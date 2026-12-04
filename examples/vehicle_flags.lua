local status = "就绪"

local function with_current_vehicle(on_vehicle)
    local queued, request_or_error = squirtlesviper.native.invoke(
        "0x2DFE46C8D8A0DAA1",
        { args = { "int32" }, returns = "ped" },
        { 0 },
        function(ok, ped_or_error)
            if not ok then
                status = "读取玩家失败：" .. tostring(ped_or_error)
                squirtlesviper.log(status)
                return
            end

            if ped_or_error.low == 0 and ped_or_error.high == 0 then
                status = "当前没有有效玩家"
                return
            end

            local vehicle_queued, vehicle_or_error = squirtlesviper.native.invoke(
                "0xE5D157829F6B52FE",
                { args = { "ped", "bool" }, returns = "entity" },
                { ped_or_error, false },
                function(vehicle_ok, vehicle_or_error)
                    if not vehicle_ok then
                        status = "读取当前载具失败：" .. tostring(vehicle_or_error)
                        squirtlesviper.log(status)
                        return
                    end

                    if vehicle_or_error.low == 0 and vehicle_or_error.high == 0 then
                        status = "请先进入载具"
                        return
                    end

                    on_vehicle(vehicle_or_error)
                end)
            if not vehicle_queued then
                status = "读取当前载具请求失败：" .. tostring(vehicle_or_error)
                squirtlesviper.log(status)
            end
        end)
    if not queued then
        status = "读取玩家请求失败：" .. tostring(request_or_error)
        squirtlesviper.log(status)
    end
end

local function set_vehicle_flag(vehicle, hash, operation, value)
    local queued, request_or_error = squirtlesviper.native.invoke(
        hash,
        { args = { "entity", "bool" }, returns = "void" },
        { vehicle, value },
        function(ok, result)
            if ok then
                status = operation .. "：Native 已执行"
            else
                status = operation .. "失败：" .. tostring(result)
                squirtlesviper.log(status)
            end
        end)
    if not queued then
        status = operation .. "请求失败：" .. tostring(request_or_error)
        squirtlesviper.log(status)
    else
        status = operation .. "：等待游戏处理"
    end
end

squirtlesviper.register_tab("当前载具标记", function(ui)
    ui.text("每个按钮只修改对应的一项载具标记。")

    if ui.button("清除当前载具的盗窃标记") then
        with_current_vehicle(function(vehicle)
            set_vehicle_flag(vehicle, "0x200DA36593CD037E", "清除盗窃标记", false)
        end)
    end

    if ui.button("标记当前载具曾由玩家拥有") then
        with_current_vehicle(function(vehicle)
            set_vehicle_flag(vehicle, "0x12C6863A44A5C057", "玩家曾拥有标记", true)
        end)
    end

    ui.text("状态：" .. status)
end)
