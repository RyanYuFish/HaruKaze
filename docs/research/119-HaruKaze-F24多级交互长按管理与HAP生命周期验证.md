# 119 · HaruKaze F24：多级交互使能、长按 Set 应用管理与 HAP 生命周期验证

> 2026-12-07 · 车主手工验收 v0.4 状态栏退避布局通过后指令：「实现界面交互按目标使能、界面初步优化、长按Set管理应用、安装应用等功能。完成后进行headless测试，证实稳定后开始构建HAP应用包的测试。」
> 结论：**F24 + 插件 v0.5 两轮 headless 冷启动与 HAP 完整生命周期测试通过**——三区焦点导航（分类栏 / 列表栏 / 管理面板）、长按 Set（原生 3.0 s）打开管理、短按 Back 逐级回退、长按 Back（原生 0.6 s）跨层直退仪表，以及收件箱 `.hap` 免解压预览、一键安装、运行采样、长按卸载全闭环；全程 `segv=0`、`Menu Destory=0`、`OTA 弹窗=0`。
> 证据边界：仅仿真测试盘验证（`dist/harukaze-e2e/ae5i-1.01.15.spvd`）；未产可刷写 OTA 包、未刷车。

## 1. 固件按键路由扩展（F24，`build-f24.py`）

### 1.1 原生长按阈值静态实证（1.01.15 `libdashclustoractivity.so`）
- `BaseWidget::keyPressEvent` @`0xedc6c` → 按键分派：
  - `SET`（`0x1100226`）→ `BaseWidget::app_key_right` @`0xeccf0`：`movw r1, #0xbb8` 启动 `[this+0x94]` QTimer（**3000 ms**）→ `BaseWidget::app_keyEnLong` → `button_long_click_en`（置 `[this+0x1ba]=1` 抑制松键短按）→ `DashTheme04::clickLongEnter` @`0x15b009` → `Menu::slot_keyLongEn` @`0x107401` → **当前页虚表 `+0xec` `RightLongOperator(int ms, OperatorWidget*)`**。
  - `BACK`（`0x110022e`）→ `BaseWidget::app_key_left` @`0xecdfc`：`mov.w r1, #0x258` 启动 `[this+0x98]` QTimer（**600 ms**）→ `BaseWidget::app_keyReLong`（置 `[this+0x1ba]=1`）→ `DashTheme04::clickLongBack` @`0x15b019` → `Menu::slot_keyLongRe` @`0x1074b1` → **当前页虚表 `+0xe8` `LeftLongOperator(int ms, OperatorWidget*)`**（注：10 s 定时器 `0x2710` 独立走 `[this+0xac]`，不受影响）。
- 保持原厂 3.0 s / 0.6 s 定时器参数零修改，完全兼容原厂手把按键习惯。

### 1.2 F24 虚表槽与 cave 布局
在 F23 基础上（复用 `hk_resolve` @`0x21064a0`），于空洞 `0x21060e0–0x21061e8`（264 / 288 B）新增 3 个 88 B Thumb 跳板，符号串置于 `0x210679c–0x21067dd`（65 / 100 B）：

| 虚表槽 | VA / 文件偏移 | 工厂 `st_value` | F24 字值 | 运行时跳板 | 导出符号 | 未处理/回退目标 |
|---|---|---|---|---|---|---|
| `LeftOperator` `+0xd0` | `0x211f45c` / `0x210f45c` | `0x14f6e1` | `0x1fb6a00` | `0x21060e1` | `harukaze_key_back` | `0x2106801` (`cave_hkLeft` 回仪表) |
| `LeftLongOperator` `+0xe8` | `0x211f474` / `0x210f474` | `0x109ab9` | `0x1ffc680` | `0x2106139` | `harukaze_key_back_long` | `0x2106801` (`cave_hkLeft` 直退仪表) |
| `RightLongOperator` `+0xec` | `0x211f478` / `0x210f478` | `0x109ab9` | `0x1ffc6d8` | `0x2106191` | `harukaze_key_enter_long` | `0x109ab9` (`bx lr`) |

跳板保存 `r0–r2`、`r4–r7`、`lr` 并维持 32 B（8 字节对齐）栈帧；插件返回 `>=1` 时在页内消费，返回 `0`（如根分类层按 Back 或任意层长按 Back）时复原寄存器与栈后 PC 相对尾跳回退目标。

