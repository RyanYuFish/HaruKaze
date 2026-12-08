# 120 · HaruKaze 专有端口 `HKTP/1`（10088）推包协议、`Sledding` 总览页与 JeeTerm v2.19 互联验证

> 2026-12-08 · 车主纠偏「`hap` 为笔误，统一为 `hkp`」并下达四项同步要求：① 在 `jeeterm` 中添加与 HaruKaze 互联与推送 `.hkp` 安装能力；② 使用专有端口避开 SSH 默认 `22` 端口以防安全隐患，采用最适合车机平台的传输协议（或借鉴 `10086` OTA 传输协议）；③「应用安装」Tab 未选中 `inbox` 内条目时右侧为白框黑底背景、Material Icons `"Sledding"` logo、`userdata` 磁盘占用显示与连接 Wi-Fi Direct 提示；④ 所有改动严守 AE5i 真实仪表软硬件边界。
> 证据边界：桌面端 `HaruKazeClient.java` ↔ `hkd:10088` 真实 TCP 分帧联调通过 + ARMv7 QEMU 两轮冷启动无头全链路验证通过；未产可刷写 OTA 包、未刷车。

## 1. 为什么采用 `10088` + `HKTP/1` 车机 10 字节二进制分帧协议

对 AE5i 既有两条无线传包链路（`docs/55` `10086` `cfmoto_P2p_server` 与 `docs/108` `10950` `apis::socket_l`）逐项对比后，为 HaruKaze 设计了专有端口 **`10088`**（`0x2768`）上的 **`HKTP/1`** 协议：

| 维度 | 原厂 `10086` (`cfmoto_P2p_server`) | 原厂 `10950` (`OTAModule` / `socket_l`) | HaruKaze `10088` (`hkd` / `HKTP/1`) |
|---|---|---|---|
| 进程与依赖 | 26 KB 独立 C 进程，仅依赖 `libc` | 嵌于 `libotamodule.so` + `libapis.so` | **20,248 B** 独立 C11 进程，**仅依赖 `libc.so.6`**（无 `Qt5Network`/OpenSSL/SSH） |
| 端口与职责隔离 | `10086`（`Key OTA` 裸 `GEMINI_PACK.BIN` 刷写） | `10950`（整机 ZIP OTA 刷写） | **`10088`**（专供 `.hkp` 用户态应用包；显式禁止 `22/5555/10086/10950`） |
| 报文边界 | 无帧头裸 `recv(1MB)` + `strlen`（实车曾粘包致文件名乱码，需 2s+3s 硬延时） | **10 字节定长头** `[0x01][chan][cmd u32 BE][len u32 BE]` + 64 KiB `DATA` 块 | **10 字节定长头** `[0x48 'H'][chan][cmd u32 BE][len u32 BE]` + 64 KiB `DATA` 块，**零粘包、零硬延时**；魔数 `0x48` 与 OTA `0x01` 互锁防误刷 |
| 回执与校验 | Fire-and-forget 零回包 | 每步 `cmd \| 0x80000000` JSON `{"code":"1"}` 门控 ACK | 每步 `cmd \| 0x80000000` JSON `{"code":"1"}` 门控 ACK + **流式整包 SHA-256 校验** + `hk-install` 内部逐文件 SHA-256 & ELF32 ARMhf 校验 |
| 安全边界 | 触发 `ioctl(0x4544)` U-Boot 刷机 | 触发 `ioctl(0x4544)` U-Boot 刷机 | **不依赖 SSH `22`、不暴露 root shell、不调用 `/bin/sh`**；仅允许 P2P/私网/回环源 IP，仅写 `userdata/harukaze/inbox/*.hkp` 并以 `fork+execve` 调 `hk-install` |

