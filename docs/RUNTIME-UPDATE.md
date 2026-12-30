# HaruKaze 框架运行时热更新（0.6.2+）

> 适用范围：已植入 HaruKaze 的用户态运行时；版本由 `runtime/src/hk_shell.cpp` 的 `kRuntimeVersion` 定义。  
> 不是 OTA，不写系统分区、MCU、CAN/485 或车控接口。

## 1. 产物与生成

```sh
bash HaruKaze/runtime/tools/build/build.sh
python3 HaruKaze/runtime/tools/packaging/make-runtime-hkp.py
```

生成物：

| 文件 | 用途 |
|---|---|
| `HaruKaze/dist/koharu-e2e/libharukaze.so` | 桥接插件（`Launcher` 进程内超薄视图与状态同步） |
| `HaruKaze/dist/koharu-e2e/hk-install` | 安装器（含 `--shell` 宿主与主题安全校验） |
| `HaruKaze/dist/koharu-e2e/hkd` | `10088` 守护进程、主题渲染引擎（`--theme`）与开机动画安全刷写器（`--anim-apply`） |
| `HaruKaze/dist/runtime-update/harukaze-runtime-<version>.hkp` | 通过 HaruLink / SpeedHunter 推送的框架热更新包 |

脚本从 `hk_shell.cpp` 读取版本号，避免包与运行时版本漂移。包内保持三项核心文件以兼容存量白名单：

```text
manifest.json
bin/hk-install
bin/hkd
lib/libharukaze.so
```

`manifest.json` 使用 `schema=1`、`id="harukaze-runtime"`、`kind="runtime"`、`category="system"`，不含 `exec`；`files[]` 的 size/SHA-256 由构建脚本自动计算。

0.7.10 在启动 ZeeLink 前收紧当前用户所有的普通 `receiver.conf` 的权限，移除组和其他用户的访问权限。ZeeLink 0.6.26 会拒绝读取这些权限过宽的配置文件并报告 `CONFIG_REQUIRED`。保留配置内容与原有所有者权限，跳过符号链接。AE5i 日志未记录文件模式，尚待实车确认是否命中本次修复。

0.7.9 变化：ZeeLink 以退出码 0 结束、但没有留下有效 HKFB 首帧时，状态显示“未进入画面”，详情提示检查 ZeeLink 诊断日志，运行日志记录 `reason=no-frame`。其他应用和已经发布首帧的 ZeeLink 保持原有退出状态规则。包位于 `dist/runtime-update/harukaze-runtime-0.7.9.hkp`，安装后重启仪表。

AE5i 本次日志显示，0.6.26 进程已成功启动，随后以退出码 0 结束，未发布 HKFB 首帧；其 `diagnostic.log` 记录 `CONFIG_REQUIRED`。目前证据只能确认接收端报告了该事件，尚不能确定它具体缺少哪项配置或车辆状态。运行时会将此情况显示为“未进入画面”，实际启动原因仍需结合 ZeeLink 专有诊断日志和接收端配置排查。此前归档中的 Binder 崩溃来自另一份日志，不能用来解释本次退出。

ARM 仿真对照中，0.6.25 在运行时 0.6.15、0.7.7、0.7.8 均发布 HKFB 首帧。两份 0.6.26 的接收端二进制完全相同，包 ID 不同。在无身份材料的环境里，兼容包在三个运行时均到达 `AUTH_REQUIRED`，公开包在 0.7.7 和 0.7.8 也到达同一状态。模拟助手测试验证了首帧前长按拦截及注册表移除时的协作式退出。AE5i Pro 和 AE7 的真实蓝牙配对、CarPlay 会话和退回原厂蓝牙均待实车验证。

车主另报告，AE5i Pro 在一次完整断电再上电后，首次进入 HaruKaze 时车辆所有警报灯点亮。该现象标记为待查问题，本次 0.7.9 不包含相关改动，也尚无证据确认它与 ZeeLink 启动有关。

