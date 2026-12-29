# HaruKaze 系统级全局主题设计与开发指南

> 适用于支持系统级全局主题的 HaruKaze 运行时（AE5i Pro / AE7 FB70）；`schema: 1`（`1024×456`）保持向后兼容。  
> 相关文档：[总览](../README.md) · [系统架构](ARCHITECTURE.md) · [`.hkp` 包规范](HKP-SPEC.md) · [Shell 视觉规范](UI-DESIGN-SPEC.md) · [运行时热更新](RUNTIME-UPDATE.md)

HaruKaze 主题是**整车仪表系统级全局主题**（`kind: "theme"`）。在 `schema: 2` 下，主题通过独立 `themeScene_`（`view_->setScene(themeScene_)`）接管 `DashTheme01` 主页 `1024×600` 场景内容、重排信息与功能分区视觉、以 `60 Hz` 双缓冲驱动动画，并与 `boot.mkv` / `shutdown.h264` 组成伪一镜到底启动体验，同时保留原厂独立状态层（Layer 2）与原生手把按键逻辑。

---

## 1. 核心架构与三层 `QGraphicsScene` 分层

```text
Layer 2（z = 101.5..115.0f，原厂独立状态层，迁移至 themeScene_）
    ├─ 强制常驻（不可隐藏）：转向灯 / 远近光 / ABS / TCS / 故障灯 / 胎压告警 / 边撑 / 蓝牙 / Wi-Fi / DrawSound
    │   └─ 精确过滤：仅采纳 origZ == 0.0 且尺寸 <= 56×56 的真实告警图标，隔离 READY 收放车动画前轮等占位项
    ├─ 默认原厂（可切换）：battery(含无 Q_OBJECT 的 DrawSOCProgressbar/Background) / weather / clock / mode / ready / cruise
    │   └─ 三重钉死（mode_pinned）：监听 xChanged/yChanged + scene changed + Paint 预检，防进入 READY 时模式图标跳回原厂速度卡位置
    └─ 可选位置与归属：gear(默认 "theme"，可设 "native" + gear_pos:[x,y]) / radar(默认 "theme" 隐藏)

Layer 1（z = 0.0f / 独立 themeScene_，HkThemeSceneItem，schema 2 为全屏 QRect(0, 0, 1024, 600)）
    └─ 零 Qt 独立渲染进程 `hkd --theme <dir>`（nice +2，RssAnon ≈ 5.6 MB）
       4,915,216 B 双槽无锁 ping-pong `/tmp/hk-theme.fb`（HK_TFLAG_DOUBLE_BUF）+ `/tmp/hk-theme.dirty`
       按 (tab, group) 预烘焙 RGB565 `bgBuf565` + ScopedClip 严格 Z 序脏矩形合成（杜绝条件卡/重叠控件抹除兄弟像素）

原厂 stockScene_（被彻底隔离，不再与主题争绘）
    └─ 原厂车速数字、READY 收放车动画、左侧旧信息卡、功率折线等完全留在 stockScene_，不再闪烁或残留前轮
```

> 说明：`BoardTopBar` / `BoardBottomBar`（`y=94..550`）仅属于二级页 `DashTheme04`；主页 `DashTheme01` 为单一 `1024×600` `QGraphicsScene`。进出设置等二级页采用 **`pause_only`** 策略保持 `themeScene_` 挂接 + `SIGUSR1` 瞬间唤醒，实现零闪回原厂界面；驻车充电 `ChargeWidget`、`PasswordUL` 密码页、`DialogControl` 弹窗或通话/通话记录（`tb in 4..7`）时仍立即让位并休眠。

### 关键可靠性设计

