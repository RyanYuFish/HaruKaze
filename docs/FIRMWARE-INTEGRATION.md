# HaruKaze v1.0 固件植入指导

## 0. 边界

本文只描述如何将 **HaruKaze v1.0（运行时 0.6.2）** 植入已有车机固件的工程流程。它不是现成 OTA，也不授权修改原始镜像、系统分区、MCU、CAN/485 总线或实车。所有写操作仅可在车主明确授权、驻车且供电稳定的条件下，对 firmware 工程副本执行；必须保留原厂回滚包。

## 1. 输入与版本约束

| 项 | 要求 |
|---|---|
| 干净源码 | `v1.0-clean` 分支；`apps/` 下开发中的 HKP、早期 `archive/v0.x/harukaze-v1/` 二进制均不提交 |
| 固件基线 | 与 Launcher 补丁脚本匹配的固定版本；当前 `build-f25.py` 只接受其固定 SHA-256 基线 |
| 工具链 | Zig / `arm-linux-gnueabihf` 目标 `arm-linux-gnueabihf.2.30`；Qt 5.3.2 头；`python3`；QEMU |
| 运行时版本 | 产品 `v1.0`；插件/安装器 `0.6.2`（`kRuntimeVersion`） |

禁止把 v25.8 的偏移直接套到其他版本。基线 SHA 不匹配时停止，不得“试补丁”。

## 2. 构建运行时

```sh
git clone https://github.com/RyanYuFish/HaruKaze.git
cd HaruKaze
git checkout v1.0-clean
bash runtime/tools/build.sh
python3 runtime/tools/make-runtime-hkp.py
```

产物（均在 `dist/`，不入库）：

```text
dist/koharu-e2e/libharukaze.so
dist/koharu-e2e/hk-install
dist/koharu-e2e/hkd
dist/koharu-e2e/hk-netcheck
dist/koharu-e2e/payload.tar.xz
dist/runtime-update/harukaze-runtime-0.6.2.hkp
```

校验要点：ELF32 ARM EABI5；`GLIBC_*` 符号版本不超过 `GLIBC_2.16`；`hk-install` / `hkd` 解释器为 `/lib/ld-linux-armhf.so.3`。

## 3. 植入点

### 3.1 Launcher / spapp

1. 对固件副本中的 `libdashclustoractivity.so` 使用与基线匹配的构建器（如 `runtime/tools/build-f24.py`、`runtime/tools/build-f25.py`）；脚本自带基线 SHA 校验。
2. 放入第 6 Tab 图标：`art/tabbar_harukaze_nor.png`、`art/tabbar_harukaze_sel.png` → `res/AE4i/`。
3. 把 `runtime/tools/bootstrap.sh` 配置为 `appinfo.rc` 的 `LATERC` 启动项；首次启动时由它创建 userdata 目录并展开 payload。
4. 在 `spapp.` 的 `/application/harukaze/` 放入 `payload.tar.xz`（或直放 `libharukaze.so` 与 `bin/*`）。`bootstrap.sh` 展开到：

```text
/media/flash/userdata/harukaze/libharukaze.so
/media/flash/userdata/harukaze/bin/hk-install
/media/flash/userdata/harukaze/bin/hkd
/media/flash/userdata/harukaze/bin/hk-netcheck
/media/flash/userdata/harukaze/{apps,bin,tmp,inbox,run}/
```

5. `hkd` 固定使用 TCP `10088`（HKTP/1）。不要占用原厂 `10086` / `10950`，不要复用 SSH `22`。

### 3.2 安装包约束

- 不要在仓库或 OTA 中夹带正在开发的 `.hkp` 应用； `.hkp` 只通过 JeeTerm/HKTP 推到 inbox。
- 运行时热更新包只含 `manifest.json`、`bin/hk-install`、`lib/libharukaze.so`；`kind=runtime`，`id=harukaze-runtime`。
- 私钥、VIN、MAC、Wi-Fi 密码、个人路径不得写入提交、README 或包内配置。

## 4. OTA 封装前门禁

1. 只对预期分区产生变化；不得触碰 bootloader、MCU 固件、分区表和引导链。
2. 校验分区 MD5、升级脚本 MD5、uImage header/data CRC 与 Launcher 静态审计。
3. QEMU 全链路冷启动：Tab 简介切换、四键短/长按、HKTP/1 推包、KoHaru 启停与卸载；要求 `segv=0`、`menu_destory=0`、`ota_popup=0`。
4. 检查 `/media/flash/userdata` 剩余空间；预留足够空间给解包与安装器原子替换。
5. 本地保留原厂金盘/恢复包与回退步骤；首次上车仅在驻车、供电稳定状态下执行。

## 5. 上车后只读核对

```sh
# 串口/日志期望
[HKBOOT] done
[HKD] listening on 0.0.0.0:10088 protocol=HKTP/1
[HK] view v0.6.2 created ...
```

核对项：第 6 Tab 图标与简介正常；顶栏告警/骑行栏与底部电量/续航/时钟栏仍由原生进程刷新；HaruKaze 页可从 inbox 安装运行时包；安装后按提示重启仪表，再确认 `runtime.version=0.6.2`。

## 6. 回滚

- 优先恢复原厂 OTA/金盘。
- 仅临时禁用 HaruKaze：移除 `appinfo.rc` 中的 `LATERC` 启动项并保留 userdata；不要删除正在映射的 `libharukaze.so` 后再热重启页面。
- 框架热更新失败时，进程内旧映射仍保持可用；重启前不要反复替换同一文件。

## 7. 明确不做

- 不写系统分区、MCU、CAN/485、车控接口。
- 不在公共仓库提交任何 `.hkp`、二进制产物、私钥或设备标识。
- 不把静态检查、QEMU 回归等同于实车验证。