## 2. 用户态多级交互与包管理（`harukaze_view.cpp` v0.5 / `hk_install.cpp` v0.5）

- **三区焦点状态机**：
  - `ZoneCategory`（分类栏）：展示已安装分类（按 `connect/device/tools/system` 排序，保留 `tools`）与固定 `应用安装`（`inbox`）分类及计数；`U/D` 切换分类并联动右侧预览，短按 `S` 进入 `ZoneList`，短按 `B` 返回 `0` 退回仪表。
  - `ZoneList`（应用/安装包列表）：`U/D` 页内循环选择（>7 项自动滚窗）；对已装应用短按 `S` 以独立进程组 `setsid` 启动；对 `inbox` 内 `.hap`/`.hkp` 包使用 `zlib` 流式内存读取 `manifest.json` 与 `res/icon.png` 免解压预览，短按 `S` 调用 `hk-install` 校验安装并实时刷新分类；长按 `S` 进入 `ZoneManage`；短按 `B` 返回 `ZoneCategory`（返回 `1` 不退页）。
  - `ZoneManage`（长按 Set 应用管理）：右侧卡片切换为管理面板，支持「启动应用 / 终止运行进程（进程组 `SIGTERM`→`SIGKILL` 回收）」「从收件箱重新安装」「卸载应用（或删除收件箱包）」「取消返回」；卸载某分类最后一项后自动退回 `ZoneCategory`；任意层级长按 `B` 重置模态并直退仪表主页。
- **安装器升级（`hk-install`）**：兼容 `.hkp` 与 `.hap`（schema 1），严格校验 `id`、`X.Y.Z` 语义版本（默认拒绝降级）、`files[]` 长度与 SHA-256、ELF32 ARM EABI5 + `/lib/ld-linux-armhf.so.3`；支持 `--force` 同版本覆盖重装与 `--uninstall <id>`（先经 `tmp/apps.json.<pid>` + `rename` 原子更新清单，再递归清理 `apps/<id>/`）。

## 3. HAP 测试包与两轮 Headless 验证

- **测试包 `hk-sysinfo-1.0.0.hap`**（`HaruKaze/runtime/src/hk_sysinfo.c` + `tools/make-hap.py`，3,766 B，SHA-256 `3c8cf02c…`）：含自定义 `166×166` 渐变图标 `res/icon.png` 与 `bin/hk-sysinfo` 原生二进制（采集 `/proc/version`、`/proc/uptime`、`/proc/meminfo`、`/proc/mounts` 写入 `/media/flash/userdata/harukaze/sysinfo-report.txt` 并读回自检输出 `[HKSYS]` 控制台标记）。开机自举将其预置至 `userdata/harukaze/inbox/`（不自动安装，留供 UI 安装验收）。
- **两轮冷启动自动化验证**（`HaruKaze/runtime/tools/test-f24-headless.py`）：
  1. 冷启动 → `harukaze_boot`（`disabled`+`oneshot`）单次执行（`hkboot_done=1`），预装 `hk-probe 0.2.0`、预置 `hk-sysinfo-1.0.0.hap`。
  2. `D,D,S` 开页 → `S` 进列表 → 短 `B` 回分类栏（不退页）→ `S` 进列表 → `S` 启动 `hk-probe`（退出 0，`PROOF-hkp-ran` 落盘）。
  3. 长按 `S`（3.25 s）触发 `Menu::slot_keyLongEn` 打开管理菜单 → 短 `B` 关闭管理菜单 → 长按 `B`（1.05 s）触发 `Menu::slot_keyLongRe` 跨层直退 `DashTheme01`。
  4. `S` 重进页面 → 切至 `应用安装` → 选中 `hk-sysinfo-1.0.0.hap` 按 `S` 完成 UI 安装（`apps.json` 与 `res/icon.png` 落盘）→ 切至新增的 `系统` 分类按 `S` 启动 `hk-sysinfo`（核验 `sysinfo-report.txt` 含 `Linux version 4.9.217` 实测数据）→ 长按 `S` 选「卸载应用」确认卸载（核验 `apps/hk-sysinfo` 目录清除、`apps.json` 仅留 `hk-probe`）→ 短 `B` 正常退回 `DashTheme01`。
  5. 两轮均 `segv=0`、`menu_destory=0`、`ota_popup=0`。
