# HaruKaze · AE5i 仪表应用启动台架构

> **2026-12-29 · 系统级全局主题架构（原生场景替换 + 60 Hz 高刷 + 分区图标/版面自绘）**。`DashTheme01` 主页通过独立 `themeScene_`（`view_->setScene(themeScene_)`）隔离原厂收放车动画与旧车速数字；Layer 2 迁移真实告警图标（`origZ == 0.0 && <= 56×56`）并三重钉死模式图标（`mode_pinned`），进出二级页采用 `pause_only` 避免闪回。`/tmp/hk-theme.fb` 为 `4,915,216 B` 双槽无锁 ping-pong 缓冲，`hkd --theme` 按单调时钟 `16 ms`（60 Hz）调度并在静止 10 拍后降回 `100 ms`，桥端间隔 `<= 20 ms` 时切换 `Qt::PreciseTimer`。主题可完全自绘 `tab_rail` 分区图标、滑动胶囊与 `visible_tabs`/`visible_groups` 分区版面（或 `home_mode: "elf"`），并可配置 `intro_anim` 启动扫表衔接末帧对齐的 `boot.mkv` / `IPPP` `shutdown.h264`（离 P 档或车速 `>= 0.5 km/h` 立即中断）。详见 [THEME-DEV-GUIDE.md](THEME-DEV-GUIDE.md)。
> **v1.0 · 2026-12-08 · 阶段性验收**。HaruKaze 独立于 KitaKaze；在原 Launcher 的「设置」下方增加独立 Tab，保留其余原厂功能。F24 + 插件 v0.6、多级交互、HKP 安装管理、专有 `HKTP/1` 推包、JeeTerm v2.19 互联已经通过手工验收和两轮 headless QEMU；没有构建可刷写 OTA 包，也没有声称实车刷写验证。当前 v1.0 盘与归档索引见 [V1.0-RELEASE.md](V1.0-RELEASE.md) 和 [ARCHIVE-MAP.md](ARCHIVE-MAP.md)。独立 GUI HKP 是 v1.0 之后的下一阶段，见 [apps/gui-sysinfo/README.md](../apps/gui-sysinfo/README.md)。
> 2026-12-04：P0 ③「独立 Tab 可新增」已由**补丁原型**在官方 1.01.15 仿真底座上验证（工具栏第 6 个 Tab，D,D,S 打开独立页面，B 返回；页面为原厂 `SystemUpgrade` 外壳，未加载 Activity，接入活动栈未做）。见 [研究 112](research/112-HaruKaze入口Tab仿真验证.md)。
> 2026-12-04：**端到端仿真通过**——入口 Tab → 从 userdata 加载 HaruKaze 插件（F22 `QLibrary::resolve` 钩子）→ 页面内启动实验性 hkp（`hk-install` 提交，探针 fork/exec 退出 0）→ B 回仪表。spapp 内带开机自举（仿真器不回写 userdata 到 .spvd；2026-12-05 起统一前端另有持久化实例，本流程未改用）。未验证：有界面 App、颜色文字缺陷（黑/灰不显示）、真实设备。见 [研究 116](research/116-HaruKaze端到端仿真验证.md)。
> 2026-12-05：**界面形态决策（车主手工测试反馈 m07248 后）**——按键被 OTA 页顶掉为结构性缺陷（view 是宿主 `SystemUpgrade` 子件、框架按键链先于我方 app filter 派发给宿主操作符，S 必弹 OTA 模态框）。后续采用**设置页模型 = 框架操作符路由**：宿主 vtable Up/Down/Right 三槽重定向到插件导出函数，删除 app 级 eventFilter 与 arming/twin 状态机；B 已通（cave_hkLeft），hkp 启动链路零改动。见 [研究 117](research/117-HaruKaze按键被顶掉根因与界面形态决策.md)。
> 2026-12-05：**方案 2 已落地 = F23 仿真通过（两轮冷启动）**——宿主 vtable Up/Down/Right 三槽 → cave 跳板 → `QLibrary::resolve` 插件导出 `harukaze_key_up/down/enter`，插件返回 1 即截断工厂操作符；页面内 U/D 选择、S 启动 `hk-probe` 退出 0、B 回仪表、S 再进入；OTA 弹窗 0、SIGSEGV 0。见 [研究 118](research/118-HaruKaze-F23设置页模型按键路由与hkp启动验证.md)。
> 2026-12-07：**F24 + 插件 v0.5 多级交互与 HKP 全生命周期仿真通过（两轮冷启动）**——退避上下状态栏（`y=94..550` 车主手工验收通过）；补齐宿主 `LeftOperator` / `LeftLongOperator` / `RightLongOperator` 三跳板，实现三区级联导航、长按 Set（3s）应用管理、短按 Back 逐级返回、长按 Back（0.6s）直退仪表，以及 `.hkp` 免解压预览、一键安装、运行与卸载闭环。见 [研究 119](research/119-HaruKaze-F24多级交互长按管理与HAP生命周期验证.md)。
> 2026-12-08：**v1.0 HKTP/1 专有端口推包与 Sledding 总览页通过两轮 headless 仿真；JeeTerm v2.19 Java 客户端 ↔ `hkd:10088` TCP 联调通过**。`10088` 与 SSH `22`、ADB `5555`、OTA `10086/10950` 隔离；HKP 单包 8 MiB、64 KiB 帧、SHA-256 后安装，不运行任意 shell。v1.0 交付盘与硬件边界见 [V1.0-RELEASE.md](V1.0-RELEASE.md)，下一步为独立 Qt5.3.2/DirectFB GUI HKP，见 [apps/gui-sysinfo/README.md](../apps/gui-sysinfo/README.md) 和 [研究 120](research/120-HaruKaze专有端口HKTP1推包与JeeTerm互联验证.md)。

