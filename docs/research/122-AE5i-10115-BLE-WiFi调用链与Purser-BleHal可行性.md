# 122 · AE5i SW.1.01.15 蓝牙/Wi-Fi 全链路静态取证与 Purser `BleHal` 可行性

> 取证日期：2026-12-08  
> 目标镜像：ZEEHO AE5i，`SW.1.01.15`（`virtual/spsdk-root/sdkinfo.rc:4`）  
> 方法：只读静态取证 + 已有 QEMU 观察记录；未改镜像、系统分区、实车或总线。  
> 隐私口径：MAC、Wi‑Fi 密码、`serial_number`、VIN/SN、编译机个人路径一律写作 `<脱敏>`；只保留路径与行号。

---

## 0. 结论摘要

| 问题 | 结论 | 置信度 / 证据 |
| --- | --- | --- |
| 是否标准 BlueZ？ | **否**。未发现 `bluetoothd`、`org.bluez`、`hciattach`/`rtk_hciattach`/`brcm_patchram_plus`；主路径是厂商私有栈。 | 高：`virtual/` 文件名检索 + `strings`/`nm -D` |
| 蓝牙硬件/链路 | 运行时在 **RG450** 与 **BW2231** 两套库间选择；物理通道为 UART2 `/dev/ttyS2`，H5 协商，1.5 Mbaud，硬件流控；另有虚拟串口 `/dev/goc_serial`。 | 高：`start_bluetooth_server.sh:3-22,48`、`blueware.properties:30-36`、`btDefSetting.json:4-8` |
| Wi‑Fi 模组/总线 | Realtek `8821cs.ko` 或 `8733bs.ko`，SDIO 由 `spsdc.ko mode=2` 承载；`cfg80211` 先行；接口 `wlan0`。 | 高：`insmod_wifi_driver.sh:16-39`、`init.rc:382-385` |
| Wi‑Fi 管理 | 私有 Binder 服务 `network.accessory.manager` / `wifi.accessory.manager` + 标准 `wpa_supplicant` / `hostapd` / `udhcpd`。 | 高：`networkmanager` strings、日志 `:458,499-500,1032,1036` |
| HMI 调用蓝牙 | `Launcher` → `libapis.so.1` / `libbluetoothmodule.so` → `libspbluetooth.so`（Binder client）→ `spbluetooth` server → `libbt-ipc.so` → UART/私有栈。 | 高：`readelf -d`、`nm -D`、符号 `com.sunplus.IBlueTooth` |
| BLE GATT 是否具备原厂 API？ | **具备**，但为私有 Binder/栈 API；`bleGattMgr_StartDiscovery/Connect/WriteData/getConnectionState` 与 `BTSrv_Gatt*` 均可证。独立 `ReadData`/`Notify` 符号未直接找到，需回调 ABI 复核。 | 中高：`libspbluetooth.so` / `libbt-ipc.so` 导出与 strings |
| Purser 推荐接入 | **不推荐 BlueZ D-Bus、不推荐直连 `/dev/ttyS2` 或 AF_BLUETOOTH**。首选经 HaruKaze/JeeTerm 提权代理复用 `spbluetooth` Binder；次选在车机内实现受控 OEM Binder 客户端。 | 高：单串口 + H5 状态机 + 手机互联/钥匙共用风险 |
| 仿真边界 | QEMU 仅实现 UART2 H5 探测与原厂 `0x1001` 读版本；未实现 Realtek 初始化、ACL/LE/GATT、SDIO PHY。 | 高：`Gemini-Dummy/docs/EMULATION.md:119-120` |

---

## 1. 取证范围与口径

### 1.1 版本锚点

```text
virtual/spsdk-root/sdkinfo.rc:4
    export SP_CONFIG_MODEL_CUSTOMER_VERSION SW.1.01.15
virtual/spsdk-root/sdkinfo.rc:6
    export SP_CONFIG_MODEL_GEMINI_PROJECT_CODE AE5I
```

结论：本报告中的 `virtual/rootfs-root`、`virtual/spsdk-root`、`virtual/spapp-root` 视为 AE5i `SW.1.01.15` 的解包视图。

### 1.2 只读命令口径

命令均在解包目录或二进制副本上执行，不写镜像：

```sh
strings -a -n 4 <binary>
nm -D --defined-only <elf>
readelf -d <elf>
objdump -d <elf>
find virtual -type f ...
```

### 1.3 脱敏

以下原文在报告中不出现：

- Wi‑Fi local name / P2P device name → `ZEEHO-<脱敏>` / `<P2P 名称脱敏>`
- Wi‑Fi `wpa_passphrase` → `<脱敏>`
- `serial_number` → `<脱敏>`
- 日志中的蓝牙/Wi‑Fi MAC → `<MAC 脱敏>`
- 二进制 strings 中的编译机家目录 → `<个人路径脱敏>`

