#include "native_explorer.hpp"

#include "logger.hpp"
#include "moddata.hpp"
#include "native_invoker.hpp"
#include "trace.hpp"

#include <Windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>

namespace native_explorer {
namespace {

constexpr std::uint64_t kGetPlayerPed = 0x2DFE46C8D8A0DAA1;
constexpr std::uint64_t kGetVehiclePedIsIn = 0xE5D157829F6B52FE;
constexpr std::uint64_t kGetEntityCoords = 0x6C660BB25792A0F9;
constexpr std::uint64_t kGetEntityHeading = 0x91D0AAF83DCF226A;
constexpr std::uint64_t kIsWaypointActive = 0x3954A11BDFD4E440;
constexpr std::uint64_t kGetWaypointCoords = 0x3C0878C4D64CF2F8;
constexpr std::size_t kHistory = 60;

struct alignas(16) Vec4 {
    float x{}, y{}, z{}, w{};
};

std::mutex g_mutex;
std::deque<Result> g_history;
std::atomic<std::uint64_t> g_next_id{};
std::atomic<int> g_in_flight{};
std::atomic<std::uint64_t> g_last_entity_low{};
std::atomic<std::uint64_t> g_last_entity_high{};

std::uint64_t parse_number(const char* text, bool* ok = nullptr) {
    char* end{};
    const bool is_hex = text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
    const auto value = is_hex ? std::strtoull(text + 2, &end, 16)
                              : static_cast<std::uint64_t>(std::strtoll(text, &end, 10));
    if (ok) *ok = end && end != text && *end == 0;
    return value;
}

bool parse_guid(const char* text, native_invoker::scrGuid& guid) {
    // "0xHIGH:0xLOW" (journal format) or "0xLOW,0xHIGH".
    std::string value(text);
    const auto colon = value.find(':');
    const auto comma = value.find(',');
    bool a_ok{}, b_ok{};
    if (colon != std::string::npos) {
        guid.High = parse_number(value.substr(0, colon).c_str(), &a_ok);
        guid.Low = parse_number(value.substr(colon + 1).c_str(), &b_ok);
    } else if (comma != std::string::npos) {
        guid.Low = parse_number(value.substr(0, comma).c_str(), &a_ok);
        guid.High = parse_number(value.substr(comma + 1).c_str(), &b_ok);
    } else {
        return false;
    }
    return a_ok && b_ok;
}

std::string describe(const Arg& arg) {
    char buffer[160]{};
    switch (arg.kind) {
        case ArgKind::Int: std::snprintf(buffer, sizeof(buffer), "%lld", arg.integer); break;
        case ArgKind::Float: std::snprintf(buffer, sizeof(buffer), "%gf", static_cast<double>(arg.real)); break;
        case ArgKind::Bool: return arg.boolean ? "true" : "false";
        case ArgKind::Hash: std::snprintf(buffer, sizeof(buffer), "hash(\"%s\")", arg.text); break;
        case ArgKind::Raw: std::snprintf(buffer, sizeof(buffer), "raw(%s)", arg.text); break;
        case ArgKind::String: std::snprintf(buffer, sizeof(buffer), "\"%s\"", arg.text); break;
        case ArgKind::Entity:
            if (arg.entity == EntitySource::Custom) std::snprintf(buffer, sizeof(buffer), "entity(%s)", arg.guid);
            else std::snprintf(buffer, sizeof(buffer), "%s", entity_source_name(arg.entity));
            break;
        case ArgKind::Vector3:
            if (arg.vector == VectorSource::Custom)
                std::snprintf(buffer, sizeof(buffer), "vec(%.2f, %.2f, %.2f)", arg.xyz[0], arg.xyz[1], arg.xyz[2]);
            else std::snprintf(buffer, sizeof(buffer), "%s", vector_source_name(arg.vector));
            break;
        case ArgKind::Count: break;
    }
    return buffer;
}

void push_result(Result result) {
    std::lock_guard lock(g_mutex);
    g_history.push_front(std::move(result));
    while (g_history.size() > kHistory) g_history.pop_back();
}

float lo_float(std::uint64_t v) {
    float f{};
    const auto bits = static_cast<std::uint32_t>(v);
    std::memcpy(&f, &bits, 4);
    return f;
}

float hi_float(std::uint64_t v) {
    float f{};
    const auto bits = static_cast<std::uint32_t>(v >> 32);
    std::memcpy(&f, &bits, 4);
    return f;
}

bool plausible_float(float f) { return std::isfinite(f) && std::fabs(f) < 1.0e7f && (f == 0.0f || std::fabs(f) > 1.0e-6f); }

} // namespace

const char* kind_name(ArgKind kind) noexcept {
    static constexpr const char* names[]{"int", "float", "bool", "hash", "raw u64", "string", "entity", "vector3"};
    const auto i = static_cast<int>(kind);
    return i >= 0 && i < static_cast<int>(ArgKind::Count) ? names[i] : "?";
}

const char* entity_source_name(EntitySource source) noexcept {
    static constexpr const char* names[]{"player ped", "current vehicle", "last returned entity", "custom GUID"};
    const auto i = static_cast<int>(source);
    return i >= 0 && i < static_cast<int>(EntitySource::Count) ? names[i] : "?";
}

const char* vector_source_name(VectorSource source) noexcept {
    static constexpr const char* names[]{"custom", "player position", "waypoint", "5 m ahead of player"};
    const auto i = static_cast<int>(source);
    return i >= 0 && i < static_cast<int>(VectorSource::Count) ? names[i] : "?";
}

int slots(const Arg& arg) noexcept {
    return arg.kind == ArgKind::Entity || arg.kind == ArgKind::Vector3 ? 2 : 1;
}

int slots(const std::vector<Arg>& args) noexcept {
    int total = 0;
    for (const auto& arg : args) total += slots(arg);
    return total;
}

std::vector<Arg> default_args(std::uint64_t hash) {
    std::vector<Arg> args;
    const auto* signature = moddata::native_signature(hash);
    if (!signature) return args;
    const auto& t = signature->args;
    const bool entity_space = signature->name_space == "ENTITY" || signature->name_space == "PED" ||
        signature->name_space == "VEHICLE";
    bool seen_entity = false;
    for (std::size_t i = 0; i < t.size(); ++i) {
        Arg arg;
        const bool xmm_pair = t[i] == "x" && i + 1 < t.size() && t[i + 1] == "xh";
        const bool i64_pair = t[i] == "i64" && i + 1 < t.size() && t[i + 1] == "i64";
        if (xmm_pair || i64_pair) {
            // The first 16-byte argument of an entity-namespace Native is almost always the
            // entity it acts on; later ones (and those elsewhere) are usually positions.
            if ((entity_space && !seen_entity) || i64_pair) {
                arg.kind = ArgKind::Entity;
                arg.entity = signature->name_space == "VEHICLE" ? EntitySource::CurrentVehicle : EntitySource::PlayerPed;
                seen_entity = true;
            } else {
                arg.kind = ArgKind::Vector3;
                arg.vector = VectorSource::PlayerPosition;
            }
            ++i;
        } else if (t[i] == "b") {
            arg.kind = ArgKind::Bool;
        } else if (t[i] == "f") {
            arg.kind = ArgKind::Float;
        } else if (t[i] == "s") {
            arg.kind = ArgKind::String;
        } else if (t[i] == "i64" || t[i] == "?") {
            arg.kind = ArgKind::Raw;
            std::snprintf(arg.text, sizeof(arg.text), "0x0");
        } else {
            arg.kind = ArgKind::Int;
        }
        args.push_back(arg);
    }
    return args;
}

bool busy() noexcept { return g_in_flight.load() > 0; }

void remember_entity(std::uint64_t low, std::uint64_t high) noexcept {
    g_last_entity_low.store(low);
    g_last_entity_high.store(high);
}

bool invoke(std::uint64_t hash, const std::vector<Arg>& args, std::string* error) {
    const auto fail = [&](const char* reason) {
        if (error) *error = reason;
        trace::event(trace::Channel::Action, "explorer.rejected", {{"hash", trace::hex(hash, 16)}, {"reason", reason}});
        return false;
    };
    if (!native_invoker::ready()) return fail("Native runtime is not ready");
    if (!native_invoker::find_handler(hash)) return fail("no handler for this hash in this build");
    if (slots(args) > static_cast<int>(native_invoker::CallContext::max_argument_slots)) return fail("too many argument slots");
    if (g_in_flight.load() >= 4) return fail("previous calls are still waiting for the script thread");

    std::string args_text;
    for (const auto& arg : args) {
        if (!args_text.empty()) args_text += ", ";
        args_text += describe(arg);
    }
    const char* name = moddata::native_name(hash);
    const auto* signature = moddata::native_signature(hash);
    Result base;
    base.id = ++g_next_id;
    base.hash = hash;
    base.name = name ? name : trace::hex(hash, 16);
    base.args_text = args_text;
    base.returns = signature ? signature->returns : "?";
    trace::event(trace::Channel::Action, "explorer.invoke", {
        {"hash", trace::hex(hash, 16)}, {"name", base.name}, {"args", args_text}, {"id", base.id}});

    auto copy = std::make_shared<std::vector<Arg>>(args);
    ++g_in_flight;
    const bool queued = native_invoker::queue([hash, copy, base]() mutable {
        Result result = std::move(base);
        result.session_ms = trace::session_ms();
        try {
            using native_invoker::invoke;
            const auto ped = invoke<native_invoker::Ped>(kGetPlayerPed, std::int32_t{0});
            const auto vehicle = [&] { return invoke<native_invoker::Entity>(kGetVehiclePedIsIn, ped, false); };
            const auto position = [&] { return invoke<Vec4>(kGetEntityCoords, ped, true); };
            native_invoker::CallContext context;
            std::vector<std::string> strings; // keep string arguments alive for the call
            strings.reserve(copy->size());
            std::string problem;
            for (const auto& arg : *copy) {
                switch (arg.kind) {
                    case ArgKind::Int: context.push(static_cast<std::int64_t>(arg.integer)); break;
                    case ArgKind::Float: context.push(arg.real); break;
                    case ArgKind::Bool: context.push(arg.boolean); break;
                    case ArgKind::Hash: {
                        bool ok{};
                        const auto parsed = parse_number(arg.text, &ok);
                        const bool literal = ok && arg.text[0] == '0' && (arg.text[1] == 'x' || arg.text[1] == 'X');
                        context.push(static_cast<std::uint32_t>(literal ? parsed : joaat(arg.text)));
                        break;
                    }
                    case ArgKind::Raw: {
                        bool ok{};
                        const auto value = parse_number(arg.text, &ok);
                        if (!ok) problem = std::string("bad raw value: ") + arg.text;
                        context.push(value);
                        break;
                    }
                    case ArgKind::String:
                        strings.emplace_back(arg.text);
                        context.push(reinterpret_cast<std::uintptr_t>(strings.back().c_str()));
                        break;
                    case ArgKind::Entity: {
                        native_invoker::scrGuid guid{};
                        switch (arg.entity) {
                            case EntitySource::PlayerPed: guid = ped; break;
                            case EntitySource::CurrentVehicle:
                                guid = vehicle();
                                if (!guid.IsValid()) problem = "not in a vehicle";
                                break;
                            case EntitySource::LastSpawned:
                                guid.Low = g_last_entity_low.load();
                                guid.High = g_last_entity_high.load();
                                if (!guid.IsValid()) problem = "no entity returned yet";
                                break;
                            case EntitySource::Custom:
                                if (!parse_guid(arg.guid, guid)) problem = std::string("bad GUID: ") + arg.guid;
                                break;
                            case EntitySource::Count: break;
                        }
                        context.push(guid);
                        break;
                    }
                    case ArgKind::Vector3: {
                        Vec4 v{arg.xyz[0], arg.xyz[1], arg.xyz[2], 0.0f};
                        if (arg.vector == VectorSource::PlayerPosition) {
                            v = position();
                        } else if (arg.vector == VectorSource::Waypoint) {
                            if (invoke<bool>(kIsWaypointActive)) v = invoke<Vec4>(kGetWaypointCoords);
                            else problem = "no waypoint set";
                        } else if (arg.vector == VectorSource::AheadOfPlayer) {
                            v = position();
                            const float heading = invoke<float>(kGetEntityHeading, ped) * 3.14159265f / 180.0f;
                            v.x -= std::sin(heading) * 5.0f;
                            v.y += std::cos(heading) * 5.0f;
                        }
                        v.w = 0.0f;
                        context.push(v);
                        break;
                    }
                    case ArgKind::Count: break;
                }
            }
            const auto handler = native_invoker::find_handler(hash);
            if (!problem.empty()) {
                result.error = problem;
            } else if (!handler) {
                result.error = "handler disappeared";
            } else {
                const auto start = native_invoker::ticks();
                handler(&context);
                native_invoker::record_call(hash, handler, context, start, "explorer");
                LARGE_INTEGER frequency{};
                QueryPerformanceFrequency(&frequency);
                result.microseconds = static_cast<double>(native_invoker::ticks() - start) * 1e6 /
                    static_cast<double>(frequency.QuadPart ? frequency.QuadPart : 1);
                const auto* ret = static_cast<const std::uint64_t*>(context.return_data());
                result.ret[0] = ret[0];
                result.ret[1] = ret[1];
                result.ok = true;
                // A 16-byte return that is not a plausible vector is probably an entity GUID.
                if (result.returns == "v128" && (ret[0] || ret[1]) &&
                    !(plausible_float(lo_float(ret[0])) && plausible_float(hi_float(ret[0])) && plausible_float(lo_float(ret[1])))) {
                    remember_entity(ret[0], ret[1]);
                }
            }
        } catch (...) {
            result.error = "exception while building or making the call";
        }
        trace::event(trace::Channel::Action, "explorer.result", {
            {"id", result.id}, {"hash", trace::hex(result.hash, 16)}, {"ok", result.ok}, {"error", result.error},
            {"ret0", trace::hex(result.ret[0])}, {"ret1", trace::hex(result.ret[1])}, {"us", result.microseconds}});
        push_result(std::move(result));
        --g_in_flight;
    });
    if (!queued) {
        --g_in_flight;
        return fail("the script-thread queue is unavailable");
    }
    return true;
}

std::vector<Result> history() {
    std::lock_guard lock(g_mutex);
    return {g_history.begin(), g_history.end()};
}

void clear_history() {
    std::lock_guard lock(g_mutex);
    g_history.clear();
}

std::string interpret(const Result& r) {
    if (!r.ok) return "error: " + r.error;
    char line[256]{};
    std::string out;
    const auto add = [&](const char* label, const std::string& value, bool primary) {
        out += primary ? "> " : "  ";
        out += label;
        out += ": ";
        out += value;
        out += '\n';
    };
    const auto s32 = static_cast<std::int32_t>(r.ret[0]);
    std::snprintf(line, sizeof(line), "%s", (r.ret[0] & 0xFF) ? "true" : "false");
    add("bool", line, r.returns == "b");
    std::snprintf(line, sizeof(line), "%d", s32);
    add("int32", line, r.returns == "i32");
    std::snprintf(line, sizeof(line), "%u (0x%08X)", static_cast<std::uint32_t>(r.ret[0]), static_cast<std::uint32_t>(r.ret[0]));
    add("uint32 / hash", line, r.returns == "u32");
    std::snprintf(line, sizeof(line), "%.6g", static_cast<double>(lo_float(r.ret[0])));
    add("float", line, r.returns == "f");
    std::snprintf(line, sizeof(line), "%lld (0x%016llX)", static_cast<long long>(r.ret[0]), static_cast<unsigned long long>(r.ret[0]));
    add("int64 / pointer", line, r.returns == "i64");
    std::snprintf(line, sizeof(line), "%.3f, %.3f, %.3f", static_cast<double>(lo_float(r.ret[0])),
        static_cast<double>(hi_float(r.ret[0])), static_cast<double>(lo_float(r.ret[1])));
    add("vector3", line, r.returns == "v128" && plausible_float(lo_float(r.ret[0])));
    std::snprintf(line, sizeof(line), "0x%016llX:0x%016llX", static_cast<unsigned long long>(r.ret[1]),
        static_cast<unsigned long long>(r.ret[0]));
    add("GUID (high:low)", line, r.returns == "v128" && !plausible_float(lo_float(r.ret[0])));
    if (r.returns == "void") out = "> void\n" + out;
    return out;
}

std::string lua_snippet(std::uint64_t hash, const std::vector<Arg>& args) {
    const auto* signature = moddata::native_signature(hash);
    const char* name = moddata::native_name(hash);
    std::string types, values, notes;
    for (const auto& arg : args) {
        if (!types.empty()) {
            types += ", ";
            values += ", ";
        }
        char value[160]{};
        switch (arg.kind) {
            case ArgKind::Int: types += "\"int32\""; std::snprintf(value, sizeof(value), "%lld", arg.integer); break;
            case ArgKind::Float: types += "\"float\""; std::snprintf(value, sizeof(value), "%g", static_cast<double>(arg.real)); break;
            case ArgKind::Bool: types += "\"bool\""; std::snprintf(value, sizeof(value), "%s", arg.boolean ? "true" : "false"); break;
            case ArgKind::Hash: types += "\"uint32\""; std::snprintf(value, sizeof(value), "0x%08X", joaat(arg.text)); break;
            case ArgKind::Raw: types += "\"uint64\""; std::snprintf(value, sizeof(value), "\"%s\"", arg.text); break;
            case ArgKind::String: types += "\"string\""; std::snprintf(value, sizeof(value), "\"%s\"", arg.text); break;
            case ArgKind::Entity:
                types += "\"entity\"";
                std::snprintf(value, sizeof(value), "ENTITY");
                notes += "-- ENTITY: { low, high } GUID, e.g. from GET_PLAYER_PED (0x2DFE46C8D8A0DAA1) with returns = \"ped\"\n";
                break;
            case ArgKind::Vector3:
                types += "\"vector3\"";
                std::snprintf(value, sizeof(value), "{ %.3f, %.3f, %.3f }", arg.xyz[0], arg.xyz[1], arg.xyz[2]);
                break;
            case ArgKind::Count: break;
        }
        values += value;
    }
    const std::string ret = !signature ? "void" : signature->returns == "b" ? "bool" : signature->returns == "i32" ? "int32"
        : signature->returns == "u32" ? "uint32" : signature->returns == "f" ? "float" : signature->returns == "i64" ? "int64"
        : signature->returns == "v128" ? "vector3" : "void";
    char hash_text[32]{};
    std::snprintf(hash_text, sizeof(hash_text), "0x%016llX", static_cast<unsigned long long>(hash));
    std::string out = "-- " + std::string(name ? name : hash_text) + " (generated by the Squirtles Native Explorer)\n";
    out += notes;
    if (notes.size()) out += "local ENTITY = { 0, 0 }\n";
    out += "squirtlesviper.native.invoke(\"" + std::string(hash_text) + "\",\n";
    out += "    { args = { " + types + " }, returns = \"" + ret + "\" },\n";
    out += "    { " + values + " },\n";
    out += "    function(ok, result)\n        squirtlesviper.log(\"" + std::string(name ? name : hash_text) +
        ": \" .. tostring(ok) .. \" \" .. tostring(result))\n    end)\n";
    return out;
}

std::uint32_t joaat(std::string_view text) noexcept {
    std::uint32_t hash = 0;
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw >= 'A' && raw <= 'Z' ? raw + 32 : raw);
        hash += c;
        hash += hash << 10;
        hash ^= hash >> 6;
    }
    hash += hash << 3;
    hash ^= hash >> 11;
    hash += hash << 15;
    return hash;
}

} // namespace native_explorer
