# 114 · HaruKaze v0.1 用户态实现（1.01.15 / F21 入口）

> 2026-12-04。承接 [研究 112](112-HaruKaze入口Tab仿真验证.md) 的 F20 入口，实现 userdata 上的
> HaruKaze 业务逻辑与实验性 `.hkp`。本文记录**可复现源码、构建链、F21 入口改动与验收边界**。
> 状态：**用户态源码与 armhf 产物已完成；F21 入口联动未通过**（dlopen/system 两种 hook 均在 Tab 打开时触发 Launcher SIGSEGV）。未产 OTA 包、未刷车。

## 1. 交付物

| 文件 | 作用 |
|---|---|
| `HaruKaze/runtime/src/harukaze_view.cpp` | Qt `QWidget` 子类：/apps.json 读取、三栏绘制、U/D/S 键、fork/execv 启动 App、500 ms 回收 |
| `HaruKaze/runtime/src/hk_entry.cpp` | 独立 ARM 可执行入口，构造上述 view 并进入 Qt 事件循环 |
| `HaruKaze/runtime/src/hk_install.cpp` | `hk-install`：tar.gz 解析（zlib gz*）、schema 1、SHA-256、ELF32 ARM EABI5 + interpreter、版本目录原子发布、apps.json 合并 |
| `HaruKaze/runtime/src/hk_probe.c` | 实验性无界面 App：写 `/media/flash/userdata/harukaze/PROOF-hkp-ran` 并退出 |
| `HaruKaze/runtime/tools/build.sh` | zig armhf 交叉构建（Qt 5.3.2 头文件 + 设备 Qt 库 + zlib） |
| `HaruKaze/runtime/tools/make-hkp.py` | 生成 `hk-probe-0.1.0.hkp`（schema 1，sha256） |
| `HaruKaze/runtime/tools/build-f21.py` | 从 F20 `.so` 生成 F21 `.so`：在 Tab 打开时调用 userdata 的 `hk-entry` |
| `HaruKaze/runtime/tools/guest_push.py` | 通过 headless QEMU 控制台把 userdata 文件写入 SPVD |

构建产物在 `dist/harukaze-v1/`：`libharukaze.so`、`hk-entry`、`hk-install`、`hk-probe`、
`hk-probe-0.1.0.hkp`、`apps.json`、`libdashclustoractivity-f21.so`、`ae5i-1.01.15.spvd`。

## 2. Qt 5.3.2 头文件链

仓库内只有设备 Qt 运行库，没有头文件。取官方 `qtbase` v5.3.2 的 `src/{corelib,gui,widgets}`，
扁平化为 `QtCore/QtGui/QtWidgets`，并做两处兼容 shim：

- `qconfig.h` ← `qconfig-dist.h`；
- `qfeatures.h` 由 `qfeatures.txt` 生成；
- `qtypetraits.h` 的 `is_unsigned/is_signed` 改用 `__is_unsigned/__is_signed`，否则 clang 17 报
  “non-type template argument is not a constant expression”；
- 设备 Qt 构建关闭了 wheel/context-menu 事件 ⇒ 编译加 `-DQT_NO_WHEELEVENT -DQT_NO_CONTEXTMENU`，
  否则 `hk-entry` 链接期缺 `QWidget::wheelEvent/contextMenuEvent`。

目标三元组固定 `arm-linux-gnueabihf.2.30`（glibc 2.30），`-mcpu=cortex_a7`。

## 3. F21 入口改动

F20 已在 `Menu::SetMenuIndex` 的 cave `0x2106300` 中为索引 11 构造 `SystemUpgrade` 页面。
F21 在 `0x2106380` 插入 12 B 跳板到 `0x2106420`：

- 调用**已导入**的 `system@GLIBC_2.4` PLT（`0x21233f0`），执行
  `/media/flash/userdata/harukaze/bin/hk-entry >/dev/null 2>&1 &`；
- 重放被覆盖的 12 B（`new(0x10)` 与 `mov r5,r0`），跳回 `0x210638c`；
- 字符串放在 F20 cave 空洞 `0x2106654`。

**未采用 dlopen/dlsym 直接注入**：曾把两个未使用 PLT 改成 `dlopen/dlsym`，虽然单独改符号/字符串
可正常启动，但加入调用 cave 后 Launcher 在 4.7 s 进入 SIGSEGV 重启；改为 `system()` 后冷启动 0 SIGSEGV。
代价：v0.1 的 HaruKaze 是**独立 Qt 进程**，不是 Launcher 内 Activity；这与“Launcher 仅注册入口”
相符，但与“同进程 Activity 插件”目标仍有差距，后续需重做 in-process ABI。

## 4. 应用清单与 hkp 契约

`apps.json` 初始为空 `apps: []`；`hk-install inbox/hk-probe-0.1.0.hkp` 后合并一条
`kind=process` 记录，`exec` 为 `apps/<id>/<version>/bin/hk-probe` 绝对路径。
页面每次构造时读取一次清单，损坏则显示内置分类且右侧为空。

`hk-probe-0.1.0.hkp` = gzip tar：`manifest.json` + `bin/hk-probe`，manifest 含
`schema/id/name/version/category/kind/exec/files[{path,size,sha256}]`。
安装器先校验全部 SHA-256 与 ELF 头/interpreter，再解到 `tmp/`，`rename` 到版本目录，
最后原子替换 `apps.json`；失败只清理本次暂存。

## 5. 按键

`harukaze_view.cpp` 在 qApp 上装 `eventFilter`，仅当页面可见时消费 3 个键：

| CFCP | QMAP 低字节 | Qt enum | 行为 |
|---|---|---|---|
| U (0xd2) | 0x25 | `Key_Percent` | 分类上移 / 首行时切上一分类 |
| D (0xd3) | 0x27 | `Key_Apostrophe` | 分类下移 / 末行时切下一分类 |
| S (0xd4) | 0x2b | `Key_Plus` | fork/execv 当前 App |
| B (0xd5) | 0x26 | `Key_Ampersand` | **不消费**，交给 F20 的 SystemUpgrade LeftOperator 回仪表 |

长按 BACK 未实现（P1 遗留）。

## 6. 实测结论（2026-12-04）

- `libharukaze.so` / `hk-entry` / `hk-install` / `hk-probe` / `.hkp` 均以 zig armhf 2.30 编译通过，ELF32 ARM EABI5 hard-float。
- F20 入口盘保持 0 SIGSEGV；F21（`system` 或 `dlopen` hook）冷启动 0 SIGSEGV，但 `D,D,S` 打开 Tab 时 1–2 次 `enter signal_segv`。
- 通过 guest shell 注入的 marker `hk-entry` 在 F21 打开 Tab 后未生成 `ENTRY-PROOF` ⇒ **入口联动尚未打通**。
- 已排除：dynstr 改名单独无害、no-op cave 无害；未排除：PLT 调用上下文、QWidget 二次进程/加载、cave 寄存器保存。

## 7. 后续阻塞与待验收

- 修复 F21 Tab 打开时的 SIGSEGV（优先改用 `Menu::SetMenuIndex` 之外的稳定 hook，或完成 in-process Activity ABI）；
- 用 guest shell 分块注入完整 userdata 文件；
- 冷启动后 `D,D,S` 打开 Tab，确认 `hk-entry` / 插件页面；
- 在页面中 `D,D,S` 选中 `hk-probe` 并启动，确认 `PROOF-hkp-ran`；
- 记录 `signal_segv=0`、帧与返回路径。
