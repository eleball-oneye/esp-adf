/*
 * main.c —— bedrail/gateway 固件入口（ESP32-C6-GEEK，复制自 thermometer-t31）
 * =============================================================================
 *   CONFIG_ONEYE_T31_ROLE_GATEWAY（默认） = COM3 网关，甲型 OY-GAW-01：
 *       App BLE 配网 → 拿 creds 分区的一机一密 → 上云（影子/status）→ **释放 NimBLE**
 *       → oneye-link-sdk 重建 NimBLE 作**中心**连床护栏子设备（T31-xxxx）
 *       → 用 sub.telemetry 代传霍尔状态 hallState。
 *   CONFIG_ONEYE_T31_ROLE_SUBDEV          = 源码兼容保留（本工程不构建；子设备见 ../sensor）
 *
 * ★ 床护栏与 thermometer-t31 的唯一行为差异在 gw_child.c：
 *   子设备 `cmd=0x03` 通用 TLV 帧不再只缓存等温度帧，而是**单独**成为一条
 *   sub.telemetry（床护栏没有温度传感器）。云端 decodeT31 解 0x57 → hallState。
 *
 * ★ 网关启动序列（逐条对应 devkitc_oneye 的甲型口径，**去掉板级自检/摄像头/音频**）：
 *   app_main
 *     ① NVS init（+ erase 重试）
 *     ② boot_identity_report()        —— 广播身份 + creds 分区是否可用（只读，不决定行为）
 *     ③ ready_worker_start()          —— 8192 栈任务，入网后的**重活**都在它里面
 *     ④ wifi_prov_set_ready_cb(on_wifi_ready) / set_disconnected_cb(on_wifi_disconnected)
 *     ⑤ key_gate_start()              —— BOOT 长按 3 s = 忘记 WiFi + `esp_restart()`
 *     ⑥ wifi_prov_boot()              —— NVS 凭据优先，否则起 BLE 配网通道
 *   入网（IP_EVENT_STA_GOT_IP → wifi_prov.c → ready_cb）：
 *     on_wifi_ready（**sys_evt**）只做两件常数级动作：停广播 + `xTaskNotifyGive(wifi_ready)`
 *     wifi_ready_work（8192 栈）：
 *       ① wifi_prov_ble_deinit_after_provisioned()  —— **释放 NimBLE 整栈**（阻塞动作，必须在本任务）
 *       ② sntp_boot_sync()                          —— 严格 TLS 需"先有钟再建链"（失败仅 WARN）
 *       ③ xTaskCreate(cloud_start_task, 6144)
 *     cloud_start_task：
 *       creds 分区（**甲型无分区/坏 = 不联网，fail-closed**）→ base_init/set_caps →
 *       event_init（`event/up` 通道）+ 起 gw_child 任务 → base_start →
 *       上报初始影子 → **BLE 移交**（oneye_link_init 重建 NimBLE 作中心）→
 *       恢复云端下发的档案 → 起 stats_task
 *
 * ★ 子设备（用户 2026-10-23 裁定：独立实体，网关代传）见 gw_child.c：
 *   云端 `command/down` 下发 `child.pair` → 档案运行时注册 + 绑定落 NVS；
 *   子设备事件 → `event/up` 的 `sub.online` / `sub.offline` / `sub.telemetry` / `sub.error`。
 *   ⛔ 网关影子**只含网关自身键**（firmwareVersion/model/power+credSource），不塞子设备数据。
 *
 * ★ BLE 双角色移交（本工程的硬顺序，⛔ 不能换序）：
 *     peripheral（SDK 配网 GATT）──deinit 整栈──► central（link-sdk 扫描/连 T31）
 *   link-sdk **没有 stop/deinit** ⇒ 「重新配网」一律 = 清 NVS Wi-Fi 凭据后 `esp_restart()`
 *   （BOOT 长按就是这条路径，⛔ 不新增 SDK API、⛔ 不在运行期反切回 peripheral）。
 * =============================================================================
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/select.h>

/* 12d 的裸 TCP 探测（绕过 SDK/TLS，直接验证到云端的 TCP 三次握手） */
#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#if CONFIG_ONEYE_T31_ROLE_GATEWAY
static const char *TAG = "t31gw";
#else
static const char *TAG = "t31sub";
#endif

/* ============================================================================
 * 0. 共享：NVS 初始化（**两个角色都要**；NimBLE 的 bonding store / SDK 的持久化面都依赖它）
 *    ⚠️ 本函数**必须定义在角色分派之前** —— 否则子设备构建会报
 *       `implicit declaration of function 'boot_nvs_init'`（本工程实测踩到过一次）。
 * ============================================================================ */
static esp_err_t boot_nvs_init(void)
{
    esp_err_t err = nvs_flash_init();

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 需要擦除（%s）⇒ erase 后重试", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    return err;
}

#if CONFIG_ONEYE_T31_ROLE_GATEWAY

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "oneye_dev_sdk.h"      /* → oneye_dev_base.h / oneye_dev_types.h */
#include "oneye_dev_creds.h"    /* creds 分区：load / apply / is_absent / state_json */
#include "oneye_link.h"         /* link-sdk：中心侧接入（⛔ 不含 oneye_dev_link.h，见头文件） */
#include "oneye_link_profile.h"
#include "oneye_link_tlv.h"

#include "adv_identity.h"       /* 身份的**唯一**读取点（creds 的 node_id / sn） */
#include "oneye_status_period.h"/* 机型 → status/up 周期 H（与 cloud 机型配置同源） */
#include "sntp_boot.h"
#include "wifi_prov.h"          /* Wi-Fi 生命周期 + 入网后**唯一收敛点** */
#include "wifi_prov_ble.h"      /* BLE 配网通道；配网后 deinit 整栈 */
#include "board_key.h"          /* Korvo-2(DU1906) 板载 ADC 按键（任意键长按 ≥3 s = 重新配网）；C6-GEEK 走 BOOT(GPIO9) */
#include "prov_boot.h"          /* 长按 → 请求下次启动进入 BLE 配网广播（RTC 保留标志） */
#include "board_lcd.h"          /* C6-GEEK 板载 ST7789 简易 GUI（温度 + WiFi 图标），⛔ 不引 LVGL */
#include "gw_child.h"
#include "gw_adv.h"           /* 子设备绑定（child.pair/unpair）+ sub.* 事件上报 */

#else  /* ======== 子设备角色：只依赖 NimBLE 外设模拟器 ======== */
#include "t31_sim.h"
#include "gnss_atgm336x.h"     /* ATGM336H-5N（UART1 NMEA）—— 仅 CONFIG_ONEYE_GNSS_ENABLE 时有实现 */
#endif /* CONFIG_ONEYE_T31_ROLE_GATEWAY（头文件分派） */

#if CONFIG_ONEYE_T31_ROLE_GATEWAY

#include "esp_wifi.h"

/* ============================================================================
 * 0b. 板载屏 UI 的**状态快照**（2026-10-25 用户要求：屏上显示温感温度 + WiFi 状态）
 *
 * 线程模型（与 gw_child 同一条纪律）：写侧只有 SDK 回调 / link 回调（`volatile` 标量赋值，
 * 无锁、无阻塞）；读侧只有本工程的 `lcd_ui_task`。⛔ 不在这里做任何解码/格式化（格式化在
 * board_lcd 里，且只在 UI 任务上下文）。
 * ============================================================================ */
static volatile bool s_ui_sub_online;
static volatile bool s_ui_has_temp;
static volatile int  s_ui_temp_centi;
static volatile int  s_ui_battery = -1;
/* 2026-11-02〔多子设备霍尔聚合〕每台子设备各自保留最近一次 0x57：
 *   · 没有任何子设备在保鲜窗口内报过 hallState ⇒ -1（屏上 "--"）
 *   · 任意一台报 0（无磁/打开）           ⇒ 0（开锁图标）
 *   · 其余（至少一台报 1）                 ⇒ 1（闭锁图标）
 *   不能再用一个全局 s_ui_hall —— 多台子设备会互相覆盖，最后一条决定屏幕。 */
#define UI_HALL_SLOTS 8
typedef struct {
    bool    used;
    char    addr[32];
    int8_t  state;
    int64_t ms;
} ui_hall_slot_t;
static ui_hall_slot_t s_ui_halls[UI_HALL_SLOTS];
static portMUX_TYPE   s_ui_hall_mux = portMUX_INITIALIZER_UNLOCKED;
/* 兼容旧日志字段：仅表示“聚合结果”，由 ui_hall_snapshot() 统一计算。 */
static volatile int  s_ui_hall = -1;
/* ── 2026-10-26〔分帧属性各自保鲜〕T31 温度/电量/定位分别在不同帧里到达（温度 cmd=0x01、
 *    电量 0xB1、定位 0x02）。每个属性**各自**粘性更新 + 各自保鲜窗口：
 *      · 帧里没带该属性 ⇒ ⛔ 不清值（保留上次）；
 *      · 超过保鲜窗口没再收到 ⇒ 视为未知（屏上回到 "--" / "--%"）；
 *      · 子设备离线 ⇒ 全部立即回到未知（用户口径：断开后要回到 --%）。
 *    这样"某帧只带温度"不会把电量清掉，反之亦然。 */
static volatile int64_t s_ui_temp_ms;
static volatile int64_t s_ui_batt_ms;
static volatile int64_t s_ui_hall_ms;
/* 保鲜窗口（ms）：温度帧 2 s 一帧 ⇒ 15 s 足够宽松；电量为低频帧 ⇒ 给 10 分钟；
 *   霍尔帧 2 s 一帧（本仓子设备每周期发 0x03）⇒ 与温度同档 15 s。 */
#define UI_TEMP_TTL_MS  (15 * 1000)
#define UI_BATT_TTL_MS  (10 * 60 * 1000)
#define UI_HALL_TTL_MS  (15 * 1000)

/* 记一台子设备的最近一次 hallState（0x57）；addr 为空则丢弃。 */
static void ui_hall_note(const char *addr, int state)
{
    if (addr == NULL || addr[0] == '\0' || state < 0 || state > 1) {
        return;
    }
    const int64_t now = esp_timer_get_time() / 1000;
    taskENTER_CRITICAL(&s_ui_hall_mux);
    int slot = -1;
    int free_slot = -1;
    int oldest = 0;
    for (int i = 0; i < UI_HALL_SLOTS; i++) {
        if (!s_ui_halls[i].used) {
            if (free_slot < 0) {
                free_slot = i;
            }
            continue;
        }
        if (strcmp(s_ui_halls[i].addr, addr) == 0) {
            slot = i;
            break;
        }
        if (s_ui_halls[i].ms < s_ui_halls[oldest].ms) {
            oldest = i;
        }
    }
    if (slot < 0) {
        slot = (free_slot >= 0) ? free_slot : oldest;
    }
    s_ui_halls[slot].used = true;
    (void)snprintf(s_ui_halls[slot].addr, sizeof(s_ui_halls[slot].addr), "%s", addr);
    s_ui_halls[slot].state = (int8_t)state;
    s_ui_halls[slot].ms = now;
    taskEXIT_CRITICAL(&s_ui_hall_mux);
}

/* 子设备离线：只清这一台；addr 为空（总线离线）则全部清。 */
static void ui_hall_clear(const char *addr)
{
    taskENTER_CRITICAL(&s_ui_hall_mux);
    for (int i = 0; i < UI_HALL_SLOTS; i++) {
        if (!s_ui_halls[i].used) {
            continue;
        }
        if (addr == NULL || addr[0] == '\0' || strcmp(s_ui_halls[i].addr, addr) == 0) {
            s_ui_halls[i].used = false;
            s_ui_halls[i].state = -1;
            s_ui_halls[i].ms = 0;
        }
    }
    taskEXIT_CRITICAL(&s_ui_hall_mux);
}

/* 聚合：没有新鲜 hallState ⇒ -1；任意一台 0 ⇒ 0；否则至少一台 1 ⇒ 1。 */
static int ui_hall_snapshot(int64_t now)
{
    int result = -1;
    taskENTER_CRITICAL(&s_ui_hall_mux);
    for (int i = 0; i < UI_HALL_SLOTS; i++) {
        if (!s_ui_halls[i].used || s_ui_halls[i].state < 0 ||
            (now - s_ui_halls[i].ms) > UI_HALL_TTL_MS) {
            continue;
        }
        if (s_ui_halls[i].state == 0) {
            result = 0;   /* 任意一台打开 ⇒ 未锁 */
            break;
        }
        result = 1;       /* 至少一台闭合，且没有打开 */
    }
    taskEXIT_CRITICAL(&s_ui_hall_mux);
    s_ui_hall = result;   /* 仅诊断日志兼容，不参与显示判定 */
    s_ui_hall_ms = now;
    return result;
}
static volatile bool s_ui_cloud_up;
static char          s_ui_model[32] = "T31";   /* link 事件里整体覆盖写，UI 侧只读（长度对齐 evt->model） */

/* 任务规格（栈字节数）：8 KB 是 devkitc 实测"sys_evt 溢出"的根治值，⛔ 不要压小 */
#define GW_READY_TASK_STACK 8192
#define GW_READY_TASK_PRIO  5
#define GW_CLOUD_TASK_STACK 6144
#define GW_CLOUD_TASK_PRIO  4
#define GW_STATE_TASK_STACK 4096
#define GW_STATE_TASK_PRIO  4
/* 统计任务只做日志（一次性读 link 统计 + 逐子设备打印），不碰 TLS/NVS/JSON。
 * 2026-12-02〔内部 RAM 裁剪第一批〕：4096 → 2048。
 *   旧值逐字留痕（⛔ 不抹）：`#define GW_STATS_TASK_STACK 4096`
 *   加 HWM 留证（见 stats_task 每个 30 s tick）；余量不足 ⇒ 回退 4096 并报告。
 * 🔴 2026-12-02〔第二批实测回退 4096〕：第一批没等到这一天 —— 当时内存闸门从没过，
 *   stats 任务在 cloud-start 后**创建失败**（日志 `统计任务创建失败`），所以 2048 的
 *   栈从未真正跑满；第二批把闸门抬过 12288/6144 后 stats 任务真的起来了，
 *   5/5 冷启动在 ~41–43 s 撞 `***ERROR*** A stack overflow in task gw_stats`
 *   （rst:0xc 重启；2048 B 装不下浮点 printf + 逐子设备打印）。
 *   旧值逐字留痕（⛔ 不抹）：`#define GW_STATS_TASK_STACK 2048`
 *   ⇒ 回填 4096（多占 2 KB；cloud-start 仍有 16.7 KB，闸门 12288/6144 不受影响）。 */
#define GW_STATS_TASK_STACK 4096
#define GW_STATS_TASK_PRIO  3

/* BOOT 键（ESP32-S3 板上 GPIO0，低有效、有外部上拉；同时是 strapping 脚 ⇒ 只在启动后读） */
#define GW_BOOT_GPIO        GPIO_NUM_0
#define GW_KEY_HOLD_MS      3000u   /* 长按阈值：3 s ⇒ 忘记 WiFi + 重启（破坏性动作，⛔ 不要缩短） */
#define GW_KEY_POLL_MS      50u

/* 影子 state 的 JSON 上限（temperature/battery/rssi/model/power + 余量） */
#define GW_STATE_MAX        224

/* ============================================================================
 * 1. 网关：诊断读数（`[res]`）—— 沿用 devkitc_oneye / korvo2_oneye 的口径
 *
 * 为什么保留阶段标签：多处读数没有标签就分不清"哪一刻的量"。本工程四处：
 *   pre-prov（配网与 NimBLE 之前）/ ble-ready（已起栈未入网）/
 *   pre-ble-deinit / post-ble-deinit（释放 NimBLE 前后，差额 = 回收量）。
 * 关键量是 `largest_internal_block`：任何 ≥8 KB 的新任务栈都要**连续**内部块。
 * ⛔ 只为读数新增常驻任务/定时器（本函数只读 heap_caps_*、不阻塞、不分配）。
 * ============================================================================ */