### `HKTP/1` 命令序列
- `0x10000011` (`CMD_STATUS`, `CHAN_CTRL=0x01`) → `0x90000011` (`CHAN_RSP=0x02`)：返回 HaruKaze 版本、端口 `10088`、`statvfs("/media/flash/userdata")`（`total_bytes`/`used_bytes`/`avail_bytes`）、`inbox` `.hkp` 列表与 `apps.json` 注册表。
- `0x10000007` (`CMD_RESET`) → 清空当前连接未完成上传会话，回 `{"code":"1"}`。
- `0x10000001` (`CMD_START`) → 校验 `fileName`（`^[a-z0-9][a-zA-Z0-9._-]*\.hkp$`）、`fileSize`（`1..8 MiB`）、64 位 `sha256` 及 `userdata` 剩余空间（须 `>= fileSize + 8 MiB`），创建 `tmp/up.part`（7 字符短名，满足 AE5i YAFFS2 `<16` 字符重命名上限）。
- `0x10000002` (`CMD_PREPARE`) → 初始化流式 SHA-256 上下文，回 `{"code":"1"}`。
- `0x10000005` (`CMD_DATA`, `CHAN_DATA=0x00`) → `64 KiB` 分帧直写 `up.part` 并更新 SHA-256（车端静态 `64 KiB` 缓冲，峰值 RSS `< 400 KB`）。
- `0x10000003` (`CMD_END`) → 核验字节数与 SHA-256，`fsync` + 原子 `rename` 至 `inbox/<fileName>`，随后 `fork+execve` 执行 `hk-install --force inbox/<fileName>` 并回传结构化结果。
- `0x10000008` (`CMD_UNINSTALL`) → 校验 `appId` 后 `fork+execve` 执行 `hk-install --uninstall <appId>`。

## 2. 仪表端 `harukaze_view.cpp` v0.6（「应用安装」白框黑底总览卡片）

- **未选中收件箱条目态（`isInbox && (zone_ == ZoneCategory || inbox_.isEmpty())`）**：
  - 分类栏停在「应用安装」且未按 `Set` 进入中间列表时，中间列表取消首行预选高亮，右侧详情区（`x = 624..1012, y = 94..550`）绘制**纯黑底 `#000000` + 2 px 纯白圆角边框 `#FFFFFF`**。
  - **Logo**：从官方 `MaterialIcons-Regular.otf` 码位 `U+E5BF`（`sledding_baseline`）超采样生成 `128×128` 白色透明 PNG 嵌入 `HaruKaze/runtime/include/sledding_icon.h`（仅 4,083 B）。
  - **磁盘占用**：通过 POSIX `statvfs("/media/flash/userdata")` 实时计算并绘制进度条与 `已用 X.X / Y.Y MB`、`可用 Z.Z MB（占用 P%）`（≥85% 自动转红预警）。
  - **Wi-Fi Direct 提示**：通过 `ioctl(SIOCGIFFLAGS/SIOCGIFADDR)` 纯本地探测 `p2p-wlan0-0`/`p2p0`/`wlan0` 活动 IPv4（未建组时默认提示车机组主 `192.168.0.1`），展示连接车辆 Wi-Fi Direct 并通过 JeeTerm 专有通道 `192.168.0.1:10088（避开 SSH 22）` 推送 `.hkp` 的指引。
  - **远程推包实时热刷新**：`timerEvent` 每秒对比 `apps.json` 与 `inbox/*.hkp` 元数据签名，JeeTerm 推包/卸载落盘后界面自动刷新。

## 3. JeeTerm `v2.19 (vc23)` 集成与双端验证

- **Android 端**（`jeeterm/`，`com.github.speedhunter.jeeterm` v2.19 / vc23）：
  - 新增 `HaruKazeClient.java`：零外部库依赖实现 `HKTP/1` 客户端与本地 `.hkp` 流式预检（发包前校验 `manifest.json` schema=1 与 32-bit ARM EABI5 ELF 头、自动规整 SAF 文件名、拦截旧 `.hap` 后缀）。
  - 主页新增「HaruKaze互联」「推送安装HKP」「远程卸载HKP」三键，复用常亮与实时字节进度条，无需导入 SSH 私钥即可在 Wi-Fi Direct 下直连 `10088` 推包。
  - 构建产物：`jeeterm/jeeterm-v2.19.apk`（10,438,062 B，SHA-256 `e9b9fb9b48ad69458f8f77afc6bdc2c77d01d475da78d9a1d187e86f92df463b`）。
- **验证结果**：
  1. **JeeTerm Java 字节码 ↔ `hkd:10088` 真实 TCP 联调**：端口 `22/5555/10086/10950` 拦截通过；`queryStatus` → `pushHkp(hk-sysinfo-1.0.0.hkp)` → `queryStatus(apps=1)` → `uninstallApp(hk-sysinfo)` 全流程通过。
  2. **ARMv7 QEMU 两轮冷启动无头回归**（`test-f24-headless.py`）：`hkd` 监听 `0.0.0.0:10088`、`0x01` OTA 串扰帧自动断连保护、客体内 `HKTP/1` TCP 推送安装卸载自检 `[HKNET]`、`Sledding` `128×128` 图标解码与 `userdata` `statvfs` 采集、多级按键导航与 `.hkp` UI 安装/运行/长按卸载两轮全部通过（`segv=0, menu_destory=0, ota_popup=0`）。
