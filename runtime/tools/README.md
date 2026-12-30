# `runtime/tools/` 目录索引

HaruKaze 运行时工具按职责划分为五个子目录；应用专用 headless 回归脚本已归位到各应用自身的 `apps/<app>/tools/` 目录。

## 目录结构

| 子目录 | 内容 | 说明 |
| --- | --- | --- |
| `build/` | `build.sh`、`setup-qt5-headers.sh` | zig armhf 交叉构建与 Qt 5.3.2 头文件准备；默认输出到 `dist/koharu-e2e/` |
| `packaging/` | `make-runtime-hkp.py`、`make-hkp.py`、`make-sysinfo-hkp.py` | 运行时热更新 `.hkp` 与内置测试应用 `.hkp` 打包器 |
| `theme/` | `make-theme-hkp.py`、`gen-theme-assets.py`、`gen-seamless-anims.py` | 系统级全局主题打包、资源生成与伪一镜到底开关机动画生成 |
| `vm/` | `build-e2e-disk.py`、`update-test-disks.py`、`guest_push.py`、`test-f24-headless.py`、`_hk-toolbar-probe.py` | 已登记 SPVD 测试盘更新、客体文件推送与宿主/Tab headless 回归 |
| `firmware/` | `bootstrap.sh`、`build-f21.py`、`build-f21-system.py`、`build-f22.py`、`build-f23.py`、`build-f24.py`、`build-f25.py`、`f25-hint.S`、`port-v258.py`、`verify_preload_trampolines.py` | 开机自举脚本、Launcher 跳板补丁构建器与预加载跳板核验工具 |

## 常用入口

```sh
# 构建运行时产物
bash runtime/tools/build/build.sh

# 生成运行时热更新包（版本自动取自 runtime/src/hk_shell.cpp）
python3 runtime/tools/packaging/make-runtime-hkp.py

# 打包主题 .hkp
python3 runtime/tools/theme/make-theme-hkp.py themes/<theme-id>

# 更新已登记仿真测试盘（需显式授权）
python3 runtime/tools/vm/build-e2e-disk.py \
  --out dist/vm/ae5i-1.01.15-harukaze.spvd --allow-spvd-write

# 跑宿主 F24 headless 回归（需显式授权临时副本与 guest 写入）
python3 runtime/tools/vm/test-f24-headless.py \
  --disk dist/vm/ae5i-1.01.15-harukaze.spvd --rounds 2 \
  --allow-spvd-copy --allow-guest-writes
```

## 已迁出的应用脚本

应用专用 headless 测试脚本统一放在本地 `apps/<app>/tools/`（受仓库 `.gitignore` 忽略）：

- `apps/dino/tools/test-dino-headless.py`
- `apps/koharu/tools/test-koharu-headless.py`
- `apps/minibrowser/tools/test-minibrowser-headless.py`
- `apps/netbox/tools/test-netbox-headless.py`
- `apps/netprobe/tools/test-netprobe-headless.py`

> `docs/research/` 下的只读历史研究归档保留当时记录的旧扁平路径 `runtime/tools/<script>`，按本索引对应到上述子目录或 `apps/<app>/tools/` 即可。
