# bedrail-GAW02 · 床护栏网关（ESP32-S3-A7670E-4G / 4G 上行 + 喇叭播报）

> 本工程从 `bedrail-GAW01` 复制而来，复用其业务逻辑（BLE 中心接子设备、`child.pair`、
> `sub.*` 上报、影子/`status`、creds 分区一机一密、BLE 配网协议）。与 GAW01 的差异：
> **① 上行由 Wi-Fi 换成 A7670E 4G（AT + PPPoS）；② 新增「围栏被解锁」喇叭播报；
> ③ 2026-12-08 新增摄像头局域网预览（SoftAP + MJPEG，见 §5）。**

---

## 1. 硬件事实（微雪 ESP32-S3-A7670E-4G）

| 项 | 值 |
| --- | --- |
| 主控 | ESP32-S3R8（16 MB flash + 8 MB **Octal** PSRAM） |
| 模组 | A7670E-FASE，固件 `A011B05A7670M7_F` |
| ESP↔模组 UART | UART1：TX=GPIO18 → 模组 RXD；RX=GPIO17 ← 模组 TXD，115200 8N1 |
| 喇叭/咪头 | 直接接 A7670E 模拟音频脚；ESP32 侧无 I2S/DAC 通路 |
| SIM | 需插卡；`AT+CPIN?` 应为 READY |
| 供电 | SW2 拨码第 4 位控 4G 模组供电 |
| 串口 | Type-C 经 CH343P → COM11 |

> ⚠️ 喇叭只能由模组自己发声，ESP32 没有音频通路到喇叭。

---

## 2. 架构

```text
子设备(床护栏传感器) ──BLE v5 广播(TLV)──► ESP32-S3
                                          │ oneye-link-sdk（central / 仅 BLE）
                                          ├─► gw_adv.c → gw_child.c → event/up sub.telemetry
                                          │      └─► gw_announce.c（TLV 0x57 1→0）
                                          ▼
                                    oneye-dev-sdk（TLS/MQTT） ── 4G PPPoS ──► mqtt.oneye.me:18886
                                                                              │
                                                                              └─► 喇叭「围栏被解锁」
```

`main/` 模块：`net_4g.c`（AT/PPPoS/断线重拨/AT 会话仲裁）、`wifi_prov.c`（4G 版收敛点）、
`gw_announce.c`（霍尔 1→0 → TTS）、`gw_adv.c`/`gw_child.c`（子设备）、`camera_lan.c`（摄像头预览）。

---

## 3. 构建与烧录（ESP-IDF 5.5.5）

```powershell
. E:\esp\esp-idf-5.5.5\export.ps1
$env:ADF_PATH = "<repo>\embedded\esp-adf"
cd <repo>\embedded\esp-adf\examples\oneye\bedrail\bedrail-GAW02
idf.py set-target esp32s3
idf.py build
idf.py -p COM11 -b 460800 flash monitor
```

