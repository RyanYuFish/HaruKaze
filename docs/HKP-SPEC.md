# HaruKaze .hkp 应用包规范

> **v1.0 · 2026-12-08**。应用包唯一后缀为 `.hkp`（`.hap` 是历史笔误，不接受）。应用只从收件箱经 `hk-install` 校验、安装，再由用户显式启动。 [v1.0 总览](../README.md) · [架构](ARCHITECTURE.md)

## 1. 设备目录

```text
/media/flash/userdata/harukaze/
├── libharukaze.so
├── bin/hk-install
├── bin/hkd
├── inbox/<id>-<version>.hkp
├── tmp/
├── apps.json
├── themes.json              # 0.10.0+ 系统级全局主题注册表
├── theme.cfg                # 0.10.0+ 当前激活主题 ID（stock = 原厂）
├── backup/                  # 0.10.0+ 首次原厂 anm_logo.orig 与壁纸备份
├── runtime.version          # 0.6.2+ 框架热更新目标版本
├── themes/<id>/             # 0.10.0+ 全局主题目录（home/、wallpaper/、anim/）
└── apps/<id>/<version>/
    ├── manifest.json
    ├── bin/<entry>
    └── res/ (optional)
```

插件、安装器和 `hkd` 由车主信任的固件维护流程部署。普通 `.hkp` 只能发布到 `apps/<id>/<version>/`，不得覆盖插件、安装器、hkd、`apps.json` 或系统文件。唯一例外是 0.6.2+ 受信任的框架热更新包（`kind="runtime"`），详见 [运行时热更新](RUNTIME-UPDATE.md)。

## 2. 归档与清单

归档是 gzip 压缩的 POSIX tar，根目录含 `manifest.json`、`bin/`，`res/` 可选。文件名为 `<id>-<version>.hkp`，压缩包上限 8 MiB，解包数据上限 32 MiB。清单采用 UTF-8 JSON：

| 字段 | 约束 |
|---|---|
| `schema` | 整数 `1` |
| `id` | `[A-Za-z0-9][A-Za-z0-9-]{1,31}`（`kind="theme"` 允许反向域名点号 `[A-Za-z0-9][A-Za-z0-9._-]{1,47}`），与包文件名/目录一致 |
| `name` | 1–24 个 Unicode 字符 |
| `version` | 三段无前导零 SemVer，与文件名一致 |
| `category` | `connect` / `device` / `tools` / `system` / `themes` |
| `kind` | `process`（普通应用）、`runtime`（仅 `id="harukaze-runtime"` 的框架热更新）或 `theme`（0.10.0+ 系统级全局主题） |
| `description` | 可选，最多 120 个 Unicode 字符 |
| `exec` | `process` 必填：`bin/` 下的包内相对路径，并出现在 `files`；`runtime` / `theme` 必须省略 |
| `files` | 非空数组；每项 `{path,size,sha256}`，SHA-256 为 64 位小写十六进制 |
| `icon` | 可选；包内相对路径，推荐 `res/icon.png` |
| `video_aperture` | 可选布尔；`true` 时宿主注入 `HK_VIDEO_APERTURE=1` 并接受 HKFB 开洞帧（硬解视频平面透出 1024×456 安全区）；缺省 `false`。ZeeLink 为历史兼容不声明也开洞 |

自运行时 0.7.0 起，应用 ID 支持 ASCII 大写字母，并区分大小写；HaruLink、JeeTerm 与 `hkd` 的 ID/包名校验同步允许大写。清单中的入口使用 `bin/` 下的相对路径，目录分隔符为 `/`。

只接受普通文件和必要目录；拒绝绝对路径、`.`/`..`、反斜线、重复/控制字符路径、符号链接、硬链接、设备节点、稀疏文件及特殊权限位。实际解包量、条目数、单文件尺寸均受限；安装器自行设置普通权限与唯一入口执行位。

## 3. 可执行与生命周期

