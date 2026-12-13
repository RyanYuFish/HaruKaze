# HaruKaze

HaruKaze 是面向嵌入式仪表环境的**用户态应用运行时与 `.hkp` 包管理框架**。它只做隔离界面实验、包管理与按键交互；不提供车控、诊断写入或系统分区修改能力。

> 边界
>
> - 仅用户态：不写系统分区、MCU、CAN/485 或车控接口。
> - 不生成 OTA；固件植入只可在车主明确授权的工程副本上进行，并保留原厂回滚手段。
> - 静态检查与仿真通过不等于实车验证。实车风险由使用者自行承担。
> - 公开仓库不含私钥、个人设备信息、固件镜像、开发中的 HKP 或二进制产物。

当前源码运行时版本：`v0.7.6`（AE7 摇杆左右原始按键、全视口快速 blit、按应用 opt-in 的 60 Hz HKFB 轮询、HKFB 脏矩形增量合成与只读映射/及时释放；普通应用详情卡、ASCII 大写 ID；应用更新后清理旧版本目录及残留文件，停止在 HaruKaze 根目录写 `zeelink-widget.log`；ZeeLink 大写包名兼容小写 receiver 别名；AE5i ZeeLink 视频孔径恢复旧背景设置；ZeeLink 启动前按 realpath+stat+X_OK 校验并自修复小写 receiver 别名，不再覆盖 ZEELINK_STATE_DIR 并记录 MFi 身份/配置/蓝牙前置条件缺失、把 ZeeLink 标准输出写入有界 zeelink-run.log；进入页首帧同步+分阶段重绘，消除不透明视图安全区黑屏）。

## 能力

- **宿主入口**：在原厂菜单框架内扩展独立入口；应用渲染限定在中央安全视口，顶栏告警/骑行信息与底栏电量/续航/时钟仍由原生进程负责。
- **HKFB + FIFO**：应用写共享显存帧缓冲，宿主统一合成；物理按键经命名管道以单字节转发，避免子应用直接创建图形栈主控。
- **原始按键模式（v0.6.8+，v0.6.9 补齐 AE7 左右与快速 blit，v0.6.11 增加 60 Hz opt-in，v0.6.12 增加脏矩形增量合成，v0.6.13 改用只读映射并及时释放）**：交互型应用可显式 opt-in，接收按下/释放配对字节（含 AE7 摇杆左右）；宿主自动提高帧缓冲轮询频率、对全视口应用启用不透明快速 blit，并处理返回键长按退出。应用写 `/tmp/hk-<id>.fps60` 可单独请求 16 ms 轮询；可选写 `/tmp/hk-<id>.dirty` 让宿主只复制/绘制变化区域。详见 [应用开发指南](docs/APP-DEV-GUIDE.md)。
- **`.hkp` 包管理**：收件箱选择、安装、启动、停止、卸载、同版本重装与资源校验；校验清单、SHA-256、ELF 格式、版本与可用空间；升级提交成功后只保留当前版本目录，并清理旧版本、残留文件、隐藏文件与符号链接。
- **专有推包通道**：`hkd` 使用专用本地 TCP 通道（HKTP/1），不复用原厂升级/诊断端口，不提供远程 shell；禁止暴露到公共网络。
- **框架热更新**：受信任的 `kind="runtime"` 包可原子替换插件与安装器，按提示重启后生效。见 [运行时热更新](docs/RUNTIME-UPDATE.md)。
- **公开调试客户端**：[HaruLink](harulink/README.md)（`io.harukaze.link`）仅保留车辆连接、HKP 装卸与受白名单约束的文件收发；无 SSH/终端能力。
- **回归验证**：提供 ARMv7 QEMU headless 脚本，覆盖冷启动、HKTP/1 自检、HKP 生命周期、按键路由与 GUI 应用启停。

## 仓库结构