- **原厂安全灯与底栏 SOC 不可被篡改**：`status_layer` 仅控制可选信息项归属；全部安全警示灯强制留在 Layer 2，主题须在顶/底状态区（如 `y=0..62`、`y=540..600`）留出纯黑融合空间。
- **两级心跳熔断与 3 次崩溃自愈**：子进程退出 `33 ms` 内立即退回原厂 `stockScene_`；存活但无心跳时保留 `2500 ms` 宽限（避免 BT/Audio 突发卡顿闪回）；30 秒内连续异常退出 `≥ 3` 次自动将 `theme.cfg` 重置为 `"stock"`。
- **电池条默认保持原厂**：若主题未提供自定义电量条样式，Layer 2 自动迁移并保持原厂 `DrawSOCProgressbar` / `DrawSOCBackground`。
- **Sunplus FreeType 依赖注意**：原厂 `libfreetype.so.6.11.1` 依赖未声明 `DT_NEEDED` 的 `png_*` 符号；引擎启动时已用 `RTLD_GLOBAL` 预载 `libz.so.1` 与 `libpng16.so.16`，日志出现 `[HK-THEME] ready ... ft=ok font=... png=ok canvas=1024x600 ... dblbuf=1 fps60=1` 即正常。

---

## 2. 功能分区图标与版面完全自定义（100% 确认支持）

结论：**功能分区（投屏 / 通话 / 音乐 / 主页 / 设置 / HaruKaze）的图标和主页版面均可以完全由主题自己绘制**，同时仍保持原厂手把操作逻辑 100% 一致：

### 2.1 自定义功能分区图标（`tab_rail`）

- **`icons`（未选中态 / 通用单色 PNG）**：支持为 `cast`、`phone`（兼容 `call`/`call_log`）、`music`、`home`、`settings`、`harukaze` 分别指定包内相对路径 PNG，引擎按 `color`（选中）与 `color_neg`（未选中）对 alpha 通道自动着色。
- **`icons_active`（选中态彩色 PNG）**：可选；指定后选中该分区时原色直绘，可与单色未选中图标混用。
- **纯图标 / 自定义文字 / 任意摆放**：支持 `show_labels: false`（纯图标居中显示）或 `labels` 覆盖默认文案；支持 `orientation: "v" | "h"` 横竖切换、任意 `(x, y, w, h)` 摆放、`slot_size` 紧致槽距、`icon_size` 尺寸、`rail_bg`（默认全透明让背景无缝延伸至左栏下）、`border_color`、`radius` 以及 `slide_ms`（60 Hz 滑动高亮胶囊）。
- **缺图兜底**：未提供 PNG 时自动回退引擎内置矢量图标。
- **内置主题图标规范**：`cf6hva`（「经典CF Moto」）与 `vbox` 均采用官方 Material Design Icons（Apache 2.0）渲染，`harukaze` 分区固定使用 `bedroom_baby_outlined`（`U+EEC8`）/ `bedroom_baby_baseline`（`U+E0D8`）。

### 2.2 自定义功能分区版面（两种模式）

1. **声明式模式（`home_mode: "declarative"`，推荐）**：
   - 顶层声明 `"custom_tab_bar": true` 与 `"keep_on_tabs": true`；
   - 所有 `cards[]` 与 `widgets[]` 均支持 `"visible_tabs": ["cast"|"phone"|"music"|"home"|"settings"|"harukaze"]`（`call` / `call_log` / `nav` 为别名）与 `"visible_groups": [0|1|2]`（FN7 信息组切换）；
   - 结合 `home.tab_name`、`home.tab_label`、`music.title`、`music.artist`、`music.state`、`phone.status`、`cast.status`、`trip.today_*` 等上下文绑定，主题可为每个分区独立编排卡片、大图、标题、状态与操作提示，同时在所有分区常驻车速表、功率带与挡位。
2. **原生 ELF 模式（`home_mode: "elf"`）**：
   - 若声明式图元仍不满足需求，主题可在 `theme.json` 中设置 `"home_mode": "elf"` 与 `"home_exec": "home/bin/<exec>"`，由自定义 ARMv7 程序直接渲染整幅 `1024×600` 双缓冲 `/tmp/hk-theme.fb`（包括完全自绘的分区图标、动效与版面）。

### 2.3 操作逻辑一致性边界（刻意保留，不可由主题篡改）

- **零按键抢占**：`Up / Down` 循环 6 个分区、`Set` 进入目标二级页、长按 `Back` 挂倒档/全局交互、手把自定义键（如 FN7 切信息组）全部由原厂 `DashTheme01` 状态机驱动，主题只负责视觉绘制。
- **强制让位场景**：来电、通话中、通话记录与活跃蓝牙音乐控台（`tb in 4..7`）、驻车充电页、密码页与系统弹窗仍强制切回原厂界面。
- **默认自动让位选项**：若主题将 `"custom_tab_bar": false` 且 `"keep_on_tabs": false`，则上下切 Tab 时自动隐藏主题并完整露出原厂左侧竖条与功能页预览。