---

## 2. 阶段 1：硬件模组、内核驱动与启动初始化

### 2.1 硬件与驱动清单

| 能力 | 模组/方案 | 总线/节点 | 驱动与加载证据 | 备注 |
| --- | --- | --- | --- | --- |
| Wi‑Fi | Realtek `8821cs`（RG450 路径） | SDIO；`wlan0` | `insmod_wifi_driver.sh:16,35`；`8821cs.ko` | `rtw_check.sh:3-13` 用 `rtwpriv wlan0 efuse_get/efuse_set` 修天线配置 |
| Wi‑Fi | Realtek `8733bs`（BW2231 路径） | SDIO；`wlan0` | `insmod_wifi_driver.sh:21,39`；`8733bs.ko` | 与 8821cs 二选一，由 `btlib.ini` 决定 |
| SDIO 宿主 | Sunplus `spsdc` | `/sys/devices/platform/spsdc.0/config` | `insmod_wifi_driver.sh:26-27`：`insmod spsdc.ko mode=2` | `mode=2` 是原厂配置；QEMU 当前未绑定真实 PHY（`EMULATION.md:120`） |
| 802.11 | `cfg80211` | 内核 cfg80211 | `init.rc:384`；`WiFiDriver.sh:4` | Wi‑Fi 触发属性为 `ro.wifi.start=1`（`init.rc:382`） |
| BT 芯片 A | RG450 / Realtek combo 路径 | `/dev/ttyS2` H5 | `start_bluetooth_server.sh:16-18`；日志 `:864` `VERSION IS RG450` | `chipcheck` 退出码 1 |
| BT 芯片 B | BW2231 / Feasycom | `/dev/ttyS2` H5 | `start_bluetooth_server.sh:19-22`；`blueware.properties:2,6` | `chipcheck` 退出码 2；需切 `LD_LIBRARY_PATH` |
| BT 使能 | GPIO 89 | `/dev/sp_gpio,89` | `blueware.properties:30`；`btDefSetting.json:5` `bt_en_node=89` | 硬件使能脚 |
| BT UART | UART2 | `/dev/ttyS2` | `blueware.properties:34-36`；`btDefSetting.json:6-7` | 1,500,000 baud，流控开启 |
| BT 虚拟串口 | `gocsdk` | `/dev/goc_serial` | `btDefSetting.json:8`；`gocsdk` strings | 上层 GBTS/手机互联通道 |
| BT H5 | `chipcheck` | UART2 H5 | strings：`h5_init_hci_cc`、`h5_post_hci_cc`、`OP_H5_SYNC Transmission error`、`Received cc of vendor change baud` | 未发现独立 `hciattach` 类工具 |

### 2.2 `.ko` 加载顺序

#### Wi‑Fi 主路径（`init.rc` 触发）

```text
virtual/rootfs-root/init.rc:382-385
on property:ro.wifi.start=1
    insmod /usr/local/drivers/mmc_core.ko
    insmod /usr/local/drivers/cfg80211.ko
    exec /bin/sh /usr/local/bin/insmod_wifi_driver.sh
```

```text
virtual/spsdk-root/bin/insmod_wifi_driver.sh:26-39
26  insmod /usr/local/drivers/spsdc.ko mode=2
27  echo dma_int_threshold 0 > /sys/devices/platform/spsdc.0/config
35  insmod /usr/local/drivers/8821cs.ko rtw_country_code=CN       # RG450 路径
36  /usr/local/bin/rtw_check.sh
39  insmod /usr/local/drivers/8733bs.ko rtw_country_code=CN       # BW2231 路径
```

另一处备用/手工脚本 `virtual/spsdk-root/bin/WiFiDriver.sh:2-9` 给出更完整的加载序列：

```sh
insmod spsdc.ko mode=2
echo dma_int_threshold 0 > /sys/devices/platform/spsdc.0/config
insmod cfg80211.ko
insmod 8821cs.ko rtw_vht_enable=2
insmod lib80211.ko
insmod lib80211_crypt_ccmp.ko
insmod lib80211_crypt_tkip.ko
insmod lib80211_crypt_wep.ko
lsmod
```

判定：`init.rc` 走 `insmod_wifi_driver.sh`；`WiFiDriver.sh` 是另一条脚本证据，不能据此断言开机必然加载全部 `lib80211*` 模块。

#### 蓝牙主路径（`init.rc` 启动）

