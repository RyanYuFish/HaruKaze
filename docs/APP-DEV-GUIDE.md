# HaruKaze 应用开发指南

本指南介绍如何为 HaruKaze v1.0 运行时开发、编译、打包并验证独立的 `.hkp` 应用程序。

---

## 1. 核心架构与运行边界

### 1.1 为什么采用 HKFB + FIFO 架构
目标设备的底层图形栈（DirectFB）运行在**单主控（single-master）模式**下：如果子应用进程再次调用 `DirectFBCreate`，会直接导致图形栈死锁。

因此，HaruKaze 推荐且原生支持**零图形栈冲突的轻量化路线**：
- **画面输出（HKFB）**：应用将 `1024×456` 的 ARGB32 像素缓冲区写入共享内存文件 `/tmp/hk-<app_id>.fb`，由 HaruKaze 宿主统一合成到中央安全视口（`y=94..550`）。
- **按键输入（FIFO）**：车机物理按键由系统 Launcher 独占，HaruKaze 宿主通过命名管道 `/tmp/hk-<app_id>.key` 将按键事件以单字节形式转发给前台应用。
- **字体渲染**：建议直接使用 `FreeType` 软渲染（可配合 ASCII/数字字形缓存降低 CPU 占用），无需拉起沉重的 GUI 运行时。

### 1.2 安全与生命周期红线
开发任何 `.hkp` 应用必须遵守以下约束：
1. **用户态隔离**：严禁写入系统分区、MCU、CAN/485 总线、车控接口或应用自身数据目录之外的路径。
2. **显式启动与独立进程组**：应用由用户在 HaruKaze 界面中显式启动，运行在独立进程组内，宿主可通过信号（`SIGTERM`）随时回收。
3. **无后台常驻残留**：收到退出信号或根页面返回指令时，必须清理 `/tmp/hk-<app_id>.fb`、原始按键标记与临时资源并正常退出（`exit(0)`）。

---

## 2. 宿主通信协议

假设你的应用在清单中声明的 `id` 为 `demo`：

### 2.1 共享显存协议（`/tmp/hk-<app_id>.fb`）
- **路径**：`/tmp/hk-demo.fb`
- **分辨率**：`1024 × 456` 像素
- **像素格式**：32 位 `ARGB8888`（每像素 4 字节，小端序为 `B, G, R, A`，总像素缓冲区大小 `1024 * 456 * 4 = 1,867,776` 字节）
- **写入方式**：使用 `open()` + `ftruncate()` + `mmap(MAP_SHARED)` 映射后直接写入像素数据。建议采用**脏标志（dirty-flag）**策略，仅在画面数据变化时重绘，降低空闲 CPU 占用。

### 2.2 按键转发协议（`/tmp/hk-<app_id>.key`）
- **路径**：`/tmp/hk-demo.key`（由宿主或应用按约定以非阻塞模式读取）
- **字节映射**：
  | 字节  | 对应车机按键   | 推荐交互语义                       |
  | :---- | :------------- | :--------------------------------- |
  | `'U'` | 上键（Up）     | 列表上移 / 切换上一视图 / 数值递增 |
  | `'D'` | 下键（Down）   | 列表下移 / 切换下一视图 / 数值递减 |
  | `'S'` | 确认键（Set）  | 进入子菜单 / 确认操作 / 暂停或恢复 |
  | `'B'` | 返回键（Back） | 返回上一级 / 在根页面退出应用      |

> **提示**：建议在主循环中使用 `poll()` 同时监听按键 FIFO 文件描述符与固定刷新周期（例如 100 ms），既能保证按键零延迟响应，又能稳定控制画面帧率。

### 2.3 原始按键模式（运行时 0.6.8+）

默认 FIFO 路由只发按键按下事件，适合菜单型应用。交互型应用可显式 opt-in 接收按下/释放配对字节：

- 应用启动后在自己的临时目录创建标记文件 `/tmp/hk-<app_id>.rawkey`；退出时必须删除。
- 宿主检测到该标记且应用处于前台后，向同一个 `/tmp/hk-<app_id>.key` FIFO 发送：
  | 字节 | 含义 |
  | :-- | :-- |
  | `'U'` / `'u'` | 上键按下 / 释放 |
  | `'D'` / `'d'` | 下键按下 / 释放 |
  | `'S'` / `'s'` | 确认键按下 / 释放 |
  | `'B'` / `'b'` | 返回键按下 / 释放 |
  | `'<'` / `','` | AE7 摇杆左键按下 / 释放（运行时 0.6.9+） |
  | `'>'` / `'.'` | AE7 摇杆右键按下 / 释放（运行时 0.6.9+） |
  | `'!'` | 宿主页面被隐藏，应用应自行保存状态并退出 |
- 原始模式下宿主的帧缓冲轮询提升到约 30 Hz；对全视口（`1024×456`）原始按键应用，宿主启用不透明快速 blit（`CompositionMode_Source`，跳过全屏清屏与抗锯齿，仅补绘上下黑边，运行时 0.6.9+）；退出或前台切换后恢复空闲/普通频率。
- **脏矩形增量合成（运行时 0.6.12+）**：应用可在启动时创建 `/tmp/hk-<app_id>.dirty`（退出删除），写入与 `harukaze_view.cpp` 中 `DirtyShm` 一致的二进制结构：magic `0x52444b48`（'HKDR'）、frame（必须与 HKFB 头 frame 一致）、flags（bit0=整帧变化）、count、最多 32 个 `{u16 x,y,w,h}`。frame 必须最后写。宿主只在 frame 匹配时按矩形复制像素并局部重绘；无该文件/frame 不匹配/skipped frames 自动退回全帧安全路径。经典 HKFB 像素布局不变，旧应用无需修改。

