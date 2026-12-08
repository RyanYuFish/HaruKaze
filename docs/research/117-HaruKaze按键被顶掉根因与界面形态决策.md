# 117 · HaruKaze 按键被顶掉根因与界面形态决策（1.01.15 静态取证）

> 2026-12-05 · 车主令 m07248（手工测试后）：「HaruKaze界面仍会被原OTA升级界面的按键行为顶掉按键事件。分析自制界面/参考原Launcher"设置"页菜单结构对系统资源的占用与实现最终"引导原生hkp软件"启动的目标，确定HaruKaze后续开发应该采用何种界面才能稳定且节省资源。」
> 全文基于官方 1.01.15 `libdashclustoractivity.so`（34,693,952 B）静态解码；PLT/GOT 与 vtable 槽全部经 reloc 交叉验证。未做新的 QEMU 运行时验证（见 §7 证据边界）。

## 1. 结论（TL;DR）

- **被顶掉是结构性缺陷，不是 filter 写法 bug**：HaruKaze view 是 `SystemUpgrade`（OTA 页）的**子件**，而 Menu 的「当前页」`[menu+0x20]` 仍是 SystemUpgrade。框架按键链把 U/D/S 派发给**当前页的操作符槽**——在 OTA 页上 U/D = 滚动版本列表、**S = 弹「请回到P档后升级!」模态框**；弹窗后 `do_button_click` 的对话框状态拦截吃掉后续按键。
- 我方的 app 级 eventFilter 在 Qt 安装顺序上**晚于**框架自身的事件分发，无论是否消费事件，OTA 操作符都已执行——arm/透传窗口只是让「开页的那次 S」必然触弹，不是根因本身。
- **决策：后续采用「设置页」模型 = 框架操作符路由（Tier 2，宿主槽重定向版）**。保留 F22 宿主页（SystemUpgrade 外壳，B 键已由 cave_hkLeft 打通），把宿主 vtable 的 Up/Down/Right 三槽重定向到插件导出函数，**整体删除** app 级 eventFilter 与 arming/twin 状态机。按键获取方式与工厂设置页（MenuSet）完全同构，常驻开销归零（仅按键时 3 次间接调用）。
- hkp 启动目标不受影响：`launchSelected`（fork/setsid/execve）已在端到端仿真验证（研究 116），Tier 2 只改「键怎么进来」，不改「键做什么」。

## 2. 工厂按键路由链（完整解码）

```
车把键(QKeyEvent)
  → 框架级事件分发（app filter / KeyDelegate, 安装于启动期）
  → BaseWidget::do_button_click(key)                @0xfd435
      头部: get_ipc_setItem1 → [sp+0x40]→[sp+0xc] 对话框状态字节
      tbh 25 案分派 (key − 0x1100226; S=0/U=1/D=5/B=8, F 落 default)
      案内: theme->vtable+0x4a0() 对话框态查询
            非零且 [sp+0xc]≠0 → 走对话框路径(按键不再到 theme)   ★顶掉点
  → DashTheme04::clickUp/clickDown/clickEnter/clickBack   (theme vtable +0xcc/+0xd0/+0xd4/+0xd8)
      clickDown → Menu::GetInstance → Menu::slot_keyDo()  (PLT 0x92050)
      clickEnter→ Menu::GetInstance → Menu::slot_keyEn()  (PLT 0x966b4)
      clickBack → Menu::slot_keyRe                       (b.w 0x995c0≈PLT 0x995c4)
      （clickDown 里另有 ConfigWord[+0x19] bit0 检查与 Music 页特例）
  → Menu::slot_keyUp@0x107091 / slot_keyDo@0x107139 / slot_keyEn@0x1071e1 / slot_keyRe@0x10803d
      [menu+0x82]≠0(在菜单内) → QTimer::start([menu+0x88], 30000)   ← 30s 无操作退回
      → r0 = [menu+0x20] 当前页, 取 vptr 槽调用:
          U → +0xc8 UpOperator(0)
          D → +0xcc DownOperator(0)
          S → +0xd4 RightOperator(空 QSharedPointer)
          B → slot_keyRe 类名链(ZeehoSet/CallInfo/Music/MessageCenter/MenuSet→hide;
               Connection/CustomButtons 特例; default→当前页 vtable+0xd0 LeftOperator)
```

OperatorWidget vtable 扩展槽（QWidget 主表止于 +0xc4，页类从 +0xc8 起追加，1.01.15 实测契约）：