```text
virtual/rootfs-root/init.rc:26-34
on early-boot
    exec /bin/sh /sbin/sys_setup.sh
    insmod /usr/local/drivers/rcar-taurus-cfcp.ko
    export LATERC /usr/local/sdkinfo.rc
    trigger sdk_laterc
    ...
    trigger sdk-boot

virtual/rootfs-root/init.rc:39-52
on sdk-boot
    start servicemanager
    start pfc_server
    start resourcemanager
    start readbtchip
    start vsserver
    start asserver
    setprop ro.start.Launcher 1
```

```text
virtual/rootfs-root/init.rc:195-208
service Launcher /application/bin/Launcher
    setenv SDK_LATE_START "init.svc.bluetooth_server;init.svc.asserver;init.svc.vsserver"
    ...

virtual/rootfs-root/init.rc:239-249
service bluetooth_server /bin/sh /usr/local/bin/start_bluetooth_server.sh
service readbtchip /bin/sh /usr/local/bin/read_bt_chip.sh
service bt_init_client /bin/sh /usr/local/bin/start_bluetooth_client.sh
```

实测启动日志同序：

```text
instruction/error-presetservicefailed.log:859  start bluetooth_server
instruction/error-presetservicefailed.log:864  VERSION IS RG450
instruction/error-presetservicefailed.log:1101 BTLIBCONFIG is RG450
instruction/error-presetservicefailed.log:1102 start gocsdk
```

### 2.3 芯片探测与 H5 参数

`start_bluetooth_server.sh` 读 `/media/flash/nvm/btlib.ini`，缺失或内容非法时调用 `chipcheck`：

```text
virtual/spsdk-root/bin/start_bluetooth_server.sh:10-24
result=`/usr/local/bin/chipcheck`
execres=$?
if [[ $execres == 1 ]]; then
    echo "VERSION IS RG450"
    echo "$RG450LIB" > $BTLIBCONFIG
elif [[ $execres == 2 ]]; then
    echo "VERSION IS BW2231"
    export LD_LIBRARY_PATH=$BW2231LD_LIBRARY_PATH
    echo "$BW2231LIB" > $BTLIBCONFIG
fi
```

`chipcheck` 的 strings 证明它直接操作 UART2 H5：

```text
/dev/ttyS2
h5_init_hci_cc
h5_post_hci_cc
OP_H5_SYNC Transmission error
Received cc of vendor change baud
Received cc of hci reset cmd
```

QEMU 侧握手复刻见 `Gemini-Dummy/tools/ble_h5.py`：

```text
:2   """Minimal H5 controller for the dashboard's UART2 chip probe."""
:10  def frame(kind, payload, *, seq=0, ack=0, reliable=False)
:18  def h5_crc(raw)
:78  UART2 H5 configured (one packet, no CRC)
:93  opcode = int.from_bytes(payload[:2], "little")
:96  0x1001: ... 0x8821       # HCI Read Local Version Information
:100 UART2 HCI 0x1001 -> ...
```

对应结论：原厂在 UART2 上完成 H5 配置后发 HCI `0x1001`；仿真控制器回 LMP subversion `0x8821`，宿主据此显示 `VERSION IS RG450`。这是**芯片探测**，不是完整 BLE/GATT 栈仿真（`Gemini-Dummy/docs/EMULATION.md:119`）。

### 2.4 设备节点与配置文件

| 类型 | 路径 | 证据 |
| --- | --- | --- |
| BT UART | `/dev/ttyS2` | `blueware.properties:34`、`btDefSetting.json:6`、`chipcheck` strings |
| BT 虚拟串口 | `/dev/goc_serial` | `btDefSetting.json:8`、`gocsdk`/`libbt-ipc.so` strings |
| BT 使能 | `/dev/sp_gpio,89` | `blueware.properties:30` |
| Wi‑Fi 接口 | `wlan0` | `softap.conf:2`、`udhcpd.conf:11`、日志 `:536,765` |
| wpa ctrl | `/var/run/wpa_supplicant/` | `wpa_0_8.conf:1`、`networkmanager` strings、日志 `:1036` |
| hostapd ctrl | `/var/run/hostapd/` | `softap.conf:1`、`networkmanager` strings |
| SDIO config | `/sys/devices/platform/spsdc.0/config` | `insmod_wifi_driver.sh:27` |
| BT 库选择 | `/media/flash/nvm/btlib.ini` | `start_bluetooth_server.sh:5,30-45` |
| GBTS 配置 | `/usr/local/etc/bluetooth/btDefSetting.json`；另有 `/media/flash/nvm/btDefSetting.json` | `gocsdk` strings |
| Blueware 配置 | `blueware.properties:2,6,30,34-36,163` | Feasycom BW2231 栈 |
| HMI BT 配置 | `virtual/spapp-root/etc/bluetooth/bluetooth_config.xml:13-22` | `MaxPairedDevice=3`，`MaxConnectDevice=1` |
| wpa 模板 | `wpa_0_8.conf:1-15` | `ctrl_interface`、`p2p_no_group_iface=1` |
| SoftAP 模板 | `softap.conf:1-17` | `interface=wlan0`、`driver=nl80211`、密码 `<脱敏>` |
| DHCP | `udhcpd.conf:5-11,60` | 地址池逐字保留为配置证据；租约文件 `/media/flash/nvm/udhcpd.leases` |