0.7.8 变化：ZeeLink 自启动起独占前台按键路由，首帧前屏蔽原生长按 BACK 的强制退出。停止或注册表替换时，先向启动器发送 SIGTERM，最多等待 2 秒让接收端清理，再强制结束进程组。启动日志记录运行时版本、包 ID、应用版本和工作目录或执行失败；0.7.7 的真实可执行路径和小写 IPC 名沿用。包位于 `dist/runtime-update/harukaze-runtime-0.7.8.hkp`，安装后重启仪表。

0.7.7 变化：修复 SH 实车日志中「大写 `ZeeLink` 启动后立即 `status=0`、无 `hkfb first frame`」的问题。反编译确认：启动器只要 `argv[0]` 含 `/` 就把 `argv[0]` 当 receiver 可执行文件解析，`$HK_APP_DIR/bin/zeelink-widget` 仅是 argv[0] 无斜杠时的回退。0.7.1–0.7.6 把别名路径同时当作 exec 路径与 `argv[0]`，进程身份与参考运行时不同。现改为始终用真实 `bin/ZeeLink` 与其绝对路径作 `argv[0]` 启动，别名只作为回退文件保留。包：`dist/runtime-update/harukaze-runtime-0.7.7.hkp`，安装后重启仪表。

0.7.6 变化：解决 AE5i 上 ZeeLink 停在 `BLUETOOTH_REQUIRED` 且无法定位原因的问题。① 不再注入 `ZEELINK_STATE_DIR`：该值本来就等于 `HK_ROOT/zeelink-widget`，去掉后启动环境与社区参考运行时一致，排除环境差异。② 把 ZeeLink 的 stdout/stderr 重新落到 `zeelink-widget/zeelink-run.log`（超过 256 KiB 轮转为 `.1`），应用自己的失败原因（`Failed: …`、SDP/RFCOMM 文本）由此可见；0.6.18 起该输出被丢弃，只剩 `diagnostic.log` 的事件码。③ 触发时记录 `[HK] ZeeLink state=… identity=… conf=… btlib=… binder=… nvmbt=…`，可一眼区分身份/配置/蓝牙库/`/dev/binder`/`btlib.ini` 哪一项缺失。包：`dist/runtime-update/harukaze-runtime-0.7.6.hkp`，安装后重启仪表。

0.7.5 变化：修复进入 HaruKaze 页首帧安全区黑屏。0.7.3 在 `showEvent` 中只用单次异步 `update()` 补绘，AE5i 固件合成器仍可能在首个 paint 事件投递前抓取该页帧；主视图自 0.6.17 起为 `WA_OpaquePaintEvent` + 关闭 auto-fill，Qt 不擦背景，首帧即呈黑色，要按一次键触发重绘才恢复。现改为：`showEvent` 内同步 `repaint(rect())` 立即画满，再用 40 ms × 8 的分阶段同步重绘覆盖合成器后续抓取窗口，自动停止、无需按键；绘制仍走原有零拷贝/整块安全区路径，不改变稳态性能。包：`dist/runtime-update/harukaze-runtime-0.7.5.hkp`，安装后重启仪表。

0.7.4 变化：修复 0.7.3 引入的 `ZEELINK_STATE_DIR` 生命周期缺陷。该变量原为 ZeeLink 启动块内的局部 `QByteArray`，块结束时即释放，而 `envp` 仍持有其指针，`fork/execve` 在块之后执行，子进程环境可能读到已释放内存。现改为在函数作用域声明，存活至 `execve` 之后。除该修复外与 0.7.3 行为一致。包：`dist/runtime-update/harukaze-runtime-0.7.4.hkp`，安装后重启仪表。