| 偏移 | 槽 | SystemUpgrade 实现 | MenuSet 实现（设置页参照） |
|---|---|---|---|
| +0xc8 | UpOperator(OperatorWidget*) | @0x14efca：[this+0xa0]→verticalScrollBar()→triggerAction(2) 滚动 | @0x1276e9：[0x74] 索引−1 + [0x6c] 列表 setCurrentRow（标准选中移动） |
| +0xcc | DownOperator | @0x14efdf：同上 triggerAction(3) | @0x127723：索引+1 环回 0 |
| +0xd0 | LeftOperator | @0x14f6e1（F 系已 patch cave_hkLeft：B 回仪表 ✓） | @0x127761 |
| +0xd4 | RightOperator(QSP) | @0x14f014 (208B)：MCUCOM 查询→**CommonMessageBox「请回到P档后升级!」@0x19468f**；[sp+0x2c]==1→升级中路径；后续「按SET确认」@0x18f5d9 | @0x127e15 (956B)：**ReflectFactory::newInstance 懒建目标页 + QSP 缓存 item+0x24 + SetCurrentWidget + Init + RegisetWidget** |
| +0x100 | ReInit(QSP) | @0x14fa05（F 系已 NOP） | @0x127763 |
| +0x128 | Init() | 继承 BaseDeviceWidget::Init@0x15287d | @0x12f741（SystemSet 9 行注册） |

vtable 槽字（_ZTV13SystemUpgrade@0x211f384，vptr=0x211f38c；文件偏移 = VA−0x10000）：Up 0x211f454/文件 0x210f454、Down 0x211f458/0x210f458、Left 0x211f45c/0x210f45c（F 系已写 0x1fb7120 = (0x2106801−0x14f6e1)）、Right 0x211f460/0x210f460；Up/Down/Right 当前=0（R_ARM_ABS32，载入时按 dynsym st_value 0x14efcb/0x14efdf/0x14f015 解析）。**Tier 2 = 对这三个字复用 Left 的已验证写法。**

## 3. 顶掉机制逐层拆解

1. **框架先跑**：Qt 5.3.2 `sendThroughApplicationEventFilters` 按安装序调用 app filter，框架自身的键分发在启动期安装，我方 filter 在开页时才装（最后调用）。框架链（do_button_click→theme click→Menu slot→**当前页操作符**）在我方 filter 看到事件**之前**已完整执行。
2. **当前页是 OTA 页**：view 只是 SystemUpgrade 的子件，`[menu+0x20]` 未变 ⇒ 每次 U/D 都滚 OTA 版本列表（视觉无害），**每次 S 都执行 OTA RightOperator**。
3. **S → OTA 模态框**：RightOperator 查 MCUCOM 车辆信息，非 P 档态即 new(0xd4) CommonMessageBox「请回到P档后升级!」并 show（PLT 0x92120）。
4. **弹窗后按键被对话框路径消费**：do_button_click 头部 `get_ipc_setItem1` 读对话框状态字节 [sp+0xc]，案内调 theme vtable+0x4a0 对话框态查询，非零即改走对话框处理 ⇒ Menu/页面路由饥饿。车主手工测试看到的就是这个：**B 没被顶掉**（LeftOperator 已换 cave_hkLeft），**U/D/S 全被顶掉**——与机制完全一致。

## 4. 我方 F21/F22 模型 vs 设置页模型（结构与资源）

| 维度 | F21/F22（app eventFilter + 子件 view） | 工厂设置页模型（框架操作符路由） |
|---|---|---|
| 键获取 | qApp filter，**对每一个应用事件都调用**（仪表刷新定时器、IPC socket notifier、VC 帧回调、工具栏 carousel 常年有事件流；跨 .so 间接调用+C++ 虚调用/事件） | 仅按键时：theme click→Menu slot→页操作符，3 次间接调用/键 |
| 常驻 CPU 开销 | O(应用事件数)，与是否在 HaruKaze 页无关 | 0（30s 超时 QTimer 是框架对任何菜单页都常驻的，非我方新增） |
| 状态机 | arming/twin 约 150 行，已两次出 bug（0x226 掩码、时间戳判定）；开页首个键必须透传（= 触发 OTA 弹窗的窗口） | 无状态机；30s 超时/反复进出由框架管理（F 系实测正常） |
| 宿主页行为 | 与 OTA 页**并行**：OTA 操作符先执行（滚条/弹窗），我方 filter 事后补消费 | 页操作符即唯一路径；OTA 行为被替换后**彻底消失** |
| 内存 | OTA 宿主页（176B 对象+标签+滚动区子件）+ view | 同上（宿主页保留作容器），无新增 |
| 维护性 | 每固件版本需复核 Qt filter 语义 + 双路径竞态 | 只需复核 3 个 vtable 字 + 槽契约（cave 补丁本来就要逐固件重定位） |

