# Squirtles VIper

[English](README.md) | 简体中文

GTA VI 单机修改器项目。

squirtlesviper 是一个独立的 Windows x64 修改器程序。运行 `squirtlesviper.exe`，它会将同目录的 `squirtlesviper.dll` 加载到可见游戏窗口所属的 VIctory runner。菜单由 DLL 内独立的 Win32/D3D11 窗口绘制，不修改 VIctory 源码，也不替换 VIctory 的 F1/F3 面板。

## 新功能

- **全新菜单**：侧边栏导航（游玩 / 世界 / 系统）、卡片布局、动画开关、生命与体力条、运行时状态标签、操作结果提示和底部状态栏。菜单会记住拖动位置和上次打开的页面。
- **切出游戏不再关闭**：Alt+Tab 后菜单保持打开，回到游戏时仍在原处。按 **Insert**、**Esc** 或右上角 × 隐藏。如需旧行为，可在 **会话 → 设置** 中开启“游戏失去焦点时隐藏菜单”。
- **会话记录**：每次点击、开关、滑块、选择、功能调用（参数、是否接受、结果状态）、Native 调用（哈希、名称、处理函数、参数、返回值、耗时）、队列、内存读写与特征码扫描、Lua 事件、窗口焦点、热键以及定时游戏状态快照，都会以文本写入 `%LOCALAPPDATA%\squirtlesviper\trace\<会话>\`（all.log、events.tsv 以及按频道分开的 *.log）。
- **模组数据导出**：Native 运行时就绪后（或在 **开发者 → 立即导出模组数据**），写入 `%LOCALAPPDATA%\squirtlesviper\moddata\`：PE 头、节表、导入/导出、内存布局、运行时签名地址、带名称的完整 Native 表、本次调用统计、武器/载具/天气目录与 Lua API 参考。
- **Native 浏览器**（Native 页面）：列出全部 6818 个 Native，按命名空间/返回类型筛选；根据签名自动填写参数（玩家、当前载具、坐标、导航点等），在脚本线程调用并以多种方式解析结果；可收藏、重命名、定时重复调用、复制为 Lua。Lua 新增 `squirtlesviper.native.name` 与 `squirtlesviper.native.signature`。
- **开发者页面**：记录文件夹、按频道开关、实时事件流、Native 调用统计表和一键状态快照。

## 运行

发行包附带「USAGE.zh-CN.txt」，包含各个按钮的操作步骤、语言切换、更新和常见问题。[使用说明](USAGE.zh-CN.txt)

按平时的方式启动 VIctory 并进入单机剧情，打开 `squirtlesviper.exe`。

窗口会自动列出 VIctory 进程。选中游戏窗口，点 **注入 DLL**。回到游戏按 **Insert** 打开菜单。可以拖动顶部标题区域移动窗口。再按 **Insert** 或 **Esc** 关闭。

有多个游戏窗口时，根据列表标题和 PID 选择正确的实例。加载器每 2.5 秒刷新一次，也可以点 **刷新**。

选中已加载的实例并点 **卸载 DLL**，VIctory 会继续运行。也可以用同目录的命令行版：

```powershell
.\squirtlesviper-cli.exe list
.\squirtlesviper-cli.exe attach <PID>
.\squirtlesviper-cli.exe detach <PID>
```

加载器按 runner 可执行文件名识别 VIctory 窗口。新版本的标题即使显示为 `Americas | VIctory` 也能被找到。若使用改名的 runner，加载器会跳过它。

## 界面语言

通过加载器的 **语言**（英文界面为 **Language**）菜单选择 **跟随系统**、**English** 或 **简体中文**。加载器会立即切换，并为当前 Windows 用户保存选择。游戏内菜单在下次按 **Insert** 打开时应用该设置。

**跟随系统**读取 Windows 显示语言，系统语言不受支持时使用英语。如果系统没有微软雅黑和宋体，游戏内菜单也会使用英语。语言设置覆盖内置界面，命令行输出、诊断详情和 Lua 脚本文案沿用各自的语言。

内置文案集中在翻译表中，每条文案包含中英文翻译。修改翻译时需保持格式占位符和 `###` 后的 ImGui 控件标识一致。[翻译表](src/translations.inc)

## 当前功能

用户实机反馈（2026-11-30）：生命、刷车正常，当前功能均没有问题。以下静态核对和未验证描述记录的是收到该反馈之前的分析状态，未额外运行测试。