- **60 fps 可选模式（运行时 0.6.11+）**：应用额外创建 `/tmp/hk-<app_id>.fps60`（内容任意，退出时删除）。宿主仅对该前台应用把 HKFB 轮询提升到约 16 ms；不写该标记的应用仍为 30 Hz，避免全局增加负载。只应用于全视口、每帧写入量可控的交互应用。
- **只读映射（运行时 0.6.13+）**：宿主对 HKFB 与脏矩形边车使用只读映射，应用退出或前台切换后立即解除映射并释放缓存图像。应用侧无需改动，但仍应在退出时自行删除 `.fb`、`.dirty`、`.fps60`、`.rawkey` 与按键 FIFO。
- 返回键 `B` 持续按住约 5 s 会被宿主强制结束应用；短按 `B`/`b` 由应用自行处理。自动重复事件不会重复注入。
- 应用应始终使用非阻塞读取 FIFO，不解析其他来源输入；不创建额外图形栈连接。

---

## 3. 最小可运行 C 应用骨架

以下示例演示如何初始化 HKFB 共享显存、响应 `SIGTERM` 信号并监听四键 FIFO：

```c
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define APP_ID   "demo"
#define FB_PATH  "/tmp/hk-" APP_ID ".fb"
#define KEY_PATH "/tmp/hk-" APP_ID ".key"
#define FB_W     1024
#define FB_H     456
#define FB_SIZE  (FB_W * FB_H * 4)

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void fill_screen(uint32_t *fb, uint32_t argb) {
    for (int i = 0; i < FB_W * FB_H; ++i) {
        fb[i] = argb;
    }
}

int main(void) {
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    int fb_fd = open(FB_PATH, O_RDWR | O_CREAT, 0644);
    if (fb_fd < 0 || ftruncate(fb_fd, FB_SIZE) != 0) {
        perror("init fb");
        return 1;
    }

    uint32_t *fb = mmap(NULL, FB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb == MAP_FAILED) {
        perror("mmap fb");
        close(fb_fd);
        return 1;
    }

    int key_fd = open(KEY_PATH, O_RDONLY | O_NONBLOCK);
    uint32_t colors[] = { 0xFF1E293B, 0xFF0F766E, 0xFF1D4ED8 };
    int color_idx = 0;
    int dirty = 1;

    while (g_running) {
        if (dirty) {
            fill_screen(fb, colors[color_idx]);
            dirty = 0;
        }

        if (key_fd >= 0) {
            struct pollfd pfd = { .fd = key_fd, .events = POLLIN };
            if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN)) {
                char ch = 0;
                while (read(key_fd, &ch, 1) == 1) {
                    if (ch == 'U' || ch == 'D') {
                        color_idx = (color_idx + 1) % 3;
                        dirty = 1;
                    } else if (ch == 'B') {
                        g_running = 0;
                    }
                }
            }
        } else {
            usleep(100000);
        }
    }

    if (key_fd >= 0) close(key_fd);
    munmap(fb, FB_SIZE);
    close(fb_fd);
    unlink(FB_PATH);
    return 0;
}
```



---

## 4. 交叉编译规范
HaruKaze 要求所有可执行文件符合以下二进制 ABI 约束，否则安装器 `hk-install` 会拒绝安装：

- 架构：ARMv7-A 硬浮点（`armhf` / `ARM EABI5`）
- C 库版本：目标兼容 glibc 2.30（若使用 Zig 交叉编译，请显式指定 `-target arm-linux-gnueabihf.2.30`）

编译示例（使用 `zig cc`）：

```bash
zig cc -target arm-linux-gnueabihf.2.30 -O2 -Wall -Wextra \
  src/main.c -o build/demo
```

验证产物格式：

```bash
file build/demo
# 预期输出包含：ELF 32-bit LSB executable, ARM, EABI5 version 1 (SYSV)
```

---

## 5. 打包为 `.hkp`

完整的包结构规范请参考 `docs/HKP-SPEC.md`。推荐使用 `runtime/tools/packaging/make-hkp.py` 生成标准 `.hkp` 包：

1. 准备好符合 `ARMv7 EABI5` 的主可执行文件与所需只读资源。

2. 生成清单（包含 `id`、`name`、`version`、`entry` 及各文件的 `sha256` 校验值）。

3. 打包输出 `<app_id>-<version>.hkp`。

---
## 6. 推包与仿真验证

1. 通过 `hkd` 推送至仿真器
   使用 `runtime/tools/vm/guest_push.py` 通过 `TCP 10088` 将 `.hkp` 推送至车机收件箱，或在仿真盘构建阶段预置至收件箱目录。

2. 界面安装与运行

- 切换至 HaruKaze Tab，在收件箱区域选中 `.hkp` 包按 `Set` 安装。
- 在已安装应用区按 `Set` 启动，验证画面在安全视口内正常显示、四键响应流畅。
- 按 `Back` 退出，确认进程已彻底回收且宿主界面无残影、无崩溃（`segv=0`）。