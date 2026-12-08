# 112 · HaruKaze 入口 Tab 仿真验证（1.01.15 官方底座，补丁原型）

> 2026-12-04。承接 [v3.1 设计](../ARCHITECTURE.md) §8 P0 ③「独立 Tab 可新增」。车主令：基于 1.01.15 固件建立
> HaruKaze 入口 Tab 的测试，用 headless ae5i 仿真器验证，至少能用该 Tab 打开一个独立界面；入口放在 [设置] 项下方
> （1.00.56 版本 OTA 升级 Tab 的位置）。
> **结论：仿真通过。** 主页工具栏「设置」下方出现第 6 个 Tab，D、D、S 打开独立页面，B 返回仪表，可反复进出。
> 这是 **P1 入口原型**：改动全在原厂 `libdashclustoractivity.so` 内，页面复用原厂 `SystemUpgrade` 外壳，
> **没有加载任何 Activity 插件**；只用于仿真，不是可刷写包。产物与回归脚本见
> [`dist/harukaze-test/README.md`](../../../dist/harukaze-test/README.md)。

## 1. 直接结论

- **入口**：仪表主页左侧工具栏在「设置」下方新增第 6 个 Tab（HaruKaze，车主绘制的图标，开机即可见）。
- **打开**：主页按 D、D 选中 HaruKaze，按 S 打开独立页面（标题「HaruKaze」+ 说明文字 + 底部提示）。
- **返回**：页面按 B 回到仪表，工具栏仍停在 HaruKaze，再按 S 可重进；重复进出无异常。
- **稳定性**：headless QEMU 三轮冷启动、两遍完整键序，`enter signal_segv` = 0，`Menu Destory` = 0。
- **改动范围**：仅 `spapp.` 分区（`.so` 相对工厂 1182 B / 18 个窗口 + 新增 2 个 PNG）；其余 18 个分区与金盘逐字节相同。

## 2. 入口位置的静态证据

### 2.1 「设置下方的 OTA Tab」是主页工具栏的一项

- 1.00.56 的 `libdashclustoractivity.so` 含工具栏图标串 `://AE4i/tabbar_ota_sel.png`（`0x11fa77`）/ `_nor.png`（`0x11fa92`），
  同版有 `SystemUpgrade` 类和「发现新版本」页；1.01.15 的 `.so` **没有任何 `tabbar_ota` 资源**，
  但 `SystemUpgrade` 类仍在（只是没有菜单行）⇒ OTA Tab 在 1.01.15 被摘掉，位置就是主页工具栏。
- 1.01.15 工具栏（`DashTheme01`）是写死的 5 项结构：坐标表 5 点、`keyClickDown` 的 `cmp r3,#3` 上限、
  `updateToolbarSelect` 的 `tbb` 5 分支、`showCurrentToolbarContent` 的 5 分支 + 默认分支。

### 2.2 按键到页面的链路（逐段反汇编 + 运行期串口标记对照）

| 键 | 路径 |
|---|---|
| D | `DashTheme01::keyClickDown` → 索引 +1 → `updateToolbarDisplay` → `showCurrentToolbarContent(idx)`；每个索引写两个槽：`[this+0x6fc]` = 菜单索引、`[this+0x748]` = clickEnter 码 |
| S | `clickEnter` → `[0x1c4] = [0x6fc]` → `changeTheme` → `DashTheme04`（菜单主题）→ `Menu` → `DashTheme0::initViewUi` → `Menu::SetMenuIndex([0x1c4])` → `SetCurrentWidget` |
| B | `Menu::slot_keyRe` 默认分支只调当前页的 `LeftOperator` 且忽略返回值，**不会**离开菜单主题；回仪表必须走 `BaseWidget::slots_button_clicked_back` → `slots_theme_chage(SetItem1[0])` |

### 2.3 页面从哪来

`Menu::SetMenuIndex` 对未知索引无分支。原型让索引 11 直接构造 `SystemUpgrade(QRect(0,0,1024,600), "HaruKaze", menu)`，
按 `MenuSet::RightOperator` 的原厂做法包成 `QSharedPointer`（16 B ECD + `setQObjectShared`），`RegisetWidget` 后 `SetCurrentWidget`。
`SystemUpgrade::ReInit` 被改成 `bx lr`：工厂 `ReInit` 会调 `ConnectOTA`，把页面槽挂到 OTA 服务的 `updateInfo/updateVersion` 信号上，入口页不应挂接。

## 3. 补丁内容

