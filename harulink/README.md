# HaruLink · `io.harukaze.link`

HaruLink 是 HaruKaze 公开发布用的 Android 调试客户端。只保留车辆连接和 HaruKaze 相关能力；不保留远程 shell、密钥直连终端、ADB/取证压缩等私有能力。

| 项 | 值 |
|---|---|
| 包名 | `io.harukaze.link` |
| 版本 | `1.1.0` / versionCode `2` |
| 通道 | Wi‑Fi Direct + TCP `10088` / HKTP/1 |
| 构建产物 | `app/build/outputs/apk/release/app-release.apk`（已签名） |
| 依赖 | Android framework + `java.*`；无第三方库 |

## 能力

- 复用 JeeTerm 的 Wi‑Fi Direct 状态机：扫描/停止扫描、连接中/已连接/断开状态、车辆优先排序、组主地址自动填入。
- **连接前置条件**：必须持有车主授权的无口令 OpenSSH Ed25519 私钥。来源为车主/固件植入者保管的车机授权密钥对私钥，与 `hkd` 内置验签公钥、车机 `authorized_keys`（JeeTerm 手工导入所用密钥）成对。HaruLink 不生成、不内嵌、不分发该私钥。
- 用户通过系统文件选择器导入私钥完成 hkd 的 HKTP/1 AUTH；App 只保存文件 URI，不复制内容入工程、日志或上传。
- 车机公钥由 `hkd` 内置，UI 不再要求输入或粘贴公钥；所有读写、安装、卸载均只走 10088。
- 查询 `hkd` 状态、userdata 空间、inbox 与已安装应用。
- 推送 `.hkp` 并安装；按 appId 卸载。
- 图形化文件管理器：目录列表、进入/上级/刷新、绝对路径输入、下载选中文件、上传文件到当前目录。

## 文件管理器

默认打开 `/media/flash/userdata/harukaze/`。界面显示绝对路径；发送前客户端把该根前缀映射成车端白名单相对路径，其他绝对路径、越权目录与符号链接在客户端即拒绝。

车端 `hkd` 做最终裁决：

| 操作 | 允许路径 |
|---|---|
| 读取 | `launch.log`、`launch.log.1`、`apps.json`、`runtime.version` |
| 读取 | `logs/…`、`run/…`、`tmp/…`、`inbox/…`、`res/…`、`data/…` 下普通文件 |
| 列目录 | HaruKaze root、`logs/`、`run/`、`tmp/`、`inbox/`、`res/`、`data/` 及其子目录 |
| 写入 | `logs/…`、`tmp/…`、`inbox/…`、`data/…` 下普通文件 |

单文件上限 8 MiB；写入按 START → DATA(64 KiB) → END 完成 SHA‑256 校验。列目录走 `FILE_LIST 0x10000033`，只读、不解析符号链接、最多 128 项。

> 真机需刷入含文件通道的 `hkd`（本分支 `runtime/src/hkd.c`）。旧车端只有 HKP/状态/日志命令，文件 GET/PUT/LIST 会返回 unknown cmd。

## 明确不具备

- 无 SSH / JSch / BouncyCastle 依赖，无远程终端，无私钥直传车机。
- 无 `/system`、`/media/flash/nvm`、MCU、CAN/485、OTA 分区写入。
- 无 7z/dump/ADB 取证功能。
- 不生成、不内嵌、不分发车主私钥；私钥由车主/固件植入者保管，用户在手机上经系统文件选择器授权读取，App 仅保存 URI。

## 认证

1. 从车主/固件植入者处取得授权私钥文件：无口令 OpenSSH Ed25519 格式，且必须与车端 `hkd` 内置验签公钥、车机 `authorized_keys` 成对。来源不是 HaruLink 生成，也不从 APK/仓库中提取。
2. 点击「导入私钥」，在系统文件选择器中选定该文件；App 只持久化文件 URI，不复制私钥内容、不写日志、不上传。
3. HaruLink 用 `hkd` 内置公钥校验私钥匹配，再调用 hkd-compatible 签名。
4. 标准 RFC 8032 签名不能通过当前 hkd；不要修改签名实现。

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

## 验证记录

- `hkd.c` native 编译通过；10088 端到端 `PUT_OK GET_OK LIST_OK CONTENT_OK PATH_GUARD_OK`。
- `hk-netcheck` 全链 PASS（含 `file_channel=OK file_list=OK`）。
- HaruLink debug/release APK 构建通过；APK 无 SSH/JSch/BouncyCastle/compress/tukaani/Material 依赖。
- `app-release.apk` 通过 v2/v3 签名校验；`adb install -r` 在已连接 adb 设备安装成功。
- 未做真车验证；实车使用由车主自行确认。

## 发布边界

- 源码可公开；不得提交任何 `.hkp`、`.spvd`、`.so`、私钥、固件镜像或个人车机数据。
- HKP 应用开发继续留在私有 `apps/`，不进入 `v1.0-clean`。
- 本客户端不修改固件；安装 APK 失败可退回原客户端，无需回滚仪表固件。