---

## 3. 主题包目录结构与 `theme.json`

全局主题以标准 `.hkp`（gzip 压缩 POSIX tar，`kind: "theme"`）分发，压缩包上限 8 MiB，解包上限 32 MiB：

```text
<theme-src-dir>/
├── theme.json                  # 必填：主题元数据与模块声明
├── home/
│   ├── layout.json             # 声明式模式（home_mode="declarative"）必填
│   ├── speed_digits.ttf        # 可选：大字号专用数字字体（digit_font）
│   ├── bin/<exec>              # 原生 ELF 模式（home_mode="elf"）必填
│   ├── fonts/<font>.ttf        # 可选：通用字体（缺省回退原厂 PuHuiTi）
│   └── icons/*.png             # 可选：tab_rail 自定义图标、分区预览大图等
├── wallpaper/
│   └── home_bg.png             # 可选：1024×600 全屏底板（同时作为 boot.mkv 末帧对齐锚点）
└── anim/
    ├── boot.mkv                # 可选：路线 A 开机硬解动画（1024×600 @60fps ≤56,272 B）
    └── shutdown.h264           # 可选：路线 A 关机硬解裸流（1024×600 IPPP 无 B 帧）
```

### 3.1 `theme.json` 规范

```json
{
  "schema": 2,
  "id": "com.example.theme.sport",
  "name": "经典CF Moto",
  "version": "1.4.0",
  "author": "AuthorName",
  "description": "1:1 复刻 8AJ1/6HVA 纯黑斜纹仪表：紧致纯图标左栏、60Hz 丝滑动画与开机扫表伪一镜到底。",
  "home_mode": "declarative",
  "fps60": true,
  "modules": {
    "home": "home/layout.json",
    "wallpaper": "wallpaper/home_bg.png",
    "boot_anim": "anim/boot.mkv",
    "shutdown_anim": "anim/shutdown.h264"
  }
}
```

| 字段 | 约束 |
|---|---|
| `schema` | `2`（`1024×600` 全屏分层，推荐）或 `1`（兼容 `1024×456`） |
| `id` | `[A-Za-z0-9][A-Za-z0-9._-]{1,47}`，不能含 `..`（推荐反向域名） |
| `name` | 1–24 个 Unicode 字符 |
| `version` | 三段无前导零 SemVer（如 `1.4.0`） |
| `description` | 不超过 120 个 Unicode 字符 |
| `home_mode` | `"declarative"` 或 `"elf"` |
| `fps60` | 布尔；`true` 启用 `16 ms`（60 Hz）单调节拍与 `Qt::PreciseTimer`；`false` 为 `33 ms`（30 FPS）；静止 10 拍后均自动降回 `100 ms` 休眠 |

### 3.2 一键打包命令

```bash
python3 HaruKaze/runtime/tools/make-theme-hkp.py HaruKaze/themes/cf6hva
# 产物输出至 HaruKaze/dist/themes/<id>-<version>.hkp
```

---

## 4. `home/layout.json` 规范与图元全表

### 4.1 顶层属性

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---|---|
| `schema` | int | `theme.json` | `2` = `1024×600`，`1` = `1024×456` |
| `canvas_h` | int | `600` / `456` | `schema: 2` 固定 `600` |
| `background` | `#RRGGBB` | `"#000000"` | 画布底色（推荐 `#000000`） |
| `background_image` | 相对路径 | `""` | 加载期一次性烘焙至 `baseBg565`（同时是 `intro_anim` 与 `boot.mkv` 衔接底板） |
| `top_fade_px` / `bottom_fade_px` | int | `0` (`schema 2`) | 五次平滑黑底渐变高度（px） |
| `font` / `digit_font` | 相对路径 | `""` | 通用 TTF / 独立数字 TTF（`widgets[]` 用 `"font": "digit"` 选用） |
| `keep_on_tabs` | bool | `true` (`schema 2`) | 切 6 分区时保持主题层并切换 `visible_tabs` 内容 |
| `custom_tab_bar` | bool | `false` | `true` = 主题自绘分区导航条与各分区主页版面 |
| `status_layer` | object | 见 §1 | 控制 `battery/weather/clock/gear/mode/ready/cruise/radar` 归属（`"native"`/`"theme"`）与可选 `gear_pos: [x,y]` |
| `intro_anim` | object | 见 §5 | 可选伪一镜到底启动扫表编排 |
| `cards` | array | `[]` | 圆角底卡：`{x, y, w, h, radius, color, border_color, visible_tabs, visible_groups}` |
| `widgets` | array | 必填 | 图元数组，按数组顺序由底向上渲染 |

