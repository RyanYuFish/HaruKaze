# 123 · AE5i SW.1.01.15 `spbluetooth` GATT 回调 ABI 逆向与 Purser 工程基线

> 取证日期：2026-12-09  
> 目标镜像：ZEEHO AE5i，`SW.1.01.15`（`virtual/spsdk-root/`、`virtual/spapp-root/`）  
> 前置报告：`122-AE5i-10115-BLE-WiFi调用链与Purser-BleHal可行性.md`  
> 方法：只读静态反汇编（Thumb-2 `objdump`、`readelf`、`c++filt`、`strings`）；未改动系统分区、实车或总线。  
> 隐私口径：不含任何 MAC、SN/VIN、密码或编译机绝对路径。

---

## 0. 核心结论摘要

| 取证项 | 结论 | 证据来源 |
| --- | --- | --- |
| `_BTAddr` 结构布局 | 固定 **6 字节**原始蓝牙地址（Binder `Parcel::write(addr, 6)` / `Parcel::read(addr, 6)`）。 | `libspbluetooth.so` (`BpBlueToothImpl::bleGattMgr_Connect` `0x2e704`)、`libbluetooth_service.so` (`BpBlueToothCallbackImpl::BTGattCbk` `0x3047e`) |
| `IBlueToothCallback` 虚表 | 依次为 `BTServiceCbk`、`BTConnectionCbk`、`BTPhoneCbk`、`BTPhoneBookCbk`、`BTAudioCbk`、`BTSppCbk`、`BTHidCbk`、`BTRfcommCbk`、`BTGattCbk`；GATT 回调 Binder 事务码为 **`0x0a`**。 | `libspbluetooth.so` (`vtable for spbt::BlueToothCallback` `0x4d1e4`、`BnBlueToothCallbackImpl::onTransact`)、`libbluetooth_service.so` (`vtable for spbt::BpBlueToothCallbackImpl` `0x583c0`) |
| `IBlueToothDataReceiver` 角色 | **仅用于 RFCOMM**（`sendRfcommConnect` / `sendRfcommDisconnect` / `sendRfcommData` / `sendData`），不承载 BLE GATT 数据。 | `libbluetooth_service.so` (`BpBlueToothDataReceiver` / `BnBlueToothDataReceiver::onTransact` `0x271e0`) |
| GATT Notify 回调通道 | 经 `IBlueToothCallback::BTGattCbk` 事件 **`5` (`GATT_DATA_IND`)** 上报；`BLEData` 头长 24 字节（`0x18`），`+0x0c` 非零表示 `e_data_notify_ind`，`+0x10` 为 `uint16_t` 长度，`+0x14` 为负载指针。 | `libbluetooth_service.so` (`0x3058c`)、`libbt-ipc.so` (`gatt_command_callback_dataind` `0x18568`)、`libbluetoothmodule.so` (`BTGattCBK` case 5 `0x32a4e`) |
| `bleGattMgr_WriteData` 语义 | Binder 事务码 **`0x42`**，6 参：`(gattId, handle, connId, datatype, data, len)`；底层 `libbt-ipc.so` 通过 `cmd_write(NULL, "LC", ...)` 拼接 `%d,%d,%d,%d,%d,%d,<HEX>` 下发。 | `libspbluetooth.so` (`0x2c47c`)、`libbt-ipc.so` (`BleGattMgr_WriteData` `0x0fc9c`) |
| 多客户端回调共存 | 客户端 `SPBlueToothImpl::establishCallback()` 以 **`getpid()`** 为键（事务码 **`0xb4`**）注册；服务端 `BlueToothServerToApplicationEventHandler` 维护 `std::map<int, sp<IBlueToothCallback>>`，事件触发时遍历快照向**全部客户端广播**，不会顶掉原厂 `Launcher`。 | `libspbluetooth.so` (`0x27b78`, `0x307e4`)、`libbluetooth_service.so` (`0x36f50`, `0x37124`) |
| FreeType 与车机字体 | `libfreetype.so.6.11.1`（SONAME **`libfreetype.so.6`**）；中文字体位于 `/application/fonts/Alibaba-PuHuiTi-{Regular,Medium,Bold}.ttf`。 | `virtual/spsdk-root/lib/libfreetype.so.6.11.1`、`virtual/spapp-root/fonts/` |

---

## 1. `IBlueToothCallback` 与 `IBlueToothDataReceiver` 虚表还原

### 1.1 `spbt::IBlueToothCallback`（Binder 描述符 `com.sunplus.IBlueToothCallback`）

