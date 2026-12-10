# HaruLink · `io.harukaze.link`

HaruLink 是 HaruKaze 公开发布用的 Android 调试客户端。它不是完整 JeeTerm 分支：只保留车辆连接和 HaruKaze 相关能力，剔除所有远程 shell、密钥直连终端、ADB/取证压缩等私有功能。

| 项 | 值 |
|---|---|
| 包名 | `io.harukaze.link` |
| 版本 | `1.0.0` / versionCode `1` |
| 通道 | Wi‑Fi Direct + TCP `10088` / HKTP/1 |
| 构建产物 | `app/build/outputs/apk/release/app-release-unsigned.apk` |
| 依赖 | Android framework + `java.*`；无第三方库 |

## 能力

- 扫描/连接仪表 Wi‑Fi Direct，自动把组主地址填入连接地址。
- 导入无口令 OpenSSH Ed25519 私钥，完成 hkd 的 HKTP/1 AUTH。
- 查询 `hkd` 状态、userdata 空间、inbox 与已安装应用。
- 推送 `.hkp` 并安装；按 appId 卸载。
- 通过 10088 读取/写入 HaruKaze 用户目录下的文件，例如 `launch.log`、`logs/…`、`tmp/…`。

## 明确不具备

- 无 SSH / JSch / BouncyCastle 依赖，无远程终端，无私钥直传车机。
- 无 `/system`、`/media/flash/nvm`、MCU、CAN/485、OTA 分区写入。
- 无 7z/dump/ADB 取证功能。
- 不内嵌任何车主私钥；私钥只由用户在手机上通过文件选择器授权读取。

## 文件白名单

车端 `hkd` 做最终裁决，客户端只做同规则预检。

| 操作 | 允许路径 |
|---|---|
| 读取 | `launch.log`、`launch.log.1`、`apps.json`、`runtime.version` |
| 读取 | `logs/…`、`run/…`、`tmp/…`、`inbox/…`、`res/…`、`data/…` 下普通文件 |
| 写入 | `logs/…`、`tmp/…`、`inbox/…`、`data/…` 下普通文件 |

绝对路径、`..`、反斜杠、冒号、控制字符、符号链接、隐藏目录和非白名单根目录全部拒绝。单文件上限 8 MiB，写入需按 START → DATA(64 KiB) → END 完成 SHA‑256 校验。

> 真机需刷入含文件通道的 `hkd`（本分支 `runtime/src/hkd.c`）。旧 v26 车端只有 HKP/状态/日志命令，文件 GET/PUT 会返回 unknown cmd。

## 认证

1. 在手机上选择车机授权的无口令 OpenSSH Ed25519 私钥。
2. 车机公钥默认使用 hkd 内嵌 key；如车端用 `--pubkey-file` 改过，在“车机公钥”框填 base64、`ssh-ed25519 …` 公钥行或 64 位 hex。
3. HaruLink 先验私钥公钥体与车机公钥一致，再调用 hkd-compatible 签名；标准 RFC 8032 签名不能通过当前 v26 hkd。

## 构建

 macOS / Android SDK 环境：

```sh
# JAVA_HOME 指向本机 Java 17 安装目录
JAVA_HOME=<JDK17_HOME> \
  ./harulink/gradlew -p ./harulink assembleRelease --offline --no-daemon
```

`assembleRelease` 必须产出已签名 APK。若未配置本机签名属性，Gradle 会退回 Android debug 签名以适配本地安装；正式分发请在 `harulink/local.properties`（已忽略，不入库）配置：

```properties
harulink.storeFile=/absolute/path/to/release.jks
harulink.storePassword=<store-password>
harulink.keyAlias=<alias>
harulink.keyPassword=<key-password>
```

APK 使用 v2/v3 签名，兼容 Android 7.0+（含 Android 9）；`minSdk=24`，`targetSdk=34`。

已验证：

```text
package: name='io.harukaze.link' versionCode='1' versionName='1.0.0'
sdkVersion:'24' targetSdkVersion:'34'
application-label:'HaruLink'
```

## 验证记录

- `hkd.c` native 编译通过；10088 文件通道端到端：`PUT_OK GET_OK CONTENT_OK PATH_GUARD_OK`。
- `hk-netcheck` 扩展后 native 全链通过：端口状态、OTA 串扰防护、AUTH、HKP 推包安装/卸载、日志、LAUNCH、文件 GET/PUT。
- HaruLink debug/release APK 构建通过；APK 无 SSH/JSch/BouncyCastle/compress/tukaani/Material 依赖。
- `app-release.apk` 通过 v2/v3 签名校验；`adb install -r` 在已连接 adb 设备安装成功，`versionName=1.0.0`，启动后无 crash 日志。
- 未做真车验证；实车使用由车主自行确认。

## 发布边界

- 源码可公开；不得提交任何 `.hkp`、`.spvd`、`.so`、私钥、固件镜像或个人车机数据。
- HKP 应用开发继续留在私有 `apps/`，不进入 `v1.0-clean`。
- 本客户端不修改固件；安装 APK 失败可退回原客户端，无需回滚仪表固件。
