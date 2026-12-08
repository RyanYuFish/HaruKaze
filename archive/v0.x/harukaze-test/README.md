# HaruKaze 入口 Tab — 1.01.15 仿真测试盘（F20）

**结果：仿真测试通过。** 在原厂 1.01.15 上打补丁的测试盘里，仪表主页左侧工具栏
「设置」下方出现第 6 个 Tab（HaruKaze，开机即可见）；**D、D、S** 打开独立的 HaruKaze 页面，
**B** 返回仪表，可反复进出。headless QEMU 三轮冷启动（两遍完整键序）：**0 SIGSEGV / 0 Menu Destory**。

> 这是 **P1 入口原型**：页面是原厂 `SystemUpgrade` 页面壳换了文案，尚未加载真正的 HaruKaze
> Activity（P2 以后）。本盘只用于仿真，**不是可刷写包**（§7）。技术研究全文见
> [`HaruKaze/docs/research/112-HaruKaze入口Tab仿真验证.md`](../../HaruKaze/docs/research/112-HaruKaze入口Tab仿真验证.md)。

## 1. 测试盘

| 项 | 值 |
|---|---|
| 文件 | `dist/harukaze-test/ae5i-1.01.15.spvd` |
| 大小 / SHA-256 | 536,875,008 B / `0f6e2fddd29a68285eb0ead16da27ada67a11f3e6273beb11fad52d484e87215`（未启动过的构建） |
| 基线 | `Gemini-Dummy/images/ae5i-1.01.15.spvd`（官方 1.01.15 金盘，未改动） |
| 变化 | 仅 `spapp.` 分区（squashfs 61,800,544 B，72 → 76 个 inode）：`lib/activity/default/libdashclustoractivity.so` 34,693,952 B，md5 `0a194bd019c7c2e26978d9a332f18751`，相对工厂 1182 B / 18 个窗口；新增 `res/AE4i/tabbar_harukaze_nor.png`（956 B）与 `res/AE4i/tabbar_harukaze_sel.png`（1391 B），来自 `HaruKaze/art/` |
| 其余分区 | 与金盘逐字节相同（已核验：`spapp.` 槽 `0x4180000–0x81c0000` 之外全盘无差异） |

headless（`run_ui.sh`）启动不写盘（启动后整盘 SHA-256 不变，已核验）；经 ae5i_emu 启动会写盘，SHA-256 随之改变（正常现象），
识别以 `spapp.` 内 `.so` 的 md5 为准。`repack.sh` 重建：squashfs 文件系统（61,800,549 B）逐字节相同，整盘另有 2 B
（`0x7cb0b8a/b`，在 squashfs 超级块 `bytes_used` 之后，非文件系统内容）逐次构建不同，所以整盘 SHA-256 不保证复现。本文件在 2026-12-04 04:00 曾被 ae5i_emu 原地启动过
一次，04:08 已恢复为未启动的构建。**请始终用副本测试。**

## 2. 运行

### 2.1 ae5i_emu 图形界面

```bash
mkdir -p /tmp/hk && cp dist/harukaze-test/ae5i-1.01.15.spvd /tmp/hk/   # 请用副本，文件名不能改
AE5I_SPVD=/tmp/hk/ae5i-1.01.15.spvd \
  Gemini-Dummy/flutter_app/build/macos/Build/Products/Release/ae5i_emu.app/Contents/MacOS/ae5i_emu
```

- 在窗口里点「启动」：app 没有自动开机（`EmuPage` 的 `autoStart` 恒为 false，也没有环境变量开关）。
- `AE5I_SPVD` 指向的盘会被 app **原地直接启动**（不在 `lab/images/` 下就不克隆）：启动前 app 先跑
  `prepare_guest_init.py` 改写盘内 `rootfs.` 分区（关掉 Wi-Fi 探测），开机后再写运行时数据。
- 硬件 profile 按文件名匹配（`ae5i-1.01.15.spvd` → `ae5i-1.01.15` → 内核 `ae5i-1.01.15-kernel.bin`）。
  文件名不匹配会启动 1.00.56 内核 + 1.01.15 用户态。

