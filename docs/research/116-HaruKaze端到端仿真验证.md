# 116 · HaruKaze 端到端仿真验证（入口 Tab → userdata 插件 → 实验性 hkp）

> 2026-12-04，车主令 m05994：「实现按预期从入口启动到 userdata HaruKaze，并进入实验性 hkp 这一端到端目标」。
> 承接 [研究 112](112-HaruKaze入口Tab仿真验证.md)（F20 入口 Tab）与 [研究 114](114-HaruKaze-v01用户态实现.md)（v0.1 用户态；F21 入口联动 SIGSEGV 未通过）。
> 状态：**端到端仿真通过**（headless 三轮冷启动 + 一轮热部署）。仅仿真证据；未做包级检查、未刷车、不是可刷写包。

## 1. 直接结论

| 环节 | 结果 | 证据 |
|---|---|---|
| 入口 Tab（主页工具栏「设置」下方第 6 个 Tab） | ✅ D,D,S 打开独立页面 | 串口 `clickEnter 11,14` → `Menu SystemUpgrade … SetCurrentWidget 115` |
| 从 userdata 加载 HaruKaze 插件 | ✅ F22 固件钩子经 `QLibrary::resolve` 取 `harukaze_create_widget`，页面即插件 view | `launch.log`：`[HK] view created apps=1 pid=659` |
| userdata 上的安装器提交实验性 hkp | ✅ `hk-install` → `apps/hk-probe/0.1.0/{bin/hk-probe,manifest.json}` + `apps.json` | 串口 `[HKBOOT] install hk-probe-0.1.0.hkp rc=0 OK hk-probe 0.1.0` |
| 页面内启动 hkp | ✅ D（解除保护）→ S：fork/exec `hk-probe`，退出状态 0 | `[HK] launch hk-probe pid=804 …/bin/hk-probe` → `[HK] app exited hk-probe status=0` |
| 探针落盘 | ✅ `PROOF-hkp-ran` = `HaruKaze experimental hkp launched at 52` | 控制台 `cat` |
| B 退出回仪表 / S 再进入 | ✅ | `changeTheme= DashTheme01`；帧 5067 色 ↔ 451 色 |
| 稳定性 | 3 轮冷启动 `enter signal_segv` = 0 | `evidence/cold/serial-markers.txt` |

交付盘：`dist/harukaze-e2e/ae5i-1.01.15.spvd`（文件名须保持，才能命中 `ae5i-1.01.15` 硬件档 → 用 1.01.15 内核）。

## 2. 为什么需要「开机自举」

QEMU 的 NAND 模型把 SPVD 以 `MAP_PRIVATE / O_RDONLY` mmap 进内存，`sp_nand_store_page` 只写 RAM
（`Gemini-Dummy/qemu-src/hw/arm/sunplus-sp8368.c` sp_vdisk_realize / sp_nand_store_page）：
**仿真器不把 userdata 写回磁盘**（2026-12-05 更新：统一前端已支持持久化实例，用户数据写入旁置的 NAND 变更日志、跨冷启动保留；本研究的 e2e 脚本仍按易失会话运行，自举方案照旧需要。见 `Gemini-Dummy/docs/EMULATION.md` §4.22）。四张盘（金盘、F20 原始构建、/tmp/hk、e2e）的 userdata 分区
（spvd 0xaac0000，0x15540000）sha256 同为 `c4947ea7…`，41,414,451 个非 FF 字节 = 工厂内容。
因此每次开机 userdata 都是空的，必须由盘内持久的部分（spapp）把插件放回 userdata：

| spapp 新增/替换 | 作用 |
|---|---|
| `lib/activity/default/libdashclustoractivity.so` | F22（F20 入口 Tab + 进程内插件钩子，见 114 §5） |
| `appinfo.rc` | `on app_laterc` 内 `start harukaze_boot` + 尾部 `service harukaze_boot /bin/sh /application/harukaze/bootstrap.sh`（v24.0 dropbear 同款注入点） |
| `harukaze/bootstrap.sh` | 等 userdata 可写 → 复制插件 → 对 `inbox/*.hkp` 逐个运行 **常规安装器** `hk-install` |
| `harukaze/libharukaze.so` / `bin/hk-install` / `inbox/hk-probe-0.1.0.hkp` | 载荷 |

自举只是「首启安装」：hkp 仍由 `hk-install` 按 HKP-SPEC v1 校验、原子发布并合并 `apps.json`；
实车若 userdata 已有同版本，第二次运行得到 `E_VERSION`（rc 3），插件仅在缺失或不同才覆盖。
LATERC 每次开机触发两次 `app_laterc`（≈1 s 与 ≈7.7 s），脚本按幂等编写。

## 3. 本轮修掉的阻塞