未发现 `hci0` / `p2p0` 持久节点证据。`wpa_0_8.conf:2` 的 `p2p_no_group_iface=1` 表明 P2P group 复用 `wlan0`，与“无独立 `p2p0`”一致。

---

## 3. 阶段 2：用户态守护进程与协议栈形态

### 3.1 蓝牙：厂商私有栈，非 BlueZ

#### 负面证据

```sh
find virtual -type f \( -name 'bluetoothd' -o -name 'org.bluez*' \
  -o -name 'hciattach' -o -name 'rtk_hciattach' \
  -o -name 'brcm_patchram_plus' \)
# 无输出
```

`strings` 全量检索 `bluetooth_server`、`bt_init_client`、`gocsdk`、`libspbluetooth.so`、`libbluetooth_service.so`、`libbt-ipc.so`、`libbt_transport.so` 未出现 `org.bluez`；`Launcher` 仅有 `libdbus-1.so.3` 字符串，不能推导为 BlueZ 路径。

#### 正面证据：服务与栈组件

| 组件 | 形态 | 关键证据 |
| --- | --- | --- |
| `servicemanager` | 类 Android Binder 服务管理 | `init.rc:75-77` |
| `bluetooth_server` | 私有栈 server 启动 shell | `init.rc:239-241` → `start_bluetooth_server.sh:48` |
| `bt_init_client` | 初始化 client | `init.rc:247-249` → `start_bluetooth_client.sh:48`：`bt_init_client /application/etc/bluetooth/bluetooth_config.xml` |
| `bluetooth_server` binary | 私有栈主服务 | strings 引用 `bluetooth_server`；日志 `:859` |
| `gocsdk` | 经典蓝牙/手机互联 SDK | strings：`/dev/ttyS2`、`/dev/goc_serial`、`CONNECT_A2DP`、`CONNECT_HFP`、`CONNECT_BLE_HID`、`Client_gattRegister` |
| `libbluetooth_service.so` | Binder server 实现 | strings：`com.sunplus.IBlueTooth`、`com.sunplus.IBlueToothCallback`、`spbluetooth` |
| `libspbluetooth.so` | Binder client 封装 | `nm -D`：大量 `BpBlueTooth*bleGattMgr_*` |
| `libbt-ipc.so` | GATT/IPC 适配层 | strings：`BleGattMgr_StartDiscovery`、`BleGattMgr_Connect`、`BleGattMgr_WriteData`、`AT+GATTUUID`、`AT+GATTSEND`、`/dev/goc_serial` |
| `libbt_transport.so` | UART 传输 | `nm -D`：`BtUart_devInit`、`BtUart_setBaudRate`、`BtUart_read/write`；strings：`BT UART set baudrate to 3M`、`/dev/ttyS%d` |

判定：BlueZ D-Bus 不是本系统的蓝牙控制面；控制面是 **Sunplus/Feasycom/GBTS 私有 Binder + 串口栈**。

### 3.2 Wi‑Fi：私有 Binder 管理面 + 标准守护进程执行面

```text
virtual/rootfs-root/init.rc:88-97
service nwserver /usr/local/bin/networkmanager
    setenv HOSTAPD_OPTIMIZE_CONFIG_ACCELERATE_AP_STA_CONNECTION "Y"
    setenv PEER_DEV_STORE_FILE "/media/flash/nvm/peer_devices.txt"
service startAp_p2pl /bin/sh /sbin/startup_wifiap_p2pl.sh

virtual/rootfs-root/sbin/startup_wifiap_p2pl.sh:3-7
/usr/local/bin/nw_control --startup
/usr/local/bin/nw_control --ebdev wifi
sleep 3
/usr/local/bin/nw_control --ebp2p wlan0
/usr/local/bin/nw_control --ebp2pg wlan0 5
```

`networkmanager` strings 关键的守护进程与控制路径：

```text
/usr/local/bin/wpa_supplicant
/usr/local/bin/hostapd
/usr/sbin/udhcpd
/var/run/wpa_supplicant/
/var/run/hostapd/
/media/flash/nvm/wpa_supplicant.conf
/media/flash/nvm/wpa_supplicant_%s.conf
p2p_find
p2p_connect
p2p_group_add freq=
network.accessory.manager
wifi.accessory.manager
network_server
```

日志闭环：