由 `libspbluetooth.so` 的 `vtable for spbt::BlueToothCallback`（`0x4d1e4`）与 `libbluetooth_service.so` 的 `vtable for spbt::BpBlueToothCallbackImpl`（`0x583c0`）交叉验证，业务回调虚函数槽位完全一致（相对主虚表偏移 `+0x14..+0x34`）：

| 槽位偏移（相对 `vtable[0]`） | 方法签名 |
| --- | --- |
| `+0x14` | `BTServiceCbk(int, spbt::_BTAddr*, spbt::BTServiceEvent, void*)` |
| `+0x18` | `BTConnectionCbk(int, spbt::_BTAddr*, spbt::BTProfileType, spbt::BTConnState)` |
| `+0x1c` | `BTPhoneCbk(int, spbt::_BTAddr*, spbt::BTPhoneEventType, int)` |
| `+0x20` | `BTPhoneBookCbk(int, spbt::_BTAddr*, spbt::BTPhonebookEvent, void*)` |
| `+0x24` | `BTAudioCbk(int, spbt::_BTAddr*, spbt::BTAudioEventType, void*)` |
| `+0x28` | `BTSppCbk(int, spbt::_BTAddr*, spbt::BTSppEventType, void*)` |
| `+0x2c` | `BTHidCbk(int, spbt::_BTAddr*, spbt::BTHidEvent, void*)` |
| `+0x30` | `BTRfcommCbk(int, spbt::_BTAddr*, spbt::BTRfcommEventType, void*)` |
| `+0x34` | `BTGattCbk(int, spbt::_BTAddr*, spbt::BTGattEventType, void*)` |

客户端 `BlueToothCallback::BTGattCbk`（`0x28c10`）通过 `SPBlueToothImpl::getCallbackObject(clientId, idx)` 遍历已注册的 `SPCallbackBase*`，用 `__dynamic_cast` 筛选 `spbt::BTCBK_Gatt*`，再调用其虚函数 `vtable[+0x08]` 即：

```cpp
virtual void BTGattCBK(spbt::_BTAddr* addr, spbt::BTGattEventType event, void* data) = 0;
```

这与 `libbluetoothmodule.so` 中 `btServiceGattCbk::BTGattCBK(spbt::_BTAddr*, spbt::BTGattEventType, void*)` 完全吻合。

### 1.2 `spbt::IBlueToothDataReceiver`（Binder 描述符 `com.sunplus.IBlueToothDataReceiver`）

由 `libbluetooth_service.so` 的 `vtable for spbt::BpBlueToothDataReceiver`（`0x5624c`）与 `BnBlueToothDataReceiver::onTransact`（`0x271e0`）确认，其唯一业务虚函数为：

```cpp
virtual void sendData(unsigned int cmd, int argc, void** argv);
```

`cmd` 仅分发 `1/2/3` 三种 RFCOMM 事件（`sendRfcommConnect` / `sendRfcommDisconnect` / `sendRfcommData`），不参与 BLE GATT。因此 Purser 的 `SpBluetoothHal` 只需实现 `BTCBK_Gatt`（或直连 `IBlueToothCallback`），无需对接 `IBlueToothDataReceiver`。

---

## 2. `_BTAddr` 与 `BTGattEventType` 序列化布局

### 2.1 `_BTAddr`

`BpBlueToothImpl::bleGattMgr_Connect`（`0x2e704`）与 `BpBlueToothCallbackImpl::BTGattCbk`（`0x3047e`）均执行 `movs r2, #6; blx Parcel::write`，`BnBlueToothCallbackImpl::onTransact`（`0x31b56`）对应 `Parcel::read(buf, 6)`。因此：

```c
typedef struct _BTAddr {
    uint8_t address[6];
} _BTAddr;
```

### 2.2 `BTGattEventType` 枚举与 Binder 负载

`BpBlueToothCallbackImpl::BTGattCbk`（`0x30448`）通过事务码 **`0x0a`** 写入 `interfaceToken`、`int32`、`6B _BTAddr`、`int32 event`，随后以 `tbb [pc, r6]`（`0x3049a`）按 `event`（`0..8`）序列化结构，并在 `libbluetoothmodule.so` 的 `btServiceGattCbk::BTGattCBK`（`0x31406`）与 `libbt-ipc.so` 中一一对应：