- 入口必须为 little-endian ELF32 ARM EABI5 hard-float 动态可执行文件，目标解释器 `/lib/ld-linux-armhf.so.3`，适配 Cortex-A7 / glibc 2.30。
- v1.0 只正式支持后台进程型 HKP：用户在 HaruKaze 页显式启动一次一个应用。Launcher 侧使用参数数组、独立工作目录和独立进程组；`U/D/Set` 不得变成任意 shell 命令入口。
- 应用退出后显示退出码；停止/卸载只允许定向到该应用进程组。应用崩溃不得影响 Launcher。
- **独立 GUI HKP 不属于 v1.0 已完成能力**。下阶段使用设备现有 Qt 5.3.2 Widgets / DirectFB，不新增常驻服务或网络栈；先通过 ABI、进程组、窗口焦点/返回、进程退出回收和内存预算，再允许实现 GUI。参见 [GUI HKP 骨架](../apps/gui-sysinfo/README.md)。

## 4. HKTP/1 专有推包

- 客户端与车机 `hkd` 通过 Wi-Fi Direct 组主地址（通常 `192.168.0.1`）连接 TCP **10088**。该通道独立于 SSH `22`、ADB `5555`、OTA `10086`/`10950`。
- 身份认证用整合固件时导出的一对密钥：公钥放车端作为验签“门锁”，私钥由车主保管并在客户端导入。同一私钥若已授权给车机内置 SSH，也可用于 SSH；10088 客户端不执行 shell，也不上传私钥。新整合不得依赖内置默认公钥。
- 每帧固定 10 字节大端头：`0x48 ('H') | channel:u8 | cmd:u32be | length:u32be | payload`；响应 channel 为 `0x02`，控制 channel `0x01`，数据 channel `0x00`。数据 payload 最大 64 KiB。
- 命令顺序：`RESET 0x10000007` → `STATUS 0x10000011`（可选）→ `START 0x10000001`（文件名、文件长度、SHA-256、安装标志）→ `PREPARE 0x10000002` → `DATA 0x10000005 × N` → `END 0x10000003`；远程卸载使用 `UNINSTALL 0x10000008`。
- 每一步均通过对应 `cmd | 0x80000000` 响应和 JSON `code == "1"` 门控。车端重新计算 SHA-256 后才原子 rename 到 inbox 并调用固定 `hk-install`，不支持续传；连接中断则丢弃 `.part` 暂存文件。
- `hkd` 不接受命令字符串，不执行 shell；只允许私网/P2P 源地址。测试之外禁止改变监听端口或放宽来源网段。

### 4.1 10088 文件通道（HaruLink）

- `FILE_GET 0x10000030`：控制帧 JSON `{path,offset,max}`；先回 `cmd|RSP_MASK` JSON `{code,size,offset,len}`，再回一个 `CHAN_DATA` 原始文件块。客户端按 offset 循环直到 EOF，`max` 上限 64 KiB。
- `FILE_PUT_START 0x10000031`：控制帧 JSON `{path,size,sha256}`；`DATA 0x10000005` 传 64 KiB 块；`FILE_PUT_END 0x10000032` 校验 SHA-256 后原子 rename 到目标。
- `FILE_LIST 0x10000033`：控制帧 JSON `{path}`（空字符串表示 HaruKaze root）；返回 `{code,path,entries}`，每项 `{n,d,s}` 为名称、是否目录、字节数。只读，不解析符号链接，按目录优先/名称排序，单次最多 128 项。
- 路径相对 HaruKaze root。读取允许顶层 `launch.log`、`launch.log.1`、`apps.json`、`runtime.version` 及 `logs/run/tmp/inbox/res/data` 子目录；写入仅允许 `logs/tmp/inbox/data`。绝对路径、`..`、反斜杠、冒号、控制字符、符号链接与非白名单根目录全部拒绝。
- 手机端文件管理器可显示绝对路径（默认 `/media/flash/userdata/harukaze/`），发送前必须映射为该 root 下的安全相对路径；其他绝对路径在客户端即拒绝，不额外开端口或 shell。
- 单文件上限 8 MiB，写入需保留至少 8 MiB userdata 余量。文件通道不调用安装器、不改 `apps.json`，与 HKP 安装会话互斥。