## 0. 首版目标

| 优先级 | 用户目标 | 首版交付 |
|---|---|---|
| 必交付 | 原生入口与最低资源占用 | 独立 Tab，按需加载 Activity。复用 Launcher、Qt、DirectFB 与原厂字体。首页不受 userdata 挂载或插件可用性影响。 |
| 必交付 | 原生体验 | 1024×600 布局目标，三栏级联，上/下/SET/BACK 四键操作。复用 EasyConnect 上下状态条的布局与资产。首版以实底、高对比显示，长按 BACK 返回原厂行车主页。 |
| 必交付 | 驻车 Wi-Fi 安装 | 复用既有 SSH，安装一个车主信任的、无界面的 ARM 应用。跑通上传、校验、安装、手动运行、升级和卸载。 |
| 可选增强 | Liquid Glass 视觉 | 先做高光边缘与层次。局部透明仅在不影响关键读数、没有残影且通过实车可读性验收时开启。 |
| 后续能力 | 外设与投屏 | 优先做 APT F600 与 ANT BMS 的离线回放。实时只读监控分别取证。原厂投屏作为原生活动交接项单独验证。 |

## 1. 平台条件与对计划的影响

| 层 | 已有证据 | 设计约束 |
|---|---|---|
| SoC / MCU | SP8368-U / Cortex-A7 / ARMv7 hard-float EABI5 / Linux 4.9.217 / glibc 2.30。GD32 独立运行车辆逻辑，CFCP 提供仪表输入与信号。见 [K09](../../docs/knowledge/K09-emulator-config.md)。 | 保留启动链、内核、eCos、GD32 和车辆协议。应用只消费原厂已有的观测数据。 |
| Qt / 显示 | Qt 5.3.2 Core/Gui/Widgets 在位，平台为 DirectFB 1.6 + galcore。目标面板 1024×600。Gemini-Dummy 另有 800×480、32bpp、stride 3200 的历史记录。见 [仿真文档](../../Gemini-Dummy/docs/EMULATION.md)。 | 以目标运行时的几何、像素格式和 pitch 为准，分别记录仿真与实车值。同一 Launcher 会话内只做一个 Activity 的界面与焦点交接。 |
| 输入 | GD32 → CFCP → Qt evdev。四键已有原厂导航证据。长按与全局键分发的优先级还需对新页面验证。 | 使用 Launcher 现有分发链。按键仅在页面获焦且处于允许状态时消费。 |
| 固定分区 | `spapp.` 长 61,800,448 B，v24.5 实际 squashfs `bytes_used=61,650,355`，当前构建包尾填充 147,456 B（144 KiB）。原厂 EasyConnect 插件 724,176 B，单文件 gzip9 为 352,092 B。见 [构建记录](../../dist/flashpack/v24.5-release/spapp-build.json)。 | 单文件压缩仅能估量体积。入口交付用同构建参数重压后的实际 squashfs、对齐余量及分区读回来验收。 |
| 可写存储 | userdata 为可写 YAFFS 分区，约 341 MB 是分区规模。真实剩余空间、挂载时机及权限待目标盘取证。 | 插件与应用放 `/media/flash/userdata/harukaze/`。安装前核对空间和挂载，保留旧版和暂存所需余量。 |
| WLAN / BLE | v24.5 实车镜像已有 dropbear，已有 SSH exec 和车主 Wi-Fi 取证。仿真器的 Wi-Fi shim 与 BLE H5 探针只覆盖部分链路。 | SSH 安装可先在隔离盘演练，再验实车 AP/P2P、传输和断连恢复。BLE 硬件及 H5 探测仅作为 GATT 台架前置证据。 |