## 5. 界面形态决策

### Tier 2（推荐）：设置页模型·宿主槽重定向

- **固件侧（F23 增量）**：复用 F22 全部钩子；cave_smi 在 `QLibrary::resolve` 成功后把 `harukaze_key_up/down/enter` 三个指针写入 statics 约定槽；新增 3 个小 thunk（查槽→非 0 则 `blx` 插件函数，0 则回原实现，保留工厂回退）；vtable 三字按 LeftOperator 已验证公式 `word = (cave_thunk|1) − st_value` 写入（0x210f454/0x210f458/0x210f460）。
- **插件侧**：`harukaze_view.cpp` **删除 eventFilter/arming/twin 全部键处理**，新增 3 个 C 导出（收 `this`/空 QSP，驱动三栏选中与启动）；paint/timerEvent/loadManifest/launchSelected 原样保留。
- **键行为**：U/D = 选中移动（对齐 MenuSet 的 [0x74]/setCurrentRow 模式）；S = 启动选中 App（已有 launchSelected→fork/setsid/execve）；B = cave_hkLeft 回仪表（已通）；30s 无操作 = 框架超时退回。
- **工作量/风险**：3 个 vtable 字 + ~40B cave + 插件 3 导出 + 删 ~150 行；机制全部是 F17–F20 已验证手段的复用。风险 = 槽位 VA 逐固件重定位（cave 补丁共性）+ thunk ABI（(this, OperatorWidget*)/空 QSP，简单值传递，无构造负担）。
- **与路线图关系**：即 P1「最小入口」的正确键路形态；P2 三栏菜单直接在 view 内实现（见上键行为）；与 userdata 插件加载、hkp 启动（研究 116）正交兼容。

### Tier 1（仅止血，不作终态）

只把 Up/Down/Right 三槽静音（bx lr，6B）+ 保留 app filter。顶掉消失，但每事件 filter 开销、arming 窗口、双路径复杂度全部保留。适合 Tier 2 构建失败时的临时回退。

### Tier 3（Activity 路线，远期）

研究 111 的 `ActivityManager::startActivity(name, PresentPeriod)` 按名启动 + userdata 插件。生命周期最正规、彻底脱离宿主页，但：Launcher 只调 `runDefaultActivty`（需额外 hook 才能接 Tab）、PresentPeriod/交接/回退验收面大、对「稳定+省资源」的当前目标无增量收益。**维持 P0 结论：先取证、不作为界面形态首选。**

## 6. hkp 启动目标的衔接

「引导原生 hkp 软件」所需能力与界面形态解耦：安装（hk-install，apps.json 清单）、启动（launchSelected fork/execve，已验证探针退出 0）、生命周期（timerEvent waitpid）均已落地。Tier 2 只把这些从「filter 捕键触发」改为「操作符槽触发」，`launchSelected` 及其前后逻辑零改动。

## 7. 证据边界

- 全部结论来自 1.01.15 .so 静态解码（PLT 经 GOT/reloc 双向解析，vtable 槽经 ABS32 reloc 全表解析）；**Tier 2 未构建、未仿真**，thunk/槽字写法沿用 F 系已验证机制但需回归。
- `do_button_click` 对话框拦截为部分解码：0x4a0 槽调用与 [sp+0xc] 条件已见，CommonMessageBox 如何写 IPC 对话框状态、弹窗是否抢焦点未运行时追踪；与手工测试现象（B 正常、U/D/S 被顶）一致，但链路末段为推断。
- 30s 超时到期行为（Menu::timerEvent）未解码；F 系实测反复进出无异常，不影响决策。
- KeyDelegate 与 ScreenInterface::initUi@0x166c48 的 installEventFilter（0x166c90，new(0x28) 对象）具体归属未完全定名；不影响「框架分发先于我方 filter」的安装序结论。

## 8. 下一步（待车主令）

1. **F23 = Tier 2 构建**：3 槽重定向 + 插件 3 导出 + 删 filter → QEMU 键序回归（D,D,S 开页、U/D/S 三栏操作/启动 hkp、B 回仪表、全程无 OTA 弹窗、serial 无 CommonMessageBox 痕迹）；
2. 顺带回归黑/灰文字不可见问题（独立缺陷，见研究 116 限制）；
3. 量产评估：v24.5 底座的槽位重定位与 cave 容量复核。