static void res_report(const char *phase)
{
    ESP_LOGI(TAG, "[res] phase=%s free_internal=%u B / largest_internal=%u B / free_psram=%u B",
             phase,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

/* ============================================================================
 * 2. 开机自证：身份（creds 分区两串）+ 云端点 + 周期 H
 *
 * ⚠️ 本函数**只读**、⛔ 不决定任何行为（连不联网由 cloud_start_task 判）。
 *    node_id = **激活码（私密）**、sn = **公开**；两者⛔ 不得互推（adv_identity.h）。
 * ============================================================================ */
static void boot_identity_report(void)
{
    adv_identity_t ids;
    adv_identity_status_t why = ADV_IDENTITY_ERR_CREDS;
    adv_identity_status_t st;
    oneye_dev_creds_t probe;
    oneye_dev_sdk_err_t rc;
    uint16_t h_s = ONEYE_STATUS_INTERVAL_SEC();

    memset(&ids, 0, sizeof(ids));
    st = adv_identity_load_ex(&ids, &why);

    ESP_LOGI(TAG, "==== thermometer-t31 网关（甲型 OY-GAW-01 · ESP32-S3）启动 ====");
    ESP_LOGI(TAG, "固件 %s / oneye-dev-sdk %s / oneye-link-sdk %s",
             CONFIG_ONEYE_FW_VERSION, oneye_dev_sdk_version(), oneye_link_version());
    ESP_LOGI(TAG, "机型 product_key=%s（机型属性，⛔ 不是身份）/ 占位 device_id=%s",
             CONFIG_ONEYE_FW_PRODUCT_KEY, CONFIG_ONEYE_FW_DEVICE_ID);
    ESP_LOGI(TAG, "云端点 %s:%d（%s）/ status/up 周期 H=%us（cloud 在线键 TTL=6×H=%us）",
             CONFIG_ONEYE_FW_CLOUD_HOST, (int)CONFIG_ONEYE_FW_CLOUD_PORT,
#if CONFIG_ONEYE_FW_TRANSPORT_TLS
             "mqtts / 严格 TLS",
#else
             "非 TLS（仅台面）",
#endif
             (unsigned)h_s, (unsigned)(6u * (uint32_t)h_s));

    /* 广播身份：甲型必须来自 creds 分区（⛔ 不回落编译期常量：那是第二来源 = 冒充） */
    if (st == ADV_IDENTITY_OK) {
        ESP_LOGI(TAG, "广播身份：creds 可用 ⇒ SN=%s（公开，进广播名/厂商字段）"
                      " / node_id=**私密**（甲型配对核验基准；⛔ 不广播）/ sn_fell_back=%d",
                 ids.sn, ids.sn_fell_back ? 1 : 0);
    } else {
        ESP_LOGE(TAG, "广播身份：读不到（%s）⇒ 甲型 BLE 配网将 fail-closed"
                      "（配对凭据的基准就是 creds.node_id，⛔ 不回落 CONFIG_ONEYE_FW_DEVICE_ID）",
                 (why == ADV_IDENTITY_ERR_EMPTY) ? "creds.node_id 为空" : "creds 读取失败");
    }

    /* creds 分区的**可用性**（与上面同一来源，这里多打镜像读数，便于产线对账） */
    memset(&probe, 0, sizeof(probe));
    rc = oneye_dev_creds_load(&probe);
    if (rc == ONEYE_DEV_SDK_OK) {
        ESP_LOGI(TAG, "creds 分区：可用 node=%s（cert %u B / key %u B / CA %u B，crc32=0x%08X）"
                      " ⇒ 甲型可上云（fail-closed 条件满足）",
                 probe.node_id, (unsigned)probe.cert_len, (unsigned)probe.key_len,
                 (unsigned)probe.ca_len, (unsigned)probe.image_crc32);
        oneye_dev_creds_free(&probe);
    } else if (oneye_dev_creds_is_absent(rc)) {
        ESP_LOGE(TAG, "creds 分区：**未写入/不存在**（%s）⇒ 甲型**不联网**（fail-closed）",
                 oneye_dev_sdk_strerror(rc));
    } else {
        ESP_LOGE(TAG, "creds 分区：**损坏/读失败**（%s）⇒ 甲型**不联网**（⛔ 不回退任何公用凭据）",
                 oneye_dev_sdk_strerror(rc));
    }
}

/* ============================================================================
 * 3. 影子状态：latest 缓存（云链路重连后要"立刻补报一次"，见 on_dev_event）
 *
 * 并发：写入者是 link-sdk 事件任务 / cloud_start_task；读出者是 state_task 与事件回调
 * ⇒ 用一把轻量临界区（`portMUX`）保护整串拷贝。串 ≤224 B，临界区极短。
 * ============================================================================ */
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_latest_state[GW_STATE_MAX];

static void latest_state_set(const char *json)
{
    taskENTER_CRITICAL(&s_state_mux);
    (void)snprintf(s_latest_state, sizeof(s_latest_state), "%s", json);
    taskEXIT_CRITICAL(&s_state_mux);
}

static bool latest_state_get(char *out, size_t cap)
{
    bool ok;

    taskENTER_CRITICAL(&s_state_mux);
    ok = (s_latest_state[0] != '\0');
    if (ok) {
        (void)snprintf(out, cap, "%s", s_latest_state);
    }
    taskEXIT_CRITICAL(&s_state_mux);
    return ok;
}

/* ============================================================================
 * 4. 影子上报（**唯一**发送方：state_task）
 *
 * ⚠️ 为什么不在事件回调里直接 `oneye_dev_base_report_state()`：
 *    SDK 文档（oneye_link.h:14）明确"事件回调在 SDK 任务上下文执行，不得阻塞超过 20 ms"，
 *    而 `oneye_dev_base_report_state()` 是**另一个** SDK 的调用（序列化 + 入 MQTT 队列）。
 *    ⇒ 回调只做"解析 + 更新缓存 + 节流判断 + 通知"，真正的上报在本任务里做。
 *    这样既满足用户"节流后调 report_state"的口径，也不违反 SDK 的非阻塞约束。
 * ============================================================================ */
static TaskHandle_t s_state_task;
static volatile int64_t s_last_report_ms;   /* 上次**发起**上报的时刻（只在通知方写；失败时本任务清零） */

static void state_task(void *arg)
{
    (void)arg;
    for (;;) {
        char st[GW_STATE_MAX];

        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!latest_state_get(st, sizeof(st))) {
            continue;
        }
        oneye_dev_sdk_err_t rc = oneye_dev_base_report_state(st);
        if (rc == ONEYE_DEV_SDK_OK) {
            ESP_LOGI(TAG, "影子上报成功（shadow/up）：%s", st);
        } else {
            ESP_LOGW(TAG, "影子上报失败（%s）⇒ 不清节流位，下一帧再试（⛔ 不假装已上报）",
                     oneye_dev_sdk_strerror(rc));
            s_last_report_ms = 0;   /* 让下一帧立刻重试（否则要等满一个节流窗） */
        }
    }
}

/* ============================================================================
 * 5. 云事件：ONYE_DEV_SDK_EVT_CLOUD_LINK_UP ⇒ **立刻**补报当前影子；
 *    ONEYE_DEV_SDK_EVT_COMMAND_RECEIVED（`command/down`）⇒ 转交 gw_child
 *
 * ⚠️ 本回调在 SDK 内部上下文执行 ⇒ ⛔ 不直接调 SDK（重入），只置位 + 通知 state_task；
 *    命令面同理：本回调里**只解析 + 投递队列**，ack/档案注册/NVS 全在 gw_child 的任务里
 *    （oneye_link.h:15 "事件回调在 SDK 任务上下文执行，不得阻塞超过 20 ms"）。
 * ============================================================================ */
static void on_dev_event(oneye_dev_event_t evt, const void *payload, size_t len, void *user_ctx)
{
    (void)user_ctx;

    switch (evt) {
    case ONEYE_DEV_SDK_EVT_CLOUD_LINK_UP:
        ESP_LOGI(TAG, "云链路已建立（CLOUD_LINK_UP）⇒ 立刻补报一次当前影子");
        s_ui_cloud_up = true;                    /* 2026-10-25：屏上 CLOUD 指示 */
        s_last_report_ms = 0;                    /* 补报不受节流限制 */
        /* 2026-10-26〔允许丢帧 + 断线清队列〕恢复子设备上报（节流位复位 ⇒ 下一帧立刻补报） */
        gw_child_on_cloud_state(true);
        if (s_state_task != NULL) {
            (void)xTaskNotifyGive(s_state_task);
        }
        break;
    case ONEYE_DEV_SDK_EVT_CLOUD_LINK_DOWN: {
        /* 🔴 2026-10-23 真机：TLS 握手 `E esp-aes: Failed to allocate memory` ⇒ SDK 反复重连
         *   （`mqtt link down (reason=-6)` → 立刻 up → 又 down，attempt 7/8）。
         *   这里加**重连风暴检测**（60 s 滚动窗口）：窗口内第 3 次起打印内部堆读数，
         *   便于烧后直接确认"是否还是内部 RAM 不足"（判据 free/largest 是否 < 8 KB）。 */
        static uint32_t s_down_cnt;
        static int64_t  s_down_win_ms;
        const int64_t now_ms = esp_timer_get_time() / 1000;

        if (s_down_cnt == 0u || (now_ms - s_down_win_ms) > 60000) {
            s_down_cnt = 0u;
            s_down_win_ms = now_ms;
        }
        s_down_cnt++;
        s_ui_cloud_up = false;                   /* 2026-10-25：屏上 CLOUD 指示 */
        /* 2026-10-26〔允许丢帧 + 断线清队列〕云断 ⇒ 暂停 sub.telemetry 入队 +
         *   在 gw_child 自己的任务里清空 SDK 事件队列（回收内存给 TLS 重连）。
         *   本回调在 SDK 上下文，⛔ 这里只置位（gw_child_on_cloud_state 内部只写 volatile）。 */
        gw_child_on_cloud_state(false);
        ESP_LOGW(TAG, "云链路断开（CLOUD_LINK_DOWN）⇒ SDK 自动重连；重连成功后补报影子"
                      "（60 s 窗口内第 %u 次）", (unsigned)s_down_cnt);
        if (s_down_cnt >= 3u) {
            ESP_LOGW(TAG, "[diag] 重连风暴（%u 次/60 s）⇒ 内部堆 free=%u B / largest=%u B"
                          "（<8 KB 即 TLS 握手内存不足；已关硬件 AES/MPI）",
                     (unsigned)s_down_cnt,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        }
        break;
    }
    case ONEYE_DEV_SDK_EVT_COMMAND_RECEIVED:
        /* child.pair / child.unpair 等 `command/down`：解析与回执都在 gw_child 的任务里 */
        gw_child_on_command(payload, len);
        break;
    default:
        break;
    }
}

/* ============================================================================
 * 6. 子设备数据：本函数**只打日志**（本地可读性）；
 *    对云的那一路在 gw_child.c（`event/up` 的 `sub.telemetry`，节流后上报）
 *
 * TLV 口径（oneeye_link_tlv.h，⛔ 与帧体 LE 不同）：
 *   · ONEYE_TLV_TEMP        0x10 = i16，单位 0.01 ℃，**大端**
 *     （oneye_link_tlv.c 的 put_u16 是 `{v>>8, v&0xFF}`）
 *   · ONEYE_TLV_BATTERY_PCT 0x08 = u8，0–100（0xFF = 未知）
 * 网关影子键（**逐字**，必须与云端 OY-GAW-01 的 TSL 一致）：
 *   firmwareVersion / model / power（+ credSource）
 * ⛔ temperature/battery/rssi 属于**子设备自己的 TSL**（OY-THE-01），⛔ 不再由网关影子上报。
 * ============================================================================ */
static void gw_on_sub_data(const oneye_link_event_t *evt, const char *addr)
{
    oneye_link_tlv_reader_t rd;
    uint16_t type = 0;
    const uint8_t *val = NULL;
    uint8_t vlen = 0;
    bool has_temp = false;
    float temp_c = 0.0f;
    int batt = -1;
    int hall = -1;
    char pretty[192] = { 0 };
    char raw_hex[49] = { 0 };       /* 2026-10-23 诊断：原始帧 hex，最多 24 B（49 = 48+1） */
    char state[GW_STATE_MAX];
    int64_t now_ms;
    {
        static const char k_hex[] = "0123456789ABCDEF";
        size_t n = (evt->raw != NULL) ? (size_t)evt->raw_len : 0u;
        size_t o = 0;

        if (n > 24u) {
            n = 24u;
        }
        for (size_t i = 0; i < n && (o + 2u) < sizeof(raw_hex); i++) {
            raw_hex[o++] = k_hex[(evt->raw[i] >> 4) & 0x0Fu];
            raw_hex[o++] = k_hex[evt->raw[i] & 0x0Fu];
        }
        raw_hex[o] = '\0';
    }

    if (evt->tlv != NULL && evt->tlv_len > 0) {
        (void)oneye_link_tlv_format(evt->tlv, evt->tlv_len, pretty, sizeof(pretty));
    }
    /* 🔴 2026-10-23 诊断（真机"温度解不出"时要有帧可看）：raw 原始帧 hex(≤24 B) + 解析出的 cmd
     *   一并打出来；`tlv` 仍是归一化结果。判据：cmd=0x01 且 TLV 里出现 TEMP(0x10)。 */
    ESP_LOGI(TAG, "[数据] %s cmd=0x%02X(has_cmd=%d) rssi=%d raw(%u B)=%s TLV(%u B)=%s",
             addr, evt->has_cmd ? evt->cmd : 0, (int)evt->has_cmd, (int)evt->rssi,
             (unsigned)((evt->raw != NULL) ? evt->raw_len : 0u),
             raw_hex[0] ? raw_hex : "(无)",
             (unsigned)evt->tlv_len, pretty[0] ? pretty : "(空)");

    oneye_link_tlv_reader_init(&rd, evt->tlv, evt->tlv_len);
    while (oneye_link_tlv_next(&rd, &type, &val, &vlen)) {
        if (type == ONEYE_TLV_TEMP && vlen >= 2 && val != NULL) {
            int16_t centi = (int16_t)(((uint16_t)val[0] << 8) | (uint16_t)val[1]);  /* 大端 */
            temp_c = (float)centi / 100.0f;
            has_temp = true;
        } else if (type == ONEYE_TLV_BATTERY_PCT && vlen >= 1 && val != NULL) {
            batt = (int)val[0];
        } else if (type == ONEYE_TLV_HALL_STATE && vlen >= 1 && val != NULL) {
            /* 0 = 无磁/打开，1 = 有磁/闭合；其它值忽略（⛔ 不猜） */
            if (val[0] <= 1u) {
                hall = (int)val[0];
            }
        }
    }

    /* 2026-11-02〔bedrail〕cmd=0x03 的霍尔 TLV 藏在**原始帧体**里：
     *   `evt->tlv` 对未知 cmd 只有 RAW_FRAME(0x80)，不展开 0x56/0x57；
     *   gw_child 会在对云 telemetry 里再拼一次，但本回调（屏 UI）拿不到那份拼装结果。
     *   ⇒ 直接从 raw `A6 03 <TLV…> sum 6A` 的帧体再走一遍 TLV reader。 */
    if (hall < 0 && evt->has_cmd && evt->cmd == 0x03u &&
        evt->raw != NULL && evt->raw_len >= 6u &&
        evt->raw[0] == 0xA6u && evt->raw[evt->raw_len - 1u] == 0x6Au) {
        oneye_link_tlv_reader_t rd_raw;
        uint16_t raw_type = 0;
        const uint8_t *raw_val = NULL;
        uint8_t raw_len = 0;

        oneye_link_tlv_reader_init(&rd_raw, evt->raw + 2, (size_t)evt->raw_len - 4u);
        while (oneye_link_tlv_next(&rd_raw, &raw_type, &raw_val, &raw_len)) {
            if (raw_type == ONEYE_TLV_HALL_STATE && raw_len >= 1u && raw_val != NULL &&
                raw_val[0] <= 1u) {
                hall = (int)raw_val[0];
                break;
            }
        }
    }

    /* 🔴 2026-10-25 板载屏 UI：把解出的温度/电量记进快照（供 lcd_ui_task 显示）。
     *   ⛔ 只写 volatile 标量，不做格式化、不碰 SPI —— 这里仍是 SDK 任务上下文。 */
    s_ui_sub_online = true;
    if (has_temp) {
        s_ui_has_temp = true;
        s_ui_temp_centi = (int)(temp_c * 100.0f + ((temp_c >= 0) ? 0.5f : -0.5f));
        s_ui_temp_ms = esp_timer_get_time() / 1000;   /* 本属性自己的"最后到达时间" */
    }
    /* 🔴 2026-10-26〔屏上电量频繁 "--%" 修复〕电量必须**粘性**：只有本帧真的带了
     *   BATTERY_PCT(0x08) 才更新；没带就**保留上一次的值**。
     *   现场：T31 只在电量帧（cmd=0xB1）里带电量，温度帧（cmd=0x01）不带 ⇒ 旧代码
     *   `s_ui_battery = (batt >= 0) ? batt : -1;` 会在每个温度帧把电量清成 -1，
     *   屏上就在"46%"和"--%"之间反复跳（但连接其实一直正常）。
     *   旧值逐字留痕（⛔ 不删）：`s_ui_battery = (batt >= 0) ? batt : -1;` */
    /* ⚠️ 0xFF(255) = 协议里的"电量未知" ⇒ ⛔ 不能当有效值写进 UI（否则屏上会显示 "255%"）。
     *   🔴 2026-10-26〔分帧〕只有本帧带有效电量才更新 + 刷新本属性到达时间；
     *   温度帧不带电量时**保留**上次值（屏上不再跳 --%）。 */
    if (batt >= 0 && batt <= 100) {
        s_ui_battery = batt;
        s_ui_batt_ms = esp_timer_get_time() / 1000;
    }
    /* 2026-11-02〔bedrail〕霍尔：本帧带了 0x57 才更新（粘性），并刷新到达时间。
     *   子设备每周期发 0x03（含 0x57），网关把它并进 temp 帧 TLV；两种帧都可能带。 */
    if (hall >= 0) {
        ui_hall_note(addr, hall);
    }

    if (!has_temp) {
        /* 没解出温度：只留日志（可能是透传帧 —— 真 T31 的 cmd=0x01 body 编码未解出时就是这样） */
        ESP_LOGW(TAG, "[数据] %s 本帧**未解出温度**（TLV 无 0x10；原始帧见上行日志）", addr);
        return;
    }

    /* 🔴 2026-10-23（用户裁定 C：子设备是独立实体）：温度**不再**作为网关自己的影子属性上报。
     * 对云的那一路 = `event/up` 的 `sub.telemetry`（gw_child.c，节流后发）：
     *   data = {node:<子设备 node_id>, model:<档案 model>, rssi, cmd, tlv, raw}
     * 由云端按子设备机型（OY-THE-01）的 TSL 校验并写**子设备自己**的影子/时序。
     * ⚠️ 只有**已配对**的子设备才代传（node_id 来自 child.pair）；未配对的在 gw_child 里丢弃并计数。 */
    ESP_LOGI(TAG, "[子设备] %s 温度 %.2f ℃（battery=%d rssi=%d）⇒ 对云走 sub.telemetry（gw_child）",
             addr, (double)temp_c, batt, (int)evt->rssi);
    (void)state;
    (void)now_ms;
}

/* ============================================================================
 * 7. link-sdk 事件回调（**SDK 任务上下文** ⇒ ⛔ 不阻塞、⛔ 重活）
 *
 * 本函数只做两件事：① 把事件原样转交 gw_child（它只拷贝 + 投递队列，对云上报在自己的任务里）；
 * ② 打本地日志。⛔ 不在这里调 oneye_dev_* 的任何上报 API。
 * ============================================================================ */
static void on_link_event(const oneye_link_event_t *evt, void *ctx)
{
    char addr[18] = { 0 };

    (void)ctx;
    oneye_link_addr_str(&evt->sub, addr, sizeof(addr));

    /* ① 先转交（原始帧指针只在本回调内有效，必须由 gw_child 当场拷走） */
    gw_child_on_link_event(evt);

    switch (evt->type) {
    case ONEYE_LINK_EVT_SUB_ONLINE:
        /* 上线：model 进日志；影子上的 power 保持 true（子设备在线 = 在工作） */
        ESP_LOGI(TAG, "[上线] %s model=%s rssi=%d（继续按温度帧代报影子）",
                 addr, evt->model, (int)evt->rssi);
        s_ui_sub_online = true;                                  /* 2026-10-25 屏上 SUB 指示 */
        if (evt->model[0] != '\0') {
            (void)snprintf(s_ui_model, sizeof(s_ui_model), "%s", evt->model);
        }
        break;
    case ONEYE_LINK_EVT_SUB_OFFLINE:
        /* 离线：按用户口径**只记日志**，不把 power 改成 false
         * （T31 是体温贴，"离线"多为超出范围/休眠，不代表设备关机；影子里的最后一次温度仍需可读） */
        ESP_LOGW(TAG, "[离线] %s model=%s（⛔ 不改 power；只保留最后一次影子值）",
                 addr, evt->model);
        s_ui_sub_online = false;                                 /* 2026-10-25 屏上 SUB 指示 */
        /* 2026-10-26〔分帧属性 · 离端口径〕子设备断开 ⇒ 屏上所有"实时属性"回到未知：
         *   温度 → "--"、电量 → "--%"（用户明确要求"断开 sub 后需要回到 --%"）。
         *   ⚠️ 云侧**影子**不受此影响（影子按"最后一次可读值"保留，见上一行注释）。 */
        s_ui_has_temp = false;
        s_ui_temp_centi = 0;
        s_ui_temp_ms = 0;
        s_ui_battery = -1;
        s_ui_batt_ms = 0;
        ui_hall_clear(addr);
        break;
    case ONEYE_LINK_EVT_SUB_DATA:
        gw_on_sub_data(evt, addr);
        break;
    case ONEYE_LINK_EVT_SUB_ERROR:
        ESP_LOGW(TAG, "[错误] %s err=%d（link-sdk 未提供 err_str ⇒ 只打码）", addr, (int)evt->err);
        break;
    case ONEYE_LINK_EVT_CLOUD:
        ESP_LOGI(TAG, "[链路] link-sdk 云状态事件（本工程上行由 oneye-dev-sdk 负责，此处仅留痕）");
        break;
    default:
        break;
    }
}

/* ============================================================================
 * 8. 统计任务（保留旧例程风格：30 s 一行 + 逐子设备明细）
 * ============================================================================ */
static void stats_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));

        oneye_link_stats_t st;
        if (oneye_link_get_stats(&st) == ONEYE_LINK_OK) {
            ESP_LOGI(TAG, "统计: 在线=%u 已知=%u 收帧=%llu 解析=%llu 透传=%llu 丢弃=%llu "
                          "上行=%llu 缓存=%llu 云=%d",
                     (unsigned)st.subdevs_online, (unsigned)st.subdevs_known,
                     (unsigned long long)st.frames_rx, (unsigned long long)st.frames_parsed,
                     (unsigned long long)st.frames_passthrough,
                     (unsigned long long)st.frames_dropped,
                     (unsigned long long)st.uplink_sent, (unsigned long long)st.uplink_queued,
                     st.cloud_connected ? 1 : 0);
        }

        size_t n = oneye_link_subdev_count();
        for (size_t i = 0; i < n; i++) {
            oneye_link_subdev_info_t info;
            char a[18] = { 0 };
            memset(&info, 0, sizeof(info));
            ONEYE_LINK_STRUCT_INIT(info);
            if (!oneye_link_subdev_get(i, &info)) {
                continue;
            }
            oneye_link_addr_str(&info.addr, a, sizeof(a));
            ESP_LOGI(TAG, "  子设备 %s model=%s state=%d rssi=%d batt=%u frames=%llu dropped=%llu",
                     a, info.model, (int)info.state, (int)info.rssi, (unsigned)info.battery,
                     (unsigned long long)info.frames, (unsigned long long)info.dropped);
        }
        res_report("stats-tick");
        /* 2026-12-02〔第一批 · 栈裁剪留证〕：HWM 单位 = 字（S3 为 4 B）⇒ 打印前 ×4。
         * 判据：余量 ≥512 B 才保留 2048，否则回退 4096 并报告。 */
        {
            unsigned hwm_words = (unsigned)uxTaskGetStackHighWaterMark(NULL);
            unsigned hwm_b = hwm_words * 4u;
            bool sane = (hwm_b <= (unsigned)GW_STATS_TASK_STACK);
            ESP_LOGI(TAG, "[stack] gw_stats HWM raw=%u words / %u B（配置 %d B）⇒ %s",
                     hwm_words, hwm_b, (int)GW_STATS_TASK_STACK,
                     !sane ? "**读数无效（>栈）**"
                           : ((hwm_b >= 512u) ? "ok（余量≥512 B）" : "**余量<512 B ⇒ 回退 4096**"));
        }
    }
}

