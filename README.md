# advhd-emu — AdvHD（WillPlus）`.arc` 游戏兼容运行时 / 模拟器

一个用 C++17 + SDL3 编写的原生 Linux 桌面运行时，可直接加载 AdvHD 引擎（WillPlus 系）的
`.arc` 游戏资源并执行其中的 WS2 字节码剧本，不需要原版 `AdvHD.exe`。

设计参考了 [DarthFly/advhd_ws2_tools](https://github.com/DarthFly/advhd_ws2_tools)（WS2 指令格式）、
[GalRev](https://github.com/Madao-1639/GalRev) 的 AdvHD 逆向文档（ARC/PNA/VM/归档分派）、
以及 artemis-compat 的「core + platform host」分层思路：`src/core` 是与平台无关的
引擎核心（归档、解码器、虚拟机），`src/platform` 是 SDL3 宿主（窗口、渲染、字体、音频、输入、界面）。

系统界面（标题菜单、Config、Gallery、读档/存档、回想、确认框、消息窗口与底部悬停工具栏等）
不是用 C++ 硬编码的：模拟器内嵌 Lua 5.3.6，直接加载并执行游戏自带的界面脚本
（`LegacyGame.lua`、`menu_base/menu_config/menu_gallery.lua`、`ui_*.lua` 等），由宿主提供
AdvHD 引擎原生 API（`lua_Layers` 图层/文字/命中测试/特效过渡、`lua_Registry`、`lua_Sounds`、
存档管理 cfunc、输入分发等）。只要游戏使用同一套界面脚本，界面就会按该游戏自己的脚本还原。

已在《悠馆夫人俱乐部》（Yukan madam club，中文汉化版，WS2 2.11 / UTF-16 文本）上验证：
17 个 ARC 归档全部解析；374 个 `.ws2` 剧本逐条解码与独立 Python 解码器完全一致；
可从开场品牌画面 → 标题界面 → 新游戏 → 对话/立绘/背景/选项 连续自动运行数千条消息无错误。

## 目录结构

```
advhd-emu/
├── CMakeLists.txt
├── src/
│   ├── core/
│   │   ├── util.h/.cpp    字符串、UTF-16LE→UTF-8、日志
│   │   ├── arc.h/.cpp     ARC(U16 文件名) mmap 解析 + ArcFileName.lua 分派规则 + ROR2 解密
│   │   ├── ws2.h/.cpp     WS2 2.11 字节码解码器（带偏移->PC 映射）与反汇编
│   │   ├── pna.h/.cpp     PNA(PNAP/PNAS) 包解析（标题/对话框图层提取）
│   │   └── vm.h/.cpp      WS2 虚拟机 + 图层/消息/选项/计时器/标题状态机
│   └── platform/
│       ├── config.h/.cpp  设置与存档槽元数据（config.txt、saves/、slot 列表）
│       ├── movie.h/.cpp   影片解码与播放（FFmpeg 解码 + 内置混音器 Mix_HookMusic 输出）
│       ├── luaui.h/.cpp   内嵌 Lua UI 运行时：加载游戏界面脚本 + 引擎原生 API + 图层渲染/输入
│       └── main.cpp       SDL3 宿主：渲染、文字排版、音频、输入、CLI，以及到 Lua/VM 的桥接
├── third_party/lua-5.3.6/ 内嵌 Lua 5.3.6 源码（MIT）
└── build/                 编译产物（advhd-emu）
```

## 构建

依赖：CMake ≥ 3.16、g++/gcc（C++17 / C99）、`sdl3`、`sdl3-image`、`sdl3-ttf`、`vorbisfile`（OGG 解码，内置混音器）、

FFmpeg 开发库（`libavformat`、`libavcodec`、`libavutil`、`libswscale`、`libswresample`，经 pkg-config 查找），
以及任意一款系统中文字体（如 Noto Sans CJK / 文泉驿）。

```bash
cd advhd-emu
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j8
```

## 运行

```bash
./build/advhd-emu "/mnt/E/PC/WillPlus/Yukan madam club"   # 也兼容 --game <dir>
```

窗口大小默认 1280x720（逻辑分辨率 1920x1080，可自由缩放）。

显示后端：当检测到 `WAYLAND_DISPLAY` 时优先用 SDL3 原生 **Wayland** 驱动创建窗口；
没有 Wayland 时回退 X11/XWayland。也可用环境变量 `SDL_VIDEODRIVER=wayland|x11` 强制指定。
渲染器默认 `auto`，按 **OpenGL ES 3 → OpenGL ES 2 → OpenGL ES → OpenGL → software** 的优先级
依次尝试（本机/驱动支持 OpenGL ES 3 时优先请求 ES 3.0 上下文，否则回退 ES 2；GLES/OpenGL 均为
GPU 加速，最后才回退软件渲染）。可用 `--renderer auto|opengles3|opengles2|opengles|opengl|software`、
环境变量 `ADVHD_RENDERER` 或 `config.txt` 中的 `renderer=` 指定（别名：`gles3`、`gles2`、`gles`、
`gl`、`sw`）。启动日志中的 `video driver: ..., renderer: ... (OpenGL ES 3.x ...)` 会显示实际选中的
后端及 GL 上下文版本。
全屏可用 `--fullscreen` 启动，或在 Config 的“窗口模式”中选择全屏/窗口，游戏内随时按 **F11** 或
**Ctrl/Alt+Enter** 切换；全屏状态会写入 `config.txt`。

### 操作

| 操作 | 说明 |
| --- | --- |
| 鼠标左键 / 空格 / 回车 | 推进对话（打字中先显示全文）；跳过等待；点击选项/标题按钮/界面控件 |
| 鼠标移到画面底部 / 右下 | Lua 脚本的消息窗口工具栏上滑弹出（Q.Save/QLoad/Save/Load/日志/自动/跳过/重复/Config/关闭等，均由脚本处理） |
| 鼠标右键 / Esc（游戏中） | 由脚本的右键动作处理（默认隐藏消息窗口；可在 Config 中改为打开设置/存读档界面/右键菜单）；`--legacy-ui` 时为旧版宿主菜单 |
| 数字键 1–9 | 选择对应选项 |
| 影片播放中任意键 / 鼠标左键或右键 | 跳过影片（开场 0.25 秒后生效，前 8 秒左下角显示“点击 / 按键跳过”提示） |
| F11 / Alt+Enter | 切换全屏（SDL 全屏桌面；同时同步脚本 `screenChangeNotification` 并保存设置） |
| ← / →、PageUp / PageDown | 存档/读档界面翻页；Config 选中下调整滑条；CG 全屏浏览切换上一张/下一张 |
| 标题界面按钮 | 由 `LegacyGame.lua` 的 `openTitle` 创建：Start / Load / Config / Gallery / Quit 等（悬停高亮、点击音效、过渡动画均为脚本逻辑） |
| Esc | 关闭当前叠加界面并返回上一层；标题界面逐级返回/退出程序 |

### 系统界面与存档

- **Load / Save**：Lua 脚本界面提供 100 个普通存档槽（每页 10 个，10 页）+ 5 个快速存档 + 5 个自动存档；
  存档页会显示 288x162 缩略图、日期与对话摘要，保存完成后界面即时刷新。存档记录调用栈各帧的剧本与指令位置、
  图层、flags/vars、当前说话人/对话/背景音乐；读档后原样恢复，若保存点停在对话等待处会重新显示该句并继续等待点击。
  （`--legacy-ui` 的旧版自绘界面仍使用 12 个槽位、每页 6 个的分页。）
- **Continue**：读取最近一次保存（每次保存同时写入 `saves/resume.sav` 与 `resume.png`）；没有存档时给出提示。
- **Config**：文字速度、自动播放间隔、BGM / 音效 / 语音音量、窗口/全屏模式、跳过已读开关等，由游戏 Config 脚本渲染；
  其中窗口/全屏按钮通过 `Request(SCREENMODE)` 由宿主切换 SDL 全屏并回调 `screenChangeNotification`。
- **Gallery**：CG 鉴赏为 4×3 缩略图网格（1126 张，94 页，按 `CG_PAGE.ws2` 的 `openCgBrowser` 顺序），
  点击进入全屏浏览并可左右切换；场景回放列出 `REPLAY_EXE.ws2` 的 52 个回放脚本（带中文摘要），
  点击后以 `var110=id / flag127=1` 进入回放，结束后自动清理状态回到 Gallery 子菜单；
  音乐鉴赏列出 `Bgm.arc` 中 15 首 BGM，点击即播放/高亮并显示“正在播放”。
- **影片（PlayMovie / ED.DAT）**：剧本中的 `PlayMovie` 会把控制权交给宿主，全屏播放对应的 `.dat` 影片
  （本作为 `ED.DAT`：ASF 容器、WMV3 1920×1080 30fps + WMAPro 48kHz 立体声，4 分 12.6 秒，单文件拼接多结局）。
  视频由 FFmpeg 解码为 RGBA 流式纹理按比例居中渲染，音频重采样为 S16 后经 `Mix_HookMusic` 写入现有
  内置混音器输出设备（与 BGM/SE 共用设备，音量跟随 Config 的 BGM 音量）；播放中自动停掉 BGM/语音/音效。
  播放结束、点击/按键跳过或出错时回到 VM 继续执行 `NextFile` 等后续指令（本作各结局脚本播完后返回标题）。
- **数据目录**：默认 `$XDG_DATA_HOME/advhd-emu/<游戏目录名>`（未设置时为 `~/.local/share/advhd-emu/<游戏目录名>`），
  可用 `--data-dir` 覆盖。目录下包含 `config.txt` 与 `saves/`（`slot_XX.sav` + `slot_XX.png`、`resume.sav` + `resume.png`）。
  存档是本模拟器自定义的纯文本格式，用于自身读写，不兼容原版 `CCST` 存档文件。
- **补丁目录（`patch/` 松散文件覆盖）**：无需重新打包 `.arc`，把要替换的文件按归档成员名直接放进目录即可。
  查找优先级从低到高：`<游戏目录>/patch/` → `<数据目录>/patch/` → `--patch <dir>`（后两者可用于用户侧覆盖，
  不存在时自动忽略，行为与原版完全一致）。
  - 既可替换脚本也可替换图片/音频/PNA 等任意资源；文件名大小写不敏感，支持平铺或子目录（按相对路径或 basename 匹配）。
  - `.lua` 可直接放明文 Lua 5.3 源码（UTF-8）或字节码；`.ws2` 同时兼容原版 `.arc` 里的 ROR2 混淆格式和已解混淆格式
    （加载时自动用 WS2 解码器探测，不必手工转码）。
  - 启动日志会打印 `[arc] patch dir ...: N files`，命中时打印 `[arc] patch: <成员> -> <文件>`；
    剧本加载日志的来源会显示 `(patch)`。详细规则见下方「补丁目录（patch overlay）」。

### 脚本界面（Lua UI）

- 内嵌 Lua 5.3.6（`third_party/lua-5.3.6`，编译为静态库 `lua53`），启动时从游戏归档按
  `LegacyGame.inc` 顺序加载 `ArcFileName / LegacyGame_utf8 / LocalizeInfo / menu_* / ui_*` 与
  `LegacyGame.lua`，再按脚本约定调用 `initLegacyGame`、`initSystemScreen`、`openTitle`。
- 已提供的引擎原生层：
  - `cclass.lua_Layers`：PNA/文本/空/缩略图/引用图层树、子层参数（POS/SIZE/COLOR/SCALE/RECT/ROTATE）、
    父子层与层级顺序、`initSubLayer/setSubLayerVisible/setSubLayerParam/getSubLayerParam`、
    `setSubLayerHitTest/getCursorPos`、快照、`startTransition` 淡入淡出、`setEffect/startEffect` 基于毫秒时长的
    POS/COLOR/SCALE 补间、文字层 TTF 渲染（中文、自动换行、阴影）、历史回想层（`insertLogLayer` 等）。
  - `cclass.lua_Registry`（设置读写）、`lua_Sounds`（BGM/系统音效转发到内置混音器）、`lua_AutoCursor`、
    `lua_MeasureTime`、`CLegacyFontInfo`、`lua_DataSort`（存档排序/删除标记）、`lua_SplitPath` 等。
  - 27 个 `cfunc`：共享变量/标志/字符串、`Request`（暂停/恢复/存读档/返回标题/退出/更新设置）、
    存档槽查询与缩略图/日期/摘要（对应宿主 `saves/slot_XX`、`resume`）。
- 宿主与脚本的协作：VM 遇到 `OpenTitle`、`ExecuteFunction(openTitle/openGalleryTitle/openGallery/openConfig/…)`
  或配置入口指令时以 `WaitingLua` 模态挂起并调用脚本入口，脚本通过 `Request(GAME_PAUSED/UNPASSED)`
  控制暂停/恢复；游戏中的消息显示会调用脚本 `openMessageWindow/closeMessageWindow` 并把说话人与
  逐字文本喂给脚本的 `Txt01/Name01` 文字层；每帧驱动脚本 `MenuEffect`、`updateOverlay` 与
  消息窗口菜单，从而获得脚本原生的悬停工具栏、按钮三态、弹出/滑入动画、确认对话框与回想界面。
- `--legacy-ui` 可回退到早期 C++ 宿主自绘界面（用于对照/故障排查）；默认使用 Lua 脚本界面。

### 界面预览

| | |
| --- | --- |
| ![Config](docs/screenshot_config.png) 系统设置 | ![CG 鉴赏](docs/screenshot_gallery_cg.png) CG 鉴赏 |
| ![CG 浏览](docs/screenshot_cg_view.png) CG 全屏浏览 | ![场景回放](docs/screenshot_gallery_scene.png) 场景回放 |
| ![音乐鉴赏](docs/screenshot_gallery_music.png) 音乐鉴赏 | ![游戏菜单](docs/screenshot_game_menu.png) 游戏内菜单 |
| ![标题（Lua UI）](docs/screenshot_lua_title.png) 标题界面（脚本渲染） | ![消息窗口与底部工具栏](docs/screenshot_lua_toolbar.png) 消息窗口与悬停工具栏 |
| ![Config（Lua UI）](docs/screenshot_lua_config.png) Config / System（脚本渲染） | ![回想（Lua UI）](docs/screenshot_lua_backlog.png) 回想（BackLog） |
| ![读档](docs/screenshot_load.png) 旧版读档（--legacy-ui） | ![存档](docs/screenshot_save.png) 旧版存档（--legacy-ui） |
| ![影片播放](docs/screenshot_movie.png) 影片播放（ED.DAT） | |

### 命令行选项

```
--game <dir>            游戏目录（含 Arc 文件的目录），也可用环境变量 ADVHD_GAME
--script <name>         直接从指定剧本开始（如 00_SCN002A），跳过开场与标题
--autoplay              自动推进对话、按顺序选项（用于演示/测试）
--auto-choice <n>       自动选第 n 个选项（默认 0）
--auto-delay <sec>      自动模式下每条消息停留时间（默认 0.12）
--choice-delay <sec>    自动模式下选项停留时间（默认 0.05）
--timer-scale <x>       自动模式下把等待类演出加速 x 倍（默认 20）
--title-action <n>      自动模式下标题界面动作：0=Start 1=Load 2=Continue 3=Config 4=Gallery 5=Quit
                        6=Gallery/CG 7=Gallery/Scene 8=Gallery/Music
--data-dir <dir>        覆盖数据目录（设置文件与存档）
--patch <dir>           追加最高优先级的补丁目录（覆盖 <游戏>/patch 与 <数据>/patch）
--fullscreen            以全屏启动（等价于设置 fullscreen=1）
--renderer <name>       渲染后端：auto | opengles3 | opengles2 | opengles | opengl | software
                        （默认 auto：按 opengles3 → opengles2 → opengles → opengl → software
                        顺序选择；也可用 ADVHD_RENDERER 环境变量或 config.txt 的 renderer= 指定）
--overlay <name>        启动后在标题界面打开系统界面：config load save game-menu
                        gallery-cg gallery-scene gallery-music cg-view
--overlay-delay <sec>   自动/脚本模式下 --overlay 的延迟（默认 0.6）
--continue              启动后自动读取最近存档继续游戏
--autosave-at <sec>     运行到第 T 秒时保存当前进度（用于演示/测试）
--autosave-slot <n>     --autosave-at 使用的存档槽（默认 0）
--movie-test <file>     启动后直接全屏播放指定影片文件（如 ED.DAT）测试，播完/按任意键后退出
--click <spec>          注入左键点击（无头 UI 测试），如 "1.5:607,956;2.1:440,270"
--move <spec>           注入鼠标移动（悬停 UI 测试），如 "2.6:960,1072"
--legacy-ui             使用旧版 C++ 自绘界面，不启用 Lua 脚本界面
--duration <sec>        运行 N 秒后自动退出
--shots <dir>           按间隔保存 PNG 截图（配合 --shot-interval）
--no-audio              禁用音频
--no-typewriter         禁用文字逐字显示
--log                   打印每条对话文本
--verbose               详细日志 + 画面左上角显示当前脚本/指令数
--dump-script <name>    仅解码并反汇编指定 WS2 剧本后退出（不初始化 SDL）
```

无显示器环境下的验证示例：

```bash
rm -rf /tmp/shots && mkdir -p /tmp/shots
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy ./build/advhd-emu \
  --game "/mnt/E/PC/WillPlus/Yukan madam club" \
  --autoplay --no-audio --log --shots /tmp/shots --shot-interval 1.0 --duration 6
```

## 实现要点

### 补丁目录（patch overlay，`core/arc.cpp`）

- `ResourceManager` 在加载游戏归档的同时递归扫描补丁目录（默认自动检测 `<gameDir>/patch`；
  `Host` 解析出数据目录后再注册 `<dataDir>/patch` 与 `--patch`），为每个文件建立
  “小写相对路径 / 小写文件名 → 磁盘路径”索引；后注册的目录覆盖先注册的。
- 所有资源读取入口统一先查补丁：`read()`、`readFromArchive()`、`readScript()`、`exists()`。
  LuaUI 的 `res.read()`（Lua 脚本、`.inc`、图片、PNA 等）与 VM 的 `readScriptCached()`（WS2 剧本）
  共用同一 `ResourceManager`，因此一个 `patch/` 目录可同时替换脚本、系统图与音频。
- `readScript()` 命中补丁后先尝试把补丁文件当作已解混淆 WS2 直接 `decodeWs2` 校验；
  校验失败则按 `.arc` 相同规则做 ROR2 反旋转 `(b >> 2) | (b << 6)` 后再校验；两者都失败会记录警告并
  继续交给 VM（保留诊断信息）。`sourceArc` 置为 `"patch"`，`--dump-script` 与加载日志会显示来源。
- `exists()`/`read()` 直接按成员名返回补丁字节，不检查 `ResKind` 分派前缀；因此补丁可以新增原本
  归档中不存在的文件（例如额外的 Lua 脚本），也可以覆盖已有文件。补丁目录不存在时 `patchFiles_` 为空，
  所有读取路径与未加补丁前完全一致。`listMembers()` 仍只列举归档成员（画廊/列表枚举不包含补丁新增文件）。
- **语言覆盖 `.lng` 与 `NameTable.txt`**：部分作品的官方多语言补丁（如 Great Deceiver 的 zh-TW 包）
  不改写原 `.ws2`，而是在 `RIO1.arc` 中放同名 `.lng` 文本表、在 `Rio.arc` 中放 `NameTable.txt`。
  模拟器在解码剧本后若找到 `<剧本>.lng`（补丁优先、归档兜底），会解析
  `<u32 count><u16 size[count]>` + 每段按字节 XOR `0x2A` 的 UTF-16LE 文本，按代码顺序依次替换
  所有 `DisplayMessage` 与 `ShowChoice` 选项文本；`NameTable.txt`（UTF-16LE，`源<TAB>目标` 行）
  用于替换 `SetDisplayName` 中的 `%LF...` 人名记号。日志会打印 `applied language overlay <name>.lng`
  与 `name table: N entries`。
- **字形替换表 `patch/charsub.txt`**：部分基于 CP932 引擎的汉化补丁无法直接把简体字写进脚本/UI 文本，
  而是把简体字替换成 CP932 可编码的罕见汉字（如 龜/鶺/凜/狢），再由运行时的字符替换把字形映射回简体
  （Aphrodisiac 的 AdvHD_chs.exe 即如此）。在补丁目录放 `charsub.txt` 即可复现该行为：UTF-8 文本，
  忽略空行和 `#` 注释，第一条有效行为源字符、第二条为目标字符（两条等长、按码点一一对应）。
  加载日志打印 `char substitution: N mappings`；替换在 LuaUI 文本渲染入口（`renderTextTexture*` 调
  `ResourceManager::applyCharSub()`）统一执行，因此剧本、选项、名字、回想与存档摘要等所有显示文本都会生效。

### ARC 归档与资源分派（`core/arc.cpp`）
- 头 `u32 count, u32 indexSize`，条目 `u32 size, u32 relOffset, UTF-16LE 名称(00 00 结尾)`，
  数据基址 `8 + indexSize`；`mmap` 零拷贝打开，成员名统一转小写索引。
- 按本作 `ArcFileName.lua` 的规则做归档分派（`bg*→Chip3`、`tg*→Chip4`、`efmsk_*/layer→Chip1`、
  `ee0/ee1/fc/ev_→Chip5`、`ee2..4→Chip6`、`sys_*→AdvHD`、`bgm→Bgm`、`se*/bgv→Se`、
  语音→`Voice`、`systemvoice→SysVoice`、剧本→`AdvHD→Rio→Rio1`），未命中时按序回退搜索全部归档。
- WS2 成员读取后做逐字节 `ROR2` 还原。

### WS2 2.11 解码（`core/ws2.cpp`）
- 与 `advhd_ws2_tools` / 调研解码器对齐的完整定长指令表，字符串为 UTF-16LE（`00 00` 结尾）；
  支持 `Condition/ShowChoice/DisplayMessage/SetDisplayName/MoveBackground/SetBackground/...`
  等全部本作出现过的 opcode；未知 opcode 报错并给出偏移。
- 解码时建立 `字节偏移 → 指令下标` 映射，条件跳转（`01` 的 a/b 双出口）、`Jump/Jump2`、
  选项内跳转（0f 子类型 6）均按绝对字节偏移定位。
- 已与 Python 参考实现逐脚本比对：AdvHD.arc / Rio.arc / Rio1.arc 共 374 个剧本指令数、
  每条指令偏移完全一致。

### 虚拟机（`core/vm.cpp`）
- 调用栈支持 `RunFile` 子调用（如每个演出块 `RunFile LAYER_ORDER`）、`NextFile` 场景切换、`FileEnd` 返回/结束。
- 变量两套空间：`SetFlag` 布尔旗标（`Condition mode=2` 读取）与 `LayerConfig` 浮点变量
  （`Condition mode∈{128,129,130,192}` 按位域运算符比较；`Condition mode=0/1` 恒真）。
- 文本：`SetDisplayName` 继承语义（`%LF` 前缀剥离，空则旁白），`DisplayMessage` 去掉 `%K/%P/%N`
  控制码后阻塞等待点击；空文本消息只清框不阻塞。
- 图层：`LayersList` 登记槽位顺序，`SetBackground` 赋图并重置变换，`ClearLayer *`/指定槽清屏，
  `MoveBackground` 按原点=屏幕中心处理：mode0 平移 `(x,y)`、mode1 平移+旋转、mode2 缩放、mode6 重置。
- 等待/演出：`C65`、`StartTimer`、`Unk67`（震动）为可点击跳过的计时等待；`Effect1/Effect2`
  读取时长并按需等待；`ShowGraphic(EFMSK_*)` 作为全屏过场遮罩，在随后的 `C65` 时长内淡出。
- 选项：`ShowChoice` 显示按钮，选择后执行 `NextFile` 目标或文件内跳转。
- 音频：`PlayMusic`/`StopMusic`（循环 BGM、淡出）、`SoundEffect`（`char*`/`bgv*` 走单通道语音，
  其余为 SE 槽位）、`SoundUnk1` 停音。
- 标题界面：`OpenTitle` 及 `mainmenu.ws2` 中的回跳会让出给宿主 UI；宿主点击后写入变量 99
  （100=Start 101=Load 102=Continue 103=Gallery 104=Quit），由原剧本完成后续路由与退出。
- 存读档（`saveState/loadState`）：把调用栈（脚本名 + 字节偏移，用 `indexOf` 恢复 pc）、图层栈与
  顺序、flags/vars、对话状态、当前 BGM 序列化为文本；`canSave()` 限制在等待消息/计时/选项等稳定状态保存。
- 内置函数 `openGalleryTitle` 等与变量 103/99 的标题循环由宿主接管；场景回放 `REPLAY_EXE` 通过
  `startScript(..., &overrides)` 注入变量 110 与 flag 127。
- 影片：`PlayMovie`（0x35）记录影片名/文件名后进入 `WaitingMovie` 状态让出执行权，宿主播完（或跳过）调用
  `finishMovie()` 恢复运行；`UnkBackground2`（0x3A，影片停止指令）在播放结束后为无操作。
  本作 5 个结局脚本（`AdvHD.arc` 与 `Rio1.arc` 中的 `03_ED_*`）通过 `PlayMovie [ED.DAT]` 触发影片。

### 影片播放（`platform/movie.cpp`）

- `MoviePlayer` 基于 FFmpeg 库：`avformat_open_input` 打开、`av_read_frame` 解复用，
  视频 `avcodec_send_packet/receive_frame` 解码后由 `libswscale` 转 RGBA 存入帧队列（带帧缓冲复用池），
  按 `clock_` 到点切换当前帧；音频由 `libswresample` 重采样为混音器格式（44100Hz S16），
  用互斥锁保护的环形缓冲 + `Mix_HookMusic` 回调喂给内置混音器，缓冲超过 4 秒时丢弃最旧数据以保持音画同步。
- `update(dt, volume)` 推进播放时钟、按需解码（保留至少 2 帧视频与 0.25 秒音频余量），
  到达流尾后在视频队列排空且音频播完时结束；另有 `clock_ ≥ duration + 0.5s` 的硬截止，防止异常末帧或
  不消费音频的输出设备导致卡死。`--no-audio` 或混音器不可用时走纯视频计时路径。
- 宿主 `updateMovie()` 在 `WaitingMovie` 时打开 `ED.DAT` 并停掉 BGM/SE/语音；`render()` 优先绘制影片帧
  （流式 `SDL_PIXELFORMAT_RGBA32` 纹理，保持宽高比黑边居中），并在前 8 秒叠加跳过提示；
  `--movie-test` 可在不进入剧本的情况下直接播放任意影片文件并验证播完退出。

### E-mote / 模型层说明（本作实际数据）

- 本作**没有 E-mote / Live2D / Spine 模型资产**：游戏目录与全部归档中不存在 `Model.arc`，
  也没有 `.psb` / `.moc` / `.mtn` 等模型文件；`ArcFileName.lua` 的 `getModelArcFileName()` 恒返回 `Model.arc`，
  但该归档不存在；374 个 WS2 剧本中没有任何 E-mote 相关指令或资源引用，人物立绘与表情均以普通 PNG
  图层（`SetBackground`/`MoveBackground`，如 `TG01B1.PNG` 等差分图）呈现，已完整支持。
- 归档 `Chip5.arc`（477 组）与 `Chip6.arc`（568 组）中与 `EE*.PNG` CG 同名的 `.MOS` 文件**不是 E-mote 模型**，
  而是 1920×1080 的 PNG 灰度 alpha **马赛克区域遮罩**（引擎导出 `isMosaic`/`isMosaicAll` 即查询此遮罩）；
  原版 CG 图本身已按 14×14 像素块烘焙了马赛克，运行时无需再次叠加，因此只需按普通 `EE*.PNG` 图层直接显示。
- 引擎 Lua 层的 `LUA_LAYER_EMOTE` / `LUA_LAYER_LIVE2D` / `LUA_LAYER_SPINE` 属于通用引擎能力，本作脚本未使用；
  本模拟器以原生方式实现了标题/菜单/图库等由这些 Lua 脚本承担的逻辑。

### 宿主（`platform/main.cpp`）
- 渲染：图层按 `LAYER_ORDER` 顺序居中定位绘制（PNG 经 SDL3_image 从内存解码，纹理缓存带
  帧引用淘汰以控制内存）；过场遮罩按进度淡出；对话框背景取自 `Sys_Dialog.pna` 中最大图层。
- 文字：SDL3_ttf 渲染（自动寻找系统中文字体），按 1600px 宽度逐字折行，打字机效果（约 60 字/秒），
  名字金色、正文白色并带黑色投影。
- 标题：从 `SYS_Title.pna` 提取 48 个图层，按原版布局合成 背景 CG + Logo（双帧闪烁）+ 版权 +
  问卷调查按钮 + 6 个主按钮（普通/悬停/按下三态）+ 图库子菜单 4 按钮；标题画面循环播放 `BGM01.OGG`。
- 音频：内置混音器（`src/platform/audio.cpp`，SDL3 音频流 + libvorbisfile）从内存加载 OGG/WAV；BGM 循环播放，语音单通道互斥，SE 按槽位复用通道；音量取自 Config。
- 系统界面：Config（5 个滑条 + 全屏开关 + 恢复默认/保存并返回）、Load/Save（存档槽网格、缩略图、
  时间戳、脚本名、说话人摘要）、游戏内菜单（Esc/右键）、Gallery CG/Scene/Music 与全屏 CG 浏览；
  叠层打开时暂停 VM 推进。界面背景从 `sys_config_P1.pna`、`SYS_GalleryBase.pna` 等提取；
  CG 缩略图按帧预算解码缓存（326×193），场景摘要按需解码剧本并截取首条 `DisplayMessage`。
- 其他：`.png` 截图（`IMG_SavePNG`）、自动游玩驱动、脚本反汇编导出。

## 已知限制

- 雨/粒子类特效尚未实现。本作不含 E-mote 模型资产，因此未实现 PSB/M2D 模型渲染；若其它 AdvHD 游戏使用 `Model.arc` 中的 E-mote / Live2D 模型，人物层将无法显示（普通 PNG 立绘不受影响）。
- `Effect1/Effect2`、`DragBackground`、`Unk42/43` 等镜头/滑动特效仅做时长同步，没有逐帧动画；
  过场遮罩以整体淡出近似原版的遮罩擦除。
- 文本仅验证了该汉化版的 UTF-16LE 内联字符串；其它仅用 `.lng` 语言包/CP932 窄字符串版本的游戏未适配。
- 存档为本模拟器自定义格式，不读写原版 `CCST` / `MessageFlag.dat`；`FlagInit` 仅依赖脚本自身的 `SetFlag`。
- Gallery 中的 CG 与场景回放未按原版 flag（1620 起的解锁位）过滤，默认全部可见；
  场景回放末尾的 `EVRET` 走 `NMSSCN` 分支时该脚本缺失，回落为返回标题/图库。