| 阻塞 | 根因 | 修复 |
|---|---|---|
| `hk-install` 报 `E_IO: cannot publish version dir` | AE5i userdata 是 yaffs2：**rename(2) 目录的源目录名 ≥16 字符时返回 ENOTEMPTY**（15 字符正常；C mkdir / QDir mkpath、内容、延时、父目录均无关；长目标名无碍；失败后留下 0xFF 幽灵项） | `hk_install.cpp`：暂存目录改为 `tmp/t<36 进制毫秒>`（≤15 字符），用 `QDir::mkdir` 循环原子认领，并对暂存目录/条目父目录 `chmod 0755` |
| 控制台「假死」 | 自伤：推送超时后发 Ctrl-C 把半行截断，引号不配对 → busybox ash 进入 `> ` 续行态吞掉后续所有行 | 恢复 = 先 `echo HKP$((1+1))` 探测，无回应再补一个引号；推送改 `stty -echo; cat > file` 流式 base64 + \x04 |
| QEMU gdb-stub / lldb 断点不命中 | 洞穴区被双映射：LOAD#0 扩展后已含洞穴（执行副本，偏移 = 载荷基址 + 洞穴 VA），原 LOAD#1 另有一份从不执行；且Launcher 重启后基址会变 | 开 `-gdb` + 客人机 `echo 0 > /proc/sys/kernel/randomize_va_space`，断点打在 LOAD#0 映射上 |

## 4. 实测（第 3 轮冷启动，交付盘）

| guest 时间 | 事件 |
|---|---|
| ≈1 s | `[HKBOOT] plugin -> …/libharukaze.so (197604 bytes)`；`install hk-probe-0.1.0.hkp rc=0 OK hk-probe 0.1.0`；`apps.json`；`done` |
| ≈3 s | Launcher 启动（pid 659） |
| ≈7.7 s | 第二次 `app_laterc`：`plugin present`、`rc=3 E_VERSION` |
| 5.3 s | `drawZeehobar`（仪表就绪） |
| D / D / S | `drawSettingbar` → `keyClickDown start: 13, 3, 4` → `clickEnter 11,14` → `Menu SystemUpgrade … SetCurrentWidget 115` → `[HK] view created apps=1` |
| D / S | `[HK] key … 0x110022b (warm)` → armed；`[HK] launch hk-probe pid=804` → `[HK] app exited hk-probe status=0` |
| B / S | `[HK] key … 0x110022e`（放行）→ `changeTheme= DashTheme01`；S → 再次 `SetCurrentWidget SystemUpgrade` |

帧（`evidence/cold/`，1024×600）：open 451 色 md5 `fa19cb07…`、launch 452 色、back 5067 色 `00927240…`、reopen 451 色 `aa2f3faf…`；
open/back/reopen 三帧 md5 在第 1、3 轮冷启动间逐字节相同（back 与第 2 轮相同）。

## 5. 证据边界 / 未完成

- 页面为插件自绘 view：白底、白色标题/页脚与高亮块可见；**黑色/灰色文字仍不显示**（颜色相关：白/红/蓝可见，黑与灰 (158) 不可见，机制未明），三栏文字因此不可读。
- 探针是无界面进程：证明 fork/exec、退出回收与落盘；未验证有界面 App、超时回收、升级/卸载。
- B/F 由插件放行给固件（BACK = Menu 隐藏 → 仪表），U/D/S 仅在 armed 后由插件消费；开机后前 ~20 s 固件输入门会吞键。
- 自举服务只在 spapp 里；实车刷入后首启同样成立，但实车 userdata 持久、第二次开机只做 `E_VERSION` 校验。
- 仿真器不回写 userdata 到 `.spvd`：`dist/harukaze-e2e/ae5i-1.01.15.spvd` 每次开机都从工厂 userdata 开始（易失会话）。2026-12-05 起统一前端可用持久化实例保留 userdata 写入（`Gemini-Dummy/docs/EMULATION.md` §4.22），本流程未改用，自举仍幂等需要。

## 6. 复现

```sh
# 1. 用户态产物（libharukaze.so / hk-install / hk-probe-0.1.0.hkp）
OUT=$PWD/dist/harukaze-e2e bash HaruKaze/runtime/tools/build.sh
# 2. 固件 .so（F22）与自举盘
/tmp/hkvenv/bin/python HaruKaze/runtime/tools/build-f22.py
python3 HaruKaze/runtime/tools/build-e2e-disk.py        # base=/tmp/hk/ae5i-1.01.15.spvd（F20 原始盘）
# 3. headless 冷启动 + 键序 D,D,S → D,S → B → S
cd Gemini-Dummy && SP_VDISK=$PWD/../dist/harukaze-e2e/ae5i-1.01.15.spvd bash run_ui.sh
python3 /tmp/hk-e2e-cold.py          # 标记驱动，帧落在 /tmp/e2e-cold-*.ppm
```

组件 sha256（盘内）：`libdashclustoractivity.so` 2f065827…、`bootstrap.sh` 8f8ef9aa…、`libharukaze.so` dca6e760…、
`hk-install` 39b0b476…、`hk-probe-0.1.0.hkp` d24a2258…。整盘 sha256 不可复现（squashfs 尾部 2 字节每次重打包不同，见 `dist/harukaze-test/README.md`），以组件为准。