/* ============================================================================
 * 9. 云链路（**唯一**调用点，只在 cloud_start_task 内）
 *
 * 甲型的失败方向（契约 §4.4.2 甲列 / 凭据分区契约 §7 红线）：
 *   · creds 分区**没有/没写过** ⇒ 不联网（fail-closed）；
 *   · creds 分区**坏了**         ⇒ 不联网（⛔ 不回退任何公用凭据）。
 *   ⚠️ 本工程**不内嵌任何证书**（main/CMakeLists.txt 无 EMBED_TXTFILES）：甲型的一机一密
 *      材料只在 creds 分区里，回退路径根本不存在 ⇒ 「坏了也照跑」这条路被物理掐掉。
 * ============================================================================ */
/* ★ 2026-10-23（用户裁定）：「本次开机是否 **经 BLE 配网** 刚入网」。
 * 定义放在 cloud_start_task **之前**：该任务要用它打「上云路径」日志。
 * 写方 = wifi_ready_work（单写，且只写一次）；读方 = cloud_start_task。
 * ⚠️ 用 volatile：让编译器⛔ 不把它缓存进寄存器（跨任务传递的意图很明确）。 */
static volatile bool s_ble_fresh_prov;

/* ============================================================================
 * 9b. cloud-start 内存闸门（fail-closed，2026-12-02）
 *
 * ── 阈值依据（⛔ 不是拍脑袋，逐字可查）──────────────────────────────────────
 *   「阈值依据 = 2026-12-02 十次冷启动统计（logs/2026-12-02-冷启动统计/）」
 *   同一固件 10 次硬复位，逐次记录 `[res] phase=cloud-start` 的 free/largest，
 *   并对照 150 s 内是否出现 `flush 发送失败 rc=-4` / `mqtt link down`：
 *     · 病态 8/10：free 3388–3604 B（largest 1152–3072）
 *                   ⇒ 8/8 出现 rc=-4（7–10 次）与 3–5 次 link down（间隔 21–44 s、
 *                      重连 10.1–11.5 s）⇒ 必然进重连循环；
 *     · 旧批"健康"2/10：free 6988 / 15544 B（largest 3584 / 7680）⇒ 零超时零重连。
 *   但 B 批 5 次真机验证（同目录 b-after-fix/）推翻了"6.9 KB 就够"这一条：
 *     · free 6752 / 6788 / 6920 B（largest 3584）**过闸后仍 rc=-4（3–7 次）+ link down
 *       1–2 次** —— 那一轮没有绑定的床护栏子设备（无 2 s 批量），B 批有（NVS 1 条 ⇒
 *       持续 2 s 流量），同一条读数在**有负载**时不够；
 *     · 真干净的是 free 15332 / 15512 / 15544 B（largest 7680）⇒ 0 次 rc=-4 / 0 次 down。
 *   ⇒ 最终写死：**free ≥ 12288 B（12 KB）且 largest ≥ 6144 B（6 KB）**。
 *     12 KB 落在"6.9 KB 有负载仍炸"与"15.3 KB 干净"之间的空档，两批样本 15/15 判定正确：
 *       A 批 8 病态 + A/B 两批所有 6.7–6.9 KB 轮次全拒（共 12 轮）、
 *       所有 15.3–15.5 KB 轮次全放行（共 6 轮）。
 *   建议区间（不是单点）：free ∈ [10240, 14336] B；largest ∈ [6144, 7168] B。
 *
 * ── 为什么闸门判据点 = cloud-start（SDK + link 都已起步），而不是 base_start 之前 ──
 *   ⛔ 不是偷懒，是**启动顺序的物理约束**：本机型内部 RAM 只有 169 KB，TLS/MQTT 会话
 *   要 ~44 KB、NimBLE central 要 ~47 KB、event 库 5–15 KB。`pre-base-start` 处还剩
 *   ~140 KB（10 次统计里 10/10 都是 140.5 KB ⇒ 在那里判**永远判不出来**）；
 *   真正的缺口只在"BLE + event + 子设备任务都起来之后"才现形 —— 那正是
 *   `[res] phase=cloud-start` 这个点，也正是 A 批统计取数的点（同一口径才能对阈值）。
 *   同时链路**必须先于** NimBLE 起来（TLS 先占 44 KB，再让 BLE 占 47 KB；
 *   反过来 BLE 占住 47 KB 后只剩 ~11 KB，TLS 连 44 KB 都申请不到 ⇒ 链路上不来）。
 *   ⇒ 闸门只能在"整条链已拉起、还没开始发数据"的这一刻判；判不过就**先原地等待重测**
 *     （2026-12-02 第二轮；旧行为"立刻整机重启"逐字留痕见下方「旧行为」段）
 *     （⛔ 不让这条病态链路继续跑，也⛔ 不去碰会撞 `oneye_net` 栈溢出的 stop 路径）。
 *
 * ── 2026-12-02 第二轮：试过「原地等待重测」，**实测否决**（⛔ 别再改回去）────────
 *   需求原话：不足时不要立刻 `esp_restart()`，先原地等 1–2 s 重测同一判据点，最多 5 次，
 *   仍不足才重启；前提是"等待期间不启动云链路"。
 *   A 版（判据点留在 cloud-start，等 5 × 1500 ms）真机实测（同固件 5 次冷启动 × 150 s）：
 *     · 病态启动共 21 次判据（3.4–6.9 KB）**0 次恢复**，等待窗里读数**单调下掉**：
 *       3680→3540→3536→2768 / 6936→6200→1720→1604 / 3576→2984→2392→1800；
 *     · 判据点在 `oneye_dev_base_start()` **之后**⇒ 链路已 up、2 s 批量照发：每次病态启动
 *       在等待窗里多出 **1 次 `flush 发送失败 rc=-4`**（第 +5.9 s 触发）—— 正是闸门要杜绝的；
 *     · 每轮多烧 7.5 s：150 s 内只重掷 7 次（第一轮 9–10 次）⇒ **收敛更慢**，不是更快。
 *   B 版（把判据点前移到 `oneye_dev_base_start()` 之前，`phase=pre-cloud-start`）：
 *     · 该点实测 free=140456–140604 B（5/5 次冷启动；A 批 10/10 也是 140.5 KB）
 *       ⇒ 阈值 12288 的 **11 倍**，永远满足 ⇒ 闸门**退化成空操作**，一个病态轮次也拦不住。
 *   ⇒ 结论（现行为）：判据点**留在** cloud-start（缺口只在这里现形），不足**立即重启**
 *     （= 第一轮行为，本文件已回退到它）；`phase=pre-cloud-start` 的读数**保留下来**
 *     （只记录、不决策），把"缺口发生在 link_start 之后"这件事钉在日志里。
 *   ⚠️ 为什么"等"修不了：缺口不是"还没稳定"，而是 BLE central + 100% 占空比扫描 + 子设备
 *     负载长期占着（post-link-init 49856 → event-init 32432 → post-link-start 11344 →
 *     cloud-start 3540，逐段掉）。要真正"等"，前提是等待期间链路不写（需要 SDK 侧
 *     暂停语义）或把这几十 KB 的占用降下来 —— 都不是改闸门能解决的。
 *
 * ── 现行为（= 2026-12-02 第一轮，逐字留痕，⛔ 不抹）──────────────────────────
 *   不足 ⇒ ERROR（带读数与阈值）+ **立即整机重启重掷内存**（`esp_restart()`），
 *   并在重启前写明"本轮不启动云链路"——重启后内存布局重掷（A 批 10 次里 2 次健康），
 *   直到某一轮通过闸门为止。
 *   现代码（逐字，⛔ 不抹；上面"立即整机重启"就是它）：
 *     ESP_LOGE(TAG, "内存闸门：**本轮不启动云链路** ⇒ 立即整机重启重掷内部 RAM"
 *                   "（⛔ 不带病链路抖 42 s；停链路径实测会撞 `oneye_net` 栈溢出，另案修）");
 *     vTaskDelay(pdMS_TO_TICKS(CLOUD_GATE_RESTART_MS));
 *     esp_restart();
 *
 * ── BLE 扫描（2026-12-02 第二轮，**如实报告，未动**）─────────────────────────
 *   曾要求：等待期间别让 BLE 扫描继续占内存 ⇒ 若扫描已开，先关扫描再等。
 *   只读核对 SDK 后的结论：oneye-link-sdk 里"关扫描"的**唯一公开入口**是 `oneye_link_stop()`，
 *   它 = `oneye_link_ble_stop()` = `ble_scan_stop()`（`ble_gap_disc_cancel`）
 *   **+ 断开所有在线子设备** **+ `started=false`（之后不会自动重扫）** —— 这就是一条
 *   **stop 路径**，正撞本轮红线「⛔ 不要调用 base_stop() / 任何 stop 路径」，
 *   而且断开子设备会直接打断 2 s 数据面（下一轮还得重连）。
 *   ⇒ 两轮试验都**没关扫描**（⛔ 不在闸门里 hack SDK）；现行为已无等待窗，更无需关。
 *     等待期间扫描仍在跑时，它用的是小缓冲，不是缺口的来源（缺口 12 KB 在 link_init→
 *     link_start 之间），所以"关扫描救闸门"这条路本来也不成立。
 *   ⚠️ 若要真正"只停扫描、不断连、不置 started"，必须先给 link-sdk 加专用 API（另案）。
 *
 * ── 动作（fail-closed：⛔ 不带病起链路）──────────────────────────────────────
 *   判据不足 ⇒ **不启动云链路** + ERROR（读数/阈值/口径）+ **立即** `esp_restart()`。
 *
 *   🔴 为什么**不用** `oneye_dev_base_stop()` 停链（三版真机实测，⛔ 别好心加回来）：
 *     2026-12-02 14:39 / 14:41 两版（2 s/4 s/8 s 重试版、单次判定版）都跑过 `stop()`：
 *       ① 网络线程正卡在 5 s 写超时里 ⇒ `stop()` 的 join(3000 ms) 返回 timeout，链路没关；
 *       ② 二次/三次再 `stop()` ⇒ **`oneye_net` 栈溢出**
 *          （`***ERROR*** A stack overflow in task oneye_net has been detected` +
 *           `rst:0xc (RTC_SW_CPU_RST)`，addr2line 落在 vApplicationStackOverflowHook）⇒ 反而崩；
 *       ③ 重试期间 heap 被压得更低：free 3348 → 2164 → 608 B。
 *     证据原文：logs/2026-12-02-冷启动统计/retry-variant-evidence.log
 *     与 b-after-fix.boot-01（单次版仍崩在 `oneye_net`）。
 *     ⇒ 本轮**不碰** SDK 的停链路径（`oneye_net` 栈/join 语义另案修），
 *       用"整机重启"这一条不经过 SDK、也真正能重掷内部 RAM 的路。
 *       （第二轮曾把"整机重启"改成"原地等 5 次仍不足才做"，实测否决后已**回退**到立即重启；
 *         停链路径⛔ 两轮都一步没走。）
 *
 * ⚠️ 语义边界（本轮红线，⛔ 不许顺手改）：批量窗口 2 s、TXQ 大小、发送超时 5 s、
 *   "连续 3 次判死"全部原样保留。本闸门只决定"这一刻要不要让设备带着这条链路继续跑"。
 *   阈值也**不变**：free ≥ 12288 B / largest ≥ 6144 B（⛔ 本轮不改阈值）。
 * ============================================================================ */
