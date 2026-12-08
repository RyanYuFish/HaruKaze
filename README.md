# HaruKaze v1.0（热更新版）

HaruKaze 是一个面向特定嵌入式车机仪表环境（基于 ZEEHO AE5i 平台 `SW.1.01.15` 底座）的用户态应用运行时与包管理框架。项目以**仿真与隔离测试**为核心边界，在原生界面中扩展独立入口，提供安全的 `.hkp` 应用包管理、共享显存渲染通道（HKFB）与纯按键交互路由。

**v1.0 定义**：具备框架热更新能力的 HaruKaze 发布版本；产品版本为 `v1.0`，运行时组件版本为 `0.6.2`（`kRuntimeVersion` / `runtime.version`）。本干净分支不包含 `apps/` 下开发中的第三方 HKP，也不包含早期归档 HKP/二进制。

> **安全与免责声明**
>
> - 运行时严格限制在用户态边界内：严禁写入系统分区、MCU、CAN/485 总线、车控接口及应用清单外路径。
> - 任何基于本仓库进行的二次修改或实机测试所引发的硬件损坏、数据丢失或安全风险，均由使用者自行承担。
> - 干净发布分支禁止提交正在开发的 `.hkp`、私钥、原始固件镜像与个人设备数据；`.gitignore` 已排除 `apps/*`、`*.hkp` 与 `archive/v0.x/harukaze-v1/`。



## 核心特性

- **原生融合入口与安全视口**：在主页「设置」下方扩展第 6 个 Tab；应用渲染严格限定在中央安全视口（`y=94..550`，`1024×456`），不遮挡顶部状态/告警栏与底部电量/续航/时钟栏。
- **低占用图形与按键解耦**：采用 **HKFB 共享显存（ARGB32）+ FIFO 按键转发** 架构，避开固件 DirectFB 单主控（single-master）死锁风险，原生适配车机四键（`U` / `D` / `Set` / `Back`）短按与长按路由。
- **可校验的 `.hkp` 包管理**：支持三区选择器下的应用安装、启动、进程组回收、同版本重装、卸载与收件箱清理；安装时强制校验 schema、版本、SHA-256、ARMv7 EABI5 ELF 格式与文件树。
- **独立推包守护进程（`hkd`）**：基于纯 libc socket 监听 `TCP 10088`（走 Wi-Fi Direct），支持状态查询、预检、流式推包与远程装卸。
- **框架热更新（0.6.2+）**：`kind="runtime"` 的 `.hkp` 可在 userdata 内原子替换插件与安装器，写入目标版本并提示重启；生成与上车步骤见 [运行时热更新](docs/RUNTIME-UPDATE.md)。
- **自动化回归验证**：支持 ARMv7 QEMU headless 全链路回归测试（校验零崩溃、零异常销毁与零原厂 OTA 弹窗干扰）。



## 仓库结构

```text
HaruKaze/
├── runtime/          # 车机端运行时底座（UI 插件、hkd 守护进程、包安装器、构建与回归脚本）
├── apps/             # 本地第三方 HKP 应用开发目录（默认忽略私有应用，详见 apps/README.md）
├── docs/             # 架构设计、HKP 规范、版本说明、研究取证与应用开发指南
│   ├── ARCHITECTURE.md
│   ├── HKP-SPEC.md
│   ├── APP-DEV-GUIDE.md
│   ├── V1.0-RELEASE.md
│   ├── FIRMWARE-INTEGRATION.md
│   └── RUNTIME-UPDATE.md
├── art/              # 入口 Tab 图标与视觉资源
└── archive/          # v0.x 历史实验补丁与验证归档（不含早期 HKP/二进制）
```



## 快速开始（仿真验证）

1. 准备工具链与依赖

- 宿主环境需安装 `arm-linux-gnueabihf`（或 Zig ARMv7 交叉编译工具链，目标 glibc 2.30）、`python3` 及 `qemu-system-arm`。
- 如需构建宿主插件，请先运行 `runtime/tools/setup-qt5-headers.sh` 准备 Qt 5.3.2 头文件。

1. 构建运行时

```bash
cd runtime/tools
./build.sh
```

1. 生成仿真盘并运行 Headless 回归

- 将只读基准镜像放置在本地指定路径后，使用 `runtime/tools/build-e2e-disk.py` 生成仿真测试盘。
- 执行回归测试：

```bash
python3 runtime/tools/test-f24-headless.py
```

生成 JeeTerm 可推送的框架热更新包：

```bash
python3 runtime/tools/make-runtime-hkp.py
# 产物：HaruKaze/dist/runtime-update/harukaze-runtime-<version>.hkp
```



## 固件植入指导（v1.0）

1. 在固件工程副本上操作：只读保留原厂金盘，使用与 Launcher 补丁脚本匹配的基线；基线 SHA 不匹配时停止。
2. 构建产物：`bash runtime/tools/build.sh`；生成更新包：`python3 runtime/tools/make-runtime-hkp.py`。
3. `spapp.` 内植入第 6 Tab 图标（`art/tabbar_harukaze_{nor,sel}.png`）、`/application/harukaze/` 运行时 payload，以及由 `appinfo.rc LATERC` 拉起的 `runtime/tools/bootstrap.sh`。
4. `bootstrap.sh` 将插件与工具展开到 `/media/flash/userdata/harukaze/`，并拉起 `hkd --port 10088`；不得占用原厂 `10086` / `10950` 或 SSH `22`。
5. OTA 封装前必须过分区/脚本 MD5、uImage CRC、Launcher 静态审计、QEMU 冷启动与四键回归；保留原厂回滚包，首次上车仅在驻车且供电稳定时执行。
6. 上车后核对 `[HKBOOT] done`、`[HKD] listening on 0.0.0.0:10088 protocol=HKTP/1`、`[HK] view v0.6.2 created ...`；热更新安装后按提示重启仪表。

完整步骤与禁止项见 [固件植入指导](docs/FIRMWARE-INTEGRATION.md)。

## 应用开发
希望为 HaruKaze 编写独立 `.hkp` 应用？请直接阅读完整开发文档：

- HaruKaze 应用开发指南：涵盖 HKFB 显存协议、FIFO 四键交互、交叉编译约束、最小 C 模板、`.hkp` 打包与 QEMU 验证全流程。
- HKP 包格式规范：包清单字段、校验规则与目录约束。
- 系统架构文档：底座插件、按键路由与生命周期管理细节。

## 参与贡献
欢迎通过 Issue 反馈仿真回归问题，或通过 Pull Request 改进运行时底座与文档。提交代码前请确保：

1. 不包含任何个人设备信息、私钥、固件二进制镜像或非授权第三方代码。
2. 遵循用户态隔离红线，不引入任何系统分区或车控总线写入逻辑。

## 非官方声明与许可证

本项目与任何车厂及其关联公司没有隶属、授权、赞助或合作关系。相关名称、图标归各自权利人所有。本项目仅用于个人设备上的兼容性研究与界面恢复，不提供官方支持，也不保证持续兼容。使用者应确保对目标设备具有合法使用权，并自行遵守所在地法律与厂商保修政策。

原创代码及文档以 **AGPL-3.0** 授权；该许可不适用于第三方 HKP、商标及通过其接口获取的数据内容。
