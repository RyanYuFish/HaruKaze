# HaruLink

HaruLink 是 HaruKaze 公开发布用的 Android 调试客户端。只保留车辆连接和 HaruKaze 相关能力，不提供远程 shell、SSH 终端或取证功能。

| 项 | 值 |
|---|---|
| 包名 | `io.harukaze.link` |
| 版本 | `1.2.1` / versionCode `4` |
| 通道 | Wi‑Fi Direct + TCP `10088` / HKTP/1 |
| 构建产物 | `app/build/outputs/apk/release/app-release.apk`（已签名） |
| 依赖 | Android framework + `java.*`；无第三方库 |

## 能力

- **Wi‑Fi Direct 连接仪表**：扫描/停止扫描、连接中/已连接/断开状态、车辆优先排序、组主地址自动填入。
- **导入公钥/私钥**：主页可导入固件整合时导出的公钥文件与车主私钥文件，也可一键清除本机密钥引用。
- 未导入公钥时，使用旧车机包内置的默认公钥；新整合应导出并使用自己的配对密钥。
- 所有查询、HKP 安装/卸载、文件读写均只走 10088；没有 SSH/终端通道。
- 查询 `hkd` 状态、userdata 空间、inbox 与已安装应用。
- 支持 ASCII 大写应用 ID 与大写开头的 `.hkp` 文件名（例如 `ZeeLink`），与 0.7.0 安装器一致。
- 图形化文件管理器：目录列表、进入/上级/刷新、绝对路径输入、下载选中文件、上传文件到当前目录。

## 密钥与认证（通俗说明）

把 HaruKaze 整合进新固件时，先在可信、离线的环境导出一对专用 Ed25519 密钥：

- **公钥**：相当于“门锁”，放到车机端 `hkd` 能读取的授权位置。可以是 OpenSSH 单行公钥，或车端要求的十六进制文本。
- **私钥**：相当于“钥匙”，由车主离线保管，在 HaruLink 里点「导入私钥」选择。必须是无口令 OpenSSH Ed25519 格式。
- **成对使用**：公钥和私钥必须匹配，否则 HaruLink 认证失败，查询/安装/卸载/文件管理都无法使用。
- 这把私钥若已加入车机内置 SSH 授权，也可用于 SSH 登录/维护；HaruLink 自身不提供 SSH 终端。

使用提示：

1. 点击「导入公钥」选择整合时导出的公钥文件。
2. 点击「导入私钥」选择对应的私钥文件。
3. 状态区只显示“已导入/内置默认/未导入”，不显示密钥内容。
4. 需要重新配置时点「清除密钥」，再重新导入。
5. 标准 RFC 8032 签名不能通过当前 `hkd`；HaruLink 使用内置兼容签名实现，不要改动。

App 只保存用户选择的文件 URI；密钥内容不复制到工程、日志、APK 或上传流量。仓库与文档不含任何真实密钥内容、口令、个人标识或敏感配置。

## 文件管理器

默认打开 `/media/flash/userdata/harukaze/`。界面显示绝对路径；发送前客户端把该根前缀映射为车端白名单相对路径，其他绝对路径、越权目录与符号链接在客户端即拒绝。

车端 `hkd` 做最终裁决：

| 操作 | 允许路径 |
|---|---|
| 读取 | `launch.log`、`launch.log.1`、`apps.json`、`runtime.version` |
| 读取 | `logs/…`、`run/…`、`tmp/…`、`inbox/…`、`res/…`、`data/…` 下普通文件 |
| 列目录 | HaruKaze root、`logs/`、`run/`、`tmp/`、`inbox/`、`res/`、`data/` 及其子目录 |
| 写入 | `logs/…`、`tmp/…`、`inbox/…`、`data/…` 下普通文件 |

单文件上限 8 MiB；写入按 START → DATA(64 KiB) → END 完成 SHA‑256 校验。列目录走 `FILE_LIST 0x10000033`，只读、不解析符号链接、最多 128 项。

> 真机需刷入含文件通道的 `hkd`（本分支 `runtime/src/hkd.c`）。旧车端只有 HKP/状态/日志命令，文件 GET/PUT/LIST 会返回 unknown cmd。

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

- 源码可公开；不得提交任何 `.hkp`、`.spvd`、`.so`、真实密钥、固件镜像或个人车机数据。
- HKP 应用开发继续留在私有 `apps/`，不进入 `v1.0-clean`。
- 本客户端不修改固件；安装 APK 失败可退回原客户端，无需回滚仪表固件。