```text
error-presetservicefailed.log:456  Wifi local name: ZEEHO-<脱敏>
error-presetservicefailed.log:458  bindTo service name : wifi.accessory.manager
error-presetservicefailed.log:499  network_server: version<network 1.1.3> starting ...
error-presetservicefailed.log:500  network_server: version<wifi 1.12.4> starting ...
error-presetservicefailed.log:522  bindTo service name : network.accessory.manager
error-presetservicefailed.log:1032 Successfully initialized wpa_supplicant
error-presetservicefailed.log:1036 /var/run/wpa_supplicant/
```

判定：`wpa_supplicant`/`hostapd`/`udhcpd` 是执行面；`networkmanager` + Binder 服务是策略/生命周期管理面。P2P 命令由 `networkmanager` 经 wpa_ctrl 下发。

### 3.3 D-Bus 的角色

- `virtual/spsdk-root/bin/dbus-daemon` 存在；
- `Launcher` strings 含 `libdbus-1.so.3`；
- 但 `Launcher` 的 `readelf -d` NEEDED 列表没有蓝牙 D-Bus 客户端；
- 未发现 `org.bluez` 或 `bluetoothd`。

判定：D-Bus 库/守护进程存在，但不是已证实的蓝牙主路径；不得因 `libdbus-1.so.3` 存在就推导 BlueZ 可用。

---

## 4. 阶段 3：原厂 HMI / Launcher 调用路径逆向

### 4.1 动态依赖链

```text
readelf -d virtual/spapp-root/bin/Launcher
  NEEDED libappframework.so.1
  NEEDED libsysset.so.1
  NEEDED libcomwidgets.so.1
  NEEDED libQt5Widgets.so.5
  ...
  strings: libdbus-1.so.3

readelf -d virtual/spapp-root/lib/libapis.so.1
  NEEDED libspbluetooth.so
  NEEDED libspwifi_manager.so.1
  NEEDED libspnetwork_manager.so.1
  NEEDED libnetwork_pps.so.1

readelf -d virtual/spapp-root/lib/module/libbluetoothmodule.so
  NEEDED libapis.so.1
  NEEDED libspbluetooth.so
```

启动日志确认模块加载：

```text
error-presetservicefailed.log:1790  /application/lib/module/libbluetoothmodule.so isOn: true
error-presetservicefailed.log:1791  module name: "...libbluetoothmodule.so" load success!
error-presetservicefailed.log:1849  [bluetoothmodule] initial line: 2700 run
error-presetservicefailed.log:1936  [bluetoothmodule] bluetoothinit success!!
```

### 4.2 蓝牙调用链图

```mermaid
flowchart TD
    A["Launcher / Qt HMI"] --> B["libbluetoothmodule.so<br/>BlueToothModuleImpl"]
    B --> C["libapis.so.1"]
    B --> D["libspbluetooth.so<br/>BpBlueTooth / BpBlueToothImpl"]
    C --> D
    D -->|"Binder: com.sunplus.IBlueTooth<br/>service: spbluetooth"| E["servicemanager"]
    E --> F["libbluetooth_service.so<br/>SPBlueToothImpl"]
    F --> G["libbt-ipc.so<br/>BleGattMgr_* / BTSrv_Gatt*"]
    G --> H["gocsdk / GBTS / Feasycom stack"]
    H --> I["libbt_transport.so<br/>BtUart_setBaudRate / read / write"]
    I --> J["/dev/ttyS2 · UART2 H5"]
    H --> K["/dev/goc_serial<br/>virtual serial"]
```

关键符号：

```text
nm -D --defined-only virtual/spsdk-root/lib/libspbluetooth.so
  _ZN4spbt11BpBlueTooth25bleGattMgr_StartDiscoveryEj
  _ZN4spbt11BpBlueTooth18bleGattMgr_ConnectEjPNS_7_BTAddrEjj
  _ZN4spbt11BpBlueTooth20bleGattMgr_WriteDataEjtijPht
  _ZN4spbt11BpBlueTooth22bleGattMgr_regGattUuidEhPhi
  _ZN4spbt11BpBlueTooth29bleGattMgr_getConnectionStateEjPNS_7_BTAddrEPNS_19BLEGattConnectStateE

strings virtual/spsdk-root/lib/libspbluetooth.so
  com.sunplus.IBlueTooth
  com.sunplus.IBlueToothCallback
  spbluetooth
```

server 侧：

```text
nm -D --defined-only virtual/spsdk-root/lib/libbluetooth_service.so
  _ZN4spbt32BlueToothIBinderOperationFactory14getServiceNameB5cxx11Ev
  _ZN4spbt9BlueTooth25bleGattMgr_StartDiscoveryEj
  _ZN4spbt9BlueTooth18bleGattMgr_ConnectEjPNS_7_BTAddrEjj
  _ZN4spbt9BlueTooth20bleGattMgr_WriteDataEjtijPht

strings virtual/spsdk-root/lib/libbluetooth_service.so
  spbluetooth
  com.sunplus.IBlueTooth
  com.sunplus.IBlueToothCallback
  com.sunplus.IBlueToothDataReceiver
```