```text
HaruKaze/
├── runtime/    # 车机端运行时、hkd、安装器、构建与 headless 回归脚本
├── apps/       # 本地开发目录；开发中的 HKP 不进入公开分支
├── docs/       # 架构、包规范、开发指南、发布与固件植入文档
├── art/        # 入口图标与视觉资源
├── harulink/   # 公开 Android 调试客户端源码
└── archive/    # 历史实验资料；不发布早期 HKP/二进制
```

## 快速开始（隔离仿真）

1. 准备 Zig 或 `arm-linux-gnueabihf` 交叉工具链、Qt 5.3.2 头文件、Python 3 与 QEMU。
2. 构建运行时产物：

   ```sh
   bash runtime/tools/build.sh
   ```

3. 更新已登记的仿真测试盘（需明确授权，不新建盘）：

   ```sh
   python3 runtime/tools/build-e2e-disk.py \
     --out HaruKaze/dist/vm/ae5i-1.01.15-harukaze.spvd --allow-spvd-write
   ```

4. 跑 headless 回归（需明确授权临时工作盘与 guest 写入）：

   ```sh
   DISK=HaruKaze/dist/vm/ae5i-1.01.15-harukaze.spvd
   python3 runtime/tools/test-f24-headless.py --disk "$DISK" --rounds 2 \
     --allow-spvd-copy --allow-guest-writes
   python3 runtime/tools/test-koharu-headless.py --disk "$DISK" --rounds 2 \
     --allow-spvd-copy --allow-guest-writes
   ```

   登记盘与其 journal 属于本机测试资产；测试只复制临时工作盘，源盘哈希前后必须一致。

5. 生成可推送的框架热更新包（产物在 `dist/`，不入库）：

   ```sh
   python3 runtime/tools/make-runtime-hkp.py
   ```

## 固件植入摘要

- 只在固件工程副本上操作；基线校验失败立即停止。
- 运行时 payload 落在车机用户数据目录，不覆盖原厂系统文件。
- `hkd` 使用专用本地 TCP 通道；不得占用原厂升级/诊断端口或远程管理端口。
- OTA 封装前必须过分区/脚本校验、启动链审计、QEMU 冷启动与按键回归；本地保留原厂恢复包。
- 首次上车仅在驻车、供电稳定条件下由车主自行执行。完整步骤见 [固件植入指导](docs/FIRMWARE-INTEGRATION.md)。

## HaruLink 客户端

- Android 调试客户端源码与构建说明见 [harulink/README.md](harulink/README.md)；包名 `io.harukaze.link`，仅用 10088 / HKTP/1，无 SSH/终端。
- **整合固件时先准备一对专用钥匙**：公钥放到车机端作为“门锁”，私钥交给车主在 HaruLink 里导入。两者必须配对；没有这一步，HaruLink 会认证失败，状态查询、安装/卸载、文件管理都无法使用。
- HaruLink 同时支持导入公钥和私钥；不导入公钥时，只兼容已经内置默认公钥的旧车机包。新整合不要依赖旧默认值。
- 同一把私钥若已授权给车机内置 SSH，也可用于 SSH 登录/维护；HaruLink 本身不提供 SSH 终端。私钥由车主离线保管，不写进仓库、APK、OTA 或日志。

## 文档

- [架构说明](docs/ARCHITECTURE.md)
- [`.hkp` 包规范](docs/HKP-SPEC.md)
- [应用开发指南](docs/APP-DEV-GUIDE.md)
- [运行时热更新](docs/RUNTIME-UPDATE.md)
- [v1.0 发布清单](docs/V1.0-RELEASE.md)
- [HaruLink 客户端](harulink/README.md)

## 贡献

提交前确认：无个人路径、密钥、车架号/序列号、MAC、Wi‑Fi 口令、私有 `.hkp` 或二进制；不引入系统分区/车控总线写入逻辑。

## 声明与许可

本项目与任何车厂及其关联公司无隶属、授权或赞助关系。相关名称与图标归各自权利人所有。本项目仅用于合法自有设备上的兼容性研究与界面恢复，不提供官方支持，也不保证持续兼容。

原创代码与文档以 **AGPL-3.0** 授权；该许可不适用于第三方 HKP、商标及通过其接口获取的数据内容。