### 4.2 加载期安全门禁（Safety Validator）

`hk-install` 与 `hkd --theme` 均执行强制校验，任一项不满足即拒绝安装或回退原厂：

- 必须存在绑定 `"speed.kmh"` 的可见节点，`font_size >= 48`（或 `h >= 48`），严格位于 `[0..1024) × [0..canvas_h)` 内且未被后续不透明图元遮挡；
- 启用 `keep_on_tabs: true` 时，`speed.kmh` 必须覆盖全部 6 个主页分区（不能限定在 `"home"` 单一 tab），防止切分区时车速消失；
- 当 `status_layer.gear` 为 `"theme"` 时，必须存在绑定 `"drive.gear"` 或 `type: "gear_rail"` 的可见节点（`>= 48 px`）；设为 `"native"` 时可省略。

### 4.3 全部 13 类声明式图元

| `type` | 用途 | 关键属性 |
|---|---|---|
| `image` | 静态/条件 PNG 图层 | `src`, `tint`(单色 alpha 着色), `x`, `y`, `w`, `h`, `color` |
| `text` | 静态标题或遥测/上下文文本 | `bind` / `label`, `font`(`"digit"` 可选), `fmt`, `suffix`, `font_size`, `align`, `color`, `thresholds[]` |
| `bar` | 单向条 / 双向分段条 / **PNG Alpha 遮罩弧形功率带** | `bind`, `min`, `zero`, `max`, `zero_frac`, `crit_val`, `bidirectional`, `segments`, `src`, `peak_hold`(已修正正负符号分离，负向回收不再在正侧误画白线) |
| `arc` | 极角 LUT 预烘焙扇区圆弧 | `bind`, `cx`, `cy`, `r_outer`, `r_inner`, `start_deg`, `sweep_deg`, `min`, `max`, `thresholds[]` |
| `image_rotate` | 定点双线性旋转指针 | `bind`, `src`(可选), `cx`, `cy`, `pivot_x`, `pivot_y`, `r_outer`, `start_deg`, `sweep_deg` |
| `lean_gauge` | IMU 倾角仪（圆弧地平线 / `bar` / `minimal_bar`） | `bind`(`drive.lean_deg`), `style`, `font`, `max`, `warn_deg`, `crit_deg`, `color`, `color_warn`, `color_crit` |
| `g_ball` | IMU G 值仪（2D 摩擦圆 / `bar` / `minimal_bar`） | `bind`(`drive.combined_g`), `style`, `font`, `cx`, `cy`, `radius`, `max_g` |
| `sparkline` | 60 秒 2 Hz 实时历史波形 | `source`(`power_ring` / `speed_ring`), `x`, `y`, `w`, `h`, `max` |
| `state_switch` | 按枚举切换文案与色块 | `bind`, `cases: [{match, text, color, bg_color}]`, `font_size`, `align` |
| `adaptive_slot` | 按 `valid_mask` 自动降级/升级槽位 | `candidates: [{bind, label, fmt, unit, color}]` |
| `card` | 动态/条件圆角卡片（支持 `visible_tabs`/`visible_groups`） | `x`, `y`, `w`, `h`, `radius`, `color`, `border_color` |
| `tab_rail` | **完全可定制的 6 分区导航条**（自动同步 `DashTheme01::getCurrentToolbar()`，启用 `keep_on_tabs`） | `orientation`(`v`/`h`), `x`, `y`, `w`, `h`, `slot_size`, `icon_size`, `show_labels`, `slide_ms`(60 Hz 胶囊滑动), `radius`, `color`, `color_neg`, `bg_color`, `border_color`, `rail_bg`(默认全透明), `icons{}`, `icons_active{}`, `labels{}` |
| `gear_rail` | 竖向/横向 `D/P/R/H` 挡位导轨 | `orientation`(`v`/`h`), `x`, `y`, `w`, `h`, `font_size`, `color` |