底层 GATT/IPC：

```text
strings virtual/spsdk-root/lib/libbt-ipc.so
  BleGattMgr_regGattCallback
  BleGattMgr_StartDiscovery
  BleGattMgr_Connect
  BleGattMgr_Disconnect
  BleGattMgr_WriteData
  BleGattMgr_getConnectionState
  BleGattMgr_SetEventMask
  BTSrv_GattaddPrimaryService
  BTSrv_GattaddCharacService
  BTSrv_GattaddDescripService
  BTSrv_GattWriteData
  AT+GATTUUID
  AT+GATTSEND
  /dev/goc_serial
```

重要辨析：

- `bleGattMgr_*` / `BleGattMgr_*` 含扫描、连接、断连、写、连接态、事件掩码，偏 **central/client** 能力。
- `BTSrv_GattaddPrimaryService` / `addCharacService` / `addDescripService` 偏 **peripheral/server** 能力。
- HMI 模块中可见 `bleGattResponseToAppResult`，说明响应经回调回到 Qt 层；但未发现单独 `GattReadData` / `GattNotify` 导出，Read/Notify 的精确 ABI 仍需动态取证。

### 4.3 Wi‑Fi 调用链图

```mermaid
flowchart TD
    A["Launcher / Qt HMI"] --> B["libapis.so.1"]
    B --> C["libspwifi_manager.so.1"]
    B --> D["libspnetwork_manager.so.1"]
    C -->|"Binder: wifi.accessory.manager"| E["networkmanager"]
    D -->|"Binder: network.accessory.manager"| E
    E --> F["nw_control / startup_wifiap_p2pl.sh"]
    E --> G["libwpa_cli.so"]
    E --> H["wpa_supplicant · /var/run/wpa_supplicant/"]
    E --> I["hostapd · /var/run/hostapd/"]
    E --> J["udhcpd · /media/flash/nvm/udhcpd.leases"]
    H --> K["wlan0 · nl80211 · cfg80211"]
    I --> K
    J --> K
    K --> L["spsdc.ko mode=2 → SDIO PHY"]
    L --> M["8821cs.ko / 8733bs.ko"]
```

`libspwifi_manager.so.1.12.4` 的 `nm -D` 关键导出：

```text
_ZN9spnetwork17SPWifiManagerImpl13enableWifiP2pERKNSt7__cxx1112basic_string...
_ZN9spnetwork17SPWifiManagerImpl13startP2pGroupERKNSt7__cxx1112basic_string...i
_ZN9spnetwork17SPWifiManagerImpl10p2pConnectERKNSt7__cxx1112basic_string...
_ZN9spnetwork17SPWifiManagerImpl13staScanERKNSt7__cxx1112basic_string...
_ZN9spnetwork17SPWifiManagerImpl15setWifiApConfigERKN7network12SoftapConfigE
```

`readelf -d` 依赖：

```text
NEEDED libwifi_client.so.1
NEEDED libbinder.so
NEEDED libutils.so
```

这与“HMI 通过 Binder 客户端库管理 Wi‑Fi，守护进程再调 wpa/hostapd/udhcpd”的结论一致。

---

## 5. 阶段 4：Purser 接入 BLE GATT 的可行性

### 5.1 独占与共存

| 风险 | 判定 | 证据/推理 |
| --- | --- | --- |
| UART2 是否被原厂占用？ | **是，至少被原厂栈作为物理 BT HCI 通道持有。** | `bluetooth_server`、`gocsdk`、`libbt_transport.so` 均指向 `/dev/ttyS2`；H5 是有状态协商。 |
| 第三方直接 `open('/dev/ttyS2')` | **高风险，不推荐。** | 会破坏 H5 状态、与手机互联/免提/钥匙/BLE HID 争用；`MaxConnectDevice=1`（`bluetooth_config.xml:14`）说明连接资源有限。 |
| BlueZ `org.bluez` 可用？ | **不可用。** | 无 `bluetoothd`、无 `org.bluez`、无 `hci0` 证据。 |
| `AF_BLUETOOTH` HCI socket 可用？ | **未证；不应依赖。** | 私有栈不经 Linux HCI 网络接口暴露；QEMU 也仅 H5 探测。 |
| 并发 BLE 扫描是否安全？ | **不安全。** | 原厂扫描/连接与手机互联共用同一 UART 状态机；需全局串行化。 |

