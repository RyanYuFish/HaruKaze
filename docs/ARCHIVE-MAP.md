# HaruKaze 归档映射

| 旧位置 | 新位置 / 处理 | 内容与注意事项 |
|---|---|---|
| `dist/harukaze-e2e/` | `HaruKaze/dist/koharu-e2e/` | 唯一保留的测试盘 + 3 HKP、F24/F23 证据、构建 payload 与二进制。重新构建只更新此目录；basename 必须为 `ae5i-1.01.15.spvd` 以匹配硬件 profile。 |
| `dist/harukaze-test/` | `HaruKaze/archive/v0.x/harukaze-test/` | F20 Tab 与早期入口 patch/evidence，历史 SPVD 盘副本已按 v1.0 清理；保留代码 patch 与 PNG/日志证据。 |
| `dist/harukaze-v1/` | 干净发布分支中已排除 | F21 独立进程实验历史 HKP/二进制不进入 `v1.0-clean`；结论保留在研究文档，文件由 `.gitignore` 排除。 |
| `HaruKaze/docs/research/111..120` | 原位保留 | 逐阶段取证与迁移前引用继续有效；当前状态以 `V1.0-RELEASE.md` 和本文为准。 |
| `HaruKaze/runtime/` | 原位保留 | F21–F24 构建器为可追溯/回归工具；默认产物/测试盘输出已统一指向 `HaruKaze/dist/koharu-e2e/`。 |
| `jeeterm/app/.../HaruKazeClient.java` | 保持在独立 `jeeterm/` Android 工程 | Android 端只引用稳定的 HKTP/1 wire contract；不把 JeeTerm 应用代码复制进 HaruKaze。协议权威说明：研究 120。 |
| `Gemini-Dummy/images/ae5i-1.01.15.spvd` | **原位只读，不移动、不修改** | 官方 1.01.15 金盘，v1.0 仿真盘只从该金盘副本重建。 |
| `.workbuddy/memory/2026-12-07.md` 与 `2026-12-08.md` | 保持工作记录 | 只保存关键进展摘要；不作为源码或发布指纹的权威来源。 |

旧路径 `dist/harukaze-e2e/`、`dist/harukaze-test/`、`dist/harukaze-v1/` 不再作为有效交付路径。`HaruKaze/dist/v1.0-e2e/`、`HaruKaze/dist/v25.8-e2e/` 的 SPVD 已移入废纸篓；旧研究报告中的路径属于形成时历史。当前唯一 SPVD = `HaruKaze/dist/koharu-e2e/ae5i-1.01.15.spvd`。公开干净发布使用 `v1.0-clean` 分支；其中不提交任何 `.hkp`、固件二进制或开发中的 `apps/` 子目录。