### 2.2 headless

```bash
pkill -9 -f qemu-system-arm            # 9123 端口必须空闲，否则静默黑屏
cd Gemini-Dummy && SP_VDISK=/tmp/hk/ae5i-1.01.15.spvd bash run_ui.sh
python3 ../dist/harukaze-test/patch/tools/hk-seq.py "D,D,S"   # 1.7 s 间隔，端口 9123
```

串口 `/tmp/ui-serial.log`，合成帧 `/tmp/ui-frame.ppm`（1024×600）。整段回归：

```bash
bash dist/harukaze-test/patch/tools/hk-f20-test.sh /tmp/hk/ae5i-1.01.15.spvd   # 开机 → D,D,S → B → S → B
```

脚本会重开 QEMU、按上表时刻发键、抓 5 帧到 `/tmp/f20-{boot,open1,back1,open2,back2}.ppm`，末尾打印串口标记和
`signal_segv` / `menu_destory` 计数（期望均为 0），QEMU 保持运行。

### 2.3 按键

按键帧值：S(SET/右) = `0xd4`，B(BACK/左) = `0xd5`，U(上) = `0xd2`，D(下) = `0xd3`；按下 = 1，松开 = 3。

| 位置 | 键 | 效果 |
|---|---|---|
| 仪表主页 | D / U | 工具栏选中下移 / 上移：Zeeho → 设置 → **HaruKaze**（末项再按 D 被忽略，不回绕） |
| 主页，HaruKaze 已选中 | **S** | **打开 HaruKaze 页** |
| HaruKaze 页 | **B** | **返回仪表**（工具栏仍停在 HaruKaze，再按 S 可重进） |
| HaruKaze 页 | U / D | 正文上 / 下滚动 |
| HaruKaze 页 | S | 无操作（`slot_keyEn true`） |
| 仪表主页 | B | 无害 |

开机后约 20 s 内按键会被输入门控吞掉，回归脚本在 23 s 后才开始发键。

## 3. 实测结果（F20 headless，客人机串口时间）

| 时间 | 按键 | 串口标记 | 帧 |
|---|---|---|---|
| 5.44 s | — | `drawZeehobar ===|drawZeehobar: Zeeho` | 主页选中 Zeeho；左栏 y=402–438 白色 HaruKaze 图标，位于「设置」(y=342–378) 正下方 |
| 22.47 s | D | `keyClickDown start: 12,-1,3` → `drawSettingbar: setting` | 选中「设置」 |
| 24.18 s | D | `keyClickDown start: 13, 3, 4` | 选中 HaruKaze（图标变粉 `#ea809e`，中心槽位） |
| 25.89 s | S | `clickEnter 11,14` → `changeTheme= DashTheme04` → `Menu SetCurrentWidget SystemUpgrade` | HaruKaze 页：标题「HaruKaze」+ 3 行说明 + 底部提示 |
| 33.17 s | B | `slot_keyRe` → `slots_theme_chage … cur_page: 0` → `changeTheme= DashTheme01` | 回仪表，HaruKaze 仍选中 |
| 41.45 s | S | 同上 | HaruKaze 页（帧与首次逐像素相同） |
| 48.74 s | B | 同上 | 回仪表 |

- 全程 `enter signal_segv` = 0，`Menu Destory` = 0。
- 交付盘（§1 的 SHA-256）的副本第三次冷启动，用 `hk-f20-test.sh` 整段回归：标记序列与上表一致
  （`drawZeehobar` 6.97 s，S 25.89 s，B 33.20 s，S 41.48 s，B 48.75 s），5 帧 md5 与前两轮各帧相同，`signal_segv=0 menu_destory=0`。
- 第二次冷启动（同一张已被写过的盘）：启动帧 md5 与首次逐像素相同（`b8034c0b…`）⇒ 工具栏选中位置不跨开机持久，
  每次开机都是「Zeeho 选中 + HaruKaze 白色图标在设置下方」。
- 探索键序（F19 盘，页面代码路径与 F20 相同，仅文案不同）：
  `D,U,U,D,D,S,U,D,S,F,B,B,S,B`，结果与 §2.3 表一致，250 s 内 0 SIGSEGV。