内置双标杆主题源码：
- [themes/cf6hva/home/layout.json](../themes/cf6hva/home/layout.json)（`1.4.0`「经典CF Moto」，纯黑全幅斜纹、紧致纯图标左栏、`slot_size=46`、`fps60: true`、`intro_anim`）
- [themes/vbox/home/layout.json](../themes/vbox/home/layout.json)（`2.4.0`「VBOX 赛道遥测」，紧致纯图标左栏、`slot_size=48`、完整 2D IMU 摩擦圆与 60 秒波形、`fps60: true`、`intro_anim`）

---

## 5. 60 Hz 高刷新率与伪一镜到底启动动画

### 5.1 60 Hz 全链路节拍与自适应休眠

- **渲染端（`hkd --theme`）**：采用单调时钟 deadline 节拍（`nextTickMs += targetMs`，滞后超 `2 × targetMs` 时重新锚定），避免「渲染耗时 + `poll()` 睡眠」把 60 Hz 拖慢到 ~45 Hz。在 `fps60: true`、扫表 `intro_anim`、胶囊滑动 `tab_rail` 或阻尼未收敛期间锁定 **`16 ms`（60 Hz）**；完全静止连续 10 拍后自动退回 **`100 ms`（10 Hz）** 休眠。
- **桥接端（`libharukaze.so`）**：`syncPollRate()` 与 `syncTimerRate()` 在间隔 `<= 20 ms` 时使用 **`Qt::PreciseTimer`**（消除 `CoarseTimer` 抖动），并跟随 `bridge->theme_poll_ms` 在 `16 ms` 与 `100 ms` 之间动态切换。
- **双槽无锁 ping-pong 缓冲**：`/tmp/hk-theme.fb` 固定 `4,915,216 B`（16 B 头 + 2 × 1024×600×4），渲染端写非活跃槽、Launcher 只读活跃槽并按 `/tmp/hk-theme.dirty` 局部上传，杜绝跳帧闪烁。
- **缩放与内存**：`hk_theme_engine.cpp` 使用定点双线性缩放，静态底板以 RGB565 预烘焙，运行期 `RssAnon ≈ 5.6 MB`。单核 QEMU TCG 启动并发下帧率受宿主软件模拟限制（实测扫表推进约 5–6 FPS 并正常收敛休眠），真机 Cortex-A7 走满 `16 ms` 节拍。

### 5.2 伪一镜到底启动编排（`intro_anim`）

`boot.mkv` 末帧（第 111 帧）直接像素对齐主题的 `wallpaper/home_bg.png`；开机切换至 `hk-theme` 时零黑屏衔接执行 `intro_anim`（零额外缓冲分配，单次线性混合 `baseBg565 → bgBuf565`）：

```json
"intro_anim": {
  "enabled": true,
  "duration_ms": 1150,
  "sweep_speed": true,
  "sweep_speed_max": 188,
  "sweep_power": true,
  "sweep_lean": true
}
```

- **时间编排**：`0–44%` `easeInOutCubic` 将功率带/车速/倾角/G 值同步扫至峰值（红线）；`44–92%` `easeOutCubic` 顺滑回落至实时值；分区淡入窗口依次揭开顶部刻度（`0.00–0.28`）、中部倾角/G 值（`0.16–0.56`）、左栏纯图标（`0.22–0.62`）与底栏信息卡（`0.30–0.72`）；结束时强制输出 1 帧完整实时状态并关闭 `intro_anim`。
- **行车安全硬门禁**：仅在 **P 挡、`speed_kmh < 0.5` 且未充电** 时播放一次；若途中挂出 P 挡、车速 `>= 0.5 km/h`、插枪充电或切换分区，立即终止扫表并直出实时遥测。从设置等二级页返回时不重播。

---

## 6. `hk_telemetry.h` 全量遥测绑定路径速查

