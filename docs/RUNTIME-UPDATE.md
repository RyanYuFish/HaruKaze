# HaruKaze 框架运行时热更新（0.6.2+，当前 0.6.7 / AE7）

> 适用范围：AE5i `SW.1.01.15` 用户态 HaruKaze 运行时，版本由 `runtime/src/harukaze_view.cpp` 的 `kRuntimeVersion` 定义。  
> 不是 OTA，不写系统分区、MCU、CAN/485 或原厂 `apps.json` 之外的车控路径。

## 1. 产物与生成

```sh
bash HaruKaze/runtime/tools/build.sh
python3 HaruKaze/runtime/tools/make-runtime-hkp.py
```

生成物：

| 文件 | 用途 |
|---|---|
| `HaruKaze/dist/koharu-e2e/libharukaze.so` | Qt 插件，含 `kRuntimeVersion`、`runtime.version` 与待重启提示逻辑 |
| `HaruKaze/dist/koharu-e2e/hk-install` | 安装器，新增 `kind="runtime"` 分支、空间检查与原子替换 |
| `HaruKaze/dist/runtime-update/harukaze-runtime-<version>.hkp` | 通过 HaruLink/JeeTerm 推送的框架热更新包；单独目录，避免改变唯一仿真盘 inbox |

脚本从 `harukaze_view.cpp` 读取版本号，避免包与插件版本漂移。包内只有：

```text
manifest.json
bin/hk-install
lib/libharukaze.so
```

`manifest.json` 使用 `schema=1`、`id="harukaze-runtime"`、`kind="runtime"`、`category="system"`，不含 `exec`；`files[]` 的 size/SHA-256 由构建脚本自动计算。`hkd` 与本包无关，保持原版本。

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

- 构建：`build.sh` 7/7 产物，目标 `arm-linux-gnueabihf.2.30`（符号版本 ≤ `GLIBC_2.16`），ARM EABI5。`libharukaze.so` SHA-256 `67db2a9133485fd30aea513c1b36a68fa99bb27dc913bb4c747b5cc75b22e238`，`hk-install` SHA-256 `63340ec7acc004f747f693031b3af0b568a705b2a5d4ea517407ec09a5d3216f`。
- 包：`harukaze-runtime-0.6.2.hkp` SHA-256 `9fad1eb5b5b84e37af8b373c2b2ab45d9e0014175c2e1b3b71341d734a58a33b`（脚本使用固定 gzip mtime，可重复生成）；`manifest.json` 与两个 payload 的 size/SHA-256 逐项核对通过。
- QEMU 直调安装：在临时 `HARUKAZE_ROOT` 下用新 `hk-install` 安装该 runtime 包，返回 `OK runtime 0.6.2`、`runtime.version=0.6.2`、`/tmp/hk-reboot.flag=0.6.2`，插件与安装器均落盘。
- headless：`test-f24-headless.py 2` PASS（`segv=0 menu_destory=0 ota_popup=0`）；`test-koharu-headless.py <唯一SPVD> 2` PASS（`segv=0 menu_destory=0`）。最终盘单轮复核 F24 PASS；KoHaru 首次因控制台 marker 超时失败，重试 PASS，非补丁相关。
- 未覆盖：真车旧安装器 → 新安装器的带外引导、重启后真实加载新插件、实车 Wi-Fi Direct 10088 推送。
