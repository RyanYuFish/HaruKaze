# 111 · HaruKaze Activity 框架静态取证（1.01.15 官方包）

> 2026-12-02。承接 `HaruKaze/docs/ARCHITECTURE.md` v2 §8 未决②（「Activity 注册机制与 ABI」）。v3 决策已改为「插件放 userdata + Launcher 独立 Tab 入口」，本文的机制证据仍然成立；§5/§6 中的 A1/A2 路线建议已被 v3 取代，仅保留作历史取证。
> 现行 [v3.1 设计](../ARCHITECTURE.md) 要求分别验证 v24.5 的 Qt/Activity ABI、userdata 显式路径加载及 Tab 导航交接。本研究提供官方底座的静态证据。
> 全部为只读静态取证：源 = `dist/hk-re/10115/spapp/`（`extract_pack.py` 从官方 1.01.15 `GEMINI_PACK.BIN` 的 `spapp.` 分区解出）。
> **无代码、无包、未刷车**；结论只用于定路线，不构成刷写许可。

## 1. 直接结论

**活动框架 = Qt 插件扫描 + `spappframework::Activity` 子类注册，原生支持多活动。**
官方包已有可扩展的活动体系。插件 ABI 与构建路径仍需验证（见 §5）。

## 2. 插件实例（.factory evidence）

`dist/hk-re/10115/spapp/lib/activity/` 下实装两个活动插件：

| 文件 | 大小 | md5 | Qt 插件入口 | className（metadata） |
|---|---:|---|---|---|
| `default/libdashclustoractivity.so` | 34,693,952 B | `9df252156a8f5d423ae24e7a4f6a3d73` | `qt_plugin_query_metadata` @`0x16c630`、`qt_plugin_instance` @`0x16c6b8` | `DashClustorActivity` |
| `libcfeasyconnect.so` | 724,176 B | `8d530d265752ae26ec71e3555fd38269` | `qt_plugin_query_metadata` @`0x70248`、`qt_plugin_instance` @`0x702d0` | `CfEasyConnectActivity` |

两者均有独立的 `.qtmetadata` 段（180 B / `0xb4`），证实是标准 Qt 5 插件，不是自研 dlopen 约定。

### 2.1 插件元数据（IID 定案）

`.qtmetadata` 原始字节头：`QTMETADATA  qbjs`（Qt 二进制 JSON，version=1）。逐项解码：

```
IID        = "activity/0.1"          ← 两个插件完全一致
className  = "DashClustorActivity" / "CfEasyConnectActivity"
version    = 17
debug      = false
```

⇒ 新增活动插件必须声明 **`Q_PLUGIN_METADATA(IID "activity/0.1")`**；IID 不是猜测值，来自产物字节。

## 3. 框架侧证据（`libappframework.so.1.0.0`，md5 `ccb03e07ce297a478a1046f5ee9fe867`）

### 3.1 加载路径是硬编码常量

`ActivityManagerImpl::loadDefaultActivity()` @`0x41F9DCA4`（size 52）：

```
0x41f9dcac  ldr r1,[pc,#0x24]     ; literal @0x41f9dcd4 = 0x9950
0x41f9dcb0  add r1,pc             ; => 0x41fa7604
0x41f9dcd4  .word 0x00009950
0x41fa7604  "/application/lib/activity/default"
0x41f9dcbc  blx r6               ; 虚调用 loadActivityInstances(path)
```

⇒ 默认扫描路径 = `/application/lib/activity/default`（只读 squashfs）；**没有** NVM 回退路径。另有平行模块路径串 `/application/lib/module/default`。

`ActivityManagerImpl::loadActivityInstances(const QString&)` @`0x41F9F188`（size 776）反汇编呈现 `QDir` 枚举（逐项迭代 + `QPluginLoader` 构造/卸载），确认是**目录扫描式插件装载**，不是静态表。

### 3.2 多活动管理导出（节选，地址来自 `dist/hk-re/appfw-exports.txt`）

| 符号 | 地址 | size | 用途 |
|---|---:|---:|---|
| `ActivityManagerImpl::checkPluginsInfo()` | `0x41FA11F1` | 1036 | 插件清单核对 |
| `ActivityManagerImpl::loadActivityInstances(QString)` | `0x41F9F189` | 776 | 目录批量装载 |
| `ActivityManagerImpl::loadActivityInstance(QString)` | `0x41FA0A71` | 576 | 单插件装载 |
| `ActivityManagerImpl::loadActivityInstanceByName(QString)` | `0x41F9F499` | 588 | 按名装载 |
| `ActivityManagerImpl::unloadPlugin(QPluginLoader*, QString)` | `0x41F9F069` | 192 | 卸载 |
| `ActivityManagerImpl::getActivityByName(QString)` | `0x41FA0CB9` | 256 | 注册表查询 |
| `ActivityManagerImpl::startActivity(QString, PresentPeriod)` | `0x41FA2189` | 668 | **按名启动（入口重定向可用）** |
| `ActivityManagerImpl::setDefaultActivity(QString)` / `setMainActivity(QString)` | — | — | 默认/主活动配置 |
| `ActivityManagerImpl::enableActivity(QString,bool)` / `disableActivity(QString,bool)` | — | — | 运行时开关 |
| `ActivityManagerImpl::readActivityInfo(QList<ActivityInfo_*>&)` / `writeActivityInfo()` | `0x41FA0F9D` / `0x41F9F129` | 588 / 96 | 活动状态持久化 |
| `ActivityManagerImpl::addActivity(QString, QPluginLoader*, Activity*)` | 见字符串表 | — | 注册 (`Already add in mActivityRegHash.`) |
| `ActivityManager::self()` / `runDefaultActivty()` | `0x41FA186D` / `0x41FA0F11` | 44 / 28 | 公开薄封装 |

