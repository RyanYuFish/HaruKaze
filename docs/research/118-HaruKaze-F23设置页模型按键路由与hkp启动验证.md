# 118 · HaruKaze F23：设置页模型按键路由落地与 hkp 启动验证

> 2026-12-05 · 车主令 m07378：「按照原生"设置"页面的菜单架构，按照方案2进行设计，直到可以启动单独验证hkp程序。」
> 结论：**F23 仿真通过（两轮冷启动）**——HaruKaze 页面内 U/D/S 由固件操作符路由直达插件导出函数，原 OTA 页的滚动/「请回到P档后升级!」弹窗不再触发；S 启动 `hk-probe` 退出 0；B 回仪表；S 再进入；0 SIGSEGV / 0 Menu Destory。
> 证据边界：仅 headless QEMU 仿真；未做包级检查、未刷车、不是可刷写包；页面内黑/灰文字仍不显示（平台字体/调色板问题，与本轮无关）。

## 1. 设计（研究 117 方案 2 的具体落地）

### 1.1 路由点
固件键路（按键**释放**时）：`BaseWidget::do_button_click` → DashTheme04 click 槽 → `Menu::slot_keyUp/Do/En` → **当前页 vtable 槽** +0xc8 / +0xcc / +0xd4。
HaruKaze 页宿主是原厂 `SystemUpgrade`（1.01.15 的 OTA 页，左操作符已是 F20 `cave_hkLeft`）。F23 把 **Up / Down / Right 三个槽字** 改为指向 cave 内的 Thumb 跳板：

| 槽 | vtable 字 VA / 文件偏移 | 工厂符号 st_value | F23 字值 | 运行时目标 |
|---|---|---|---|---|
| Up +0xc8 | 0x211f454 / 0x210f454 | `_ZN13SystemUpgrade10UpOperatorEP14OperatorWidget` 0x14efcb | 0x1fb752a | 0x21064f5 (`thunk_up`) |
| Down +0xcc | 0x211f458 / 0x210f458 | `…DownOperator…` 0x14efdf | 0x1fb7566 | 0x2106545 (`thunk_down`) |
| Right +0xd4 | 0x211f460 / 0x210f460 | `…RightOperatorE14QSharedPointerI14OperatorWidgetE` 0x14f015 | 0x1fb7580 | 0x2106595 (`thunk_right`) |
| Left +0xd0 | 0x211f45c / 0x210f45c | 0x14f6e1 | 0x1fb7120（F20 不变） | 0x2106801 `cave_hkLeft` |

公式同 Left 已验证的形式：字值 = (跳板 VA | 1) − st_value（R_ARM_ABS32 对工厂符号；运行时槽 = 装载偏移 + 字值 + st_value）。三个槽字是相对 F22 的**仅有的 12 B 非代码变化**。

### 1.2 cave 布局（1.01.15 `libdashclustoractivity.so`，VA = 文件偏移）
- `hk_resolve` 公共子程序 @0x21064a0（0x54 B）：r1=符号名 → r0=`QLibrary::resolve(路径, 名)`。路径串复用 F22 的 0x2106654 `/media/flash/userdata/harukaze/libharukaze.so`；`QLibrary::resolve` 运行时地址 = GOT[`QString::operator=`](0x2123ba8) + (0x4159693f − 0x41510813 = 0x8612c)（Qt5Core 预链接，静态差值恒定）。
- `thunk_up` @0x21064f4 / `thunk_down` @0x2106544 / `thunk_right` @0x2106594（各 0x48 B + 池 8 B）：
  `push {r4-r7,lr}; sub sp,#4; r6=page; r5=qsp; r1=符号名; bl hk_resolve; r4=导出; 无导出 → 工厂;  有导出 → r0=page, r1=qsp, blx r4; 返回值 <1 → 工厂; 否则 r0=1 返回`。
  工厂分支：`r0=page, r1=qsp; add sp,#4; pop {r4-r7}; pop {r3}; mov lr,r3; bx ip→工厂操作符`（栈与 lr 复原到入口态，工厂操作符的 `bx lr` 直接回 `Menu::slot_key*`）。
- 符号名 @0x21066b0 `harukaze_key_up` / 0x21066c0 `harukaze_key_down` / 0x21066d2 `harukaze_key_enter`（原 F22 留白区 0x21066b0-0x2106700）。
- cave 总占 0x21064a0–0x21065e4（324 B），位于 F22 cave（止于 0x210649c）与 F20 池（0x2106600 起）之间的原留白；phdr 0x2106ad4 不变。

### 1.3 插件侧（`HaruKaze/runtime/src/harukaze_view.cpp` v0.3）
- **删除** app 级 `installEventFilter`、`armed_/armTwin_/armTs_/lastPressTs_` 状态机与按键吞发逻辑（框架在释放时恰好调用一次操作符，不存在双投递与「开门键释放」问题）。
- 新增导出 `extern "C" int harukaze_key_up(void *page)` / `harukaze_key_down(void *page)` / `harukaze_key_enter(void *page, void *qsp)`：view 存在且可见且 `view->parentWidget()==page` 才处理，返回 1；否则返回 0（跳板走工厂操作符，插件缺失时页面行为回到工厂态）。
- `harukaze_create_widget` 不变；再次进入页面时 `Menu::GetWidget("HaruKaze")` 命中已注册实例，不再构造、不再调用 create_widget，view 原样复用（保留运行状态）。
- hkp 启动链（apps.json → fork/setsid/execve → waitpid）零改动。

