# Squirtles VIper

English | [简体中文](README.zh-CN.md)

squirtlesviper is a GTA VI single-player trainer for Windows x64, loaded into the game by a small VIper mod. The Native runtime targets Scarlett `1.0.2.1`. The menu is a separate Win32/D3D11 window drawn over the game.

## Squirtles VIper

Squirtles VIper is the trainer packaged for [VIper](https://github.com/divyeshganta/viper), the GTA VI modding framework: a single-player trainer for use with your own game dump only. It ships with a redesigned in-game menu, a full session journal for every interaction and a mod-data dump for building your own mods.

### What's new

- **New menu.** Sidebar navigation (Play / World / System), card layout, animated switches, health and stamina meters, a runtime status pill, toast notifications for every result and a live status bar. The window remembers where you dragged it and which page you were on.
- **Stays open when you tab out.** Alt+Tab no longer hides the menu. It stays on top of the game and is still there when you come back. **Insert** or **Esc** (or the × in the header) hides it. The old behaviour is available under **Session → Settings → Hide the menu when the game loses focus**.
- **Session journal.** Every click, toggle, slider commit, selection, feature call (with its arguments, whether it was accepted and the status it produced), Native call (hash, name, handler, arguments, return value, timing), queue push/run, memory read/write/scan, Lua load/error/event, window focus change, hotkey and periodic game-state snapshot is written as text. See [Journal files](#journal-files).
- **Mod data dump.** When the Native runtime comes up (and on demand from **Developer → Dump mod data now**) the trainer writes the game image layout, imports, memory map, resolved runtime signatures, the full Native handler table joined with Native names, Natives missing from this build, call statistics, catalogs and the Lua API reference to `%LOCALAPPDATA%\squirtlesviper\moddata\`. See [Mod data](#mod-data).
- **Developer page.** Journal folder, per-channel recording switches, verbose Native logging, a live colour-coded event feed, a searchable table of every Native called this session and one-click state snapshots.

**How it plugs into VIper.** VIper links every DLL in the game's `mods\` folder into its patched copy of the game (`<game>.viper`). Those mods are `no_std` Rust with no Windows imports, so the full trainer (D3D11 menu, MinHook hook, Lua, journal) cannot be linked in. Squirtles VIper therefore has two parts:

| Part | File | Where it goes |
| --- | --- | --- |
| Bootstrap VIper mod (Rust, `viper-mod/`) | `squirtles_viper_boot.dll` | `<game folder>\mods\` |
| Trainer | `squirtlesviper.dll` | `%LOCALAPPDATA%\squirtlesviper\bin\` (**not** in `mods\`) |

When you are first in the game (VIper's `on_start`), the bootstrap finds `LoadLibraryW` through the process environment block and loads the trainer. **F7** retries the load manually (for example after reinstalling while the game runs). The trainer then runs in standalone mode: it waits for the game window and the game image, accepts VIper's patched image (same build timestamp, larger image, or, if the timestamp was rewritten, the script-update signature), validates its signatures and installs its hook.

**Install.**

1. Install Visual Studio 2022 with the C++ desktop workload, and Rust from https://rustup.rs (the default `x86_64-pc-windows-msvc` toolchain includes `rust-lld`).
2. Double-click `build.bat`. It builds the trainer and the bootstrap mod into `dist\squirtles-viper\`.
3. Double-click `install-viper.bat` and paste your game folder (the one with `game_scarlett_master.exe` and VIper's `mods` folder). It is remembered in `game-folder.txt`. You can also pass it: `install-viper.bat "D:\GTA VI"`.
4. Start the game with `viper.exe` (VIper relinks the mods folder by itself), enter Story Mode and press **Insert**.

The bootstrap writes to `viper.log` (or `mods\squirtles-viper-boot.log` when several mods are linked): `squirtles: loaded ... Press Insert for the menu.` or the reason it could not load.

**Build ABI.** `viper-mod/Cargo.toml` depends on VIper from GitHub. VIper's link ABI must match the VIper release you run; if VIper refuses the mod after an update, run `cargo update` in `viper-mod` and rebuild, or point the dependency at your local VIper checkout (`viper = { path = "..." }`).

**Hotkeys.** The trainer uses **Insert**; VIper's own trainer uses F4/F5/F12; the bootstrap uses F7 (rebindable in `viper.toml` as `squirtles_load_trainer`).

**Not yet tested in-game.** The bootstrap was type-checked against VIper's documented API (`register!`, `Mod::on_start`, `Mod::action`, `Key::F7`); if VIper's `on_start` signature differs in your release, the compiler will point at `viper-mod/src/lib.rs`. If the menu opens but features say the runtime is not ready, VIper probably patched code the trainer hooks: use **Session → Export report** and **Developer → Dump mod data** and send both.

**Export report.** On the **Session** tab, **Export report + copy to clipboard** writes a plain-text diagnostic report to `%LOCALAPPDATA%\\squirtlesviper\\exports\\squirtlesviper-report-<timestamp>.txt` and copies the same text to the clipboard. It contains the build time, process and game image details, native handler count, feature availability, loaded modules, saved locations, installed Lua scripts, and the full log.

**Windows shortcut.** Double-click `build.bat` to configure, build, collect and zip everything into `dist\\`, then `install-viper.bat` to install the trainer and the bootstrap mod. It needs Visual Studio with the C++ workload and an internet connection for the first run. `clean.bat` wipes `build` and `dist`.

## Running the trainer

The archive includes a Chinese quick-start guide covering player controls, language selection, updates, and troubleshooting. [Usage guide](USAGE.zh-CN.txt)

1. Start VIctory and enter Story Mode. Run `squirtlesviper.exe` with `squirtlesviper.dll` in the same folder.
2. Select the game window and click **Inject DLL**. If you have multiple windows, use the title and PID to select the right one.
3. Return to the game and press **Insert** to open the menu. Drag the header to move it. Press **Insert**, **Esc** or the × to hide it. Alt+Tab no longer hides it.
4. To unload the trainer while VIctory keeps running, select the loaded instance and click **Unload DLL**.

The loader refreshes every 2.5 seconds. Click **Refresh** to update the list immediately. The loader identifies VIctory by the runner executable name, so window titles such as `Americas | VIctory` work with the expected executable name.

The CLI provides the same operations.

```powershell
.\squirtlesviper-cli.exe list
.\squirtlesviper-cli.exe attach <PID>
.\squirtlesviper-cli.exe detach <PID>
```

## Interface language

In the loader, use **Language** (中文界面为 **语言**) to select **System default**, **English**, or **简体中文**. The loader updates immediately and saves the selection for your Windows account. The in-game menu applies it the next time you open the menu with **Insert**.

**System default** follows the Windows display language and falls back to English for unsupported languages. The in-game menu also falls back to English if neither Microsoft YaHei nor SimSun is available. The language setting covers the built-in interface. Command-line output, diagnostic details, and Lua script text appear in their original language.

The translation catalog stores both languages for each built-in string. Keep format placeholders and the ImGui identifier after `###` consistent across translations. [Translation catalog](src/translations.inc)

## Features

User feedback (2026-11-30): health and vehicle spawning work, and the user reports no issues with the current features. References below to pending in-game verification describe the earlier static-analysis stage. No additional tests were run.

- **Session** displays the process ID, build, log path, diagnostics export and settings.
- **Logs** shows recent runtime messages with a filter.
- **Developer** shows the session journal, mod data, Native call statistics and a live event feed.
- **Player** provides invincibility, stamina restoration, clearing the wanted level, setting the maximum wanted level, and teleporting to an active map waypoint. Teleport moves the player's current vehicle when occupied and the player when on foot. Native calls run on the game's script thread.
- **Set cash** on the **Player** tab sets the current player's cash balance to the entered nonnegative integer. The operation resolves the cash item from the current inventory on the game script thread and reads the amount back after writing it. A failure appears in the status and log.
- **Set wanted level** applies the selected level from 0 to 6 using `SET_PLAYER_WANTED_LEVEL` on the game script thread.
- **Health** on the **Player** tab shows the current and maximum health while the tab is open. **Restore health** uses the current maximum and reads health back after applying it.
- **Player protection and movement** adds six-part armour refill, prevent ragdoll, invisibility, extended underwater breathing and noclip. Close the menu for noclip movement: WASD, Space/Ctrl up/down, Shift for triple speed. It follows the camera and moves the occupied vehicle when applicable; movement pauses when the menu is open or the game loses focus.
- **Attributes** applies four attribute ranks (0–100) for Lucia or Jason, criminal record levels (0–3), and relationship points (0–100). Ranks update the paired statistics; criminal records use staged transitions and confirm the resulting game level. Relationship changes also synchronize the grade. These controls affect character progress.
- **Add cash through inventory transaction** adds the entered amount (1–10,000,000) through game-owned reward requests in batches of at most 100,000. Each batch waits for the expected balance before continuing. A timeout stops processing without resubmitting; a request already sent can still complete. The existing **Set cash** button continues to set a target balance directly.
- **Vehicle** provides repair, engine start/stop, cleaning, and uprighting while preserving the current heading. Enter the vehicle before using these actions.
- **Vehicle resources** adds normalized fuel/charge refill, bulletproof tyres, and a nitro kit with continuous refill. Nitro uses the game's existing controls; installation is confirmed by reading the fitted part. Leaving/changing vehicles, disabling the switch or unloading requests restoration of the original part. No replacement is repeatedly queued after a failure.
- **Vehicle spawning** embeds 329 candidate models with 24 established categories plus Other, case-insensitive display/internal-name search, and copying the occupied vehicle's model. Filtering preserves the selection; check **Selected** before spawning. Missing display names use internal names, and no external catalog file is required. Select an open space 5–30 metres ahead and click **Spawn vehicle ahead**. The game checks model validity and vehicle type, then loads the model before submitting one creation request and observing new matching vehicles nearby. **Stop waiting** releases the model request and stops observation; an accepted creation request may still complete. Copying a model does not copy modifications or damage, and spawning does not automatically seat the player. The 329 entries have not each been verified in-game; boats and aircraft need suitable locations, and trailers/trains may need a separate creation flow.
- **Weapons** lets you search by name or filter by category and request a single weapon for the current character. The menu reports when the weapon appears in inventory. Ammo refill acts on the equipped weapon, and infinite ammo clip has its own switch.
- **Stamina multipliers** on **Player** controls depletion and recharge from 0x to 5x. Current stamina is displayed alongside health. Use **Restore original multipliers** to undo the override.
- **Map** provides waypoint teleportation and named saved locations. Saving the same name updates its position and heading. Select a location to return to it or delete it. Locations are stored at `%LOCALAPPDATA%\squirtlesviper\locations.txt` and shared between trainer sessions.
- **Teleport loading** requests destination collision over several script updates, checks readiness and then applies coordinates and heading. Waypoints query ground height; saved locations keep their recorded height. Teleport can be cancelled, times out after 12 seconds, and stops on a character/vehicle change. Completion clears the streaming focus and checks the resulting coordinates.
- **World** provides hour/minute controls, slow motion from 0.1x to 1x, and weather selection from the game's loaded weather list. Unknown weather types are identified by their hash. Restore buttons return speed and weather to their previous settings.
- **Scripts** loads local Lua files that can add custom tabs and call game Natives. The archive includes [quick actions](examples/quick_actions.lua), [Native invocation](examples/native_invoke.lua), a [player-position probe](examples/position_probe.lua), and separate [vehicle stolen](examples/vehicle_flags.lua) and [player-owned](examples/vehicle_flags.lua) flag buttons.
- The DLL supports unloading and reloading through a dedicated stop event and `FreeLibraryAndExitThread`.

Temporary player and vehicle switches follow the current entity while the menu is hidden. Disabling, changing entity or unloading requests restoration of captured settings on the game script thread. A stalled script thread can prevent cleanup, which is recorded in the log. Cash and character progress changes persist as game changes rather than temporary switches. The PS5-derived additions were checked against the Scarlett image and compiled, without running tests or verifying their effects in-game. The full paint/mod catalogue is not included. Vehicle spawning currently provides a small model selection and nearby-vehicle detection rather than a complete model catalogue or a game completion receipt. [Reverse-engineering evidence and implementation limits](analysis/ps5-feature-port.md) · [Vehicle spawn IDB analysis](analysis/vehicle-spawn-scarlett.md)

## Native Explorer

The **Natives** page lists every Native handler found in the running game (6,818 on Scarlett 1.0.2.1) with its namespace, argument slots and return type from `data/native_signatures.tsv` (generated from the 1.0.2.1 handler analysis).

- Filter by name, hash or RVA, namespace (ENTITY / PED / VEHICLE / PLAYER / MISC), return type, named, favorites or "called this session".
- Arguments are pre-filled from the signature. A 16-byte slot pair becomes an **entity** (player ped, current vehicle, last returned entity, custom GUID) or a **vector3** (player position, waypoint, 5 m ahead, custom). Other kinds: int, float, bool, hash (model/weapon name, hashed with JOAAT), raw u64, string.
- **Call on script thread** runs it and shows the result decoded as bool / int / uint / float / int64 / vector3 / GUID. A 16-byte result that is not a plausible vector becomes the "last returned entity" for the next call. **Repeat every N ms** turns any getter into a live readout.
- **Copy as Lua** produces a ready `squirtlesviper.native.invoke(...)` call; **Save name** stores your own name in `%LOCALAPPDATA%\\squirtlesviper\\data\\user_names.tsv`, which then appears everywhere (journal, mod data, Lua).
- Names: your own > 78 names verified by the trainer's own calls > the bundled database. The first session journal showed the database mislabelled stamina getters (`0x49EC11AA34BD501D` returned 40.8, not max health); verified names fix those.
- Every explorer call is journaled (`action.log`: `explorer.invoke` / `explorer.result`; `native.log` with origin `explorer`).

Calling a Native with the wrong arguments can crash the game: start with getters and save first.

Lua additions: `squirtlesviper.native.name(hash)` and `squirtlesviper.native.signature(hash)` (namespace, rva, argc, slots, returns, available).

The **Developer** page also gained a **Live state** card (player ped GUID, health, position, heading, vehicle, menu state) from the 5-second snapshots, and the status bar no longer stays on "Native runtime is starting." once the runtime is ready.

## Journal files

Each session writes to `%LOCALAPPDATA%\squirtlesviper\trace\<yyyyMMdd-HHmmss>-pid<PID>\` (the newest session is named in `trace\LATEST.txt`).

| File | Contents |
| --- | --- |
| `session.txt` | Build, process, trainer module, Windows version, hardware |
| `all.log` | Every event in order, human readable |
| `events.tsv` | Every event as one row: sequence, wall time, microseconds since start, thread id and role, channel, event, page, fields |
| `ui.log` | Button clicks, switches, slider/input commits, selections, page changes, Lua script widgets |
| `action.log` | Each feature call with its arguments, whether it was accepted, the status at that moment, runtime state and queue depth |
| `status.log` | Status transitions, including results produced on the game script thread with their duration |
| `native.log` | Native calls: hash, name, handler VA and RVA, origin (`trainer` / `lua`), raw argument slots, return slots, microseconds. Rate-limited to 12 lines per hash per second; the suppressed count is shown on the next line |
| `native_stats.tsv` | Every Native called: count, total/average/max time, first/last call, origins, last arguments and return (refreshed every 5 s) |
| `queue.log` | Script-thread queue pushes, each queued action's run time and batch totals |
| `memory.log` | Every memory read/write (address, game RVA, size, bytes) and pattern scan (module, section, pattern, result, time) |
| `lua.log` | Script loads, errors and events |
| `window.log`, `input.log` | Menu open/close with reason, focus changes, game minimize/restore, Insert/Esc, mouse clicks |
| `state.log`, `state/latest.txt` | Player ped, existence, health, position, heading, vehicle, vehicle position/rotation plus menu state — every 5 s and after every action |
| `lifecycle.log`, `log.log` | Startup, runtime resolution, feature availability changes, mod data dumps; a mirror of the classic log |

Channels can be switched off individually on the **Developer** page; the choice is saved in `%LOCALAPPDATA%\squirtlesviper\settings.ini`.

## Mod data

`%LOCALAPPDATA%\squirtlesviper\moddata\` (latest) and `trace\<session>\moddata\` (per session):

| File | Contents |
| --- | --- |
| `game_image.txt` | PE header fields, data directories, entry point, rebase delta |
| `sections.tsv`, `memory_map.tsv` | Section table and the full VirtualQuery map of the game image |
| `imports.tsv`, `exports.tsv` | Every import with its IAT slot and resolved target; exports |
| `runtime.txt` | Signatures and addresses resolved at startup (UpdateAll, TLS holder, thread hash count/table) and the handler calling convention |
| `natives.tsv` | All Native handlers found at runtime: hash, name, namespace, VA, RVA, database RVA and whether it matches, parameters, return type |
| `natives_missing.tsv` | Database Natives without a handler in this build |
| `natives_called.tsv` | Natives called this session, with timing and last arguments |
| `weapons.tsv`, `vehicles.tsv`, `weather.tsv`, `locations.tsv` | Catalogs with keys, internal names and categories |
| `features.tsv` | Feature availability and current switch states |
| `modules.tsv`, `threads.tsv` | Loaded modules and threads |
| `lua_api.txt` | Lua API reference |

Names come from `data\natives.tsv` next to the DLL (installed from `analysis/native-handlers-scarlett-1.0.2.1.tsv`).

## Lua scripting

Place Lua 5.4 source files in `%LOCALAPPDATA%\squirtlesviper\scripts`, then select **Reload scripts** on the **Scripts** tab. Each `.lua` file can register one or more tabs. Script errors appear in the log and disable the affected script.

```lua
squirtlesviper.register_tab("My menu", function(ui)
    ui.text("Single-player script example")
    if ui.button("Write to log") then
        squirtlesviper.log("Menu button clicked")
    end
end)
```

Available controls are `ui.text`, `ui.button`, `ui.checkbox`, `ui.slider_int`, and `ui.separator`. Use `squirtlesviper.on_tick(interval_ms, callback)` for tasks that run every 16 to 60,000 milliseconds, including while the menu is hidden. Use `squirtlesviper.on_event(name, callback)` for `menu.open` and `menu.close`. The event callback receives the event name.

### Native calls

`squirtlesviper.native.invoke(hash, signature, args, callback)` accepts a 64-bit hash as a Lua integer, a decimal string, or a hexadecimal string with a `0x` prefix. The script provides the signature. For example, `{ args = { "ped", "bool" }, returns = "void" }` describes arguments of the form `{ ped, true }`.

Supported types are `bool`, `int8/uint8`, `int16/uint16`, `int32/uint32`, `int64/uint64`, `float`, `double`, `pointer`, `string`, `guid`, `ped`, `entity`, and `vector3`. Pass pointer addresses as Lua integers or hexadecimal strings. The host passes string arguments as pointers to NUL-terminated buffers and returns `string` results as integer addresses. GUID, Ped, and Entity values use the array `{ low, high }` in both arguments and results. Indices `1` and `2` contain the low and high 64-bit Lua integers. Vector3 values use a three-number array. Each call can use up to 32 Native argument slots.

Queueing returns `true, request_id` on success or `nil, error` on failure. After execution the callback receives `true, result`, `true` for a `void` return, or `false, error`. [Native call example](examples/native_invoke.lua)

### Memory API

`squirtlesviper.memory` provides asynchronous operations. Submission returns `true, request_id` or `nil, error`. An execution error reaches the callback as `false, error`.

| Function | Success callback |
| --- | --- |
| `find_pattern(module, section, pattern, callback)` | `callback(true, address)` |
| `read(address, type, callback)` | `callback(true, value)` |
| `write(address, type, value, callback)` | `callback(true)` |
| `read(address, "bytes", length, callback)` | `callback(true, data)` |
| `write(address, "bytes", data, callback)` | `callback(true)` |

`find_pattern` looks for a unique match in the readable regions of one PE section. Select `"game"` for the detected game image, `"self"` for the process's main executable, or provide the file name of a loaded module. For example, use `".text"` as the section and `"48 8B ?? 89"` as the pattern. Each `??` matches one byte. Patterns support up to 256 bytes. Zero matches and multiple matches produce separate errors.

Pass addresses as nonzero Lua integers, decimal strings, or hexadecimal strings with a `0x` prefix. Read and write support `bool`, `int8/uint8`, `int16/uint16`, `int32/uint32`, `int64/uint64`, `float`, `double`, and `pointer`. A `bool` occupies one byte and a pointer occupies eight bytes. Lua represents a `uint64` with its highest bit set as a signed integer with the same bit pattern. Raw transfers support 1 to 65,536 bytes in a Lua string, including embedded NUL bytes. Writes require writable, non-executable pages.

Pattern scans run on a dedicated worker. A separate memory worker processes reads and writes in submission order, and the Lua scheduler delivers the callbacks. Scans, memory transfers, and Native calls use separate queues. Chain dependent operations in their completion callbacks. The game can update the same data concurrently, so reads of several fields can reflect different game updates. Reloading scripts cancels their queued memory requests and drops their old callbacks. A write already in progress can still finish.

## Runtime and diagnostics

Logs are stored at `%LOCALAPPDATA%\squirtlesviper\logs\squirtlesviper-<PID>.log`. They include Native handler discovery, signature validation, hook installation, player Native checks, queueing, and unload status. A DLL logging thread writes to disk.

The Native runtime identifies Scarlett `1.0.2.1` using the PE timestamp and image size. It validates the Native stubs and script-update signatures before installing the MinHook hook. It resolves Native handlers from the PE exception directory and drains the Native queue from the hooked script-update function.

The local `game_scarlett_master.exe` has SHA-256 `E95020B2FA4A721DB3DF59FDECF75621730AC559D8835252F6C3B658D5A08993`. The health, vehicle repair, and ammo refill Native argument and return layouts were checked against this executable. Their gameplay effects still need in-game confirmation. Health uses the integer Native getters from the newer supplied Native list. [ScriptHookVI Native notes](https://github.com/larpingvibecoder/gta-vi-scripthook/blob/main/docs/natives-database.md) · [GTA VI Native database](https://github.com/OnlyMoisties/gta6-native-db)

The invincibility, stamina, and wanted-level hashes each matched once in `.text` of the tested Xbox image. Invincibility was verified in-game on this build. Stamina and wanted-level effects still need individual Xbox verification. The player controls call `SET_PED_STAMINA_FULL_FRACTION(ped, 1.0)`, `SET_PLAYER_WANTED_LEVEL(ped, 0)`, and `SET_MAX_WANTED_LEVEL(level)` for these actions.

## Building

GitHub Actions builds Windows x64 Release on pushes to `main`, pull requests targeting `main`, and manual runs. Open **Actions → Windows build**, select a successful run, and download **Squirtles-VIper-windows-x64** from **Artifacts**. Extract the artifact to get the program ZIP, which includes the programs, usage guide, Lua examples, and licenses. The workflow uses `BUILD_TESTING=OFF`.

Install Visual Studio 2022 with the C++ desktop workload and CMake 3.24 or later. CMake builds Lua 5.4.8 statically. It verifies the dependency archives and uses local copies when present in the repository root.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
cmake -S . -B build/squirtlesviper-package-build -G "Visual Studio 17 2022" -A x64 -DBUILD_TESTING=OFF
cmake --build build/squirtlesviper-package-build --config Release --parallel
cmake --install build/squirtlesviper-package-build --config Release --prefix build/squirtlesviper-release
New-Item -ItemType Directory -Force build/squirtlesviper-distribution
Copy-Item build/squirtlesviper-release/squirtlesviper.exe,build/squirtlesviper-release/squirtlesviper-cli.exe,build/squirtlesviper-release/squirtlesviper.dll,build/squirtlesviper-release/README.md,build/squirtlesviper-release/README.zh-CN.md,build/squirtlesviper-release/LICENSE,build/squirtlesviper-release/LICENSE-Dear-ImGui.txt,build/squirtlesviper-release/LICENSE-MinHook.txt,build/squirtlesviper-release/LICENSE-Lua-5.4.txt build/squirtlesviper-distribution
New-Item -ItemType Directory -Force build/squirtlesviper-distribution/examples
Copy-Item build/squirtlesviper-release/examples/quick_actions.lua build/squirtlesviper-distribution/examples
Copy-Item build/squirtlesviper-release/examples/native_invoke.lua,build/squirtlesviper-release/examples/position_probe.lua,build/squirtlesviper-release/examples/vehicle_flags.lua build/squirtlesviper-distribution/examples
Compress-Archive -Path build/squirtlesviper-distribution/* -DestinationPath build/squirtlesviper-x64.zip -Force
```

The ZIP contains the project license and the licenses for Dear ImGui v1.92.6, MinHook v1.3.4, and Lua 5.4.8. [Project license](LICENSE)

CTest uses a standalone Win32 host to exercise loading, startup logging, menu visibility, title-bar dragging, control hit testing, unloading, reloading, and the Lua memory API. Test **Insert** and **Esc** with the actual game window focused. In-game testing confirmed that the loader found the correct runner, the DLL loaded, the log recorded 6,818 Native handlers and hook initialization, and VIctory remained responsive.
