# 121 · v26 Tab 简介取证、OTA 构建阻塞（2026-12-08）

## 结论

**本轮未构建 v26 OTA，未产可刷包。** 车主选择「先攻简介再构建」。QEMU 实证确认：原厂 Tab 高亮有简介（齿轮图标 + `按「SET」进入`），HaruKaze Tab 高亮无简介；但负责该预览的宿主分支未在静态文件中定位到可安全改写的槽位，禁止凭猜测打补丁。

## 已核实事实

### v26 底座与构建链

- 仓库内不存在 v26 官方/中间固件；`v26` 只可作为项目版本递增，直接父包应为 `dist/flashpack/v25.8-release/OTA_zip_v25.8_HARUKAZE.zip`（SHA-256 `5bf4260d8160493be8d22b36a9352bff189ae2041e2e31138c439276f278c67d`）。
- 构建链：`tools/fw/build-v258.py`（父包 v25.7，88 inode，仅 `spapp.`，双 Launcher 门禁）→ `HaruKaze/runtime/tools/build.sh` → `make-hkp.py` / `make-sysinfo-hkp.py`。
- v25.8 README 明示：实车验证 PENDING；不能作为「已上车安全」基线。

### Tab 简介证据（QEMU 单盘）

- 测试盘：`HaruKaze/dist/koharu-e2e/ae5i-1.01.15.spvd`（唯一 SPVD）。
- 原厂 Tab 高亮：[v26-factory-tab-intro.png](evidence/v26-factory-tab-intro.png) — 左侧齿轮图标 + `按「SET」进入`。
- HaruKaze Tab 高亮：[v26-harukaze-tab-no-intro.png](evidence/v26-harukaze-tab-no-intro.png) — 仅粉色第 6 Tab 图标，中央/右侧无简介。两帧均来自通过 `test-f24-headless.py` 的同一轮冷启动，非手工猜测。
- 该差异与车主描述一致：HaruKaze 缺少其他页面已有的简介能力。

### 静态取证

- `DashTheme01::updateToolbarSelect(int,bool)` @ `HaruKaze/dist/v25.8/libdashclustoractivity-v258.so:0xaec51`：F18/F19 已劫持它替换第 6 Tab 的 `tabbar_harukaze_{nor,sel}.png` 图标路径；这是图标切换，不是简介文案/卡片槽。
- `FirstBaseWidget::paintEvent(QPaintEvent*)` @ `0x10a7c4`：包含 `按「SET」进入` / `骑行分析` / `按「BACK」返回` 等简介文案字面量；`0x10ac68`、`0x10b82e` 等处引用 `按「SET」进入`。
- 其分支表经 `ldr [pc] → add pc → ldr [sb, r3]` 的 GOT/RELATIVE 重定位，静态文件内的表值为 0；`tbh [pc, r3, lsl #1]` 的 8 个 case 无法从当前文件字节直接安全还原。
- 结论：没有经过运行时重定位/实机验证的情况下改写该分支持有极高风险（错误分支可能击中绘制路径 → Launcher panic / 卡开机动画）。

## 未执行（安全红线）

- 未改 `libdashclustoractivity-v258.so`；未产 `OTA_zip_v26_*.zip`。
- 未跑 v26 六项检查、Launcher 门禁、QEMU 多轮回归、分区/空间与故障降级门禁。
- 未刷车，无实车证据。

## 后续必须先做

1. 在 QEMU 或受控调试会话中 dump 重定位后的 `FirstBaseWidget::paintEvent` 分支表，确认第 6 Tab 对应 case 与该 case 的文字/图标对象。
2. 以最小等长字面量重定向或已验证的 host 函数指针绑定实现简介；跑快速 6-Tab 切换，`segv=0`、`Menu Destory=0`。
3. 再按 v25.8→v26 链路构建候选包，并执行车主列出的全部上车门禁。任何一项不通过即 `DO_NOT_FLASH`。
