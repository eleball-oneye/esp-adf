# clawbot BLE HID（HOGP）实现说明

本文记录 clawbot 固件当前使用的 BLE HID 架构、配对策略、配置协议与已知问题，便于后续维护。

## 1. 协议栈与服务结构

- 协议栈：**NimBLE**（`CONFIG_BT_NIMBLE_ENABLED=y`，Bluedroid 关闭）
- HID 服务：Espressif 官方 **`esp_hidd`**（HOGP Device），不再手写 GATT 表
- 服务列表（按注册顺序）：

| 服务 | UUID | 说明 |
|---|---|---|
| HID | `0x1812` | `esp_hidd_dev_init()` 注册 |
| Battery | `0x180F` | NimBLE `ble_svc_bas_init()`，`0x2A19` 电量 |
| Vendor Config | `0xFFF0` | 自定义，特征 `0xFFF1`（Read / Write / Write No Rsp） |

> 所有服务必须在 **host sync 之前**注册（`nimble_port_freertos_init()` 之前）。
> 在 `on_sync()` 里注册会返回 0 但服务不进入 GATT 表（`ble_gatts_find_svc` 返回 ENOENT）。

## 2. 广播

```
Adv:  Flags + 16-bit UUID 0x1812 + Appearance 0x03C2 (Mouse)
ScanRsp: Complete Local Name "clawbot-mouse"
Interval: 32–48 ms (fast)
```

`own_addr_type` 使用公共地址（板载 MAC），**不要**用每次上电随机的静态地址——否则 Windows/手机上的配对记录会全部失效。

## 3. 配对与绑定

```c
sm_io_cap = NO_IO;    // Just Works，无 PIN
sm_bonding = 1;       // 保存密钥到 NVS
sm_mitm = 0;          // 不做 MITM，避免弹出 PIN 框
sm_sc = 1;            // 支持 LE Secure Connections
```

- 密钥持久化：`ble_store_config_init()` + `CONFIG_BT_NIMBLE_NVS_PERSIST=y`
- 容量：`CONFIG_BT_NIMBLE_MAX_BONDS=8`、`CONFIG_BT_NIMBLE_MAX_CCCDS=16`
- **不要**在 `BLE_GAP_EVENT_REPEAT_PAIRING` 里自动删除旧绑定：
  Windows 每次连接都会触发该事件，删除会导致“连接—断开”无限循环。
- 换机/清绑定：串口命令 `ble forget`（清空全部绑定）
- 断电、复位、重新烧录（不擦 NVS）**不会**清绑定

## 4. 配置协议（App → 固件，`0xFFF0/0xFFF1`）

写入（3 字节）：

```
01 <gain_lo> <gain_hi>   灵敏度 ×10，范围 5–100（0.5×–10.0×）
02 <action>              右键行为 0=返回 1=长按 2=不发送
```

读取（3 字节，连接后 App 自动读取）：

```
[gain_lo, gain_hi, action]
```

持久化：写入后立即写入 NVS（命名空间 `clawbot`，键 `gain` / `action`），上电 `cfg_load()` 恢复并应用到运行参数。

## 5. 电量

- 上报：`esp_hidd_dev_battery_set()` → NimBLE BAS
- 连接建立时主动上报一次，避免主机缓存旧值
- 无电池（USB 供电，ADC 读到 0）时上报 **100%**；电池供电时上报实测百分比

## 6. 已知问题

### 6.1 电池供电时静止漂移

现象：拔掉 USB、改 3.7 V 电池供电后，设备静止时光标仍持续移动（PC 与手机一致）。

排查方向：

1. 上电自动零偏校准（`imu_recalibrate()`）在电池供电下的收敛情况；
2. `motion.c` 的静止判定阈值（`STILL_GYRO_DPS`、`STILL_ACC_*`）是否过严，导致零偏跟踪从未触发；
3. 运行中零偏跟踪的收敛速度（`BIAS_TRACK_ALPHA`）。

当前已放宽：`STILL_GYRO_DPS=15`、`STILL_SAMPLES=5`、`BIAS_TRACK_ALPHA=0.10`、加速度窗口 0.85–1.15 g，并把上电校准等待延长到 1.5 s（需重新烧录验证）。

### 6.2 电量显示

部分 Windows 版本会缓存电量值，需断开重连或重新配对后刷新。

## 7. 串口命令

| 命令 | 作用 |
|---|---|
| `ble on` / `ble off` | 开关 BLE |
| `ble status` | 输出 `EVT,ble,<enabled>,<connected>,<last_disconnect_reason>` |
| `ble forget` | 清空所有绑定 |
| `csv on` / `csv off` | CSV 数据流开关 |
| `cal` | 手动陀螺零偏校准 |

断开原因码为 HCI 错误 + `0x200` 基址，例如 `531 = 0x213` → `0x13`（Remote User Terminated）。