## 4. 实现

全部在 `libdashclustoractivity.so` 内，地址 = 文件偏移 = 运行期 VA（LOAD#0 恒等映射）。
代码补丁放在原 `LOAD#1` 之前的文件空洞 `0x2106000–0x2106ad4`，四个 12 B 跳板从原函数头跳入。

| 位置 | 改动 | 作用 |
|---|---|---|
| ELF 头 `0x64/0x68` | `LOAD#0` `p_filesz/p_memsz` `0x2105b1c` → `0x2106ad4` | 把补丁区映射进可执行段 |
| `0xb5f18` → cave `0x2106000` | `DashTheme01::C2` 内，工具栏坐标表分配处 | 坐标表 5 点 → 6 点（追加第 6 点 `(9,449)`）；创建第 6 个 `QGraphicsPixmapItem` 并 append 到图标向量 `[this+0x6ec]` |
| `0xba030` | `DashTheme01::keyClickDown` 的 `cmp r3,#3` → `#4` | 允许 D 走到第 6 项 |
| `0xaec50` → cave `0x2106700` | `DashTheme01::updateToolbarSelect(int,bool)` 函数头 | 索引 5：给图标 5 加载 `/application/res/AE4i/tabbar_harukaze_{sel,nor}.png` 并 `setPixmap`；其余索引重放原序言后跳回 `tbb @0xaec5c` |
| `0xb916e` → cave `0x2106200` | `DashTheme01::showCurrentToolbarContent(int)` | 索引 5：写 `[this+0x6fc]=11`（菜单索引）与 `[this+0x748]=14`（clickEnter 码）；0–4 走原分支表 |
| `0x107c90` → cave `0x2106300` | `Menu::SetMenuIndex(int)` 函数头 | 索引 11：以 `SystemUpgrade(QRect(0,0,1024,600), "HaruKaze", menu)` 构造页面，包成 `QSharedPointer`，`RegisetWidget` 后 `SetCurrentWidget`；其余索引重放原 12 B 后跳回 `0x107c9e` |
| `0x210f45c` | `SystemUpgrade` 虚表 `LeftOperator` 槽 → cave `0x2106800` | B 退出：清 `Menu` 标志 `[menu+0x82]`、停定时器、emit `signal_clearSelect`，沿 `Menu → DashTheme04 → Widget` 父链调 `BaseWidget::slots_button_clicked_back` → `slots_theme_chage(SetItem1[0])` → 回 `DashTheme01` |
| `0x14fa04` | `SystemUpgrade::ReInit` → `bx lr` | 工厂 `ReInit` 会调 `ConnectOTA`（把页面槽接到 OTA 服务的 `updateInfo/updateVersion` 信号）；入口页不应挂接 OTA |
| `0x14f6b4 / 0x14f6c4 / 0x14f6cc / 0x14f6dc` | `SystemUpgrade::C2` 字面量池 4 个字重定向 | 页面文案换成「HaruKaze」/「HaruKaze P1 · 「BACK」返回」/ 3 行说明；`":XXXXX"` 后缀与工厂正文指向空串。原字符串字节不动（「新版本」是「当前已是最新版本」的尾部共享串） |
| spapp 文件 | 新增 2 个 PNG | 第 6 个 Tab 的图标（`HaruKaze/art/`，50×50 RGBA，未选白色 / 选中粉色） |

页面标题串 `0x21069c0`、提示 `0x21069cc`、正文 `0x21069ec`；补丁区上限 `0x2106ad4`。

## 5. 复现

```bash
export PY=/tmp/hkvenv/bin/python     # 需要 capstone + pyelftools
cd dist/harukaze-test/patch
bash apply-f20.sh                  # f17.so → f18 → f19 → f20，逐级打印 md5，并自动跑 verify-f20.py
bash repack.sh /tmp/hk/ae5i-1.01.15.spvd   # 金盘 + f20.so + 2 个 PNG → 测试盘（输出文件名不能改）
```