结论：**不能把这套系统当作标准 Linux/BLE 主机来接**。Purser 不应自行发 HCI 命令、不应直接读写 `/dev/ttyS2`、不应期待 BlueZ D-Bus。

### 5.2 接入路线对比

| 方案 | 可行性 | 风险 | 建议 |
| --- | --- | --- | --- |
| A. BlueZ D-Bus | 否 | 栈不存在 | 放弃 |
| B. 直连 UART2 / HCI | 低 | 破坏原厂 H5、手机互联、钥匙/通话 | 放弃 |
| C. Purser 直接链接 `libspbluetooth.so` 调 Binder | 中 | 需系统身份/服务白名单；契约未公开；回调 ABI 未完全取证 | 车机内受控实现可选 |
| D. 经 HaruKaze/JeeTerm 提权代理复用 `spbluetooth` | **高** | 需定义受限命令集与 UUID 白名单 | **推荐** |

推荐 D 的原因：项目已有两条车机侧可信通道——HKTP/1 TCP 10088 与 SSH 22；把 Binder 访问封装在车机侧 helper，可避免把 root/Binder 能力暴露给 Purser，且能统一做排队、冲突检测和审计。

### 5.3 `BleHal` 建议接口与映射

```text
BleHal::init()
  - 绑定 spbluetooth
  - 注册 IBlueToothCallback
  - 建立串行命令队列

BleHal::scan(filter, timeout)
  -> bleGattMgr_StartDiscovery
  <- callback: discovered device

BleHal::connect(addr, addrType, timeout)
  -> bleGattMgr_Connect
  -> bleGattMgr_getConnectionState 做状态确认

BleHal::disconnect(addr)
  -> bleGattMgr_Disconnect

BleHal::write(handleOrUuid, value, withResponse)
  -> bleGattMgr_WriteData
  - 操作前检查原厂手机互联/HFP/A2DP 是否占用

BleHal::read(uuid/handle)
  - 未发现明确 ReadData 导出
  - 暂标为 UNSUPPORTED_UNTIL_PROVEN
  - 需通过 IBlueToothCallback / GATT UUID 注册事件补证

BleHal::subscribe(uuid/handle, onNotify)
  - bleGattMgr_SetEventMask + callback 是候选
  - 未发现明确 Notify 注册导出
  - 需动态取证确认

BleHal::close()
  - 取消扫描、断连、释放 callback、清空队列
```

约束：

1. 全局互斥：扫描/连接/读写/通知注册串行执行。
2. 原厂占用优先：手机互联、HFP/A2DP、BLE HID 活动期间拒绝或排队 Purser 请求。
3. UUID 白名单：只允许 Purser 业务 UUID，禁止改配对、写 NVM、改本地地址等配置类 API。
4. 失败降级：`spbluetooth` 不可用、回调超时、连接态不一致时返回明确错误，不回退到 UART。
5. 日志脱敏：地址与设备名只打长度或哈希，不打完整 MAC。

### 5.4 依赖库与权限

| 依赖 | 作用 |
| --- | --- |
| `libspbluetooth.so` | Binder client 封装；`BpBlueTooth*bleGattMgr_*` |
| `libbinder.so` / `libutils.so` / `libcutils.so` | Binder IPC 基础 |
| `libbluetooth_service.so` | Binder server 实现，服务名 `spbluetooth` |
| `libbt-ipc.so` / `libbt_transport.so` | GATT 私有 API → UART/GBTS 栈 |
| `com.sunplus.IBlueTooth` / `IBlueToothCallback` | 接口与回调契约 |
| root/系统身份或已有提权代理 | 访问私有 Binder 的实际权限要求需在真机确认；不得假定普通用户可直接绑定 |

---

## 6. 可复核命令

### 6.1 本地只读静态命令

```sh
cd <workspace-root>

# BlueZ / HCI 工具负面证据
find virtual -type f \( -name 'bluetoothd' -o -name 'org.bluez*' \
  -o -name 'hciattach' -o -name 'rtk_hciattach' \
  -o -name 'brcm_patchram_plus' \)

# HMI → Binder client
readelf -d virtual/spapp-root/lib/module/libbluetoothmodule.so | grep NEEDED
readelf -d virtual/spapp-root/lib/libapis.so.1 | grep NEEDED
readelf -d virtual/spsdk-root/lib/libspbluetooth.so | grep NEEDED

# GATT client 符号
nm -D --defined-only virtual/spsdk-root/lib/libspbluetooth.so \
  | grep -E 'bleGattMgr_(StartDiscovery|Connect|WriteData|regGattUuid|getConnectionState)'

# 服务名与 Binder interface
strings -a -n 4 virtual/spsdk-root/lib/libbluetooth_service.so \
  | grep -E 'spbluetooth|com\.sunplus\.IBlueTooth'

# 私有 GATT/IPC 与 UART
strings -a -n 4 virtual/spsdk-root/lib/libbt-ipc.so \
  | grep -E 'BleGattMgr_|BTSrv_Gatt|AT\+GATT|/dev/goc_serial'
nm -D --defined-only virtual/spsdk-root/lib/libbt_transport.so | grep BtUart

# Wi-Fi 管理面
strings -a -n 4 virtual/spsdk-root/bin/networkmanager \
  | grep -E 'wpa_supplicant|hostapd|udhcpd|p2p_|accessory\.manager|/var/run'
```