#define CLOUD_GATE_FREE_MIN_B     12288u   /* 内部 RAM 空闲下限（实测：6.9 KB 有负载仍炸，15.3 KB 干净） */
#define CLOUD_GATE_LARGEST_MIN_B   6144u   /* 最大连续块下限（实测：3584 仍炸，7680 干净） */
#define CLOUD_GATE_RESTART_MS       200u   /* 让 ERROR 日志落串口（115200 ≈ 2 KB/s）再重启 */

/* 只读判据：free 与 largest **都**要达标（largest 单独不够也照样写不出去）。 */
static bool cloud_gate_ok(size_t *free_b, size_t *largest_b)
{
    size_t f = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t l = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

    if (free_b != NULL) {
        *free_b = f;
    }
    if (largest_b != NULL) {
        *largest_b = l;
    }
    return (f >= (size_t)CLOUD_GATE_FREE_MIN_B) && (l >= (size_t)CLOUD_GATE_LARGEST_MIN_B);
}

/* 链路是否真的在线。
 * ⚠️ 必须一起判：**停链后**内存是"好看"的（TLS/MQTT 已释放，free 反而 ~47 KB），
 *    只按 heap 判会在"链路根本没起来"时误判通过 ⇒ 放着一个反复 TLS 申请失败的 SDK
 *    在下面自己抖。判据 = free/largest 达标 **且** MQTT 确实已连上。 */
static bool cloud_gate_link_up(void)
{
    oneye_dev_link_status_t st;

    memset(&st, 0, sizeof(st));
    ONEYE_DEV_STRUCT_INIT(st);
    if (oneye_dev_base_get_link_status(&st) != ONEYE_DEV_SDK_OK) {
        return false;
    }
    return st.cloud_link_up;
}

/* 闸门本体：在 `[res] phase=cloud-start` 打完之后调用（此时链路已在、数据面未起量）。
 * 2026-12-02 第二轮（实测否决）曾改成"原地等 5 × 1500 ms 再重启"，真机证明等待不回内存、
 *   还会把链路留在病态态里多打出 rc=-4 ⇒ 已回退为**立即重启**（逐字留痕见 9b 注释）。
 * 🔴 只读：只调 heap_caps_* 与 oneye_dev_base_get_link_status()；本函数不 start、不 stop。 */
static void cloud_gate_after_cloud_start(void)
{
    size_t f = 0;
    size_t l = 0;
    bool link_up = cloud_gate_link_up();
    bool heap_ok = cloud_gate_ok(&f, &l);

    if (link_up && heap_ok) {
        ESP_LOGI(TAG, "内存闸门：通过（free=%u B / largest=%u B ≥ 阈值 %u/%u；口径 = [res] phase=cloud-start）",
                 (unsigned)f, (unsigned)l,
                 (unsigned)CLOUD_GATE_FREE_MIN_B, (unsigned)CLOUD_GATE_LARGEST_MIN_B);
        return;
    }

    ESP_LOGE(TAG, "内存闸门：**判据不足** —— cloud_link_up=%d / cloud-start free=%u B / "
                  "largest=%u B 低于实测阈值 free≥%u B / largest≥%u B"
                  "（口径：同一次启动内 `[res] phase=cloud-start` 判据点）",
             link_up ? 1 : 0, (unsigned)f, (unsigned)l,
             (unsigned)CLOUD_GATE_FREE_MIN_B, (unsigned)CLOUD_GATE_LARGEST_MIN_B);
    /* 2026-12-02 第二轮留痕：这里**不再**原地等 5 × 1500 ms —— 实测 21 次重测 0 次恢复、
     *   free 单调下掉、每个病态轮次多一次 rc=-4、150 s 内重掷次数由 9–10 掉到 7。 */
    ESP_LOGE(TAG, "内存闸门：**本轮不启动云链路** ⇒ 立即整机重启重掷内部 RAM"
                  "（⛔ 不带病链路抖 42 s；停链路径实测会撞 `oneye_net` 栈溢出，另案修）");
    vTaskDelay(pdMS_TO_TICKS(CLOUD_GATE_RESTART_MS));
    esp_restart();
}