代码补丁放在 `LOAD#0` 与 `LOAD#1` 之间的文件空洞 `0x2106000–0x2106ad4`，并把 `LOAD#0` 的 `p_filesz/p_memsz`
从 `0x2105b1c` 扩到 `0x2106ad4`（先经节表确认空洞，见 §5-1）。地址 = 文件偏移 = 运行期 VA。

| 位置（函数） | 改动 | 作用 |
|---|---|---|
| `0xb5f18`（`DashTheme01::C2`）→ cave `0x2106000` | 坐标表分配处 | 坐标表 5 点 → 6 点；创建第 6 个 `QGraphicsPixmapItem` 并 append 到图标向量 `[this+0x6ec]` |
| `0xba030`（`DashTheme01::keyClickDown`） | `cmp r3,#3` → `#4` | 允许 D 走到第 6 项 |
| `0xaec50`（`updateToolbarSelect`）→ cave `0x2106700` | 函数头 12 B | 索引 5：从 `/application/res/AE4i/tabbar_harukaze_{sel,nor}.png` 加载 `QPixmap` 并 `setPixmap`；其余索引重放原序言后跳回 `tbb` |
| `0xb916e`（`showCurrentToolbarContent`）→ cave `0x2106200` | 尾部 12 B | 索引 5：`[this+0x6fc]=11`、`[this+0x748]=14`；0–4 走原分支表 |
| `0x107c90`（`Menu::SetMenuIndex`）→ cave `0x2106300` | 函数头 12 B | 索引 11：构造 / 包 QSP / 注册 / 切换到 HaruKaze 页；其余索引重放原 12 B 后跳回 `0x107c9e` |
| `0x210f45c`（`SystemUpgrade` 虚表 `LeftOperator` 槽） | → cave `0x2106800` | B 退出：清 `Menu` 标志、停定时器、emit `signal_clearSelect`，沿 `Menu → DashTheme04 → Widget` 父链调 `slots_button_clicked_back` |
| `0x14fa04`（`SystemUpgrade::ReInit`） | → `bx lr` | 不挂接 OTA 服务 |
| `0x14f6b4/c4/cc/dc`（`SystemUpgrade::C2` 字面量池） | 4 个字重定向 | 页面文案换成 HaruKaze；原字符串字节不动 |
| spapp 文件 | 新增 `res/AE4i/tabbar_harukaze_{nor,sel}.png` | 第 6 个 Tab 图标（`HaruKaze/art/`，50×50 RGBA，未选白色 / 选中粉色 `#ea809e`） |

## 4. 实测（headless，客人机串口时间）

盘：金盘 `Gemini-Dummy/images/ae5i-1.01.15.spvd` + 补丁后的 `spapp.`（文件名必须保持 `ae5i-1.01.15.spvd`，内核按文件名选 profile）。

| 时间 | 键 | 串口标记 | 帧 |
|---|---|---|---|
| 5.4 s | — | `drawZeehobar: Zeeho` | 主页选中 Zeeho；左栏 y=402–438 白色 HaruKaze 图标，位于「设置」(y=342–378) 正下方 |
| 22.5 s | D | `keyClickDown start: 12,-1,3` → `drawSettingbar: setting` | 选中「设置」 |
| 24.2 s | D | `keyClickDown start: 13, 3, 4` | 选中 HaruKaze（图标变粉，中心槽位） |
| 25.9 s | S | `clickEnter: 11, 14` → `changeTheme= DashTheme04` → `Menu SetCurrentWidget SystemUpgrade` | HaruKaze 页 |
| 33.2 s | B | `slots_theme_chage … cur_page: 0` → `changeTheme= DashTheme01` | 回仪表，HaruKaze 仍选中 |
| 41.5 s / 48.8 s | S / B | 同上 | 重进 / 再退出，帧与前一次逐像素相同 |

- 冷启动 1：上表整段；冷启动 2（同一张已写过的盘）：启动帧与冷启动 1 逐像素相同 ⇒ 工具栏选中位置不跨开机持久。
- 冷启动 3（交付盘的副本，回归脚本 `patch/tools/hk-f20-test.sh`）：整段重跑通过，5 帧 md5 与前两轮相同
  （启动 `b8034c0b…` / HaruKaze 页 `a4e3dad7…` / 回仪表 `537c5998…`）。