### 6.2 QEMU 只读/实验观测

QEMU 当前只覆盖 H5 芯片探测，不覆盖完整 BLE/GATT：

```sh
# 启动实验模式后查看串口日志（按现有仿真流程启动）
grep -E 'UART2 H5|UART2 HCI 0x1001|VERSION IS|BTLIBCONFIG' /tmp/ui-serial.log
```

预期证据：

```text
UART2 H5 configured (one packet, no CRC)
UART2 HCI 0x1001 -> ...
VERSION IS RG450
BTLIBCONFIG is RG450
```

不得用该结果声称 GATT 已通（`Gemini-Dummy/docs/EMULATION.md:119-120`）。

### 6.3 真机/调试环境最小只读验证

以下均不写配置、不触发连接；`<车机IP>` 为占位符。

```sh
ssh root@<车机IP> 'cat /media/flash/nvm/btlib.ini 2>/dev/null'
ssh root@<车机IP> 'ps | grep -E "bluetooth_server|bt_init_client|gocsdk|networkmanager|wpa_supplicant|hostapd|udhcpd"'
ssh root@<车机IP> 'ls -l /dev/ttyS2 /dev/goc_serial /var/run/wpa_supplicant /var/run/hostapd 2>/dev/null'
ssh root@<车机IP> 'cat /sys/devices/platform/spsdc.0/config 2>/dev/null'
ssh root@<车机IP> 'ip -brief address show wlan0 2>/dev/null || ifconfig wlan0 2>/dev/null'
ssh root@<车机IP> 'dmesg | grep -Ei "8821|8733|spsdc|ttyS2|h5|wlan0" | tail -n 80'
ssh root@<车机IP> 'wpa_cli -p /var/run/wpa_supplicant -i wlan0 status 2>/dev/null'
ssh root@<车机IP> 'hostapd_cli -p /var/run/hostapd -i wlan0 status 2>/dev/null'
```

仅当调试环境装有 BlueZ 工具时做负面确认：

```sh
ssh root@<车机IP> 'command -v hciconfig btmgmt bluetoothctl dbus-send 2>/dev/null'
ssh root@<车机IP> 'hciconfig -a 2>/dev/null; btmgmt info 2>/dev/null'
ssh root@<车机IP> 'dbus-send --system --dest=org.bluez --print-reply / \
  org.freedesktop.DBus.ObjectManager.GetManagedObjects 2>/dev/null || echo "no org.bluez"'
```

若服务工具存在，可只读确认 Binder 服务注册：

```sh
ssh root@<车机IP> 'service list 2>/dev/null | grep -E "spbluetooth|network|wifi"'
```

---

## 7. 边界与未决项

1. **未实车动态抓包**：本报告的 GATT Read/Notify 映射基于静态符号，未证明运行时回调语义。
2. **QEMU 仿真边界**：`wlan0` 在 QEMU 中是改名隧道接口，wpa_supplicant 无法初始化；SDIO PHY 未绑定；BLE 仅 H5 探测（`EMULATION.md:119-120`）。
3. **服务权限未证**：`spbluetooth` 是否允许第三方 UID 绑定、是否需 sepolicy/system UID，需真机只读探查或 OEM SDK 证据。
4. **P2P 接口命名**：未发现 `p2p0`；`p2p_no_group_iface=1` 更像 group 复用 `wlan0`，但不能替代真机 `ip link` 确认。
5. **Purser 侧实现仍未落地**：本文件只给方案与门禁；未新增 Binder 客户端代码、未改车机服务、未在实车验证。

---

## 8. 最终建议

- **路线**：Purser `BleHal` 经 HaruKaze/JeeTerm 提权代理访问 `spbluetooth` Binder；禁止 BlueZ、禁止直连 UART/HCI。
- **首版能力**：scan / connect / disconnect / write / connection state；read / notify 标为待动态取证。
- **安全门禁**：全局串行化、UUID 白名单、原厂连接优先、失败不回退 UART、日志脱敏。
- **验证顺序**：本地静态符号核验 → QEMU H5 负/正对照 → 真机只读进程/节点/服务查询 → 车机侧代理最小闭环 → 再考虑 Purser 集成。