- **会话**页面显示游戏进程 PID。
- **日志**页面显示最近运行日志，**会话**页面显示日志文件路径。
- **玩家**页面提供本地角色无敌、恢复体力、清除通缉等级、设置最高通缉等级和传送到地图标点。乘坐载具时传送整辆载具，步行时传送玩家。Native 请求在游戏脚本线程执行。
- **设置现金**位于**玩家**页面。输入大于或等于零的整数，点击**设置现金**，将当前角色的现金余额设为该金额。操作在游戏脚本线程中查找当前库存里的现金条目，写入后读取确认。失败原因会显示在状态栏和日志中。
- **设置通缉等级**位于**玩家**页面，选择 0 到 6 后点击按钮，在游戏脚本线程调用 `SET_PLAYER_WANTED_LEVEL` 应用所选等级。
- **生命值**在**玩家**页面打开时刷新，显示当前生命和最大生命。点击**恢复生命**将生命设为当前上限，并读取确认结果。
- **玩家防护与移动**新增六部位护甲补满、禁止倒地、隐身、延长水下憋气和穿墙。穿墙关闭菜单后使用 WASD 移动、空格/Ctrl 升降、Shift 三倍加速，方向跟随镜头；在载具中移动当前载具。菜单打开或游戏失去焦点时暂停移动。
- **属性**页面可分别设置露西亚、杰森的四项属性等级（0–100）、犯罪档案等级（0–3）和伴侣关系点数（0–100）。属性同时更新对应统计项；犯罪档案按步骤转换并回读等级确认；伴侣关系点数会同步对应等级。这些操作会改变角色进度。
- **通过库存交易增加现金**将输入金额作为增量，范围为 1–10,000,000，每批最多 100,000，等待读取到预期余额后才继续下一批。超时停止且不重复提交，已提交请求仍可能完成。原有**设置现金**按钮继续直接设置目标余额。
- **载具**页面提供修复、引擎开关、清洁和扶正操作，扶正时保留原朝向。请先进入需要操作的载具。
- **载具资源**新增补满燃油/电量、防弹轮胎、氮气套件与持续补充。氮气沿用游戏本身的操作，安装后查询部件确认；关闭、下车、换车和卸载时请求恢复原装部件，失败时停止自动安装。
- **车辆生成**内置 329 个候选车型，支持 24 个已有分类及“其他”、按显示名称或内部名搜索，并保留复制当前乘坐载具车型。筛选不会更换已选车型，点击前可查看“已选车型”。名称缺失时显示内部名；目录不需要额外文件。在前方选择空地，设置 5–30 米距离后点击**在前方生成载具**。模型通过当前构建的有效性和载具类型检查、加载后提交一次请求，再检测目标附近的新载具。**停止等待**释放模型请求并停止观察，已经交给游戏的生成请求仍可能完成。复制车型不复制改装和损伤，生成后不会自动上车。329 为候选数，尚未逐车型实机验证；船艇、飞行器需合适场地，挂车和列车可能需要专用创建流程。
- **武器**页面可按名称搜索或按分类筛选，选中后点击「获取武器」即可请求单件武器，菜单在确认入库后显示结果。补弹作用于已装备的武器，无限弹匣有独立开关。
- **玩家 → 体力倍率**可设置 0 到 5 倍的消耗及恢复倍率，并可恢复原倍率。体力数值与生命值一起刷新。
- **地图**页面提供标点传送和地点收藏。输入名称保存当前位置及朝向，保存同名地点会更新原记录。选中地点可传送或删除。地点保存在 `%LOCALAPPDATA%\squirtlesviper\locations.txt`，重新加载修改器后仍然保留。
- **传送加载流程**会跨多次脚本更新请求目标区域碰撞并检查就绪，然后应用位置和朝向。标点传送查询地面高度，收藏传送保留记录高度；支持取消、12 秒超时和切换角色/载具时停止，结束清理加载焦点并读取位置确认。
- **世界**页面可设置小时和分钟、应用 0.1 到 1 倍慢动作，以及选择游戏实际加载的天气。未识别名称的天气通过 hash 区分。速度和天气均提供恢复原设置的按钮。
- **脚本**页面加载本地 Lua 脚本。脚本可以创建自己的 ImGui 页签，并通过 `squirtlesviper.native.invoke` 调用游戏 Native。发行包附带快捷操作、Native 调用、玩家坐标读取，以及两个独立按钮用于清除当前载具盗窃标记、标记为玩家曾拥有的示例。
- DLL 通过专用退出事件和 `FreeLibraryAndExitThread` 支持正常卸载与重新加载。