- 探索键序（F19 盘，页面代码路径相同、仅文案不同）：`D,U,U,D,D,S,U,D,S,F,B,B,S,B`，250 s 内 0 SIGSEGV。
- 启动后约 20 s 内按键被输入门控吞掉，脚本从 23 s 后开始发键。

## 5. 踩坑（影响结论的几条）

1. **补丁区选址**：`0x2106000` 是 `LOAD#0` 与 `LOAD#1` 之间的文件空洞，须先用节表确认；本项目早先的 v23.8 曾落在 `.gnu.version` 里导致插件加载失败黑屏。
2. **补丁区被双重映射**：扩展 `LOAD#0` 后补丁区在 `LOAD#0`（执行的那份）和 `LOAD#1`（从不执行）各有一份，断点下错那份永不命中。
3. **跳回点**：补丁尾跳不能落回被跳板覆盖的函数头（会再进跳板，死循环）；须重放被覆盖指令后跳到第一条未覆盖的指令。
4. **栈对齐**：跳板内 `push` 的寄存器数加 `sub sp` 必须凑成偶数个字，否则 Qt5Gui 的 `vst1.8` 触发 `Alignment trap`。
5. **图标资源缺失 = Launcher 崩溃循环**：1.01.15 没有 OTA 图标，用不存在的资源路径构造 `QPixmap` 后补丁函数体本身跑得通，但崩在下游绘制，Launcher 进入 SIGSEGV 重启循环、开机即黑屏；改为从 spapp 文件按绝对路径加载图标后正常。
6. **B 键退出**：见 §2.2；父链 `Menu → DashTheme04 → Widget` 是在运行期用 `/proc/PID/mem` 读出来验证的（Qt 5.3 `QObjectData`：`d_ptr=[obj+4]`，`parent=[d_ptr+8]`）。
7. **内核选错**：盘文件名不匹配 profile 时会用 1.00.56 内核启动 1.01.15 用户态（本任务前几轮曾踩）。

## 6. 对 P0 / P1 的意义

| 设计项 | 本次状态 |
|---|---|
| P0 ③ 独立 Tab 可新增 | ✅ 仿真已证：原厂工具栏可扩到 6 项，选中 / 打开 / 返回 / 重进全通，原厂其余菜单项与顺序不变 |
| P0 ③ 接入活动栈 | ⏳ 未做：页面是 Launcher 进程内的原厂 Widget，未经 ActivityManager；`startActivity` 交接仍待验证 |
| P0 ①② Activity ABI / 显式路径加载 | ⏳ 未做（见 [研究 111](111-HaruKaze-Activity框架静态取证.md)） |
| P1 的返回与焦点交接 | 部分证据：B 回到 `DashTheme01` 后按键路由正常；告警抢占、长按 BACK、驻车 / READY 两态未测 |
| 兼容目标 v24.5 | ⏳ 未做：本次只在官方 1.01.15 底座上验证，v24.5 的 `spapp.` 不同，需另做对照 |

## 7. 证据边界

- 只有仿真证据（QEMU `-M sunplus-sp8368` + 原装 1.01.15 内核）；未做 pack 级六项检查 / 双门禁，未刷车，不对应任何版本号，不是可刷写包。
- 页面内容是换文案的原厂 `SystemUpgrade` 外壳，不代表 HaruKaze 的界面、三栏布局或任何设备功能。
- 图形验证以合成帧（`/tmp/ui-frame.ppm`，1024×600）的像素统计和人工看图为准，未做视频 / 动画评估。
- 本机已知无关项：仿真里 `libspbluetooth` 的良性 SIGSEGV（`si_addr=0`）在特定窗口仍可能出现；本次各轮均未出现。
- 盘经 ae5i_emu 启动后会被写入（SHA-256 随之改变；headless `run_ui.sh` 启动不写盘）；识别以 `spapp.` 内 `.so` 的 md5 `0a194bd019c7c2e26978d9a332f18751` 为准。

## 8. 复现与产物

- 测试盘 `dist/harukaze-test/ae5i-1.01.15.spvd`（536,875,008 B，未启动构建 SHA-256 `0f6e2fdd…`）；使用前拷副本。
- `dist/harukaze-test/patch/`：`apply-f20.sh`（工厂 `.so` → f17 → f18 → f19 → f20 并自动校验）、`repack.sh`、`verify-f20.py`、
  `tools/hk-f20-test.sh`（整段回归）、`tools/hk-seq.py`（发键）。
- `dist/harukaze-test/evidence/`：启动帧、HaruKaze 页、返回帧、滚动帧的 PNG 与串口日志。
