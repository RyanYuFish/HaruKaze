# KoHaru 1.0.0 · 系统管理 HKP

2026-12-08。源码 `apps/koharu/`，构建 `apps/koharu/tools/build.sh` + `make-hkp.py`，测试 `runtime/tools/test-koharu-headless.py`。

## 图形栈结论（重要）
- 复用 Qt 会让子进程常驻 ~50 MB（见 KitaKaze A/B），故 KoHaru 不用 Qt。
- **固件 DirectFB 为单主进程**：在 Launcher 运行时，第二个进程 `DirectFBCreate()` 挂起（仿真实测，停在该调用）。因此不能照搬 KitaKaze 的 DirectFB 渲染（KitaKaze 是替换 Launcher，非共存）。
- 采用 KitaKaze 的思路（原始位图 + TTF 字体 + 脏标记渲染，1 Hz）但改为 **FreeType 软件渲染到 HKFB 共享缓冲** `/tmp/hk-<id>.fb`（16 B 头 `HKFB,w,h,frame` + ARGB32，1024×456）。HaruKaze 宿主在前台应用存在 `.fb` 时把它贴到安全区 y=94..550。KoHaru 实测 RSS ≈ 1 MB。

## HaruKaze 宿主协议（v0.6+）
- 启动环境：带固件 `PATH/LD_LIBRARY_PATH/DFBARGS`（原为空环境）。
- 按键：前台应用存在 `/tmp/hk-<id>.key` FIFO 时，宿主转发 `U/D/S/B`；Back 同时 SIGTERM 兜底。
- 子进程 stderr 不在控制台，KoHaru 同步写 `/dev/kmsg`。

## 功能
系统版本（`/usr/local/sdkinfo.rc`：SW.1.01.15 / AE5I / 构建时间 / 内核）；实时 CPU、内存、userdata、自身 RSS（1 Hz，变化才重绘）；Set 扫描 → 再按 Set 清理 `/media` 下（深度≤4）`update.zip` 与 `GEMINI_PACK.BIN`（10086 OTA 残留）；跳过 `harukaze/` 目录；`cfmoto_P2p_server` 运行中拒绝清理；只删普通文件。安装于 userdata，不写系统分区。

## 验证（仿真，1 轮）
安装（UI）→ 启动 → GUI 就绪 + 版本/统计读取 → 宿主收到首帧 → 转发 Set 扫描 2 个文件 → 清理 → harukaze/ 内同名文件保留 → Back 退出，HaruKaze 仍响应；segv=0，Menu Destory=0。**视觉效果未经自动验收，需车主手测**（帧缓存 `dist/koharu-e2e/koharu-frame-1.ppm`）。
未验证：2 轮冷启动稳定性、实车。测试中曾有一次 `GEMINI_PACK.BIN` 在植入后、扫描前消失（疑似固件自清理，未查明），故测试在扫描前补植。