临时角色及载具开关在菜单隐藏时继续作用于当前实体。关闭、切换实体或卸载时，会在脚本线程请求恢复保存的原设置；脚本线程停滞时可能无法完成，日志会记录该情况。现金和角色进度属于实际变更，不随临时开关恢复。本次源自 PS5 菜单的新增功能已核对 Scarlett 映像并编译，未运行测试、未进行游戏内验证。完整喷漆改装目录尚未接入；车辆生成目前提供少量预设和附近新载具检测，尚非完整车型目录或游戏完成回执。[逆向依据与实现边界](analysis/ps5-feature-port.md) · [车辆生成 IDB 分析](analysis/vehicle-spawn-scarlett.md)

Lua 脚本放在 `%LOCALAPPDATA%\squirtlesviper\scripts`，每个 `.lua` 文件可注册一个或多个页签。保存脚本后，在 **脚本**页面点 **重新加载脚本**。

```lua
squirtlesviper.register_tab("我的菜单", function(ui)
    ui.text("单机脚本示例")
    if ui.button("写入日志") then
        squirtlesviper.log("菜单按钮已点击")
    end
end)
```

目前脚本控件 API 包含 `ui.text`、`ui.button`、`ui.checkbox`、`ui.slider_int` 和 `ui.separator`。周期任务通过 `squirtlesviper.on_tick(interval_ms, callback)` 注册，间隔范围为 16 到 60000 毫秒，即使菜单隐藏也会运行。`squirtlesviper.on_event(name, callback)` 支持 `menu.open` 和 `menu.close`，回调收到事件名参数。

`squirtlesviper.native.invoke(hash, signature, args, callback)` 接受 Lua 整数、十进制字符串或 `0x` 十六进制字符串作为 64 位 Native hash。签名由脚本指定，例如 `{ args = { "ped", "bool" }, returns = "void" }` 对应 `{ ped, true }`。支持 `bool`、`int8/uint8`、`int16/uint16`、`int32/uint32`、`int64/uint64`、`float`、`double`、`pointer`、`string`、`guid`、`ped`、`entity` 和 `vector3`。整数指针地址可用 Lua 整数或十六进制字符串传入。字符串参数按 NUL 结尾缓冲区地址传递，字符串返回签名按指针地址整数返回。GUID、Ped 和 Entity 的参数与回调结果均使用 `{ low, high }` 数组，下标 `1` 和 `2` 分别存放低位和高位的 64 位 Lua 整数。Vector3 使用含三个数字的数组表。每个调用最多占用 32 个 Native 参数槽。

成功入队返回 `true, request_id`。参数、签名或运行时检查失败时返回 `nil, error`。异步执行后的回调收到 `true, result`、`true`（`void` 返回）或 `false, error`。完整示例见 `examples/native_invoke.lua`。脚本错误会写入日志并停用对应脚本。脚本以 Lua 5.4 源码加载。

### Lua 内存接口

`squirtlesviper.memory` 提供以下异步接口。提交成功返回 `true, request_id`，提交失败返回 `nil, error`。执行失败时回调收到 `false, error`。

| 接口 | 成功回调 |
| --- | --- |
| `find_pattern(module, section, pattern, callback)` | `callback(true, address)` |
| `read(address, type, callback)` | `callback(true, value)` |
| `write(address, type, value, callback)` | `callback(true)` |
| `read(address, "bytes", length, callback)` | `callback(true, data)` |
| `write(address, "bytes", data, callback)` | `callback(true)` |

`find_pattern` 在一个 PE 节的可读区域内查找唯一匹配。模块可以是 `"game"`（已识别的游戏映像）、`"self"`（当前进程的主程序）或已加载模块的文件名。节名示例为 `".text"`，特征示例为 `"48 8B ?? 89"`，其中每个 `??` 匹配一个字节。特征最多 256 字节，零匹配和多重匹配会分别报错。