| `event` | 语义（来自 `bt_dump_GattCbkEvent_*`） | 结构体与定长头大小 | 变长尾字段 |
| --- | --- | --- | --- |
| `0` | `GATT_REGISTER_UUID` | `BTGattRegUUID`（`0x10` B：`dResult`, `gattId`, `dUUIDLen`, `pbUUID`） | `dUUIDLen` 字节 UUID |
| `1` | `GATT_UNREGISTER_UUID` | `BTGattUnregUUID`（`0x10` B） | `dUUIDLen` 字节 UUID |
| `2` | `GATT_CONNECT` | `BLEConnect`（`0x4c` B：含 `gattId`, `connectId`, `dResult`, `name`） | 无 |
| `3` | `GATT_DISCONNECT` | `BLEDisConnect`（`0x4c` B） | 无 |
| `4` | `GATT_SERVICE_IND` | `BLEGattService`（`0x0c` B：`type`, `...`, `datastruct*`） | `type` 为 `0/3/4` 时附 `0x28` B 子结构 |
| `5` | `GATT_DATA_IND`（**Notify / Write 接收入口**） | `BLEData`（`0x18` B） | `len`（`+0x10` `u16`）字节原始负载 |
| `6`, `7` | 保留 / 内部扫描过渡事件 | 写 `0`（不附负载） | 无 |
| `8` | BLE 扫描结果（`gatt_command_searchresault_callback`） | `0x6c` B（设备信息/广播数据） | 无 |

### 2.3 `BLEData`（`event == 5`）精确字段偏移

由 `libbt-ipc.so` 的 `gatt_command_callback_dataind`（`0x18568`）、`libbluetooth_service.so` 的 `0x3058c` 以及 `libbluetoothmodule.so` 的 `0x32a4e` 三方互证：

```c
typedef struct BLEData {
    uint32_t gattId;      // +0x00
    uint32_t connectId;   // +0x04
    uint16_t handle;      // +0x08
    uint16_t _pad0;       // +0x0a
    uint32_t datatype;    // +0x0c: 0 = e_data_write_ind, 非 0 = e_data_notify_ind
    uint16_t dataLen;     // +0x10
    uint16_t _pad1;       // +0x12
    uint8_t* data;        // +0x14 (长度 dataLen)
} BLEData;                // sizeof == 0x18 (24 B)
```

结论：**122 号报告中悬而未决的 BLE Notify 接收路径已闭合**——无需额外 `Notify` 导出符号，只要注册 `BTCBK_Gatt` 监听 `event == 5` 且 `datatype != 0`，即可在 `BLEData::data[0..dataLen-1]` 收到设备推送的 Notify 帧。

---

## 3. `bleGattMgr_WriteData` 与核心 GATT Client 接口语义

### 3.1 `bleGattMgr_WriteData`

- **签名**（`libspbluetooth.so`）：
  `BpBlueToothImpl::bleGattMgr_WriteData(uint32_t gattId, uint16_t handle, int connId, uint32_t datatype, uint8_t* data, uint16_t len)`
- **Binder 事务码**：`0x42`（`0x2c4e2`），依次写入 5 个 `int32`（`gattId`, `handle`, `connId`, `datatype`, `len`）及 `len` 字节原始数据，读取 `int32` 返回码。
- **底层 IPC 实现**（`libbt-ipc.so` `0x0fc9c`）：
  1. 校验 `(len + 15) * 2 <= 1024`（单次写入上限约 **497 字节**，超限返回 `3` 并打印 `buffer overflow`）。
  2. 按 `snprintf(hdr, 60, "%d,%d,%d,%d,%d,%d", 16, gattId, handle, connId, datatype, len)` 格式化头，再拼接 `","` 与大写十六进制字节流 `%02X`。
  3. 调用 `cmd_write(NULL, "LC", buf)` 下发至蓝牙服务栈。

### 3.2 其余 GATT Client 事务码与调用链

- `bleGattMgr_regGattUuid(uint8_t mode, uint8_t* uuid, int len)`：注册应用 UUID，异步通过 `event == 0` 返回 `gattId`。
- `bleGattMgr_StartDiscovery(uint32_t gattId)` / `bleGattMgr_CancelDiscovery()`：启动/停止 BLE 扫描，设备通过 `event == 8` 上报。
- `bleGattMgr_Connect(uint32_t gattId, _BTAddr* addr, uint32_t addrType, uint32_t ...)`（事务码 `0x47`）：发起连接，`libbt-ipc.so` 以 `"%d,%s,%d,%d"`（首参 `1`）走 `LC` 下发；连接结果通过 `event == 2` 返回 `connectId`。
- `bleGattMgr_SetEventMask(uint32_t gattId, uint32_t mask)`：`libbt-ipc.so` 以 `"%d,%d,%d"`（首参 `11`）走 `LC` 下发。
- `bleGattMgr_Disconnect(uint32_t gattId, _BTAddr* addr, uint32_t connId)`：断开连接。
- `bleGattMgr_getConnectionState(uint32_t gattId, _BTAddr* addr, BLEGattConnectState* out)`：同步查询连接态。

