local memory = squirtlesviper.memory
local function success(ok, value)
    assert(ok, value)
    return value
end

local function unexpected_callback()
    error("Rejected memory request received a callback")
end

local queued, err = memory.find_pattern("self", ".data", "ZZ", unexpected_callback)
assert(queued == nil and err:find("hex bytes"))
queued, err = memory.read(0, "int32", unexpected_callback)
assert(queued == nil and err:find("nonzero"))
queued, err = memory.read(1, "bytes", 65537, unexpected_callback)
assert(queued == nil and err:find("65536"))

success(memory.find_pattern("self", ".data", "??", function(ok, result)
    assert(not ok and result:find("multiple addresses"))
end))
success(memory.find_pattern("self", ".data", ("A9 "):rep(32), function(ok, result)
    assert(not ok and result:find("was not found"))
end))
success(memory.find_pattern("self", ".data",
    "E2 10 58 D5 49 ?? CA 1B 3E 14 A7 90 56 8F AB 2D", function(ok, result)
        local address = success(ok, result) + 16
        success(memory.read(address, "uint32", function(read_ok, initial_value)
            assert(success(read_ok, initial_value) == 0x44332211)
        end))
        success(memory.write(address, "int32", -34, success))
        success(memory.read(address, "int32", function(read_ok, updated_value)
            assert(success(read_ok, updated_value) == -34)
        end))
        success(memory.write(address, "bytes", "\0A\0B", success))
        success(memory.read(address, "bytes", 4, function(read_ok, bytes)
            assert(success(read_ok, bytes) == "\0A\0B")
        end))
        success(memory.read(1, "uint8", function(read_ok, read_error)
            assert(not read_ok and read_error:find("not readable"))
        end))
        success(memory.write(address, "uint32", 0x44332211, function(write_ok, write_error)
            success(write_ok, write_error)
            squirtlesviper.log("Memory API smoke passed")
        end))
    end))
