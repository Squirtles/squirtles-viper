local status = "Press Read player position to query the current Ped."

local function log_error(message)
    status = tostring(message)
    squirtlesviper.log("Position probe: " .. status)
end

local function read_position()
    local queued, request_or_error = squirtlesviper.native.invoke(
        "0x2DFE46C8D8A0DAA1",
        { args = { "int32" }, returns = "ped" },
        { 0 },
        function(ok, ped_or_error)
            if not ok then
                log_error(ped_or_error)
                return
            end

            if ped_or_error[1] == 0 and ped_or_error[2] == 0 then
                log_error("Local player Ped is not ready.")
                return
            end

            local coords_queued, coords_request_or_error = squirtlesviper.native.invoke(
                "0x6C660BB25792A0F9",
                { args = { "entity", "bool" }, returns = "vector3" },
                { ped_or_error, true },
                function(coords_ok, coords_or_error)
                    if not coords_ok then
                        log_error(coords_or_error)
                        return
                    end

                    status = string.format(
                        "Position: X %.3f, Y %.3f, Z %.3f",
                        coords_or_error[1], coords_or_error[2], coords_or_error[3])
                    squirtlesviper.log("Position probe: " .. status)
                end)

            if not coords_queued then
                log_error(coords_request_or_error)
            else
                status = "Reading player coordinates..."
            end
        end)

    if not queued then
        log_error(request_or_error)
    else
        status = "Reading player Ped..."
    end
end

squirtlesviper.register_tab("Position probe", function(ui)
    ui.text(status)
    if ui.button("Read player position") then
        read_position()
    end
end)