主题进程**严禁直接读取 `/sys/.../qmi8658` 或抢占蓝牙/总线**；所有数据统一经只读共享内存聚合层（`/tmp/hk-vehicle.shm` + 可选 `/tmp/hk-purser.shm` + `/tmp/hk-home-ctx.shm`）零锁消费，已自动完成 `-40°C / -48°C` 哨兵清洗与 `Purser` 蓝牙高精度融合：

| 分组 | 绑定路径 | 类型/单位 | 有效性说明 |
|---|---|---|---|
| 车速与动力 | `speed.kmh` | float (km/h) | 总线在线 |
| | `drive.gear` / `drive.gear_num` | `P`/`H`/`D`/`R` (0..3) | 总线在线 |
| | `drive.mode` / `drive.mode_num` | `ECO`/`STREET`/`SPORT`/`ASSIST` | 总线在线 |
| | `drive.status` | `READY`/`PARK`/`CRUISE`/`HOLD`/`STAND`/`CHG`/`OFFLINE` | 综合状态 |
| | `drive.rpm` | int (RPM) | 总线在线 |
| IMU 姿态与 G 值 | `drive.lean_deg` | float (°，左负右正) | `HAS_IMU_ONLINE`（已做 3×3 校准与向心补偿） |
| | `drive.pitch_deg` | float (°) | `HAS_IMU_ONLINE` |
| | `drive.lon_g` / `drive.lat_g` | float (G) | `HAS_IMU_ONLINE` |
| | `drive.combined_g` / `drive.peak_g` | float (G) | 聚合层派生 + 8 点尾迹 |
| | `drive.max_lean_deg` / `drive.max_left_lean` / `drive.max_right_lean` | float (°) | 会话左右峰值 |
| 三电与热管理 | `battery.power_w` / `battery.power_kw` | float (+放电 / -回充) | 总线或 Purser 在线 |
| | `battery.voltage_v` / `battery.current_a` | float (V / A) | 连上 Purser BLE 自动升级真值 |
| | `battery.soc_pct` / `battery.12v_v` | float (% / V) | 不写回原厂底栏 |
| | `battery.vdiff_mv` / `battery.cell_max_v` / `battery.cell_min_v` | float (mV / V) | `HAS_CELL_STATS`（Purser BMS / AE7 OBD） |
| | `battery.rem_ah` / `battery.cycles` | float (Ah) / int | `HAS_PURSER_BMS` |
| | `motor.temp_c` / `ctrl.temp_c` / `battery.temp_c` | float (°C) | 过滤 `<= -38°C` 或 `>= 210°C` 哨兵；AE5i 屏蔽旧 `vi1[5..6]` 伪电控温 |
| 胎压胎温 | `tire.front_bar` / `tire.rear_bar` | float (bar) | `HAS_FRONT_TIRE` / `HAS_REAR_TIRE` |
| | `tire.front_kpa` / `tire.rear_kpa` | int (kPa) | 自动过滤 `0` / `0xFF` / `0xFFFF` |
| | `tire.front_c` / `tire.rear_c` | int (°C) | 同上 |
| 里程与会话积分 | `odo.km` / `range.km` | float (km) | 总里程 / 表显续航 |
| | `trip.dist_km` / `trip.energy_wh` / `trip.regen_wh` / `trip.wh_per_km` | float | 本次上电连续积分 |
| | `trip.max_speed` / `trip.avg_speed` / `trip.max_power_kw` | float | 本次上电峰值/均值 |
| | `trip.today_km` / `trip.today_kwh` / `trip.today_avg` / `trip.today_time` / `trip.trip1_km` / `trip.odo_km` | string | 原厂格式化字符串（`/tmp/hk-home-ctx.shm`） |
| 分区与媒体上下文 | `home.tab_state` / `home.tab_name` / `home.tab_label` | int / string | `12`=home、`9/10`=music、`3`=phone、`4`=call_log、`5..7`=call、`1/2`=cast、`13`=settings、`14`=harukaze |
| | `home.info_group` / `home.info_group_name` | 0..2 / string | `trip` / `today` / `tire` |
| | `music.playing` / `music.title` / `music.artist` / `music.state` | int / string | 蓝牙音乐状态与曲目 |
| | `phone.connected` / `phone.status` / `cast.connected` / `cast.status` | int / string | 通话与投屏连接态 |

---

## 7. 路线 A 开关机动画硬解编码规格与生成工具