v24.5 是车主指定的兼容目标，2026-11-27 的 SSH dump 与发行镜像对应。官方包的研究地址只作导航，P0 要核对 v24.5 实际插件、框架、Qt、映射及哈希，并与官方底座分别记录。按项目 §7，入口 UI 原型从官方底座起步，另以 v24.5 做兼容对照。集成与 OTA 产物按项目基线和发布规则评审。恢复基准为官方 `OTA_zip_ORIG.zip`。 [实车 dump](../../firmware/SSH-FullDump/README.md) · [项目约束](../../AGENTS.md#7-red-lines)

## 2. 插件、Tab 与故障边界

```mermaid
flowchart LR
    A[原 Launcher 的 HaruKaze Tab] --> B[选择入口时检查并加载]
    B --> C[userdata 上的 Qt Activity]
    C --> D[三栏菜单和内置页面]
    C --> E[显式启动的可信后台应用]
    C --> F[退出并交接给原厂活动]
```

- **活动加载。** 原厂两个插件的 IID 均为 `activity/0.1`，默认扫描路径固定为 `/application/lib/activity/default`。P0 优先验证原厂 `loadActivityInstance` 是否接受显式路径，以及是否完成实例类型检查、注册和生命周期管理。只有这条路径的能力不足时，才评估由最小入口调用 `QPluginLoader` 并复用已证实的活动注册/启动流程。IID 与 Qt 元数据相符是必要条件，Activity 类布局和调用约定仍需单独验证。 [研究 111](research/111-HaruKaze-Activity框架静态取证.md)
- **ABI 与工具链。** 用匹配 5.3.2 的 Qt 头文件及宿主构建工具，目标 sysroot 对齐原厂 Qt、glibc 与 C++ 库。正常插件用 moc 生成 Qt 插件元数据，纯绘制页面按需使用 Qt 元对象。仅对厂商私有 Activity 接口补最小声明。以两个原厂样本交叉验证重定位后的虚表、对象尺寸、构造/析构、`ActivityProperty` 返回约定、符号版本和 hard-float 属性。现成 zig armhf 工具链可作为构建起点，Habe 的 ARM 工具可运行性和 Qt 插件 ABI 分别验证。 [研究 111](research/111-HaruKaze-Activity框架静态取证.md) · [交叉工具链](../../KitaKaze/toolchain/README.md)
- **Tab 与 Activity 交接。** `MainMenu`、`configItem` 和 `ReflectFactory` 已有静态证据。`FirstNewWidget(QString)` 表示按名创建 Widget，Tab 的导航动作如何转入 ActivityManager 仍待证明。核对配置来源、数量/index 相关分支、选中/返回路由和活动栈后再定入口。HaruKaze 增加一项原厂菜单行为，保留其余项及顺序。
- **同进程边界。** 独立 `.so` 与 Launcher 共享进程。空指针、内存破坏或死锁可带走整台仪表界面。选择 Tab 前不加载插件，先做兼容与完整性检查，再实例化。缺失、禁用和可预检的不兼容应停在原有界面，提供简单的不可用反馈。注册一次，复用同一实例，保留加载器至 Launcher 退出。升级后的插件在下一次已验证的 Launcher 冷启动生效。普通 `.hkp` 仅写应用目录，插件只走受信维护路径。
- **回退。** Tab 入口或 ABI 未通过验收则暂停集成，保留原厂导航。设备恢复区分禁用 HaruKaze、恢复上一个插件、官方 OTA 回退三种场景。独立 DirectFB 进程涉及图层、输入抢占与回程验证，属于另案。

## 3. 页面、输入与应用

### 3.1 三栏和状态条

上、下状态条沿用 EasyConnect 规格。左栏是分类图标，中栏是页码指示，右栏是名称和运行状态。先用原厂资产与只读数据自绘。只有原组件能脱离投屏会话、生命周期和订阅都可独立管理时才复用实例。状态条逐项对照原厂数据源，缺失或过期值用占位。速度、档位和原厂告警优先于应用界面。

| 焦点 | 上 / 下 | SET | BACK 短按 | BACK 长按 |
|---|---|---|---|---|
| 分类栏 | 循环切换分类 | 进入有条目的列表 | 返回原厂主页 | 返回原厂主页 |
| 应用列表 | 上下移动并跨页 | 打开内置页或请求启动 | 回到分类栏 | 返回原厂主页 |
| 内置页 | 页内操作 | 按页面定义 | 回到应用列表 | 返回原厂主页 |

空列表、按住重复、松键、失焦、告警抢占及返回后首次按键纳入测试。短按在释放时确认，长按消费一次，退出时撤销挂起计时器和按键状态。只在 HaruKaze 获焦期间接管对应事件。首版建议驻车使用，P1 先验证原厂驻车/READY 信号与优先级。状态未知、离开驻车或原厂高优先级界面出现时，入口关闭或页面让权。原厂长按关机等全局行为须单独回归。

### 3.2 应用与数据

| 类型 | 首版行为 | 后续准入 |
|---|---|---|
| 内置页 | 空清单和内置示例页。APT F600 与 ANT BMS 可做标明「回放」的离线页面。 | 两设备分别验证真实捕获、GATT 服务与通知、断连恢复、与原厂蓝牙钥匙/投屏共存。比对读数后才开启实时只读入口。 |
| 已装应用 | 一次显式启动一个车主信任的无界面进程。状态来自启动、退出及超时结果。 | 外装前台界面待独立证明显示/焦点交接，再纳入计划。 |
| 原厂投屏 | 可选入口交给原厂 EasyConnect。 | 先验证启动、返回及投屏结束后的焦点。新投屏协议和视频链单独立项。 |

`habe-native` 有 30 个协议档案和 28 个帧解析器，MockHal 与合成样本可用于离线验证。实测帧需与手机端读数对拍。HaruKaze 首次交付不依赖真实 GATT，实时路线从 F600、ANT 各一种设备做起。控制器参数写入属于后续独立决策。 [Habe Native](../habe-native/README.md)

外装进程通过参数数组启动，用单独进程组及本次启动的子进程身份跟踪。页面退出、失焦或进程超时后异步回收，有界等待再定向清理并回收退出状态。禁止以 Launcher 所在进程组为目标。安装清单由安装器提交，进入页面时读取一次，损坏条目跳过，坏清单回退到内置条目。 [应用包规范](HKP-SPEC.md)

## 4. 性能预算与验收方法

以下数值是计划目标，P1 首测时记录实值与依据。以同一内核、同一 v24.5 文件、同样的 GD32/CFCP 桥、运行条件与状态做原厂对照。仿真报告同时记录软件渲染和 stub 设置。启动耗时、CPU 和内存分别记录，实车仍需复测。

| 指标 | 初始目标 | 取证 |
|---|---|---|
| 常驻开销 | Launcher 未访问 Tab 时 0 个新增常驻进程，插件无映射且无清单轮询 | 比对 guest 进程表和 Launcher `maps`，覆盖冷启动和返回主页 |
| 内存 | 首个页面稳定后 Launcher 增量 PSS ≤5 MiB，另记录退出后残留及后台应用的峰值 | 同一状态多次采 `/proc/<pid>/smaps`，报告冷加载、活动页与返回主页三段 |
| 响应 | 首次进入 ≤500 ms、再次进入 ≤300 ms，按键至焦点更新 ≤150 ms | 从按键到首个 paint 完成记录单调时钟及最多耗时病例，用户手工检查实际上屏 |
| 空闲 | 连续 30 秒无输入时无 HaruKaze 驱动的连续重绘，CPU 增量目标 ≤1 个百分点（单核归一） | guest `/proc` 同窗对照，记录合法数据更新和脏区重绘次数 |
| 存储 | 插件 gzip ≤120 KiB 为轻量目标，入口的固件约束为 squashfs 实测容量 | 分开记录插件 ELF / 压缩大小、入口 delta、对齐后包尾及 userdata 可用空间 |
| 可读性 | 关键读数用实底，文字与背景对比目标 ≥7:1 | 车主手工验收三栏焦点、强光/夜间、长按返回、告警抢占及局部透明回退 |

## 5. 开发顺序与退出条件

| 阶段 | 交付 | 退出条件 |
|---|---|---|
| **P0 平台取证** | 同一份官方 / v24.5 基线清单，Qt 兼容构建记录，Activity 生命周期报告，Tab 路由图 | 三条主线都得到证据：① 目标 sysroot 能在隔离进程中接受最小 Qt 插件，Activity ABI 与两个样本一致 ② 可按显式路径加载、正确注册，已有活动成功交接与返回 ③ 独立 Tab 可新增并接入活动栈。缺一项则记录阻塞，继续独立工具和回放工作。 |
| **P1 最小入口** | 隔离会话盘内的 Tab、空壳插件、返回与焦点交接 | 正常进入/退出/反复进入。缺失、禁用、损坏或版本不符时原厂可用。测试驻车/READY 两态、告警抢占、长按 BACK、原厂其它页与关机。原厂对照无新增 Launcher 故障，核对启动、分区和资源数据。 |
| **P2 菜单首版** | 三栏、状态条、内置示例与可信进程生命周期 | 空项、长列表、坏清单、重复键、返回焦点、进程提前退出与超时均可解释。达成 §4 初始预算或有可复核的修订依据。 |
| **P3 WLAN 安装** | `hk-install` 和一个可信示例 App | 验证传输、校验、安装、刷新、启动、卸载。覆盖半传、坏包、空间不足、同 ID 升级、并发、提交前后中断及恢复。先在隔离盘验证，再单独记录车主 Wi-Fi AP/P2P 结果。 |
| **P4 可选能力** | F600/ANT 各自的回放与实时台架报告，原厂投屏交接 | 回放与真机证据分别记录。任何一项未闭环，仅延后对应入口。 |
| **发布资格** | 固件分区对照、六项检查、Launcher 审计、官方回退演练 | 沿用项目整机仿真前置门槛。单独区分原生 OTA、客户端编排和实车链路。产包与实车刷写按车主明示。静态、QEMU 文本、车主手工仿真和实车观察分别记录。 |

P0 的 Qt / Activity 与 Tab 取证可并行。最小入口优先使用官方底座的私有 SPVD 会话副本，v24.5 兼容对照使用对应独立副本。QEMU 图形验证由车主经 Gemini-Dummy Flutter 手工操作并导出日志。宿主单测与日志分析可自动化。 [仿真文档](../../Gemini-Dummy/docs/EMULATION.md) · [项目约束](../../AGENTS.md#5-build--test--run)

## 6. 证据索引

- [应用包规范](HKP-SPEC.md) · [系统级全局主题设计与开发指南](THEME-DEV-GUIDE.md) · [活动框架静态取证](research/111-HaruKaze-Activity框架静态取证.md) · [按键路由与界面形态决策](research/117-HaruKaze按键被顶掉根因与界面形态决策.md)
- [AE5i v24.5 构建报告](../../dist/flashpack/v24.5-release/README.md) · [AE5i SSH 取证](../../archive/research/firmware-production/91-AE5i-v240固件内嵌SSH可行性与产包.md)
- [KitaKaze 对照方案](../../KitaKaze/DESIGN.md) · [Habe 协议矩阵](../habe-native/docs/PROTOCOL-MATRIX.md)