0.7.3 变化：社区 `ZeeLink` 0.6.26 包只带 `bin/ZeeLink`，其启动器按 `$HK_APP_DIR/bin/zeelink-widget` 解析 receiver，并强制 `realpath()`、普通文件与 `access(X_OK)` 三项检查。运行时启动前按同一判据校验该别名，缺失时依次尝试 symlink、hardlink、复制可执行文件；同时显式传入 `ZEELINK_STATE_DIR=/media/flash/userdata/harukaze/zeelink-widget`，并在日志输出 `[HK] ZeeLink state=... identity=ok|missing`，便于区分「未带 MFi 身份」和「蓝牙未配对」。另修正首次显示时的整屏补绘。包：`dist/runtime-update/harukaze-runtime-0.7.3.hkp`，安装后重启仪表。

0.7.2 变化：修复 AE5i 上旧 `zeelink-widget` 的 CarPlay 视频孔径不显示。0.6.17 起主视图使用不透明零拷贝绘制；运行时只在 ZeeLink 前台期间恢复 `setAutoFillBackground(true)` 并关闭 `WA_OpaquePaintEvent`，退出或启动失败后恢复原设置，避免影响 Dino/Doom 等应用。包：`dist/runtime-update/harukaze-runtime-0.7.2.hkp`，安装后重启仪表。

0.7.1 变化：修复社区 `ZeeLink` 0.6.26+ 启动即退出。该包使用大写 `id=ZeeLink`、`exec=bin/ZeeLink`，但内部 receiver 仍按 `$HK_APP_DIR/bin/zeelink-widget` 解析；运行时启动前在该目录补小写 `zeelink-widget` 符号链接（失败时尝试硬链接），并以别名作为 `argv[0]` 与工作路径。日志出现 `[HK] ZeeLink receiver alias=...` 即生效。包：`dist/runtime-update/harukaze-runtime-0.7.1.hkp`，安装后重启仪表。

0.7.0 变化：普通应用支持 `manifest.json` 的 `User-defined Theme=1` 与包内 `res/card.png` 详情卡（388×456、≤2 MiB、SHA-256 校验）；应用 ID 允许 ASCII 大写字母并区分大小写。`hk-install` 在 `apps.json` 原子提交成功后，只保留本次安装的 `apps/<id>/<version>/`，删除同一应用下其他旧版本目录、残留/隐藏文件及符号链接；清理失败仅记录警告，不回滚已经提交的新版本。包：`dist/runtime-update/harukaze-runtime-0.7.0.hkp`，安装后重启仪表。

0.6.18 变化：`hk-install` 在 `apps.json` 原子提交成功后，只保留本次安装的 `apps/<id>/<version>/`，删除同一应用的其他 SemVer 版本目录；清理失败仅记录警告，不回滚已经提交的新版本。Zeelink 启动不再在 HaruKaze 根目录创建 `zeelink-widget.log`，其自身数据目录下的 `diagnostic.log` 不受影响。包：`dist/runtime-update/harukaze-runtime-0.6.18.hkp`，安装后重启仪表。

0.6.13 变化：HKFB 与脏矩形边车改为只读 `mmap`，应用退出或前台切换时立即解除映射并释放缓存图像，避免每帧反复 `open/read/seek` 与常驻 ~1.86 MB 副本；像素布局和 0.6.12 完全一致，旧应用无需改动。包：`dist/runtime-update/harukaze-runtime-0.6.13.hkp`，安装后重启仪表。

0.6.12 变化：支持可选 `/tmp/hk-<id>.dirty` 脏矩形边车文件。前台全视口 raw-key 应用在 HKFB frame 匹配时，宿主仅读取/绘制变化矩形（每帧 ~50–150 KB 而不是 1.87 MB），并只调用 `update(region)`；首帧、状态切换（flags bit0）、跳帧或缺少边车文件时自动退回全帧路径。

0.6.11 变化：前台原始按键应用创建 `/tmp/hk-<id>.fps60` 时，HKFB 轮询从 33 ms 提升到 16 ms（约 60 Hz）；无该标记的应用保持原频率。需重启仪表后生效。

## 2. 安装器行为（0.6.2+ `hk-install`）