### 7.1 开机动画（`anim/boot.mkv`）

`hkd --anim-apply` 执行五重安全门禁（P 挡且车速 `0`、`/proc/mtd` 动态定位唯一白名单 `"anm_logo"`、MKV+SPS 严格校验、首次自动备份 `anm_logo.orig`、跳坏块擦写 + 全量回读 SHA-256 校验失败自动回滚）。编码要求：

- 容器：Matroska (`.mkv`)，单视频轨、**无音频轨、无 metadata**
- 编码：H.264 `High` Profile，**`level_idc <= 32`（Level 3.2，高于 3.2 会导致黑屏）**，推荐 **`-bf 0` 无 B 帧**
- 分辨率与色彩：`1024×600`、`yuv420p`、`SAR 1:1`、`bt709`（tv range）
- 帧率与体积：`60 fps`；`112 帧`（`1.867 s`），严格 **`<= 56,272 B`**（含 48 B `PART` 头 `<= 56,320 B`）

### 7.2 关机动画（`anim/shutdown.h264`）

通过只读 `mount --bind` 挂载至 `/usr/local/share/shutdown.h264`（绝不写只读 `spsdk.` 分区，也不触碰 `shutdown_seat_cushion_not_close.h264`）：

- 格式：裸 Annex-B H.264 流（`.h264`）
- 帧结构：**严禁 B 帧（必须 `IPPP...`，`-bf 0 -x264-params bframes=0:annexb=1`）**
- 规格：`1024×600`、`yuv420p`、`High@3.1`、`SAR 1:1`、`bt709`、`25 fps`（约 `37` 帧）

### 7.3 一键生成伪一镜到底素材

```bash
python3 HaruKaze/runtime/tools/gen-seamless-anims.py
# 直接读取 themes/cf6hva 与 themes/vbox 的 wallpaper/home_bg.png，
# 生成末帧像素对齐的 boot.mkv 与反向收束的 IPPP shutdown.h264。
```

---

## 8. 本地校验、打包与实车部署

1. **宿主机离线单测（含 `intro_anim`、`ridingGuard`、胶囊滑动与 C++ `boot.mkv`/`shutdown.h264` 校验）**：
   ```bash
   c++ -std=c++11 -O2 -IHaruKaze/runtime/include \
     HaruKaze/runtime/tests/test_theme_engine.cpp \
     HaruKaze/runtime/src/hk_theme_engine.cpp \
     HaruKaze/runtime/src/hk_anim_apply.cpp \
     -lm -ldl -lz -o /tmp/test_theme_engine && /tmp/test_theme_engine && rm -f /tmp/test_theme_engine
   ```
2. **打包主题 `.hkp`**：
   ```bash
   python3 HaruKaze/runtime/tools/make-theme-hkp.py <your-theme-dir>
   ```
3. **模拟器手工视觉与按键验收**：
   - 使用统一桌面前端 `Gemini-Dummy/app/build/macos/Build/Products/Release/gemini_dummy.app` 加载登记盘 `HaruKaze/dist/vm/ae5i-1.01.15-harukaze.spvd` 或 `ae7-v2.0-candidate-063.spvd`；
   - 按原厂手把逻辑依次验收：**下 → 下 → SET** 进 HaruKaze → 「应用安装」装入主题 → 「主题」切换应用 → 长按 BACK 回主页 → 上下键切 6 分区确认滑动高亮胶囊与各自版面 → READY + 油门 + IMU 压弯 → 进出设置确认零闪回 → P 挡一键「恢复原厂默认主题」。
4. **无线推包上车（TCP 10088 / HaruLink / SpeedHunter）**：
   - 车机运行支持主题的运行时时，经 HaruLink 或 SpeedHunter 推送主题 `.hkp` 即可在「主题」分类秒切；两款客户端均支持查看当前启用主题、已安装主题及远程卸载（卸载当前主题会自动退回 `stock`）。
   - 若车机仍在早期公版运行时，先无线推送最新 `harukaze-runtime-<ver>.hkp`（兼容旧三文件白名单），再推送主题包；未刷预加载跳板固件的存量车机在每次上电点进一次 HaruKaze Tab 后主题即常驻生效，刷入含 `DashTheme01` 预加载跳板的固件可实现上电直达。