## 5. 安装、升级、卸载

1. JeeTerm 先检查扩展名 `.hkp`、包大小、tar/manifest、每个 `files[].size/sha256`、目标 ELF 头；再通过 `HKTP/1` 发送文件。
2. `hkd` 限制 8 MiB 压缩包和 userdata 剩余空间（至少额外保留 8 MiB），流式收包与 SHA-256 校验成功后才 rename 到 inbox。
3. `hk-install` 在短文件名 YAFFS2 暂存目录完成解析/校验，发布完整版本目录，再通过 `apps.json` 的原子 rename 提交；提交成功后只保留本次版本目录，删除同一 `id` 下的其他旧版本目录、残留/隐藏文件及符号链接。旧版本清理失败只输出警告，不回滚已提交的新版本。
4. 默认拒绝降级；`--force` 仅由受信服务端管理操作调用。GUI 中长按 Set 可发起同版本重装、停止进程、卸载或清理 inbox 文件。
5. 卸载先从清单移除，再回收版本目录；已启动进程先停止并确认退出。失败时不得删除正在使用的版本。
6. 框架热更新包使用 `kind="runtime"` / `id="harukaze-runtime"`，兼容存量白名单（`lib/libharukaze.so`、`bin/hk-install`、`bin/hkd`、`res/icon.png`），0.10.0+ 同时前向放行 `bin/hk-theme`、`bin/hk-anim-apply`；必须包含 `lib/libharukaze.so`。升级时若 `libharukaze.so` SHA-256 未变则走**级别 1 热重载**（跳过重写 `.so`，`hkd` 优雅重启子进程后原地 `execv`，`<0.5 s` 不重启 Launcher）；若 `.so` 变化则原子替换磁盘 `.so` 并支持在 P 挡且车速为 0 时经**级别 2 软重启**（`hkd` 仅结束 `Launcher` 由系统 `init` 自动拉起）免熄火生效；完整步骤见 [运行时热更新](RUNTIME-UPDATE.md)。
7. 系统级全局主题包使用 `kind="theme"`，内含 `theme.json`（支持 `schema: 2`、`fps60`）及可选 `home/layout.json`（或 `home/bin/<exec>`）、自定义分区图标 `home/icons/*.png`、字体 `home/*.ttf`、`wallpaper/home_bg.png`、`anim/boot.mkv`（`1024×600 @60fps`、`High@3.2`、无音频、`<=56,272 B`）、`anim/shutdown.h264`（`1024×600` Annex-B `IPPP` 零 B 帧）。安装时须通过安全门禁（声明式主页布局必须包含可见、不越界、未遮挡且 `>=48 px` 的 `speed.kmh` 与 `drive.gear`；启用 `keep_on_tabs` 时 `speed.kmh` 必须覆盖全部 6 个主页分区）。`tab_rail` 与 `visible_tabs` 允许主题完全自绘 6 分区图标与各分区版面（原厂仍保留按键循环、二级页进入与强干扰场景接管）。卸载可通过 `hk-install --uninstall-theme <id>` 或 `hk-shell`「主题」分类执行（若为当前激活主题则自动先退回 `stock`）。`STATUS 0x10000011` 响应在保持原有字段兼容的基础上追加 `active_theme` 与 `themes` 列表。完整设计规范与字段表见 [系统级全局主题设计与开发指南](THEME-DEV-GUIDE.md)。

## 6. 许可与安全

只安装车主信任来源的包；SHA-256 仅验证完整性，不证明发布者身份。传输安全由 HKTP/1 的 Wi-Fi Direct 私网边界与车端/手机端整包校验提供；**不能将 10088 暴露至公共网络**。HKP 权限等同目标进程用户权限，代码按 root 威胁模型审查。禁止系统分区写入、MCU/车辆控制、私钥/API key 打包及规避原厂安全/驻车门控。