## 2. 验证（headless QEMU，`dist/harukaze-e2e/ae5i-1.01.15.spvd`）
键序：D(设置栏) → D(HaruKaze Tab) → S(开页) → D → U → D → S(启动) → B(回仪表) → S(再进) → B(回仪表)；按键间隔 ~1.2 s。

| 项 | 冷启动 1 | 冷启动 2 |
|---|---|---|
| 开页 `Menu SystemUpgrade … SetCurrentWidget` + `SystemUpgrade showEvent` | ✓ | ✓ |
| 插件 `[HK] view created apps=1` | ✓ pid 661 | ✓ pid 660 |
| D/U/D → `[HK] op code=0x2b / 0x27 / 0x2b`（串口同时 `Menu slot_keyDo/Up`） | ✓ | ✓ |
| OTA 弹窗「请回到P档后升级!」 | 0 | 0 |
| S → `[HK] op code=0x26` → `[HK] launch hk-probe pid=804/805` → `[HK] app exited hk-probe status=0` | ✓ | ✓ |
| `PROOF-hkp-ran`（「HaruKaze experimental hkp launched at 25/26」） | ✓ 41 B | ✓ |
| B → `changeTheme= DashTheme01`（回仪表）；S → 页面重开；B → 回仪表 | ✓ | ✓ |
| SIGSEGV / Menu Destory | 0 / 0 | 0 / 0 |
| 帧（1024×600 色数）开页 1148 / 导航 1148 / 启动 1148 / 回仪表 13180 / 再进 1148 | ✓ | ✓ |

帧差异（隔行隔列采样）：open↔nav 74 px（页脚 ops 计数）、open↔launch 216 px（状态列「已运行完成」+ 退出码）、launch↔reopen **逐像素相同**（同一 view 复用）。
证据：`dist/harukaze-e2e/evidence/f23/cold{1,2}/`（串口日志 + 5 帧 PNG）、`evidence/f23/hk-f23-test.py`（驱动脚本）。

## 3. 踩坑（本轮构建期全部静态/首轮暴露并修复）
- **Thumb cave 内调用必须带 bit0**：首轮 `blx r7` 调 `hk_resolve` 时 r7 为偶地址 → 切到 ARM 执行 Thumb 字节 → `SIGILL si_addr=0xafef24a4`（= 装载偏移 0xadeec000 + 0x21064a4）。F22 的 `call()` 只用于 ARM 模式 PLT 桩，这次是首次用它调 Thumb 函数。
- Bcc T1 编码 `1101 cond imm8`：cond 在**高字节**（0xD0|cond），imm8 在低字节；早先把 cond 写进 imm8 位置得到 `beq` 而非 `blt`。
- PUSH/POP T1：bit8 是 M(LR)/P(PC)，`push {r4}`=0xB410、`push {r4,lr}`=0xB510；POP **不能弹 LR**，需 `pop {r3}; mov lr,r3`（`mov lr,r3`=0x469E，Rdn=6+D=1；0x469F 是 `mov pc,r3`）。
- ADD/SUB sp 立即数：bit7=1 为 **SUB**（0xB085=sub sp,#0x14），bit7=0 为 ADD（工厂 RightOperator 序言 `8f b0`=sub sp,#0x3c 可对照）。
- 寄存器搬移用 MOV T1（0x46xx）；`adds r5,r7,r1`=0x187D（0001100 Rm=1 Rn=7 Rd=5），不是 0x1C3D。
- capstone 5.0.7 把 16 位 `str/ldr rX,[sp,#imm]`（0x9071/0x9871）误解成 `str r0,[sp,#0x1c4]`，对工厂代码同样误报——以此类指令为信号前先用工厂序言对照，或改用寄存器形式（本轮 helper 已改为 r4/r5 保存，不用 sp 相对读写）。
- 工厂分支的栈复原：跳板已 `push {r4-r7,lr}; sub sp,#4`，尾跳工厂前必须把 lr 与 sp 都恢复到入口态，否则工厂操作符 `bx lr` 返回到调用者时 sp 偏 4 B。

## 4. 对后续开发的影响
- HaruKaze 页面现在与原生「设置」页同一套按键契约（OperatorWidget +0xc8/+0xcc/+0xd0/+0xd4），不再依赖事件过滤器顺序；插件缺失/未自举时自动退回工厂行为。
- `hk_resolve` 每次按键做一次 `QLibrary::resolve`（首次 dlopen 后走句柄缓存 + dlsym），开销可忽略；**运行中替换 libharukaze.so 不会热生效**，需重启 Launcher（与 F22 相同）。
- 自举服务 `harukaze_boot` 非 oneshot，init 在脚本退出后会再拉起一次（第二轮幂等：`plugin present` + `E_VERSION already installed`），日志可见两次 `[HKBOOT] done`；建议下次产包给 appinfo.rc 加 `oneshot`+`disabled`。
- 下一阶段可按 HKP-SPEC 做有界面 hkp（当前探针无界面），并把 view 内黑/灰文字不可见的问题单独取证。