---

## 4. 多客户端共存机制（与原厂 `Launcher` 隔离分析）

1. **客户端注册键**：`SPBlueToothImpl::establishCallback()`（`0x27c18`）调用 `getpid()` 作为 `int key`，经 Binder 事务码 `0xb4` 调用服务端 `establishCallback(pid, sp<IBlueToothCallback>)`。
2. **服务端多监听者存储**：`BlueToothServerToApplicationEventHandler::establishCallback`（`0x37124`）将 `(pid, cbk)` 插入红黑树 `std::map<int, sp<IBlueToothCallback>>`；若 `pid` 不重复则共存，不覆盖已有项。
3. **广播分发**：`BlueToothServerToApplicationEventHandler::BTGattCbk`（`0x36f50`）遍历 `0..size-1` 复制出局部回调表，再逐一调用各客户端的 `BTGattCbk`。
4. **风险边界**：
   - 回调层**支持多进程共存**，Purser 作为独立进程（独立 `pid`）调用 `SPBlueTooth::GetInstance()` + `RegisterCallback()` 不会顶掉原厂 `Launcher`。
   - 射频与连接槽位仍受 `bluetooth_config.xml` 的 `MaxConnectDevice=1` 与单 UART 状态机约束；Purser 仍须遵守 **UUID 白名单、全局串行队列、原厂 HFP/A2DP 占用优先、退出前 `unregGattUuid` + `releaseCallback` + `ReleaseInstance`** 的门禁。

---

## 5. FreeType、字体与 `BleHal` 对齐盘点

### 5.1 车机字体与 FreeType

- **FreeType 库**：`virtual/spsdk-root/lib/libfreetype.so.6.11.1`，ELF `SONAME` 为 **`libfreetype.so.6`**，运行时位于 `/usr/local/lib`（交叉链接使用 `-Wl,-rpath,/usr/local/lib -lfreetype`）。
- **车机内置字体**（`virtual/spapp-root/fonts/`，实车挂载于 `/application/fonts/`）：
  - `/application/fonts/Alibaba-PuHuiTi-Regular.ttf`
  - `/application/fonts/Alibaba-PuHuiTi-Medium.ttf`
  - `/application/fonts/Alibaba-PuHuiTi-Bold.ttf`

### 5.2 `apps/koharu` HKFB 模板与 `habe-native` `BleHal` 接口对齐

- **HKFB 模板核对**：`apps/koharu/src/main.c` 验证了 `1024×456` ARGB32 + 16 字节 `HKFB` 头 + `__sync_synchronize(); fbhdr[3]++; msync(...)` 发布模式与非阻塞 FIFO 按键读取。Purser 已据此封装 `apps/purser/include/purser_hkfb.hpp` 与 `src/hkfb.cpp`，并补齐 `'L'`（长按 Set >= 3000 ms）解析及 `HK_*` 宿主环境变量优先读取。
- **`BleHal`（`habe-native/include/habe/ble_hal.hpp`）与 `spbluetooth` 对齐缺口**：
  1. 现有 `BleHal` 为同步接口（`scan` / `connect` / `characteristics` / `subscribe` / `write`），而 `spbluetooth` 为全异步回调驱动；`SpBluetoothHal` 需在内部用条件变量/队列将异步 `BTGattCBK` 桥接为同步超时等待，并将 `event == 5`（`e_data_notify_ind`）转投 `Session::on_notify(Bytes)`。
  2. `BleHal::write(service, char, value, no_response)` 使用 UUID 字符串，而 `bleGattMgr_WriteData` 使用 `uint16_t handle` 与 `connId`；需在 `GATT_SERVICE_IND`（`event == 4`）阶段建立 `UUID -> handle` 映射表。
  3. `habe-native` 当前仅包含只读实时采集链路，阶段 3/4 需补充参数定义表（范围/步进/读写标记）与 4 步写参闭环（范围校验 → 长按确认 → 写后回读 → 写前快照回滚）。