1. 校验 `manifest.json`、tar 路径、文件 size/SHA-256、包大小 ≤ 8 MiB、userdata 可用空间 ≥ 15 MiB。
2. 只允许白名单目标路径；`libharukaze.so` 必须是 ELF32 ARM `ET_DYN`，`hk-install`/`hkd` 必须是带 `/lib/ld-linux-armhf.so.3` 解释器的 ELF32 ARM 可执行文件。
3. 读取 `runtime.version` 做 SemVer 比较；拒绝降级和同版本重装，除非 `--force`。
4. 用同目录短名临时文件 + `rename(2)` 原子替换目标文件；YAFFS2 上不留长名暂存。
5. 写入 `runtime.version` 与 `/tmp/hk-reboot.flag`，`sync()` 后输出 `OK runtime <version> (reboot required)`。
6. 运行中的 Launcher 仍持有旧 `libharukaze.so` 映射；HaruKaze 页会显示“框架已更新至 vX.Y.Z，请重启仪表应用更改”，重启后生效。

## 3. 上车更新流程（JeeTerm）

### 3.1 一次性引导

旧版 `hk-install` 不识别 `kind="runtime"`。若车上仍是 0.6.2 之前的安装器，先用可信的车主维护通道把新 `hk-install` 放到：

```text
/media/flash/userdata/harukaze/bin/hk-install
```

确认权限 `0755`。后续框架更新不再需要这一步。

### 3.2 常规更新

1. JeeTerm 通过专有 HKTP/1（TCP `10088`，Wi-Fi Direct）把 `harukaze-runtime-<version>.hkp` 推到车机 inbox。
2. 进入 HaruKaze → 「应用安装」→ 选中“HaruKaze 运行时”包；短按 Set 安装，长按 Set 可强制重装。
3. 看到“框架已更新至 vX.Y.Z，请重启仪表”后重启仪表。
4. 重启后进 HaruKaze 页核对版本显示与 `launch.log` 中的 `[HK] view vX.Y.Z created ...`。

## 4. 安全边界

- 框架包可替换安装器与插件，权限等同车主信任的维护操作；只从本人构建、本人推送的包安装。
- 不修改系统分区、不生成 OTA、不触碰 bootloader/MCU；失败时旧映射仍在内存中，重启前不会加载新插件。
- 安装器保留 `--uninstall` 对 `harukaze-runtime` 的保护，防止误删运行时。
- 静态编译与 headless 回归不等于实车验证；实车结果需车主自行记录。

## 5. 验证

- 构建：`build.sh` 7/7 产物，目标 `arm-linux-gnueabihf.2.30`（符号版本 ≤ `GLIBC_2.16`），ARM EABI5。产物指纹以本地构建输出为准，不在公开文档固化。
- 包：`harukaze-runtime-0.6.13.hkp` 由当前源码确定性生成（固定 gzip mtime）；`manifest.json` 与 payload 的 size/SHA-256 由脚本逐项计算核验。本次构建 SHA-256 `7e3c967a264da9d9e933d419a66ee8eda513de1c482575e37697e84664f2e48a`，仅作本次记录。
- 热更新语义：`hk-install` 读取 `runtime.version` 做 SemVer 比较，拒绝降级；写入版本与重启标记后提示重启。
- headless（0.6.13 临时替换插件）：`runtime/tools/vm/test-f24-headless.py --rounds 1` PASS（`v0.6.13`、`segv=0 menu_destory=0 ota_popup=0`）；`apps/koharu/tools/test-koharu-headless.py --rounds 1` PASS（`v0.6.13`、`segv=0 menu_destory=0`）；登记盘和其 journal 哈希前后一致。
- 性能（Dino 1.2.1，0.6.13 临时替换插件）：`16ms fps60=1`，连续 PLAY `62.47 fps`，间隔 p50 `16.0 ms` / p95 `23.5 ms`，HKFB 增量复制 `147` 次 / 全帧 `3` 次；`segv=0`、`Menu Destory=0`、内核 panic 0。
- 未覆盖：真车旧安装器带外引导、重启后真实加载新插件、实车 Wi-Fi Direct 10088 推送。