`apply-f20.sh` 内的构建脚本写死 `/tmp` 路径（先拷到 `/tmp` 再跑），`verify-f20.py <patched.so> [factory.so]` 校验
全部跳板、字面量池、文案串与「相对工厂差异只在白名单窗口内」，有任一失败则退出码非 0。
链路已就地重跑验证：f17 `74975b9b…` → f18 `cdd78a08…` → f19 `aa39ef99…` → f20 `0a194bd0…`，与被测产物一致。
`libdashclustoractivity-f20.so` 是权威产物；`f16-to-f17.py` / `hk-fbuild.py` / `*-f17.so` 保留作前段历史。

## 6. 踩坑记录

1. **补丁区选址**：`0x2106000` 是 `LOAD#0` 与 `LOAD#1` 之间的文件空洞；必须先用 readelf 节表确认（更早的 v23.8 版本曾落在 `.gnu.version` 里导致插件加载失败黑屏）。
2. **补丁区被双重映射**：扩展 `LOAD#0` 后，补丁区同时出现在 `LOAD#0`（执行的那份）和 `LOAD#1`（从不执行）；调试断点要下在 `LOAD#0` 那份，否则永不命中。
3. **跳回点**：补丁尾跳不能落回被跳板覆盖的函数头（会再次进入跳板，死循环）；要重放被覆盖的指令后跳到第一条未覆盖的指令。
4. **栈对齐**：跳板内 `push` 的寄存器数加上 `sub sp` 必须凑成偶数个字；否则 Qt5Gui 的 `vst1.8` 触发 `Alignment trap` 后崩溃。
5. **图标资源**：1.01.15 的 RCC 里没有 OTA 图标（只在 1.00.56），用不存在的资源路径构造 `QPixmap` 会让 Launcher 进入 SIGSEGV 重启循环（补丁函数体本身跑得通，崩在下游绘制）。改为从 spapp 文件按绝对路径加载用户图标后正常。
6. **B 键退出**：`Menu::slot_keyRe` 默认分支只是调用 `LeftOperator` 且忽略返回值，不会离开菜单主题；真正回仪表要走 `BaseWidget::slots_button_clicked_back`（`Menu → DashTheme04 → Widget` 父链在运行期用 `/proc/PID/mem` 读出验证）。
7. **内核选错**：盘的文件名不匹配 profile 时会用 1.00.56 内核启动 1.01.15 用户态。
8. **仿真器**：`SP_IPC_STUB=1` 必须有（`run_ui.sh` 已带），否则黑屏；端口 9123 被占时 QEMU 静默黑屏。

## 7. 边界

- 只做了仿真验证，未做 pack 级六项检查 / 双门禁，未刷车，不对应任何版本号。
- 页面是原厂 `SystemUpgrade` 外壳（`ReInit` 已关，不挂 OTA 服务）；真正的 HaruKaze 界面要等 P2 在页面里加载自有代码。
- 工具栏在末项不回绕（工厂行为：D 被忽略）。
- 原厂「系统升级」入口在 1.01.15 本就没有菜单行；本补丁复用其页面类，不改变任何既有菜单项。
- 本机已知无关项：仿真里 `libspbluetooth` 的良性 SIGSEGV（`si_addr=0`）在特定窗口仍可能出现，与本补丁无关；本次各轮均未出现。

## 8. 目录

- `ae5i-1.01.15.spvd` — 测试盘（见 §1）。
- `patch/` — `apply-f20.sh`、`repack.sh`、`verify-f20.py`、`hk-f18.py` / `hk-f19.py` / `hk-f20.py`、`libdashclustoractivity-f20.so`；
  `patch/tools/` — `hk-seq.py`（发键）、`hk-f20-test.sh`（回归）、`hk-frame.py` / `hk-rail.py` / `hk-bands.py`（帧统计）、`hk-xref3.py`（Thumb 字面量交叉引用）。
- `evidence/` — `f20-boot-instrument.png`、`f20-harukaze-page.png`、`f20-back-instrument-harukaze-selected.png`、
  `f19-page-scrolled.png`、`serial-f20-flow.log`、`serial-f19-explore-keys.log`、`frame-analysis.txt`。