static void cloud_start_task(void *arg)
{
    static oneye_dev_creds_t s_creds;          /* SDK **借用**其中的指针直到 base_init 结束 */
    oneye_dev_base_config_t cfg;
    oneye_dev_caps_t caps;
    oneye_dev_sdk_err_t rc;
    oneye_dev_creds_source_t cred_src = ONEYE_DEV_CREDS_SOURCE_UNKNOWN;
    char shadow[GW_STATE_MAX];

    (void)arg;

    /* ★ 2026-10-23：把「本次是 BLE 首次配网（已过宽限窗）」这一事实带进云任务日志，
     *   便于真机对照两种开机路径（NVS 直连 vs BLE 配网）。只读，⛔ 不改任何行为。 */
    ESP_LOGI(TAG, "上云路径：%s（BLE 宽限窗=%d s）",
             s_ble_fresh_prov ? "BLE 配网成功（已过宽限窗）" : "NVS 凭据直连（未走宽限窗）",
             (int)CONFIG_ONEYE_T31_PROV_GRACE_SEC);

    memset(&cfg, 0, sizeof(cfg));
    ONEYE_DEV_STRUCT_INIT(cfg);
    oneye_dev_base_config_defaults(&cfg);

    /* ---- 身份（甲型的**唯一**来源）：creds 分区 ---------------------------------- */
    rc = oneye_dev_creds_load(&s_creds);
    if (rc == ONEYE_DEV_SDK_OK) {
        if (oneye_dev_creds_apply(&cfg, &s_creds) != ONEYE_DEV_SDK_OK) {
            ESP_LOGE(TAG, "凭据写入 base 配置失败（缺私钥 / 身份不合法）⇒ **不联网**");
            vTaskDelete(NULL);
            return;
        }
        cred_src = ONEYE_DEV_CREDS_SOURCE_PARTITION;
        ESP_LOGI(TAG, "凭据来源：**creds 分区** node=%s（cert %u B / key %u B / CA %u B）",
                 s_creds.node_id, (unsigned)s_creds.cert_len, (unsigned)s_creds.key_len,
                 (unsigned)s_creds.ca_len);
    } else if (oneye_dev_creds_is_absent(rc)) {
        ESP_LOGE(TAG, "甲型无 creds 分区（%s）→ **不联网**（fail-closed；⛔ 不回落任何公用凭据）",
                 oneye_dev_sdk_strerror(rc));
        vTaskDelete(NULL);
        return;
    } else {
        ESP_LOGE(TAG, "creds 分区损坏（%s）→ **不联网**（⛔ 坏了不回退；串口原因见上，设备送修）",
                 oneye_dev_sdk_strerror(rc));
        vTaskDelete(NULL);
        return;
    }

    /* ---- 云端点与承载（与 Kconfig 逐项对应；⛔ 不用 backend_uri，避免两个事实源）---- */
    cfg.cloud_host = CONFIG_ONEYE_FW_CLOUD_HOST;
    cfg.cloud_port = (uint16_t)CONFIG_ONEYE_FW_CLOUD_PORT;
#if CONFIG_ONEYE_FW_TRANSPORT_TLS
    cfg.transport = ONEYE_DEV_TRANSPORT_MQTT_TLS;
#else
    cfg.transport = ONEYE_DEV_TRANSPORT_MQTT_TCP;
#endif
#if CONFIG_ONEYE_FW_TLS_INSECURE
    cfg.tls_insecure_skip_verify = true;    /* 仅 dev/产测；⛔ 生产必须 n（信任链来自 creds 的 CA） */
#else
    cfg.tls_insecure_skip_verify = false;
#endif
    cfg.enable_status_topic = true;         /* status/up（retained + 遗嘱 LWT） */
    cfg.status_interval_s = ONEYE_STATUS_INTERVAL_SEC();
    cfg.event_cb = on_dev_event;
    cfg.user_ctx = NULL;

    rc = oneye_dev_base_init(&cfg);
    if (rc != ONEYE_DEV_SDK_OK) {
        ESP_LOGE(TAG, "base init 失败：%s ⇒ 不联网", oneye_dev_sdk_strerror(rc));
        vTaskDelete(NULL);
        return;
    }

    /* 能力集：**严格口径**（本工程无音视频/显示 ⇒ NONE 是如实声明，⛔ 不是"开关没开"） */
    memset(&caps, 0, sizeof(caps));
    ONEYE_DEV_STRUCT_INIT(caps);
    caps.caps = (uint32_t)ONEYE_DEV_CAP_NONE;
    caps.model_version = "1";
    caps.fw_version = CONFIG_ONEYE_FW_VERSION;
    if (oneye_dev_base_set_caps(&caps) != ONEYE_DEV_SDK_OK) {
        ESP_LOGW(TAG, "set_caps 失败（仅告警：不影响影子/温度上报）");
    }

    /* ---- event 库与子设备任务：**推迟到 link_start 之后**（2026-10-23 内存批，两轮订正）------
     * 旧行为（旧字留痕，⛔ 不抹）：这里就 `oneye_dev_event_init()` —— SDK 缺省实占 ≈34 KB
     *   内部 RAM（queue 4 KB + offline 4 KB + 固定 16 KB track + scratch）。它在
     *   `oneye_link_init()` 之前就把内部堆吃掉 ⇒ 真机 `nimble_port_init 失败: ESP_ERR_NO_MEM`。
     * 第一轮：挪到 `oneye_link_init()` 成功之后、`oneye_link_start()` 之前。
     *   真机读数：`post-link-init largest_internal=31744` → event 库一起掉到 `7680`
     *   ⇒ `oneye_link_start 失败`（start 也要连续内部块）。
     * 第二轮（现行为）：再挪到 `oneye_link_start()` **之后**（见下方 link 块末尾）。
     * ⚠️ 风险（如实登记）：base_start 之后、event 库起来之前的窗口内若云端下发 `child.pair`，
     *   该命令的**事件侧**可能丢（base 仍会把 COMMAND_RECEIVED 分发给 on_dev_event，但
     *   `oneye_dev_event_report` 依赖 event 库）。判据：`event 库已起（link_start 之后）`
     *   出现在任何 `child.pair` 之前即无影响。
     */

    /* ★ 2026-12-02 第二轮（实测留证）：`pre-cloud-start` = **链路 start 之前**的判据点。
     *   这里**只测量、只打判据、不决策**（⛔ 不在这里重启、更不在这里等待）。
     *   为什么只记录：5 次冷启动实测该点 5/5 都是 free=140456–140604 B（阈值 12288 的 11 倍），
     *   A 批 10/10 也是 140.5 KB ⇒ 在这个点判"不足"永远判不出来，闸门会退化成空操作。
     *   真正的缺口只在 base_start + link_init + link_start 之后现形（cloud-start 点），
     *   所以决策仍留在那里。这条读数的作用 = 把"缺口发生在 link_start 之后"钉进日志。 */
    {
        size_t f_pre = 0;
        size_t l_pre = 0;
        bool ok_pre = cloud_gate_ok(&f_pre, &l_pre);

        res_report("pre-cloud-start（base_start 之前；链路尚未 start）");
        ESP_LOGI(TAG, "前置判据（只记录、不决策）：free=%u B / largest=%u B / 阈值 %u/%u ⇒ %s",
                 (unsigned)f_pre, (unsigned)l_pre,
                 (unsigned)CLOUD_GATE_FREE_MIN_B, (unsigned)CLOUD_GATE_LARGEST_MIN_B,
                 ok_pre ? "满足（实测该点≈140 KB ⇒ 无判别力，决策在 cloud-start 点）"
                        : "不足（异常：缺口已前移，回看 9b 注释的启动顺序）");
    }

    res_report("pre-base-start（creds 已装载、MQTT 将申请 RX/TXQ）");
    rc = oneye_dev_base_start();
    if (rc != ONEYE_DEV_SDK_OK) {
        ESP_LOGE(TAG, "base start 失败：%s ⇒ 不联网", oneye_dev_sdk_strerror(rc));
        vTaskDelete(NULL);
        return;
    }
    if (oneye_dev_base_wait_event(3000) != ONEYE_DEV_SDK_OK) {
        ESP_LOGW(TAG, "3 s 内未等到首个云事件（链路可能仍在建；⛔ 继续走，影子会在 LINK_UP 时补报）");
    }

    /* ---- 影子上报任务（要早于 link-sdk 事件，否则首帧会丢通知）-------------------- */
    if (xTaskCreate(state_task, "gw_state", GW_STATE_TASK_STACK, NULL, GW_STATE_TASK_PRIO,
                    &s_state_task) != pdPASS) {
        s_state_task = NULL;
        ESP_LOGE(TAG, "影子任务创建失败（内存不足）⇒ 温度帧只进缓存、不上云");
    }

    /* ---- 初始影子（**逐字**按云端 TSL 的键）------------------------------------
     * 2026-10-23 用户裁定 C（子设备独立实体）后，网关影子**只含网关自身键**：
     *   {"firmwareVersion":…,"model":"T31","power":true}
     *  + credSource（`oneye_dev_creds_state_json()` 产出后**内层**拼入；取不到就省略该键）。
     * ⛔ 不再含 temperature/battery/rssi —— 那些属于子设备自己的 TSL（OY-THE-01）。
     * ⚠️ JSON 合法性的钉子（devkitc 2026-10-20 踩过）：`oneye_dev_creds_state_json()` 产出的
     *    是**整个对象** `{"credSource":"partition"}` ⇒ 去掉开头的 `{` 后，结尾那个 `}`
     *    正好当本对象的收尾，⛔ **不再补第二个 `}`、⛔ 也不重复写键名**。
     */
    {
        char src_json[64];
        if (oneye_dev_creds_state_json(cred_src, src_json, sizeof(src_json)) == ONEYE_DEV_SDK_OK) {
            const char *inner = (src_json[0] == '{') ? src_json + 1 : "\"credSource\":\"unknown\"}";
            (void)snprintf(shadow, sizeof(shadow),
                           "{\"firmwareVersion\":\"%s\",\"model\":\"T31\",\"power\":true,%s",
                           CONFIG_ONEYE_FW_VERSION, inner);
        } else {
            (void)snprintf(shadow, sizeof(shadow),
                           "{\"firmwareVersion\":\"%s\",\"model\":\"T31\",\"power\":true}",
                           CONFIG_ONEYE_FW_VERSION);
            ESP_LOGW(TAG, "凭据来源未知 ⇒ 初始影子省略 credSource（⛔ 报含糊值比不报更坏）");
        }
        latest_state_set(shadow);
        rc = oneye_dev_base_report_state(shadow);
        if (rc == ONEYE_DEV_SDK_OK) {
            ESP_LOGI(TAG, "初始影子已上报：%s", shadow);
        } else {
            ESP_LOGW(TAG, "初始影子上报失败（%s）⇒ 链路 UP 时会自动补报同一份：%s",
                     oneye_dev_sdk_strerror(rc), shadow);
        }
    }

    /* ========================================================================
     * ★ BLE 双角色**移交**：此刻 NimBLE 已被 `wifi_prov_ble_deinit_after_provisioned()`
     *   整栈释放（wifi_ready_work 里做的，**早于**本任务），所以这里可以让
     *   oneye-link-sdk **重新起 NimBLE 作中心**。⛔ 顺序不可换：
     *     peripheral 起栈 → 配网成功 → deinit 整栈 → central 起栈
     *   若把 deinit 挪到本函数或更晚：`nimble_port_init()` 会返回"已初始化"，
     *   link-sdk 的 central 起不来（link-sdk 没有 stop/deinit，⛔ 也不能在运行期反切）。
     *   ⚠️ 2026-10-23 内存批：这里打印 `[res] pre-link-init` —— 它就是
     *      `nimble_port_init()` 前的**唯一判据点**（真机要求 largest_internal ≥ 12 KB）。
     * ======================================================================== */
    res_report("pre-link-init（NimBLE central 申请内部 RAM 前）");
    {
        oneye_link_config_t lcfg;

        memset(&lcfg, 0, sizeof(lcfg));
        ONEYE_LINK_STRUCT_INIT(lcfg);
        /* ⚠️ node_id 取 **creds 分区的 node_id**（= 云端认得的那台设备），
         *    ⛔ 不用 CONFIG_ONEYE_FW_DEVICE_ID（那只是台面占位；甲型必然有分区凭据）。 */
        lcfg.node_id = s_creds.node_id;
        lcfg.max_links = 5;   /* 2026-10-25：2–5 台子设备场景（原 4） */
        /* 2026-11-18??????? Kconfig ???? 200/200 = ????????????????
     * ????? T31 ????????? window ??????? */
    lcfg.scan_interval_ms = CONFIG_ONEYE_LINK_SCAN_ITVL_MS;
    lcfg.scan_window_ms = CONFIG_ONEYE_LINK_SCAN_WINDOW_MS;
        /* 2026-10-25〔云链路闪断修复〕扫描窗口 200 ms → 100 ms：
         *   原值 = 20% 占空比，和 Wi-Fi STA 抢同一套射频 ⇒ 现场出现过 `reason=200`（beacon 超时）
         *   导致云链路闪断。子设备只有 T31 一台、且连上后就不再需要扫描 ⇒ 降到 10% 足够，
         *   首次连接最多晚 ~1 s，换来 Wi-Fi 稳定。 */
#if CONFIG_ONEYE_GAW01_TELE_ALWAYS_SCAN
        /* 2026-11-19???? TLV ????? = 100 ms?50% ????? Wi-Fi ??????
         * ??????? TLV ???? ? ??? = ???100% ??????
         * ?? 2 s ?????????????????TLV 4~6 s ???????
         * ???Wi-Fi ????????? `esp_coex_preference_set(ESP_COEX_PREFER_BT)` ???
         * ???????`lcfg.scan_window_ms = 100;` */
        lcfg.scan_window_ms = lcfg.scan_interval_ms;
#else
        lcfg.scan_window_ms = 100;
#endif
        /* 🔴 2026-10-26〔MG3 化 · 缓存按资源可配〕断网缓存条数**不再写死 512**（旧值逐字留痕：
         *   原代码 `lcfg.cache_entries = 512;`），改在初始化处按**本机资源**决定：
         *     · 有 PSRAM 且空闲 ≥ 256 KB ⇒ 512 条（可承受较长断网补传）；
         *     · 无 PSRAM、内部空闲 ≥ 80 KB ⇒ 64 条（约覆盖 2–3 分钟 2 s 帧）；
         *     · 否则 ⇒ **0（关闭）**：缓存每条 topic/json 都是堆分配，会和 BLE+TLS 抢内存，
         *       反而让"云掉线后 TLS 重连"分不到 13–16 KB 连续块（现场已复现）。
         *   语义：`cache_entries=0` ⇒ 断网期间子设备数据直接丢弃，由云侧影子 TTL + 重连补报兜底。
         *   ⚠️ 这是产品已批准的"允许丢帧/补报"口径（用户 2026-10-26 裁定）。 */
        {
            size_t psram_free = 0;
            size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
#if CONFIG_SPIRAM
            psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
#endif
            uint32_t cache_n = 0;
            if (psram_free >= 256u * 1024u) {
                cache_n = 512;      /* 有 PSRAM：可承受较长断网补传 */
            }
            /* 无 PSRAM（C6-GEEK）⇒ 0：实测 BLE 连接 + TLS 会话后 largest 只剩 5–10 KB，
             * 断网缓存一旦堆积就会挤掉 TLS 重连所需的 13–16 KB 连续块 ⇒ 优先保"能重连"，
             * 断网数据靠云侧影子 TTL + 重连补报兜底（用户已批准"允许丢帧/补报"口径）。 */
            lcfg.cache_entries = cache_n;
            ESP_LOGI(TAG, "断网缓存策略（按资源自适应）：psram_free=%u B / internal_free=%u B "
                          "⇒ cache_entries=%u（0=关闭，断网数据丢弃靠云侧影子兜底）",
                     (unsigned)psram_free, (unsigned)int_free, (unsigned)cache_n);
        }
        /* 🔴 2026-10-25 真机订正：从 true 改成 **false**。
         *   原值 true = 「广播里有名字/服务就接」，现场环境里那些无关 BLE 设备（耳机/iBeacon 等）
         *   也会被接进 4 个槽位 ⇒ 槽位被占满后 `ble_scan_start()` 因 `free_slot_count()<=0`
         *   直接返回 ⇒ **真正的 T31 永远扫不到 / 屏上 sub 一直是 0**（重启才恢复，因为槽位清空）。
         *   产品口径也是"只接自己的子设备"：⛔ 不认识机型就别连。 */
        lcfg.passthrough_unknown = false;

        if (oneye_link_init(&lcfg) != ONEYE_LINK_OK) {
            ESP_LOGE(TAG, "oneye_link_init 失败 ⇒ **T31 子设备接入不可用**"
                          "（云端仍在线，但不会有温度；检查 BLE deinit 是否早于本调用）");
            res_report("link-init-FAILED（NimBLE 没起来）");
        } else {
            res_report("post-link-init（NimBLE central 已起）");
            const char *t31 = oneye_link_profile_builtin_t31();
            if (oneye_link_profile_register_json(t31, strlen(t31)) != ONEYE_LINK_OK) {
                ESP_LOGE(TAG, "内置 T31 档案注册失败");
            }

            /* ---- 云端下发过的档案（NVS 里的 linkProfile）先注册回来 --------------------
             * 🔴 2026-10-23 真机订正（顺序是硬的，与上一版**相反**）：
             *   上一版 = 内置 → SIM → NVS；真机结果仍是 `cmd=0x00 + RAW_FRAME[8]`（解码走
             *   passthrough），说明**运行时生效的不是 SIM 档**（NVS 里那条云端扁平档按同 model
             *   后来居上覆盖了 SIM）。⇒ 本仓自测阶段把顺序钉成：
             *     ① 内置 t31.json（保证有基础档）
             *     ② NVS/云端下发档（先让它进来，校验不合法则回退 SIM 并写回自愈）
             *     ③ **SIM 完整档（最后注册，同 model 一定赢）** ⇒ 保证 COM13 模拟器解码走 SIM
             *   ⚠️ 接真 T31 时把 ③ 去掉（改为云端档最后注册）。
             *   顺序仍必须早于 `oneye_link_start()`（link-sdk 要求"先有档案再 start"）。 */
            gw_child_restore_profiles();

            /* ③ 覆盖为"模拟器自洽档案"（**同一 model = 覆盖**）：
             * 内置 t31.json 的 cmd 0x01 `fields: []`（真 T31 的 body 编码尚未解出）
             * ⇒ 用本仓 COM13 模拟器的帧体自洽口径补上字段映射，温度才能进 TLV 0x10。
             * 🔴 2026-10-23：常量已**上移为共享事实源** `gw_child_sim_profile_t31()`
             *   （gw_child.c）—— 档案回退（下发残缺 / NVS 不合法）用的也是这一份。
             *   `body_len: 0` = 按帧动态取长度（0x01=4 B、0xB1=3 B）。
             * ⚠️ 接**真 T31** 时删掉这份覆盖、改用内置 t31.json。 */
            {
                const char *sim = gw_child_sim_profile_t31();
                oneye_link_err_t prc =
                    oneye_link_profile_register_json(sim, strlen(sim));
                if (prc == ONEYE_LINK_OK) {
                    ESP_LOGI(TAG, "已注册**模拟器** T31 档案覆盖（cmd 0x01: temp i16le@0 → TLV 0x10；"
                                  "%u B；真 T31 编码未解出，本档案只保证本仓两块板自洽）",
                             (unsigned)strlen(sim));
                } else {
                    ESP_LOGW(TAG, "模拟器档案注册失败（%d）⇒ 退回内置档案：温度将只能靠透传原始帧",
                             (int)prc);
                }
                /* 🔴 2026-10-23 开机自检（用户要求，避免再盲烧）：硬编码样本帧验解码路径，
                 *   目标 `cmd=0x01 temp=3668`；打印运行时档案数/模型与生效档命令/字段数。 */
                gw_child_profile_selftest();
            }

            if (oneye_link_register_event_cb(on_link_event, NULL) != ONEYE_LINK_OK) {
                ESP_LOGE(TAG, "link 事件回调注册失败 ⇒ 收不到子设备数据");
            }

            /* ⚠️ 2026-10-23 内存批（第二轮，真机反馈后）：判据点 = `link_start` **之前**。
             *   第一轮真机读数：`post-link-init largest_internal=31744` → event 库一起就掉到
             *   `7680` → `oneye_link_start 失败`。⇒ event 库必须再往后挪到 start **之后**。 */
            /* ========================================================================
             * ★ 2026-10-23 内存批（第二轮）：event 库挪到 `oneye_link_start()` **之后**。
             *   第一轮放在 start 之前 ⇒ 真机 `largest_internal=7680` 不够，start 失败。
             * ⚠️ 风险（如实登记）：start 后到本段执行之间的毫秒级窗口内，若子设备立刻上报，
             *   首帧会因 event 库未起而丢（日志里有 `rc=STATE` 可判；扫描命中通常 ≥1 s）。
             * ⛔ 不要再挪回 start 之前：那是真机验证过的 OOM 点。
             * ======================================================================== */
            {
                oneye_dev_event_config_t ev_cfg;
                oneye_dev_sdk_err_t erc;

                memset(&ev_cfg, 0, sizeof(ev_cfg));
                ONEYE_DEV_STRUCT_INIT(ev_cfg);
                ev_cfg.enabled = true;
                ev_cfg.track_enabled = false;
                /* 2026-11-18?S3-4MB ????link_start ???? free=15 KB / largest=7.6 KB?
                 * 4+4 KB ? event ?????init ?? ? ?? rc=-2 STATE??
                 * ????? sub.* / status ??**??**?<1 KB???? 1+1 KB ??? */
                ev_cfg.queue_bytes = 1u * 1024u;
                ev_cfg.offline_bytes = 1u * 1024u;
                /* 2026-11-04〔C6 共存降载 · 恢复〕子设备 2 s 一轮产 4 条 sub.telemetry；
                 * 200 ms 窗口 ⇒ 每轮 4 次 QoS1/TLS 写，真机实测每 ~55 s 就撞一次
                 * `flush 发送失败 rc=-4（超时 5000 ms）` ⇒ 链路 DOWN。
                 * 1.5 s 窗口把同一轮合成 1 帧，TLS 写次数降到约 1/4。
                 * ⚠️ 之前的“证书混入 event/up”已定位为 T31 云端档重复注册/free
                 *   （profile 悬垂），不是批量窗口；该根因已在 gw_child.c 用
                 *   `t31_builtin_only` 修掉，且有 SDK 层 event/up 信封哨兵兜底。 */
                ev_cfg.batch_window_ms = 1000;
                ev_cfg.max_items_per_frame = 4;
                ev_cfg.item_bytes = 1u * 1024u;   /* ?? JSON ?????? 118 B?1 KB ? */
                ev_cfg.event_cb = on_dev_event;
                ev_cfg.user_ctx = NULL;

                erc = oneye_dev_event_init(&ev_cfg);
                if (erc == ONEYE_DEV_SDK_OK) {
                    ESP_LOGI(TAG, "event 库已起（**link_start 之前**；queue=%u B / offline=%u B / track=off）"
                                  "⇒ sub.* 可上行",
                             (unsigned)ev_cfg.queue_bytes, (unsigned)ev_cfg.offline_bytes);
                } else {
                    ESP_LOGE(TAG, "event 库初始化失败（%s）⇒ 子设备事件不会上行（影子与回执不受影响）",
                             oneye_dev_sdk_strerror(erc));
                }
                res_report("event-init（link_start 之前：largest 更大，event 面才装得下）");
            }
            res_report("pre-link-start（NimBLE central 已起、link_start 前）");
#if 0 /* A/B 实验结束（2026-10-25）：恢复正式行为 = 正常启动 BLE 扫描/接入。
       * 实验结论见 logs/th-20261025-c6-smoke/ab2-bleoff.txt：BLE 关闭 7 分钟
       * beacon 超时 0 / Wi-Fi 断开 0 / 云掉线 0 ⇒ 共存确为根因；后续按"降低 BLE 占空比"方案处置。 */
            ESP_LOGW(TAG, "⚠️ 台面 A/B：**跳过 oneye_link_start()** ⇒ BLE 中央完全停用（测试共存影响）");
#else
            if (oneye_link_start() != ONEYE_LINK_OK) {
                ESP_LOGE(TAG, "oneye_link_start 失败 ⇒ 不扫描子设备");
            } else {
                ESP_LOGI(TAG, "★ T31 接入已启动：扫描 1000/200 ms、最多 4 链路、"
                              "命中 `T31*` + 服务 FFF0、notify FFF1");
                gw_adv_start();  /* 床护栏传感器 v5 广播接收（纯广播、不连接） */
                res_report("post-link-start（扫描已启动）");
            }
#endif

            /* ★🔴 2026-10-23（真机 `子设备事件队列满`）：**先建队列 + 任务，再建 event 库**。
             *   上一版顺序 = 先 init event（≈34 KB 内部 RAM）→ 再 `xTaskCreate(gw_child, 8192)`；
             *   内存一紧任务创建就会失败，而**队列仍在**（`on_link_event` 照发）⇒ 从此无人出队，
             *   真机表现正是「队列满 + 后续无任何上报日志」。
             *   任务先起：event 库尚未 init 时上报只会返回 STATE（带 rc/耗时日志），
             *   队列始终有人排空 ⇒ ⛔ 不会堵死。 */
            if (!gw_child_report_start()) {
                ESP_LOGE(TAG, "子设备任务未起 ⇒ child.pair 与 sub.* 都不可用（影子与温度日志仍工作）");
            }

        }
    }

    if (xTaskCreate(stats_task, "gw_stats", GW_STATS_TASK_STACK, NULL, GW_STATS_TASK_PRIO,
                    NULL) != pdPASS) {
        ESP_LOGW(TAG, "统计任务创建失败（仅影响日志，不影响上云）");
    }

    res_report("cloud-start（SDK + link 都已起步）");

    /* ★ 2026-12-02 内存闸门（fail-closed）：判据点与 A 批统计**逐字同口径**
     *   （`phase=cloud-start`）。不足 ⇒ ERROR（读数/阈值/口径）+ **立即整机重启**，
     *   ⛔ 不带病起链路。（第二轮试过"原地等待重测"，真机 21 次判据 0 次恢复 ⇒ 已回退；
     *   逐字留痕见 9b 注释。） */
    cloud_gate_after_cloud_start();

    ESP_LOGI(TAG, "云链路 + T31 接入均已就绪；本任务退出（栈让给 BLE/TLS）");
    vTaskDelete(NULL);
}

