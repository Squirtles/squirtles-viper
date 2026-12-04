local maximum_wanted_level = 5
local timer_ticks = 0
local menu_state = "closed"
local native_status = "Ready"

local function invoke(hash, signature, args, on_success)
    local queued, request_or_error = squirtlesviper.native.invoke(
        hash, signature, args, function(ok, result)
            if ok then
                on_success(result)
            else
                native_status = result
            end
        end)
    native_status = queued and "Request queued" or request_or_error
end

local function player_action(hash, argument_type, argument)
    invoke("0x2DFE46C8D8A0DAA1", { args = { "int32" }, returns = "ped" }, { 0 },
        function(ped)
            if ped[1] == 0 and ped[2] == 0 then
                native_status = "Local player is not ready"
                return
            end
            invoke(hash, { args = { "ped", argument_type }, returns = "void" },
                { ped, argument }, function()
                    native_status = "Action completed"
                end)
        end)
end

squirtlesviper.on_tick(1000, function()
    timer_ticks = timer_ticks + 1
end)

squirtlesviper.on_event("menu.open", function()
    menu_state = "open"
end)

squirtlesviper.on_event("menu.close", function()
    menu_state = "closed"
end)

squirtlesviper.register_tab("Quick actions", function(ui)
    ui.text("Lua script menu")
    ui.text("Timer ticks: " .. timer_ticks)
    ui.text("Menu event: " .. menu_state)
    ui.separator()

    if ui.button("Enable invincibility") then
        player_action("0x3BD903475A3C78C9", "bool", true)
    end

    if ui.button("Disable invincibility") then
        player_action("0x3BD903475A3C78C9", "bool", false)
    end

    if ui.button("Restore stamina") then
        player_action("0x76405DE098A97F2F", "float", 1.0)
    end

    if ui.button("Clear wanted level") then
        player_action("0x88C97E5E37D82C5F", "int32", 0)
    end

    local changed, level = ui.slider_int("Maximum wanted level", maximum_wanted_level, 0, 5)
    if changed then
        maximum_wanted_level = level
        invoke("0x11DC91E6D75B42D3", { args = { "int32" }, returns = "void" }, { level },
            function()
                native_status = "Maximum wanted level updated"
            end)
    end

    ui.text("Native status: " .. native_status)
end)