地址使用非零 Lua 整数、十进制字符串或 `0x` 字符串。类型支持 `bool`、`int8/uint8`、`int16/uint16`、`int32/uint32`、`int64/uint64`、`float`、`double` 和 `pointer`。`bool` 占一个字节，`pointer` 占八个字节。高位为 1 的 `uint64` 值在 Lua 中用带符号整数保留原始位。原始字节以可包含 NUL 的 Lua 字符串表示，单次访问 1 到 65536 字节。写入目标须为可写的非执行页面。

扫描在单独的后台线程执行。所有读写请求在内存工作线程按提交顺序执行，回调由 Lua 调度器执行。扫描、读写和 Native 队列各自调度，可以在完成回调里提交下一步。游戏可能同时修改这些数据，多字段读取结果可能来自不同更新时刻。重载会取消旧脚本尚未开始的内存请求并丢弃旧回调，已经开始的写入可能完成。

日志文件保存在 `%LOCALAPPDATA%\squirtlesviper\logs\squirtlesviper-<PID>.log`。Native handler 扫描、签名校验、hook 安装、玩家 Native 探测、请求队列和卸载状态都会记录。写文件由 DLL 的日志线程完成，游戏脚本更新点只投递一条内存日志。

Native runtime 按 PE 时间戳和映像大小识别 Scarlett `1.0.2.1`，验证 Native stub 与脚本更新签名后才安装 MinHook。Native handler 从映像的 Exception Directory 动态解析。任务队列直接从已 hook 的游戏脚本更新函数消费，避免 TLS 线程指针访问。

本机 `game_scarlett_master.exe` 的 SHA-256 为 `E95020B2FA4A721DB3DF59FDECF75621730AC559D8835252F6C3B658D5A08993`。生命读取与恢复、修复载具和补充弹药接口的参数及返回值布局已与此文件核对，实际游戏效果仍待确认。生命功能使用新版 Native 清单中的整数读取接口。[ScriptHookVI Native 适配说明](https://github.com/larpingvibecoder/gta-vi-scripthook/blob/main/docs/natives-database.md) · [GTA VI Native 数据库](https://github.com/OnlyMoisties/gta6-native-db)

无敌、恢复体力和通缉等级 Native hash 均在本机 Xbox 映像的 `.text` 中唯一命中。公开数据库的 `confirmed` 标记来自其对应平台，Xbox 上的实际效果仍需逐项验证。无敌已在当前游戏构建中启用。恢复体力和通缉操作调用 `SET_PED_STAMINA_FULL_FRACTION(ped, 1.0)`、`SET_PLAYER_WANTED_LEVEL(ped, 0)` 与 `SET_MAX_WANTED_LEVEL(level)`。[ScriptHookVI Native 适配说明](https://github.com/larpingvibecoder/gta-vi-scripthook/blob/main/docs/natives-database.md) · [GTA VI Native 数据库](https://github.com/OnlyMoisties/gta6-native-db)

## 构建

GitHub Actions 会在推送到 `main`、向 `main` 提交 PR 或手动运行时构建 Windows x64 Release。进入仓库的 **Actions → Windows build**，打开成功的运行，在 **Artifacts** 中下载 **Squirtles-VIper-windows-x64**，解压即可取得程序 ZIP。包内包含程序、使用说明、Lua 示例和许可证。自动构建使用 `BUILD_TESTING=OFF`。

需要 Visual Studio 2022 的 C/C++ 工作负载和 CMake 3.24+。项目固定使用 Lua 5.4.8，CMake 在构建时静态编译 Lua。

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

Dear ImGui 使用固定版本 `v1.92.6`，MinHook 使用固定版本 `v1.3.4`。下载归档 SHA-256 会在配置时校验。若根目录提供 `imgui-v1.92.6.tar.gz` 和 `minhook-v1.3.4.tar.gz` 则使用本地归档。发行包附带 MIT 项目许可证，以及 Dear ImGui、MinHook 和 Lua 的许可证。 [项目许可证](LICENSE)

CTest 使用独立的 Win32 测试宿主，验证注入、启动日志、菜单初始隐藏、标题拖动命中区域、控件区域、窗口显示与关闭、卸载日志和重新加载。Insert/Esc 需要在真实桌面中游戏获得焦点时验证。实机已验证加载器识别正确 runner、DLL 能进入本机游戏进程，文件日志包含 6818 个 Native handler 与 hook 初始化记录，VIctory 持续响应。