/* ============================================================================
 * 10. 入网后收敛点（**唯一**触发边；所有配网通道共用）
 *
 * ★ 执行上下文与触发边分离（2026-10-20 devkitc 真机踩到栈溢出后的根治口径）：
 *   `on_wifi_ready()` 跑在 **sys_evt**（CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE，缺省 2304）
 *   ⇒ 这里只许**常数级**动作：停广播 + 任务通知。
 *   重活（加密上报 / mbedtls 授时 / deinit NimBLE / 建上云任务）全在 `wifi_ready`（8192）。
 * ============================================================================ */
static TaskHandle_t s_ready_task;
static bool s_cloud_started;
/* 本次启动是否处于「按键请求的 BLE 配网广播模式」：成功入网后清掉，供 10 min 兜底任务判断。 */
static volatile bool s_prov_boot_mode;

/* `s_ble_fresh_prov` 的**定义**在 cloud_start_task 之前（那里要用它打"上云路径"日志）；
 * 这里是它的**写入点**说明，⛔ 不要在此重复定义。 */

/* 本次开机是否「经 BLE 配网成功」刚入网 —— 判据 = 凭据来源的规范标签 == "ble"
 * （取值闭集见 `wifi_prov.h:248`）。**只读、可重入、无副作用**。
 * 宽限窗关闭（`CONFIG_ONEYE_T31_PROV_GRACE_SEC=0`）时恒 false ⇒ 完全退回旧行为。 */
static bool wifi_ready_is_ble_fresh(void)
{
#if CONFIG_ONEYE_T31_PROV_GRACE_SEC > 0
    const char *src = wifi_prov_source();
    return src != NULL && strcmp(src, "ble") == 0;
#else
    return false;
#endif
}

static void wifi_ready_work(void)
{
    if (s_cloud_started) {
        return;                        /* 上云链路只启动一次（重连不重建） */
    }
    s_cloud_started = true;

    ESP_LOGI(TAG, "Wi-Fi 已入网：ip=%s（ssid=%s，来源 %s）",
             wifi_prov_ip(), wifi_prov_ssid(), wifi_prov_source());

    /* ★★ 2026-10-23 用户裁定：「deinit BLE 的时机需要重新设计，要确保给 App 返回结果
     *    让其能发起绑定请求后才能执行」。⇒ 本次经 BLE 配网时：
     *      ① 先把 `prov.status{connected, ip}` 发给 App（BLE 仍活着，走 SDK 既有发送路径）；
     *      ② 再进宽限窗：保持 BLE 广播/可连接 N 秒（CONFIG_ONEYE_T31_PROV_GRACE_SEC），
     *         期间⛔ 不 deinit、⛔ 不启云链路；**会话断开即提前结束**（2026-10-23 用户反馈
     *         「添加成功，但用时很久」⇒ 不再死等满窗）；
     *      ③ 窗满/提前结束才 deinit（下面的既有路径）。
     *    NVS 已有凭据的普通开机⛔ 不走本窗（尽快上云，保持旧行为）。 */
    bool prov_status_sent = false;
    s_ble_fresh_prov = wifi_ready_is_ble_fresh();
    if (s_ble_fresh_prov) {
        esp_err_t prc = wifi_prov_ble_report_prov_connected(wifi_prov_ssid(), wifi_prov_ip(),
                                                            wifi_prov_source());
        if (prc == ESP_OK) {
            prov_status_sent = true;
            ESP_LOGI(TAG, "★ prov.status{state=connected, ip=%s} 已交给 BLE 发送路径 ⇒ "
                          "App 可立即发起绑定请求", wifi_prov_ip());
        } else if (prc == ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "prov.status 未发出（link 未 init/未 start）⇒ App 可能收不到配网结果");
        } else {
            ESP_LOGW(TAG, "prov.status 发送失败（%s）⇒ App 可能收不到配网结果；"
                          "宽限窗仍保持 BLE 可连接", esp_err_to_name(prc));
        }

#if CONFIG_ONEYE_T31_PROV_GRACE_SEC > 0
        {
            /* 提前结束（2026-10-23 用户反馈「添加成功，但用时很久」）：
             *   App 完成绑定后会**断开 BLE** ⇒ 每秒轮询 SDK 只读快照
             *   （`wifi_prov_ble_session_connected()` → `oneye_dev_ble_get_status()->connected`），
             *   观察到「有连接 → 断开」即立刻结束宽限；
             *   最短驻留 PROV_GRACE_MIN_S = 5 s（防 App 刚报完 connected 就闪断把窗口掐死）。 */
            const int PROV_GRACE_MIN_S = 5;
            const int total = (int)CONFIG_ONEYE_T31_PROV_GRACE_SEC;
            bool seen_conn = false;
            int disc_polls = 0;
            int elapsed = 0;

            ESP_LOGI(TAG, "[prov-grace] 进入宽限窗 %d s：BLE 保持广播/可连接、"
                          "⛔ 不 deinit、⛔ 不启动云链路（等 App 绑定；会话断开则提前结束）", total);
            for (elapsed = 0; elapsed < total; elapsed++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (wifi_prov_ble_session_connected()) {
                    disc_polls = 0;
                    if (!seen_conn) {
                        seen_conn = true;
                        ESP_LOGI(TAG, "[prov-grace] 检测到配网会话已连接（App 正在与设备交互）");
                    }
                } else if (seen_conn) {
                    disc_polls++;
                    if (disc_polls >= 2 && (elapsed + 1) >= PROV_GRACE_MIN_S) {
                        ESP_LOGI(TAG, "[prov-grace] 会话断开 ⇒ 提前结束宽限（已等 %d s / 上限 %d s）",
                                 elapsed + 1, total);
                        break;
                    }
                } else if (prov_status_sent && (elapsed + 1) >= PROV_GRACE_MIN_S) {
                    /* 窗口内一次都没观察到连接：App 已结束配网会话（或从未重连）⇒ 不再干等 */
                    ESP_LOGI(TAG, "[prov-grace] 未观察到配网会话（App 未重连）⇒ 提前结束宽限"
                                  "（已等 %d s / 上限 %d s）", elapsed + 1, total);
                    break;
                }
                if (((elapsed + 1) % 5) == 0 && (elapsed + 1) < total) {
                    ESP_LOGI(TAG, "[prov-grace] 剩余 %d s（保持 BLE 可连接，等待 App 绑定）",
                             total - (elapsed + 1));
                }
            }
            if (elapsed >= total) {
                ESP_LOGI(TAG, "[prov-grace] 宽限窗满 %d s（未收到会话断开信号）", total);
            }
            ESP_LOGI(TAG, "[prov-grace] 结束宽限 ⇒ 释放 NimBLE 整栈、切换 link-sdk 作中心");
        }
#endif
    }

    /* ---- ① 释放 NimBLE 整栈：把 BLE 让给 link-sdk 作中心 -------------------------
     * 硬要求：必须在 **8192 栈的任务**里调（`nimble_port_stop()` 要等主机任务退出，属阻塞动作），
     * ⛔ 不能放 sys_evt，⛔ 不能在 cloud_start_task 里（那时 LInk 已要 init，晚一步就起不来）。 */
    res_report("pre-ble-deinit（已入网；宽限窗已结束）");
    {
        esp_err_t ble_rc = wifi_prov_ble_deinit_after_provisioned();
        if (ble_rc == ESP_OK) {
            ESP_LOGI(TAG, "★ NimBLE 整栈已释放（配网外设使命结束）⇒ 交由 oneye-link-sdk 重建作中心");
        } else {
            ESP_LOGW(TAG, "NimBLE deinit 未成功（%s）⇒ link-sdk 可能起不来（看下面 oneye_link_init 结果）",
                     esp_err_to_name(ble_rc));
        }
    }
    res_report("post-ble-deinit（建云链路前）");

    /* ---- ② 授时：严格 TLS 必须"先有钟再建链"（失败仅 WARN，不阻塞上云）----------- */
    if (!sntp_boot_sync()) {
        ESP_LOGW(TAG, "SNTP 授时未成功（仅 WARN）⇒ 严格 TLS 下可能 BADCERT_FUTURE"
                      "（可临时 CONFIG_ONEYE_FW_TLS_INSECURE=y 定位，⛔ 生产禁止）");
    }

    /* ---- ③ 建上云任务 ------------------------------------------------------------ */
    if (xTaskCreate(cloud_start_task, "gw_cloud", GW_CLOUD_TASK_STACK, NULL, GW_CLOUD_TASK_PRIO,
                    NULL) != pdPASS) {
        s_cloud_started = false;       /* 内存不足 ⇒ 允许下一次 GOT_IP 再试 */
        ESP_LOGE(TAG, "上云任务创建失败（内存不足）—— 设备已联网但不会上平台");
        return;
    }
    ESP_LOGI(TAG, "已联网 → 启动上云（oneye-dev-sdk）");
}

static void ready_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* 等 on_wifi_ready() 的一次通知 */
        wifi_ready_work();
    }
}

static void ready_worker_start(void)
{
    if (xTaskCreate(ready_worker_task, "wifi_ready", GW_READY_TASK_STACK, NULL,
                    GW_READY_TASK_PRIO, &s_ready_task) != pdPASS) {
        s_ready_task = NULL;
        ESP_LOGE(TAG, "入网后处理器（8192 B）创建失败 ⇒ 入网后重活退回 sys_evt（⚠️ 退化路径，有溢出风险）");
        return;
    }
    ESP_LOGI(TAG, "入网后处理器已起步（task=wifi_ready stack=%d）：BLE deinit / SNTP / 建云任务都在它里面",
             (int)GW_READY_TASK_STACK);
}

/* 收敛点本体：**运行在 sys_evt** ⇒ 只许常数级动作 */
static void on_wifi_ready(void)
{
    /* 已入网 ⇒ 退出“按键请求的配网广播模式”，10 min 兜底任务不再重启。 */
    s_prov_boot_mode = false;
    if (!s_cloud_started && wifi_ready_is_ble_fresh()) {
        /* ★ 宽限窗：⛔ 不停广播 —— App 收到 prov.status{connected} 后要**再连一次设备**
         *   发绑定请求；此刻停广播它就找不到设备（用户 2026-10-23 逐字裁定）。
         *   ⚠️ 本分支只打一行日志，真正的等待在 wifi_ready_work（8192 任务，可阻塞）。 */
        ESP_LOGI(TAG, "[prov-grace] 本次为 BLE 配网成功 ⇒ **保持广播**（宽限 %d s，等 App 绑定）",
                 (int)CONFIG_ONEYE_T31_PROV_GRACE_SEC);
    } else {
        wifi_prov_ble_stop_advertising();     /* 已入网 ⇒ 停广播（幂等） */
    }

    if (s_ready_task != NULL) {
        if (xTaskNotifyGive(s_ready_task) != pdPASS) {
            ESP_LOGW(TAG, "通知 wifi_ready 失败（本次不入网后流程；下一段 GOT_IP 会再来）");
            return;
        }
        return;
    }
    ESP_LOGW(TAG, "[diag] wifi_ready 未起步 ⇒ 退回 sys_evt 直接执行（⚠️ 退化路径）");
    wifi_ready_work();
}

/* Wi-Fi 会话结束（断开）：只留痕。
 * ⚠️ 本工程**不**在这里做任何重活：`s_cloud_started` 保持 true（上云链路不重建），
 *    SDK 自己重连；link-sdk 的 BLE 中心也不受 Wi-Fi 影响。 */
static void on_wifi_disconnected(void)
{
    ESP_LOGW(TAG, "Wi-Fi 断开（本段配网会话结束）⇒ SDK 自动重连；"
                  "BLE 中心（T31 接入）不受影响");
}

/* ============================================================================
 * 11. 配网启动：NVS 凭据优先 → 否则 BLE 配网通道
 *
 * ⚠️ 本机型**只有 BLE 一条交互式通道**（无 SD 卡槽）：`CONFIG_ONEYE_FW_ENABLE_WIFI_FILE`
 *    这个符号在本工程根本不存在 ⇒ C3 凭据文件那一段编不进来（不是"忘了打开"）。
 * ⛔ 本函数**不做任何"入网后"动作**：那些全在 on_wifi_ready() 的收敛点下游。
 * ============================================================================ */