本机常用包装脚本：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File C:\Users\EDY\AppData\Local\Temp\idfrun2.ps1 -Cmd "build"
powershell -NoProfile -ExecutionPolicy Bypass -File C:\Users\EDY\AppData\Local\Temp\idfrun2.ps1 -Cmd "-p COM11 -b 460800 flash"
```

分区表 `partitions-16mb.csv`（creds 偏移与 GAW01 一致 = 0x300000）；`sdkconfig.defaults.esp32s3`
开 Octal PSRAM；`sdkconfig.defaults.esp32s3.mem` 收敛 BLE/4G 内存。

---

## 4. 喇叭播报（TLV 0x57 1→0）

子设备 TLV `0x57` 由「有磁(1)」→「无磁(0)」时，经 `gw_announce` 任务借 `net_4g_at_window`
挂起 PPP，发 `AT+CTTS` 让 A7670E 播「围栏被解锁」，随后恢复 PPP。台面自检：
`CONFIG_ONEYE_GAW02_ANNOUNCE_BENCH_TEST=y`（量产必须关）。

---

## 5. 摄像头局域网预览（2026-12-08 新增；本期不上云）

### 5.1 能力与边界

- 板：**ESP32-S3-A7670E-4G V2.0 + OV5640**（CAM 拨码必须 ON；24pin FPC）。
- 设备开 **SoftAP**：`ONEYE-CAM` / WPA2 `oneye1234` / `192.168.71.1` / 信道 6。
- HTTP `:81`：`GET /stream`（MJPEG）、`GET /snapshot.jpg`、`GET /api/camera/status`、`GET /`。
- **只做局域网**：⛔ 不声明 `video.live`、⛔ 不新增云端 topic/影子键。
- App 侧：设备列表「放大卡片」内嵌预览（`mobile/Android/feature-provisioning/.../CameraPreviewSection.kt`）。

### 5.2 构建开关（`main/Kconfig.projbuild`）

| 配置 | 缺省 | 说明 |
| --- | --- | --- |
| `CONFIG_ONEYE_GAW02_CAM_ENABLE` | `y` | 总开关 |
| `CONFIG_ONEYE_GAW02_CAM_BOARD_V2` | `y` | V2=39/42/41/46；V1=34/36/35/37（V1 须同时改 QSPI PSRAM） |
| `CONFIG_ONEYE_GAW02_CAM_AP_SSID` / `_PASSWORD` | `ONEYE-CAM` / `oneye1234` | 仅本期联调；量产一机一密 |
| `CONFIG_ONEYE_GAW02_CAM_HTTP_PORT` | `81` | |
| `CONFIG_ONEYE_GAW02_CAM_START_DELAY_MS` | `8000` | 让 4G/BLE 先收敛；AP 常开但摄像头按需 |
| `CONFIG_ONEYE_GAW02_CAM_FRAMESIZE_*` | QQVGA | 内存约束下取 160×120 |
| `CONFIG_ONEYE_GAW02_CAM_JPEG_QUALITY` | `12` | 0..63 |
| `CONFIG_ONEYE_GAW02_CAM_XCLK_MHZ` | `20` | 10..40 |

### 5.3 真机踩坑（非常关键）

1. **`esp_camera_set_psram_mode(true)` 必须在 `esp_camera_init()` 之前**：本固件内部最大连续块
   仅 ~3.5 KB，否则 30 KB 内部 DMA 分配失败，摄像头永远起不来。
2. **RGB565 优先**：OV5640 在本板 JPEG 直出会 `NO-EOI`；`cam_start()` 固定先 RGB565，
   只有 RGB565 起不来才试 JPEG。
3. **PSRAM**：`CAMERA_FB_IN_PSRAM` + `fb_count=2` + `grab_mode=LATEST`；V2 引脚避开 33..37。
4. **单客户端**：同一时刻只允许一路 `/stream`；流期间状态/单帧端点可能被长连接占住。
5. **Wi-Fi 配置坑**：`CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y` 会让 AP 崩在
   `ieee80211_hostap_attach`；Wi-Fi TX 必须动态缓冲（静态 16 个 ⇒ `esp_wifi_init` NO_MEM）。
6. **httpd**：`max_open_sockets=5`、`stack_size=4096`，且 httpd 必须在摄像头 init 之后创建。

### 5.4 按需预览（AP 常开，摄像头按需）

AP 在 8 s 常开；摄像头 + httpd **只在手机连上 AP 且云链路已就绪（约 55 s）后启动**，
手机断开即停摄像头/httpd（AP 保留）。这样 BLE/云初始化时不会和摄像头抢内部 RAM，
手机下次连上可再次启动，**不需要重启设备**。控制任务每 500 ms 查
`esp_wifi_ap_get_sta_list()`，不依赖可能早于 handler 注册的 `AP_STACONNECTED` 事件。
实测：手机连上 → 2 s 内出帧；断开再连 → 第二次 `摄像头出帧 OK`。

> ✅ `cloud-start` 内存闸门：AP 常开版在 link init 前预留 **12 KB 内部 RAM**、cloud-start
> 前释放 ⇒ 实测 `free=29667 B / largest=12288 B`、`cloud_link_up=1`，60 s 后不重启
> （`main.c` 的 `s_cloud_reserve`；不是降低闸门阈值）。

### 5.5 验证

串口应出现：

```text
I (9xxx) cam_lan: ★ SoftAP 已启动：SSID=ONEYE-CAM … IP=192.168.71.1 信道=6
I (48xxx) gaw02: 内存闸门：通过（free=29667 B / largest=12288 B；cloud_link_up=1）
I (58xxx) cam_lan: ★ 手机连上 SoftAP ⇒ 按需启动摄像头 + httpd
I (59xxx) cam_lan: 摄像头出帧 OK：OV5640 PID=0x5640 160x120 fmt=rgb565 len=38400
```

PC/手机连 `ONEYE-CAM` 后：

```powershell
curl.exe http://192.168.71.1:81/api/camera/status
curl.exe -o snap.jpg http://192.168.71.1:81/snapshot.jpg
```

实测：snapshot 200 / 1349 B / 160×120；`/stream` 5 s 71 帧（≈14 fps）；断开再连会再次出帧。

详细方案、App 链路与云端规划见
[`docs/Iot-platform/摄像头局域网取流与云端规划.md`](../../../../../../docs/Iot-platform/摄像头局域网取流与云端规划.md)。

---

## 6. 台面模式（调试）

`CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK=y` 时，无凭据可起 BLE 扫描，串口打印每帧
`[bench-adv]`；开机 8 s 注入一次 `bench-inject 1→0` 自证播报链路。量产必须关。
