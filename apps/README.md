# HaruKaze 应用目录 (`apps/`)

本目录用于存放基于 HaruKaze 运行时开发的独立 `.hkp` 应用程序。

出于隐私与私有项目隔离考虑，仓库根 `.gitignore` 默认忽略 `apps/` 下的所有子目录。你可以在本地自由创建自己的应用工程（例如 `apps/my-app/`），而无需担心意外提交到上游仓库。

## 开始开发你的第一个应用

请阅读完整开发文档：[docs/APP-DEV-GUIDE.md](../docs/APP-DEV-GUIDE.md)，其中包含：
- 视口分辨率（`1024×456` ARGB32）与 HKFB 共享显存约定
- 四键（`U` / `D` / `S` / `B`）FIFO 通信协议
- ARMv7 EABI5 + glibc 2.30 交叉编译配置
- `.hkp` 打包与仿真器端到端测试步骤