/* ============================================================================
 * 11b. 按键请求的「下次启动进入 BLE 配网广播」
 *
 * 为什么不能即时起广播：配网完成后 NimBLE 已被 `wifi_prov_ble_deinit_after_provisioned()`
 * 交给 link-sdk 做中心（连接 T31）；link-sdk 没有 stop/deinit ⇒ 只能重启到配网启动模式。
 * 🔴 2026-11-04 实测：`RTC_DATA_ATTR` 在 C6 的 `esp_restart()` 后**没有可靠保留**（长按重启
 *    直接连回 WiFi）⇒ 改用 **NVS 一次性键**（复位/断电都不丢；读完即擦）。
 * ============================================================================ */
#define GW_PROV_NVS_NS  "oneye_prov"
#define GW_PROV_NVS_KEY "boot_adv"

void prov_boot_request_set(void)
{
    nvs_handle_t h;
    esp_err_t rc = nvs_open(GW_PROV_NVS_NS, NVS_READWRITE, &h);
    if (rc == ESP_OK) {
        rc = nvs_set_u8(h, GW_PROV_NVS_KEY, 1u);
        if (rc == ESP_OK) {
            rc = nvs_commit(h);
        }
        nvs_close(h);
    }
    ESP_LOGW(TAG, "已置位：下次启动进入 BLE 配网广播（NVS %s/%s，rc=%d；⛔ 不擦 WiFi 凭据）",
             GW_PROV_NVS_NS, GW_PROV_NVS_KEY, (int)rc);
}

bool prov_boot_request_take(void)
{
    nvs_handle_t h;
    uint8_t v = 0u;
    bool valid = false;

    if (nvs_open(GW_PROV_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_get_u8(h, GW_PROV_NVS_KEY, &v) == ESP_OK && v == 1u) {
            valid = true;
        }
        (void)nvs_erase_key(h, GW_PROV_NVS_KEY);
        (void)nvs_commit(h);
        nvs_close(h);
    }
    return valid;
}

/* 配网广播模式兜底：10 min 内没入网 ⇒ 重启回正常 WiFi（否则设备一直不上云）。 */
static void prov_boot_fallback_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(10u * 60u * 1000u));
    if (s_prov_boot_mode) {
        ESP_LOGW(TAG, "配网广播 10 min 未完成入网 ⇒ 重启回正常 WiFi");
        esp_restart();
    }
    vTaskDelete(NULL);
}

static void gw_wifi_prov_boot(void)
{
    char ssid[WIFI_PROV_SSID_MAX] = { 0 };
    char pass[WIFI_PROV_PASS_MAX] = { 0 };
    const bool force_prov = prov_boot_request_take();

    ESP_LOGI(TAG, "[prov-boot] force_prov=%d（NVS 一次性键 %s/%s；0=正常 WiFi，1=按键要求广播）",
             (int)force_prov, GW_PROV_NVS_NS, GW_PROV_NVS_KEY);
    if (force_prov) {
        ESP_LOGW(TAG, "按键请求生效：**本次跳过 NVS WiFi 连接，直接进入 BLE 配网广播**"
                      "（WiFi 凭据保留；10 min 未入网则自动重启回正常 WiFi）");
    } else if (wifi_prov_load_nvs(ssid, sizeof(ssid), pass, sizeof(pass)) == ESP_OK &&
               ssid[0] != '\0') {
        if (wifi_prov_submit_credentials(ssid, pass, WIFI_PROV_CHAN_NVS) == ESP_OK) {
            ESP_LOGI(TAG, "NVS 记忆的 Wi-Fi 入网成功（ssid=%s）⇒ **本次不进 BLE 配网广播**；"
                          "上云链路由收敛点下游自动启动", ssid);
            return;
        }
        ESP_LOGW(TAG, "NVS 凭据未能入网（ssid=%s）⇒ 继续起 BLE 配网通道（AP 暂时不可达属预期）",
                 ssid);
    }

#if CONFIG_ONEYE_FW_ENABLE_BLE_PROV
    wifi_prov_ble_set_autostart(true);    /* 开机即广播（本工程缺省不按键门控） */
    if (wifi_prov_ble_start() == ESP_OK) {
        /* 只要本次靠 BLE 配网广播启动（按键请求 或 NVS 无可用 WiFi），就进入“配网模式”：
         * ① Wi-Fi 自愈看门狗不得在 180 s 时重启（会打断 300 s 配网窗口）；
         * ② 10 min 兜底重启，避免设备永久停在广播态。 */
        s_prov_boot_mode = true;
        if (xTaskCreate(prov_boot_fallback_task, "gw_prov_fb", 3072, NULL, 3, NULL) != pdPASS) {
            ESP_LOGW(TAG, "配网广播兜底任务创建失败（内存不足）⇒ 需手动复位退出配网模式");
        }
        if (force_prov) {
            ESP_LOGW(TAG, "★ 长按触发的 BLE 配网广播已开启：App 现在可扫描 **ONEYE-<后缀>**"
                          "（窗口 %d s；成功入网或 10 min 超时后退出）",
                     (int)CONFIG_ONEYE_FW_BLE_PROV_PAIRING_WINDOW_S);
        } else {
            ESP_LOGW(TAG, "无可用 NVS WiFi ⇒ 已进入 BLE 配网广播（窗口 %d s；10 min 未入网自动重启）",
                     (int)CONFIG_ONEYE_FW_BLE_PROV_PAIRING_WINDOW_S);
        }
        ESP_LOGW(TAG, "下一步：手机 App 扫描并连接 **ONEYE-<广播名后缀>**，"
                      "配对凭据 = **一次性 chal**（⛔ 配对阶段不判 code）；"
                      "本机档位 甲 ALPHA ⇒ prov.verify.req **必经**（与 creds.node_id 逐字比对）");
        ESP_LOGW(TAG, "长按 BOOT ≥ %u ms = **重启进入 BLE 配网广播**（保留 WiFi 凭据）",
                 (unsigned)GW_KEY_HOLD_MS);
        res_report("ble-ready（NimBLE 已起栈；入网前）");
        return;
    }
    if (force_prov) {
        ESP_LOGE(TAG, "按键请求的 BLE 配网广播启动失败 ⇒ 重启回正常 WiFi");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }
    ESP_LOGE(TAG, "BLE 配网通道启动失败 ⇒ 本次启动不会上云（本机型没有第二条配网通道）");
#else
    ESP_LOGE(TAG, "本构建未启用 BLE 配网通道（CONFIG_ONEYE_FW_ENABLE_BLE_PROV=n）"
                  "且无 SD 卡通道 ⇒ **一条配网通道都没有**（配置错误）");
#endif
}

/* ============================================================================
 * 12. 按键：**长按 BOOT ≥3 s = 重启进入 BLE 配网广播（保留 WiFi 凭据）**
 *
 * 为什么是"重启"而不是"就地重新配网"（本工程的硬约束）：
 *   `oneye-link-sdk` **没有 stop/deinit** ⇒ 一旦 NimBLE 被它接管作中心，就无法在运行期
 *   退回 peripheral 重新配网。⇒ 重新配网 = 置 RTC 请求标志 + `esp_restart()`；
 *   下次启动 `gw_wifi_prov_boot()` 跳过 NVS WiFi、直接起 BLE 广播。⛔ 不新增 SDK API。
 * ⚠️ 短按（< 3 s）无副作用；RESET = 硬件复位。
 * ============================================================================ */
/* ⚠️ 2026-10-25 C6 换板后清理：本段（`key_gate_*`，监听 **GPIO0**）是 S3/Korvo-2 时代的实现，
#if CONFIG_ONEYE_GAW01_BOARD_KEY
 *   C6-GEEK 的真按键是 **GPIO9**（由 `board_key.c` 的 `board_key_start()` 负责）。
#else
    ESP_LOGI(TAG, "本板无按键（CONFIG_ONEYE_GAW01_BOARD_KEY=n）⇒ 不启动 board_key（避免浮空 ADC 误触发重配网）");
#endif
 *   两条都开着会让 C6 的串口同时打「按键就绪：长按 BOOT(GPIO0)」和「板载 BOOT 按键已启动：GPIO9」，
 *   容易误判到底哪个键生效（C6 上 GPIO0 没有按键）⇒ **C6 构建把它整段关掉**，只留 board_key.c。 */
#if !CONFIG_IDF_TARGET_ESP32C6
static void key_gate_task(void *arg)
{
    bool pressed = false;
    bool long_fired = false;
    int64_t t0 = 0;

    (void)arg;
    for (;;) {
        const bool down = (gpio_get_level(GW_BOOT_GPIO) == 0);
        const int64_t now = esp_timer_get_time();

        if (down && !pressed) {
            pressed = true;
            long_fired = false;
            t0 = now;
            ESP_LOGI(TAG, "[key] BOOT(GPIO0) 按下：按住 ≥ %u ms = 忘记 WiFi 凭据并重启；短按无动作",
                     (unsigned)GW_KEY_HOLD_MS);
        } else if (!down && pressed) {
            pressed = false;
            if (!long_fired) {
                ESP_LOGI(TAG, "[key] BOOT(GPIO0) 短按（%lld ms < %u ms）⇒ 无动作",
                         (long long)((now - t0) / 1000), (unsigned)GW_KEY_HOLD_MS);
            }
        } else if (down && pressed && !long_fired &&
                   (now - t0) >= (int64_t)GW_KEY_HOLD_MS * 1000) {
            long_fired = true;
            ESP_LOGW(TAG, "[key] 长按 BOOT(GPIO0) ≥ %u ms ⇒ 忘记 WiFi 凭据 + 重启（重新配网）",
                     (unsigned)GW_KEY_HOLD_MS);
            /* `wifi_prov_forget_wifi()` 会 esp_wifi_stop()（阻塞）⇒ 必须在任务上下文调用 */
            esp_err_t rc = wifi_prov_forget_wifi("BOOT-3s-reprovision");
            if (rc != ESP_OK) {
                ESP_LOGE(TAG, "[key] 忘记 WiFi 失败（%s）⇒ 仍重启；若下次开机仍自动连旧网，请再按一次"
                              "或擦 nvs 分区", esp_err_to_name(rc));
            }
            ESP_LOGW(TAG, "[key] 重启中…… 下次上电 NVS 无 Wi-Fi 凭据 ⇒ 直接进 BLE 配网广播");
            vTaskDelay(pdMS_TO_TICKS(300));
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(GW_KEY_POLL_MS));
    }
}

static void key_gate_start(void)
{
    gpio_config_t io = { 0 };

    io.pin_bit_mask = (1ULL << (int)GW_BOOT_GPIO);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    if (gpio_config(&io) != ESP_OK) {
        ESP_LOGW(TAG, "BOOT 键（GPIO%d）配置失败 ⇒ 长按重配不可用（只能 RESET / 重烧）",
                 (int)GW_BOOT_GPIO);
        return;
    }
    if (xTaskCreate(key_gate_task, "gw_key", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "按键任务创建失败（内存不足）⇒ 长按重配不可用");
        return;
    }
    ESP_LOGI(TAG, "按键就绪：长按 BOOT(GPIO0) ≥ %u ms = 忘记 WiFi + 重启（重新配网）；短按无副作用",
             (unsigned)GW_KEY_HOLD_MS);
}
#endif /* !CONFIG_IDF_TARGET_ESP32C6 */

/* ============================================================================
 * 12b. 板载屏 UI 任务（2026-10-25 用户要求）
 *
 * 用户逐字：「其上屏幕需要实现简易的GUI，显示连接的温感子设备的温度数据以及当前wifi
 *            连接状态（一个wifi图标展示是否连接以及信号强度），UI背景图在
 *            E:\Oneye\logo\oneye1.png」
 *
 * 分工：**本任务只取状态 + 判变化 + 调 board_lcd_render()**；像素级绘制全在 board_lcd.c。
 *   · WiFi 状态：直接问 `esp_wifi_sta_get_ap_info()`（成功 = 已连上 AP，rssi = 信号强度）；
 *   · 温度/电量/子设备在线：SDK/link 回调写的 volatile 快照（见 §0b）；
 *   · 云链路：dev-sdk 的 CLOUD_LINK_UP/DOWN 事件。
 * 刷新策略：**状态变了才重绘**（SPI 40 MHz 全屏 ≈ 20–40 ms），另加 RSSI 5 dBm 分桶，
 *   避免信号抖动把 SPI 打成常亮。
 * ============================================================================ */