字符串表佐证：`Already add in mActivityRegHash.`、`Plugin Name:`、`PluginName`、`QPluginLoader::instance/unload/setLoadHints` 均在位。

### 3.3 Launcher 侧确认

`dist/hk-re/10115/spapp/bin/Launcher` 动态符号：**仅**导入 `ActivityManager::runDefaultActivty()`（无 `startActivity`、无 fork/exec）。
⇒ 启动链本身只跑 default；活动切换由框架/插件内部（隐式规则 `ImplicitRuleManager`、`enableActivity(QString,bool)` 等）驱动，入口重定向应改插件页函数体或经 cave 调 `ActivityManagerImpl::startActivity`。

## 4. Activity 子类形状（来自 `CfEasyConnectActivity`）

导出虚方法：`onCreat()` @`0x39AAC`（size 220）、`onStart()`、`onStop()`、`onDestory()`、`getProperty()`、`registerImplicitRule()`、`qt_metacast()` / `qt_metacall()`；`_ZTV/_ZTI/_ZTS` 在位，基类符号 `_ZTSN14spappframework8ActivityE` = `spappframework::Activity`。
`getProperty()` 返回 `ActivityProperty`，构造签名含 `(QString, ACTVITY_TYPE, QSharedPointer<ActivityEventCbk>, QStringList, TRIGGER_PRIORITY, AnmType, ACTVITY_RESUME_TYPE)`。

`onCreat()` 反汇编显示它经 `this+0xc` 的共享指针虚调用取框架对象，再构造 `ActivityProperty`（字面量池 `movs r2,#1; movs r3,#0x4e` 等参数），末尾调用注册链。具体 vtable 槽位在文件中为 0（依赖 `.rel.dyn` RELATIVE 重定位，静态文件未应用），**未在本轮定案**。

## 5. 构建侧现实约束（新增 P0）

- `virtual/spsdk-root/qt/` **只有运行库，无 `include/`、无 `qmake`、无 moc**；全仓也找不到 `QtWidgets/qwidget.h` / `QtCore/qstring.h`。
- ⇒ 无法用原厂头文件直接编译新 Activity 插件。可选构建路径（待 P0 定案）：
  1. **A1 新插件**：按 `activity/0.1` IID 自行声明最小 ABI 兼容头（QString/QObject/QWidget/QPluginLoader 子集）+ zig armhf C++，用 `_ZTV21CfEasyConnectActivity` 运行时重定位后的槽位反推虚表；风险最高。
  2. **A2 页内扩展（建议优先评估）**：不动活动注册，直接改 `showCallLog()` 函数体 trampoline → cave `dlopen("/media/flash/nvm/lib/libharukaze.so")`，_helper.so 放可写 NVM（init.gui.rc 已把 `/media/flash/nvm/lib` 置于 `LD_LIBRARY_PATH` 首位）。HaruKaze 作为 `DashTheme01` 页内 UI 存在，**完全绕开 Activity ABI 与 squashfs 插件新增**；仍复用 Launcher 已加载的 Qt/DirectFB 运行时，符合目标 1。
  3. **A3 直接改现有插件**：在 `libdashclustoractivity.so` 上做既有工艺的语言行/函数体重定向，新 UI 逻辑走 cave；体积可控但 cave 内实现三栏 UI 工作量大。

## 6. 对设计文档的影响

- `ARCHITECTURE.md` §8 ②「Activity 注册机制」→ **机制已定案**（插件扫描 + IID `activity/0.1` + 硬编码目录）；剩余问题改列为「ABI/构建路径」。
- 路线裁定不变（A 主 / B 回退），但 A 内部建议新增 A2 作为**低风险实现子路线**，待车主确认。
- 入口候选 E1（`showCallLog` 函数体重定向）优先级上升：它同时是 A2 的落点，无需 ActivityManager 调用即可进入页面。

## 7. 证据边界

- 全部结论基于 1.01.15 官方包提取树；实车基线 v24.5 的血统需按 §8④ 重勘后再落地（但活动框架属骨架层，跨 v23.x 家族未变）。
- 静态反汇编 ≠ 运行时行为；QPluginLoader 的真实扫描顺序、隐式规则触发链、QML/资源加载均未实证。
- 无 QEMU/实车图形验证；无 OTA 包产出。