static void lcd_ui_task(void *arg)
{
    (void)arg;
    int  last_temp = INT32_MIN;
    int  last_rssi_bucket = INT32_MIN;
    int  last_batt = INT32_MIN;
    int  last_hall = INT32_MIN;
    bool last_wifi = false;
    bool last_sub = false;
    bool last_cloud = false;
    bool last_has_temp = false;
    bool first = true;
    uint32_t renders = 0;

    for (;;) {
        lcd_status_t st;
        wifi_ap_record_t ap;

        memset(&st, 0, sizeof(st));
        memset(&ap, 0, sizeof(ap));
        st.wifi_connected = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
        st.wifi_rssi = st.wifi_connected ? (int)ap.rssi : 0;
        st.cloud_up = s_ui_cloud_up;
        const int64_t now_ms = esp_timer_get_time() / 1000;
        st.sub_online = s_ui_sub_online;
        /* 2026-10-26〔分帧属性各自保鲜〕温度/电量分别按**自己的到达时间**判断新鲜度：
         *   · 某帧没带该属性 ⇒ 不清值（保留上次）；
         *   · 超过保鲜窗口 ⇒ 显示未知（-- / --%）；
         *   · 子设备离线 ⇒ 上面 on_link_event 已把两属性清零，这里再受 sub_online 门控。 */
        st.has_temp = st.sub_online && s_ui_has_temp &&
                      (now_ms - s_ui_temp_ms) <= UI_TEMP_TTL_MS;
        st.temp_centi = s_ui_temp_centi;
        st.battery = (st.sub_online && s_ui_battery >= 0 &&
                      (now_ms - s_ui_batt_ms) <= UI_BATT_TTL_MS) ? s_ui_battery : -1;
        /* 2026-11-02〔多子设备〕任意一台 hallState=0 ⇒ 未锁；否则至少一台=1 ⇒ 已锁；
         *   没有任何子设备在保鲜窗口内报过 0x57 ⇒ -1（屏上 "--"）。 */
        st.hall_state = ui_hall_snapshot(now_ms);
        st.sub_model = s_ui_model;
        if (st.battery < 0 && st.sub_online) {
            /* 2026-10-26〔屏显 --% 修复 · 兜底〕若 TLV 路径还没拿到过电量（例如电量帧先于 UI 任务
             *   就绪），回退读 link-sdk 的"最近一次电量"（子设备表项里对连接是粘性的）。
             *   ⚠️ 用固定上界 8（= 本工程 max_links 5 + 余量），避免依赖未公开的 capacity()。 */
            for (size_t i = 0; i < 8u; i++) {
                oneye_link_subdev_info_t info;
                if (oneye_link_subdev_get(i, &info) && info.state == ONEYE_LINK_SUB_ONLINE &&
                    info.battery <= 100u) {
                    st.battery = (int)info.battery;
                    break;
                }
            }
        }

        const int rssi_bucket = st.wifi_rssi / 5;
        /* 重绘判据包含 RSSI 分桶（信号每变 5 dBm 刷一次）；**打日志只认状态变化**
         * （否则 WiFi 抖动会把串口刷成每秒一行） */
        const bool need_draw = first ||
                               st.wifi_connected != last_wifi ||
                               rssi_bucket != last_rssi_bucket ||
                               st.cloud_up != last_cloud ||
                               st.sub_online != last_sub ||
                               st.has_temp != last_has_temp ||
                               st.temp_centi != last_temp ||
                               st.battery != last_batt ||
                               st.hall_state != last_hall;
        const bool state_changed = first ||
                                   st.wifi_connected != last_wifi ||
                                   st.cloud_up != last_cloud ||
                                   st.sub_online != last_sub ||
                                   st.has_temp != last_has_temp ||
                                   st.temp_centi != last_temp ||
                                   st.battery != last_batt ||
                                   st.hall_state != last_hall;

        if (need_draw) {
            board_lcd_render(&st);
            renders++;
            first = false;
            last_wifi = st.wifi_connected;
            last_rssi_bucket = rssi_bucket;
            last_sub = st.sub_online;
            last_cloud = st.cloud_up;
            last_has_temp = st.has_temp;
            last_temp = st.temp_centi;
            last_batt = st.battery;
            last_hall = st.hall_state;
            if (state_changed) {
                /* 只在状态变化时打一行（也是"屏到底有没有在刷新"的判据） */
                ESP_LOGI(TAG, "[lcd] 刷新 #%u：wifi=%d rssi=%d cloud=%d sub=%d temp=%d.%02d batt=%d hall=%d",
                         (unsigned)renders, (int)st.wifi_connected, st.wifi_rssi, (int)st.cloud_up,
                         (int)st.sub_online, st.temp_centi / 100, abs(st.temp_centi % 100),
                         st.battery, st.hall_state);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* ============================================================================
 * 12c. Wi-Fi 自愈看门狗（2026-10-25 现场：Wi-Fi 会"卡死在连不上"的状态，重启才恢复）
 *
 * 现场证据（`wifi-drop-now.txt`）：85 s 内 `Wi-Fi 断开 reason=201`（NO_AP_FOUND）**35 次**，
 *   期间同一位置的路由器对 PC 可见、且设备**一重启 1.4 s 就重新连上** ⇒ 不是没信号，
 *   而是 STA/驱动内部状态卡住（共存 + 扫描 + 省电历史状态的坑）。
 * 策略（和"长按 BOOT 忘 WiFi"互补，⛔ 不清凭据）：
 *   · 连续断网 **60 s**  ⇒ 原地重启 Wi-Fi 驱动（`esp_wifi_stop()` → `start()`，保留 NVS 凭据）；
 *   · 连续断网 **180 s** ⇒ 整机 `esp_restart()`（真机已验证：重启是最可靠的自愈手段）。
 * 判据只用 `esp_wifi_sta_get_ap_info()`（= "有没有连上 AP"），⛔ 不看云链路（云掉线另有原因）。
 * ============================================================================ */
/* ============================================================================
 * 12d. 云端自愈 + 裸 TCP 探测（2026-10-25 现场：Wi-Fi 正常但到云端的 TCP 连不上）
 *
 * 现场证据（`io-to-fix.txt`）：Wi-Fi rssi=-40 且 DNS 正常，但
 *   `sock_connect: TCP 连接超时 host=mqtt.oneye.me port=18886 timeout=10000 ms`
 *   反复出现、SDK 重连全部失败 ⇒ 屏上 `cloud=0` 一直不恢复（只能人工复位）。
 * 本任务做两件事：
 *   ① **裸 TCP 探测**：云断 30 s 时，绕过 TLS/MQTT/DNS 直接对云公网 IP 的 443/18886 各连一次，
 *      把「SYN 是否通、耗时、errno」打出来 —— 下次一眼分清是运营商/防火墙丢 SYN，还是设备协议栈问题；
 *   ② **云端自愈**：云连续断 **120 s** ⇒ 整机重启（真机已验证重启必恢复；凭据/绑定都在 NVS，不丢配置）。
 * 判据用 `s_ui_cloud_up`（CLOUD_LINK_UP/DOWN 事件写的 volatile 快照），⛔ 不碰 Wi-Fi 逻辑
 *（Wi-Fi 有自己的 12c 看门狗）。
 * ============================================================================ */
static void tcp_probe(const char *ip, uint16_t port, uint32_t timeout_ms)
{
    struct sockaddr_in sa;
    int fd;
    int flags;
    int rc;
    int64_t t0;
    int64_t cost_ms;

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &sa.sin_addr) != 1) {
        ESP_LOGW(TAG, "[probe] %s:%u IP 非法", ip, (unsigned)port);
        return;
    }
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGW(TAG, "[probe] %s:%u socket() 失败 errno=%d", ip, (unsigned)port, errno);
        return;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }

    t0 = esp_timer_get_time();
    rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) {
        cost_ms = (esp_timer_get_time() - t0) / 1000;
        ESP_LOGI(TAG, "[probe] %s:%u ✅ TCP 直连成功（%lld ms，绕过 TLS/MQTT/DNS）",
                 ip, (unsigned)port, (long long)cost_ms);
    } else if (errno == EINPROGRESS) {
        fd_set wf;
        struct timeval tv;
        int sel;

        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        tv.tv_sec = (time_t)(timeout_ms / 1000u);
        tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
        sel = select(fd + 1, NULL, &wf, NULL, &tv);
        cost_ms = (esp_timer_get_time() - t0) / 1000;
        if (sel > 0) {
            int soerr = 0;
            socklen_t slen = (socklen_t)sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 && soerr == 0) {
                ESP_LOGI(TAG, "[probe] %s:%u ✅ TCP 直连成功（%lld ms）",
                         ip, (unsigned)port, (long long)cost_ms);
            } else {
                ESP_LOGW(TAG, "[probe] %s:%u ❌ TCP 失败 so_error=%d（%lld ms）",
                         ip, (unsigned)port, soerr, (long long)cost_ms);
            }
        } else if (sel == 0) {
            ESP_LOGW(TAG, "[probe] %s:%u ❌ TCP 超时（%u ms 未完成三次握手）",
                     ip, (unsigned)port, (unsigned)timeout_ms);
        } else {
            ESP_LOGW(TAG, "[probe] %s:%u ❌ select 失败 errno=%d", ip, (unsigned)port, errno);
        }
    } else {
        ESP_LOGW(TAG, "[probe] %s:%u ❌ connect 立即失败 errno=%d", ip, (unsigned)port, errno);
    }
    (void)close(fd);
}

static void cloud_heal_task(void *arg)
{
    (void)arg;
    int down_s = 0;
    bool probed30 = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (s_ui_cloud_up || !s_cloud_started) {
            if (down_s >= 120) {
                ESP_LOGI(TAG, "[cloud-heal] 云链路已恢复（断 %d s 后）", down_s);
            }
            down_s = 0;
            probed30 = false;
            continue;
        }
        down_s += 5;
        if (down_s == 30 && !probed30) {
            probed30 = true;
            ESP_LOGW(TAG, "[cloud-heal] 云已断 30 s ⇒ 做一次裸 TCP 探测（区分 DNS/TLS/运营商）");
            tcp_probe("8.136.141.88", 443, 4000);
            tcp_probe("8.136.141.88", 18886, 4000);
        }
        if (down_s == 60) {
            ESP_LOGW(TAG, "[cloud-heal] 云已断 60 s（Wi-Fi 若正常，说明是到云端的 TCP 路径问题）");
        }
        if (down_s >= 120) {
            /* ⚠️ 只在 Wi-Fi 正常时才整机重启：Wi-Fi 本身断了由 12c 看门狗负责，
             *   两套同时重启会互相打断（一个刚重启到一半又被另一个重启）。 */
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
                if ((down_s % 30) == 0) {
                    ESP_LOGW(TAG, "[cloud-heal] 云断 %d s 但 Wi-Fi 也断 ⇒ 交给 Wi-Fi 看门狗，本任务先不重启",
                             down_s);
                }
                continue;
            }
            ESP_LOGE(TAG, "[cloud-heal] ★ 云连续断 %d s 且 Wi-Fi 正常 ⇒ 整机重启（凭据/绑定均在 NVS，不丢配置）",
                     down_s);
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
    }
}

static void cloud_heal_start(void)
{
    if (xTaskCreate(cloud_heal_task, "cloud_heal", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "云端自愈任务创建失败（内存不足）⇒ 云掉线只能靠手动复位");
        return;
    }
    ESP_LOGI(TAG, "云端自愈看门狗已启动（断 30 s 裸 TCP 探测 / 断 120 s 整机重启）");
}

static void wifi_heal_task(void *arg)
{
    (void)arg;
    int down_s = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        /* 按键请求的配网广播模式下没有 WiFi 是预期状态：⛔ 不要触发 Wi-Fi 自愈重启，
         * 否则 180 s 就会把 300 s 的配网窗口打断。 */
        if (s_prov_boot_mode) {
            down_s = 0;
            continue;
        }
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            if (down_s >= 60) {
                ESP_LOGI(TAG, "[wifi-heal] Wi-Fi 已恢复（断网 %d s 后）", down_s);
            }
            down_s = 0;
            continue;
        }
        down_s += 5;
        ESP_LOGW(TAG, "[wifi-heal] 未连上 AP：已持续 %d s（60 s 重启 Wi-Fi 驱动 / 180 s 整机重启）", down_s);
        if (down_s == 60) {
            ESP_LOGW(TAG, "[wifi-heal] ★ 重启 Wi-Fi 驱动（保留 NVS 凭据）：stop → ps=NONE → start");
            (void)esp_wifi_stop();
            (void)esp_wifi_set_ps(WIFI_PS_NONE);
            esp_err_t rc = esp_wifi_start();   /* STA_START 事件里 wifi_prov 会自己 esp_wifi_connect() */
            if (rc != ESP_OK) {
                ESP_LOGE(TAG, "[wifi-heal] esp_wifi_start 失败 rc=%d(%s)", (int)rc, esp_err_to_name(rc));
            }
        } else if (down_s >= 180) {
            ESP_LOGE(TAG, "[wifi-heal] ★ 连续 180 s 连不上 AP ⇒ 整机重启（真机已验证可恢复）");
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
    }
}

static void wifi_heal_start(void)
{
    if (xTaskCreate(wifi_heal_task, "wifi_heal", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Wi-Fi 自愈任务创建失败（内存不足）⇒ 断网只能靠手动复位");
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi 自愈看门狗已启动（断 60 s 重启 Wi-Fi 驱动 / 断 180 s 整机重启）");
}

static void lcd_ui_start(void)
{
    if (!board_lcd_ready()) {
        ESP_LOGI(TAG, "板载屏未就绪 ⇒ 不起 UI 任务（本板可能没有屏 / 构建未启用 LCD）");
        return;
    }
    if (xTaskCreate(lcd_ui_task, "lcd_ui", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "LCD UI 任务创建失败（内存不足）⇒ 屏保持最后一帧");
        return;
    }
    ESP_LOGI(TAG, "LCD UI 任务已启动（500 ms 轮询，变化才重绘）");
}

#endif /* CONFIG_ONEYE_T31_ROLE_GATEWAY */

/* ============================================================================
 * 13. app_main（按角色分派）
 * ============================================================================ */
void app_main(void)
{
    esp_err_t err = boot_nvs_init();

    if (err != ESP_OK) {
        /* NVS 不可用：网关必然失败（creds/wifi/SDK 都依赖），子设备也起不来（NimBLE store）
         * ⇒ 如实报错并停在这里（⛔ 不静默继续跑一个功能残缺的固件）。 */
        ESP_LOGE(TAG, "NVS 初始化失败（%s）⇒ 停止启动", esp_err_to_name(err));
        return;
    }

#if CONFIG_ONEYE_T31_ROLE_GATEWAY
    /* ⓪ 板载屏（仅 C6-GEEK 有；S3 构建/无屏板返回 NOT_SUPPORTED）——失败只 WARN，不影响上云
     *   ⚠️ 前后各打一行 [res]：C6 无 PSRAM，屏的条带缓冲/SPI DMA 是**从内部堆里拿的**，
     *   必须能量出它的真实代价（真机首测就吃掉 ~25 KB）。 */
#if CONFIG_ONEYE_T31_LCD_ENABLE
    res_report("pre-lcd-init");
    if (board_lcd_init() != ESP_OK) {
        ESP_LOGI(TAG, "板载屏未启用/不可用 ⇒ 跳过屏幕 UI（不影响配网与上云）");
    }
    res_report("post-lcd-init");
#else
    ESP_LOGI(TAG, "无屏构建（CONFIG_ONEYE_T31_LCD_ENABLE=n）⇒ 跳过 LCD 初始化");
#endif

    /* ① 自证（身份 / creds / 云端点 / 周期）——只读，不影响行为 */
    boot_identity_report();

    /* ①b 子设备绑定表：从 NVS 恢复（只读；档案注册要等 oneye_link_init 之后） */
    gw_child_boot();

    res_report("pre-prov（配网与 NimBLE 之前）");

    /* ② 入网后处理器**必须先于** ready_cb 与 wifi_prov_boot：
     *    前者回调里要往该任务投递；后者一起栈就可能入网。 */
    ready_worker_start();

    /* ③ 收敛点注册（**唯一**注册点） */
    wifi_prov_set_ready_cb(on_wifi_ready);
    wifi_prov_set_disconnected_cb(on_wifi_disconnected);

    /* ④ 按键（长按 = 忘记 WiFi + 重启）
     * 🔴 2026-10-23：Korvo-2（DU1906）**没有 BOOT 键**，它的 VOLUP/VOLDOWN/MUTE/SET 四键挂在
     *   GPIO2 的 ADC 电阻梯上（`components/audio_board/esp32_korvo_du1906/board_def.h:84-116`）；
     *   ⇒ 增加板载 ADC 按键长按触发（任意键长按 ≥3 s = 重新配网广播）。
     * ⚠️ 2026-10-25：上述 `key_gate_*` 是 **S3 专用**（监听 GPIO0）；C6-GEEK 的按键在 GPIO9，
     *   由 `board_key_start()` 负责 ⇒ C6 构建不启动 key_gate（避免两套并存、日志互相打脸）。 */
#if !CONFIG_IDF_TARGET_ESP32C6
    key_gate_start();
#endif
#if CONFIG_ONEYE_GAW01_BOARD_KEY
    (void)board_key_start();
#else
    ESP_LOGI(TAG, "本板无按键（CONFIG_ONEYE_GAW01_BOARD_KEY=n）⇒ 不启动 board_key");
#endif

    /* ④a Wi-Fi 自愈看门狗：断网 60 s 重启 Wi-Fi 驱动、180 s 整机重启（现场"卡死连不上"的兜底） */
    wifi_heal_start();

    /* ④a2 云端自愈看门狗：云断 30 s 做裸 TCP 探测、断 120 s 整机重启（现场"Wi-Fi 正常但到云端 TCP 不通"的兜底） */
    cloud_heal_start();

    /* ④b 板载屏 UI（C6-GEEK）：温度 + WiFi 图标/强度 */
#if CONFIG_ONEYE_T31_LCD_ENABLE
    res_report("pre-lcd-ui-task");
    lcd_ui_start();
    res_report("post-lcd-ui-task");
#else
    ESP_LOGI(TAG, "无屏构建 ⇒ 不起 lcd_ui 任务");
#endif

    /* ⑤ 配网：NVS 凭据优先，否则 BLE 通道 */
    gw_wifi_prov_boot();

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
#else
    /* ---- 子设备角色：只起 NimBLE 外设（⛔ 不连云、⛔ 不读 creds、⛔ 不做配网）---- */
    ESP_LOGI(TAG, "==== thermometer-t31 温感子设备模拟器（ESP32-C6/ZERO）启动 ====");
    ESP_LOGI(TAG, "固件 %s / 角色 SUBDEV / 周期 %d ms",
             CONFIG_ONEYE_FW_VERSION, (int)CONFIG_ONEYE_T31_SUB_TEMP_REPORT_MS);

#if CONFIG_ONEYE_GNSS_ENABLE
    /* GNSS 先起（UART 与 BLE 互不依赖；失败只 WARN —— 本板仍是一台可用的温感子设备） */
    err = gnss_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GNSS 启动失败（%s）⇒ 本板只发温度、不发定位", esp_err_to_name(err));
    }
#endif

    err = t31_sim_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "子设备模拟器启动失败（%s）⇒ 本次不广播", esp_err_to_name(err));
        return;
    }

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
#endif
}
