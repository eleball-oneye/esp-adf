/*
 * main.c —— bedrail/GAW02 固件入口（微雪 ESP32-S3-A7670E-4G / COM11）
 * =============================================================================
 * ★ GAW02 = GAW01 的**业务逻辑原样复用** + 两处改动：
 *   ① **上行换承载**：Wi-Fi → **A7670E 4G（AT + PPPoS）**。
 *      动机（GAW01 实测根因）：BLE 扫描子设备与 Wi-Fi 抢同一个 2.4 GHz 射频 ⇒
 *      MQTT 写超时 rc=-4 / 云链路反复 DOWN。GAW02 的射频只剩 BLE 一家，共存问题消失。
 *      ⚠️ 因此本工程**不初始化 esp_wifi**：不连 AP、不扫描 AP、没有 Wi-Fi 省电/看门狗。
 *   ② **新增喇叭播报**：子设备 TLV 0x57 由 **1（有磁）→ 0（无磁）** 时，
 *      让板载喇叭播报「围栏被解锁」（gw_adv.c → gw_announce.c → 模组 AT）。
 *
 * 启动序列（与 GAW01 对照；差异只在"谁提供 IP"）：
 *   app_main
 *     ① NVS init
 *     ② boot_identity_report()        —— 身份/creds/云端点（只读）
 *     ③ gw_child_boot()               —— 子设备绑定表从 NVS 恢复
 *     ④ ready_worker_start()          —— 8192 栈：入网后的重活（BLE deinit/SNTP/建云任务）
 *     ⑤ wifi_prov_set_ready_cb(on_uplink_ready) —— 收敛点（实现见 wifi_prov.c 的 4G 版）
 *     ⑥ key_gate_start()              —— BOOT 长按 3 s = 重启进 BLE 配网广播
 *     ⑦ gw_net_boot()                 —— **4G 起链**（net_4g.c）+ 可选起 BLE 配网通道
 *  4G 拿到 IP（IP_EVENT_PPP_GOT_IP → wifi_prov.c 的 up 边）：
 *     on_uplink_ready（**事件任务**）只做常数级动作：清配网位 + 通知 ready 任务
 *     on_uplink_work（8192 栈）：BLE 宽限窗 → 释放 NimBLE → SNTP → 播报自检 → 建云任务
 *     cloud_start_task：与 GAW01 **逐字相同**（creds → base_init/set_caps → event_init →
 *       base_start → 初始影子 → BLE 移交（link-sdk 作中心）→ 起 stats）
 *
 * ★ BLE 双角色移交顺序（与 GAW01 同一条硬约束，⛔ 不能换序）：
 *     peripheral（SDK 配网 GATT）──deinit 整栈──► central（link-sdk 扫描/连子设备）
 *   link-sdk **没有 stop/deinit** ⇒ 「重新配网」一律 = 置一次性请求后 `esp_restart()`。
 * =============================================================================
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/time.h>
#include <sys/select.h>

#include "lwip/sockets.h"
#include "lwip/inet.h"

#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

static const char *TAG = "gaw02";

/* ============================================================================
 * 0. NVS 初始化（NimBLE bonding store / SDK 持久化面 / 绑定表都依赖它）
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

#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "oneye_dev_sdk.h"      /* → oneye_dev_base.h / oneye_dev_types.h */
#include "oneye_dev_creds.h"    /* creds 分区：load / apply / is_absent / state_json */
#include "oneye_link.h"         /* link-sdk：中心侧接入 */
#include "oneye_link_adv_v5.h"  /* GAW02 bench：v5 广播结构/位掩码 */
#include "oneye_link_profile.h"
#include "oneye_link_tlv.h"

#include "adv_identity.h"       /* 身份的唯一读取点（creds 的 node_id / sn） */
#include "oneye_status_period.h"/* 机型 → status/up 周期 H */
#include "sntp_boot.h"
#include "wifi_prov.h"          /* 收敛点契约（4G 实现在 wifi_prov.c） */
#include "wifi_prov_ble.h"      /* BLE 配网通道；入网后 deinit 整栈 */
#include "prov_boot.h"          /* 长按 → 请求下次启动进入 BLE 配网广播（NVS 一次性键） */
#include "net_4g.h"             /* GAW02：4G 上行（AT + PPPoS），替代 Wi-Fi */
#include "gw_announce.h"        /* GAW02：霍尔 1→0 → 喇叭播报「围栏被解锁」 */
#include "gw_child.h"
#include "gw_adv.h"             /* 子设备广播接收 + sub.* 上报 */
#include "camera_lan.h"         /* GAW02：摄像头局域网预览（SoftAP + MJPEG；本期不上云） */
#include "preview_mode.h"
#include "preview_wake.h"

/* ============================================================================
 * 0b. 本地状态快照（GAW01 供板载屏 UI 用；GAW02 无屏，保留作日志/后续 LED 判据）
 *
 * 线程模型（与 gw_child 同一条纪律）：写侧只有 SDK 回调 / link 回调（volatile 标量），
 * 读侧只有 stats_task。⛔ 回调里不做格式化。
 * ============================================================================ */
static volatile bool s_ui_sub_online;
static volatile bool s_ui_has_temp;
static volatile int  s_ui_temp_centi;
static volatile int  s_ui_battery = -1;
static volatile bool s_ui_cloud_up;

/* 多子设备霍尔聚合：任何一台 0 ⇒ 0（打开）；否则至少一台 1 ⇒ 1；都没有 ⇒ -1 */
#define UI_HALL_SLOTS 8
typedef struct {
    bool    used;
    char    addr[32];
    int8_t  state;
    int64_t ms;
} ui_hall_slot_t;
static ui_hall_slot_t s_ui_halls[UI_HALL_SLOTS];
static portMUX_TYPE   s_ui_hall_mux = portMUX_INITIALIZER_UNLOCKED;

#define UI_TEMP_TTL_MS  (15 * 1000)
#define UI_BATT_TTL_MS  (10 * 60 * 1000)
#define UI_HALL_TTL_MS  (15 * 1000)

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
            result = 0;
            break;
        }
        result = 1;
    }
    taskEXIT_CRITICAL(&s_ui_hall_mux);
    return result;
}

/* 任务规格（栈字节数）：8 KB 是 GAW01 实测"事件任务溢出"的根治值，⛔ 不要压小 */
#define GW_READY_TASK_STACK 8192
#define GW_READY_TASK_PRIO  5
#define GW_CLOUD_TASK_STACK 6144
#define GW_CLOUD_TASK_PRIO  4
#define GW_STATE_TASK_STACK 4096
#define GW_STATE_TASK_PRIO  4
#define GW_STATS_TASK_STACK 4096
#define GW_STATS_TASK_PRIO  3

/* BOOT 键（ESP32-S3 板上 GPIO0，低有效、有外部上拉；同时是 strapping 脚 ⇒ 只在启动后读） */
#define GW_BOOT_GPIO        GPIO_NUM_0
#define GW_KEY_HOLD_MS      3000u
#define GW_KEY_POLL_MS      50u
/* 独立「蓝牙广播键」（可选；-1 = 不接，沿用 BOOT 长按）。短按即进 BLE 广播，供 App 扫描添加。 */
#if CONFIG_ONEYE_GAW02_BLE_ADV_BTN_GPIO >= 0
#define GW_ADV_BTN_GPIO     ((gpio_num_t)CONFIG_ONEYE_GAW02_BLE_ADV_BTN_GPIO)
#define GW_ADV_BTN_RELEASE_MS 80u
#endif

/* 影子 state 的 JSON 上限 */
#define GW_STATE_MAX        224

/* ============================================================================
 * 1. 诊断读数（`[res]`）—— 沿用 GAW01 口径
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
 * 2. 开机自证：身份 + creds + 云端点 + 上行类型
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

    ESP_LOGI(TAG, "==== bedrail-GAW02 网关（甲型 OY-GAW-02 · ESP32-S3-A7670E-4G）启动 ====");
    ESP_LOGI(TAG, "固件 %s / oneye-dev-sdk %s / oneye-link-sdk %s",
             CONFIG_ONEYE_FW_VERSION, oneye_dev_sdk_version(), oneye_link_version());
    ESP_LOGI(TAG, "机型 product_key=%s（机型属性，⛔ 不是身份）/ 占位 device_id=%s",
             CONFIG_ONEYE_FW_PRODUCT_KEY, CONFIG_ONEYE_FW_DEVICE_ID);
    ESP_LOGI(TAG, "★ 上行：**4G（A7670E / AT+PPPoS）**，⛔ 本构建不初始化 Wi-Fi"
                  "（Wi-Fi/BLE 共存竞争是 GAW01 的根因）");
    ESP_LOGI(TAG, "云端点 %s:%d（%s）/ status/up 周期 H=%us（cloud 在线键 TTL=6×H=%us）",
             CONFIG_ONEYE_FW_CLOUD_HOST, (int)CONFIG_ONEYE_FW_CLOUD_PORT,
#if CONFIG_ONEYE_FW_TRANSPORT_TLS
             "mqtts / 严格 TLS",
#else
             "非 TLS（仅台面）",
#endif
             (unsigned)h_s, (unsigned)(6u * (uint32_t)h_s));

    if (st == ADV_IDENTITY_OK) {
        ESP_LOGI(TAG, "广播身份：creds 可用 ⇒ SN=%s（公开）/ node_id=**私密** / sn_fell_back=%d",
                 ids.sn, ids.sn_fell_back ? 1 : 0);
    } else {
        ESP_LOGE(TAG, "广播身份：读不到（%s）⇒ 甲型 BLE 配网将 fail-closed",
                 (why == ADV_IDENTITY_ERR_EMPTY) ? "creds.node_id 为空" : "creds 读取失败");
    }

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
 * 3. 影子状态：latest 缓存（云链路重连后要"立刻补报一次"）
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
 * ============================================================================ */
static TaskHandle_t s_state_task;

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
            ESP_LOGW(TAG, "影子上报失败（%s）⇒ 下一帧再试（⛔ 不假装已上报）",
                     oneye_dev_sdk_strerror(rc));
        }
    }
}

/* ============================================================================
 * 5. 云事件：LINK_UP ⇒ 补报影子；COMMAND_RECEIVED ⇒ 转交 gw_child
 * ============================================================================ */
static void on_dev_event(oneye_dev_event_t evt, const void *payload, size_t len, void *user_ctx)
{
    (void)user_ctx;

    switch (evt) {
    case ONEYE_DEV_SDK_EVT_CLOUD_LINK_UP:
        ESP_LOGI(TAG, "云链路已建立（CLOUD_LINK_UP）⇒ 立刻补报一次当前影子");
        s_ui_cloud_up = true;
        gw_child_on_cloud_state(true);
        if (s_state_task != NULL) {
            (void)xTaskNotifyGive(s_state_task);
        }
        break;
    case ONEYE_DEV_SDK_EVT_CLOUD_LINK_DOWN: {
        static uint32_t s_down_cnt;
        static int64_t  s_down_win_ms;
        const int64_t now_ms = esp_timer_get_time() / 1000;

        if (s_down_cnt == 0u || (now_ms - s_down_win_ms) > 60000) {
            s_down_cnt = 0u;
            s_down_win_ms = now_ms;
        }
        s_down_cnt++;
        s_ui_cloud_up = false;
        gw_child_on_cloud_state(false);
        ESP_LOGW(TAG, "云链路断开（CLOUD_LINK_DOWN）⇒ SDK 自动重连；重连成功后补报影子"
                      "（60 s 窗口内第 %u 次）", (unsigned)s_down_cnt);
        if (s_down_cnt >= 3u) {
            ESP_LOGW(TAG, "[diag] 重连风暴（%u 次/60 s）⇒ 内部堆 free=%u B / largest=%u B",
                     (unsigned)s_down_cnt,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        }
        break;
    }
    case ONEYE_DEV_SDK_EVT_COMMAND_RECEIVED:
        gw_child_on_command(payload, len);
        break;
    default:
        break;
    }
}

/* ============================================================================
 * 6. 子设备数据：本函数只打日志（对云那一路在 gw_child.c）
 *
 * TLV 口径（oneye_link_tlv.h）：TEMP 0x10 = i16 大端 / 0.01 ℃；BATTERY 0x08 = u8；
 * HALL_STATE 0x57 = u8（0 无磁 / 1 有磁）。播报判据在 gw_adv.c → gw_announce.c，
 * ⛔ 本函数不参与播报决策（避免两处判据漂移）。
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
    char raw_hex[49] = { 0 };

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
    ESP_LOGI(TAG, "[数据] %s cmd=0x%02X(has_cmd=%d) rssi=%d raw(%u B)=%s TLV(%u B)=%s",
             addr, evt->has_cmd ? evt->cmd : 0, (int)evt->has_cmd, (int)evt->rssi,
             (unsigned)((evt->raw != NULL) ? evt->raw_len : 0u),
             raw_hex[0] ? raw_hex : "(无)",
             (unsigned)evt->tlv_len, pretty[0] ? pretty : "(空)");

    oneye_link_tlv_reader_init(&rd, evt->tlv, evt->tlv_len);
    while (oneye_link_tlv_next(&rd, &type, &val, &vlen)) {
        if (type == ONEYE_TLV_TEMP && vlen >= 2 && val != NULL) {
            int16_t centi = (int16_t)(((uint16_t)val[0] << 8) | (uint16_t)val[1]);
            temp_c = (float)centi / 100.0f;
            has_temp = true;
        } else if (type == ONEYE_TLV_BATTERY_PCT && vlen >= 1 && val != NULL) {
            batt = (int)val[0];
        } else if (type == ONEYE_TLV_HALL_STATE && vlen >= 1 && val != NULL) {
            if (val[0] <= 1u) {
                hall = (int)val[0];
            }
        }
    }

    /* cmd=0x03 的霍尔 TLV 藏在原始帧体里（未知 cmd 的 evt->tlv 只有 RAW_FRAME） */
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

    s_ui_sub_online = true;
    if (has_temp) {
        s_ui_has_temp = true;
        s_ui_temp_centi = (int)(temp_c * 100.0f + ((temp_c >= 0) ? 0.5f : -0.5f));
    }
    if (batt >= 0 && batt <= 100) {
        s_ui_battery = batt;
    }
    if (hall >= 0) {
        ui_hall_note(addr, hall);
    }
}

/* ============================================================================
 * 7. link-sdk 事件回调（SDK 任务上下文 ⇒ ⛔ 不阻塞、⛔ 重活）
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
        ESP_LOGI(TAG, "[上线] %s model=%s rssi=%d", addr, evt->model, (int)evt->rssi);
        s_ui_sub_online = true;
        break;
    case ONEYE_LINK_EVT_SUB_OFFLINE:
        ESP_LOGW(TAG, "[离线] %s model=%s（⛔ 不改 power；只保留最后一次影子值）",
                 addr, evt->model);
        s_ui_sub_online = false;
        s_ui_has_temp = false;
        s_ui_temp_centi = 0;
        s_ui_battery = -1;
        ui_hall_clear(addr);
        break;
    case ONEYE_LINK_EVT_SUB_DATA:
        gw_on_sub_data(evt, addr);
        break;
    case ONEYE_LINK_EVT_SUB_ERROR:
        ESP_LOGW(TAG, "[错误] %s err=%d", addr, (int)evt->err);
        break;
    case ONEYE_LINK_EVT_CLOUD:
        ESP_LOGI(TAG, "[链路] link-sdk 云状态事件（上行由 oneye-dev-sdk 负责，此处仅留痕）");
        break;
    default:
        break;
    }
}

/* ============================================================================
 * 8. 统计任务（30 s 一行 + 逐子设备明细 + 4G 读数）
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

        /* 4G 读数：直接反映"链路是否真的在跑"（PPP 掉线时 up=0 而 MQTT 可能还在重连） */
        net_4g_status_t net;
        net_4g_get_status(&net);
        ESP_LOGI(TAG, "[4g] up=%d ip=%s op=%s csq=%d apn=%s redials=%u drops=%u",
                 net.up ? 1 : 0, net.ip[0] ? net.ip : "-", net.op[0] ? net.op : "-",
                 net.csq, net.apn, (unsigned)net.redials, (unsigned)net.drops);
        ESP_LOGI(TAG, "[state] sub_online=%d cloud=%d hall_agg=%d", s_ui_sub_online ? 1 : 0,
                 s_ui_cloud_up ? 1 : 0, ui_hall_snapshot(esp_timer_get_time() / 1000));

        res_report("stats-tick");
        {
            unsigned hwm_words = (unsigned)uxTaskGetStackHighWaterMark(NULL);
            ESP_LOGI(TAG, "[stack] gw_stats HWM raw=%u words / %u B（配置 %d B）",
                     hwm_words, hwm_words * 4u, (int)GW_STATS_TASK_STACK);
        }
    }
}

/* ============================================================================
 * 9. 云链路（**唯一**调用点，只在 cloud_start_task 内）
 *
 * 甲型的失败方向（契约 §4.4.2 甲列 / 凭据分区契约 §7 红线）：
 *   · creds 分区**没有/没写过** ⇒ 不联网（fail-closed）；
 *   · creds 分区**坏了**         ⇒ 不联网（⛔ 不回退任何公用凭据）。
 * ============================================================================ */
static volatile bool s_ble_fresh_prov;

/* 2026-12-08（GAW02 摄像头批）：cloud-start 内存闸门的"预留块"。
 *
 * 现象：摄像头预览面在 30 s 已停，BLE central 起完后内部 free 仍只有 ~8 KB、
 * largest 只有 ~3 KB ⇒ 闸门（free≥12288 / largest≥6144）判不足 ⇒ 整机重启。
 * 根因不是总量，而是 BLE central 把内部堆切碎，cloud-start 前找不到 6 KB 连续块。
 *
 * 做法：在 BLE link init 之前先占一块 12 KB 内部 RAM（此时摄像头已停、free 充足），
 * 一直持有到 `res_report("cloud-start")` 前再释放。释放出来的是一整块连续内部 RAM，
 * free +12 KB、largest +12 KB，闸门可过；不是降低闸门阈值，也不是伪造读数。
 * 若 12 KB 分配失败（内存更紧的板/配置），保留 NULL，行为退回原状（闸门照旧判）。 */
#define CLOUD_RESERVE_BYTES (12u * 1024u)
static void *s_cloud_reserve;


/* ---- 9b. cloud-start 内存闸门（沿用 GAW01 的阈值与判据点）--------------------------------
 * 阈值依据（GAW01 2026-12-02 十次冷启动统计）：free ≥ 12288 B 且 largest ≥ 6144 B。
 * ⚠️ GAW02 去掉了 Wi-Fi 栈，读数应显著好于 GAW01；阈值**保持不变**（宁可严，不可放松）。
 * 不足 ⇒ **不启动数据面**，立即整机重启重掷内存（不带病链路抖）。 */
#define CLOUD_GATE_FREE_MIN_B     12288u
#define CLOUD_GATE_LARGEST_MIN_B   6144u
#define CLOUD_GATE_RESTART_MS       200u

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

static void cloud_gate_after_cloud_start(void)
{
    size_t f = 0;
    size_t l = 0;

    /* 🔴 2026-12-07〔4G 冷启动重启循环批〕：**先等链路，再判内存**。
     *
     * 旧行为（逐字留痕，⛔ 不抹）：`bool link_up = cloud_gate_link_up();` 当场判，
     * 判据不足就 `esp_restart()`。真机后果 = **重启循环**（实测 rst:0xc 每 ~50 s 一次）：
     * 4G 下 MQTT 建立本来就慢（PPP 30~40 s 才通，TLS+MQTT 再几秒），而本函数在
     * `cloud_start_task` 尾部**立刻**执行 ⇒ `cloud_link_up=0` 是**正常早期状态**，
     * 不是"内存不足"。日志原文：
     *   `内存闸门：**判据不足** —— cloud_link_up=0 / free=56203 B / largest=31744 B`
     *   （free/largest 都远高于阈值 12288/6144 ⇒ 真正缺的只有"链路还没起来"）
     *
     * 现口径（与 GAW01 的内存闸门意图一致，但不再把"链路慢"当"内存坏"）：
     *   · **只有内存真的不足**才重启（阈值不变）；
     *   · 链路未起只**等**（最多 20 s，仅用于日志读数），到点没起也**照常放行** ——
     *     SDK 会在后台自动重连，⛔ 不用重启去"催"它。 */
    bool link_up = false;
    for (int i = 0; i < 40; i++) {          /* 40 × 500 ms = 20 s */
        link_up = cloud_gate_link_up();
        if (link_up) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    const bool heap_ok = cloud_gate_ok(&f, &l);

    if (heap_ok) {
        ESP_LOGI(TAG, "内存闸门：通过（free=%u B / largest=%u B ≥ 阈值 %u/%u；cloud_link_up=%d）",
                 (unsigned)f, (unsigned)l, (unsigned)CLOUD_GATE_FREE_MIN_B,
                 (unsigned)CLOUD_GATE_LARGEST_MIN_B, link_up ? 1 : 0);
        return;
    }

    ESP_LOGE(TAG, "内存闸门：**内存不足** —— free=%u B / largest=%u B"
                  "（阈值 free≥%u B / largest≥%u B；cloud_link_up=%d）",
             (unsigned)f, (unsigned)l,
             (unsigned)CLOUD_GATE_FREE_MIN_B, (unsigned)CLOUD_GATE_LARGEST_MIN_B,
             link_up ? 1 : 0);
    ESP_LOGE(TAG, "内存闸门：**本轮不启动云链路** ⇒ 立即整机重启重掷内部 RAM");
    vTaskDelay(pdMS_TO_TICKS(CLOUD_GATE_RESTART_MS));
    esp_restart();
}

/* ============================================================================
 * 9c. 台面模式：**没有 creds 也要能验子设备广播/播报**（Kconfig 开关，缺省 n）
 *
 * 为什么需要它（2026-12-03 现场）：「BLE 中心 + 广播回调」在正常路径里是在
 *   `cloud_start_task` 的 creds 校验**之后**才起的 —— 没写 creds 就直接 `vTaskDelete`，
 *   于是 `gw_adv_start()` 从未调用 ⇒ 收不到 v5 广播 ⇒ **不会有任何播报**。
 *   这不是播报逻辑坏了，而是整条子设备链路根本没起来。
 *
 * 只在 `CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK=y` 时调用：不起云链路、不读凭据，
 *   只把 NimBLE 作中心 + 扫描 + v5 广播回调拉起来，用于台面验证
 *   「子设备在发广播 → TLV 0x57 1→0 → 喇叭说话」。
 *   ⛔ 量产必须关（关着时与 GAW01 的 fail-closed 行为完全一致）。
 * ========================================================================== */
#if CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK
/* 台面专用 v5 广播回调：只打日志 + 转交播报判据。
 * ⛔ 台面模式**不**走 gw_adv_start()：那条路会创建批量出口任务，出口经 oneye-dev-sdk 的
 *    event 库上报；没有 base_init 时调它直接 abort（2026-12-03 实测 RTC_SW_CPU_RST 循环）。 */
static void bench_adv_cb(const char *addr, const oneye_link_adv_v5_t *v5,
                         const uint8_t *mfg, uint16_t mfg_len, int8_t rssi, void *ctx)
{
    (void)mfg;
    (void)ctx;
    if (addr == NULL || v5 == NULL) {
        return;
    }
    ESP_LOGI(TAG, "[bench-adv] mac=%s model=%u seq=%u hall=%d fw=%u.%u.%u batt=%u rssi=%d tlv=%u B",
             addr, (unsigned)v5->model_id, (unsigned)v5->seq,
             (v5->mask & ONEYE_LINK_ADV_V5_HAS_HALL) ? (int)v5->hall : -1,
             (unsigned)v5->fw_major, (unsigned)v5->fw_minor, (unsigned)v5->fw_patch,
             (unsigned)v5->battery, (int)rssi, (unsigned)mfg_len);
    if ((v5->mask & ONEYE_LINK_ADV_V5_HAS_HALL) != 0u) {
        gw_announce_on_hall(addr, (int)v5->hall);
    }
}

static void bench_link_only(void)
{
    static bool s_started;
    oneye_link_config_t lcfg;

    if (s_started) {
        return;                 /* 幂等：app_main 与云任务两处都可能调它 */
    }
    s_started = true;

    memset(&lcfg, 0, sizeof(lcfg));
    ONEYE_LINK_STRUCT_INIT(lcfg);
    lcfg.node_id = "BENCH-NOCREDS";
    lcfg.max_links = 5;
    lcfg.scan_interval_ms = CONFIG_ONEYE_LINK_SCAN_ITVL_MS;
    lcfg.scan_window_ms = CONFIG_ONEYE_LINK_SCAN_WINDOW_MS;
    lcfg.cache_entries = 0;
    lcfg.passthrough_unknown = false;

    if (oneye_link_init(&lcfg) != ONEYE_LINK_OK) {
        ESP_LOGE(TAG, "[bench] oneye_link_init 失败 ⇒ 收不到子设备广播");
        return;
    }
    const char *t31 = oneye_link_profile_builtin_t31();
    (void)oneye_link_profile_register_json(t31, strlen(t31));
    const char *sim = gw_child_sim_profile_t31();
    (void)oneye_link_profile_register_json(sim, strlen(sim));
    (void)oneye_link_register_event_cb(on_link_event, NULL);

    if (oneye_link_start() != ONEYE_LINK_OK) {
        ESP_LOGE(TAG, "[bench] oneye_link_start 失败 ⇒ 收不到子设备广播");
        return;
    }
    /* ⛔ 不用 gw_adv_start()：批量出口依赖 dev-sdk 的 event 库（要求 base_init 先跑），
     *    没有云链路时调它会 abort（2026-12-03 实测 RTC_SW_CPU_RST 循环）。
     *    台面只验"广播 → 播报"，子设备上云那一路等 creds 齐了再验。 */
    if (oneye_link_register_adv_v5_cb(bench_adv_cb, NULL) != ONEYE_LINK_OK) {
        ESP_LOGE(TAG, "[bench] 注册 v5 广播回调失败 ⇒ 收不到广播");
        return;
    }
    oneye_link_set_discovery(true);
    ESP_LOGW(TAG, "★ [bench] 台面模式：BLE 扫描已启动（**无云链路**）"
                  "⇒ 子设备广播会打到 [adv] 日志并触发播报判据");
}
#endif

#if CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK
/* 🔴 2026-12-03 真机教训：把台面模式挂在 `cloud_start_task` 的 creds 失败分支里**根本不会跑** ——
 *   那个任务只有"4G 拿到 IP"才会被创建；没 SIM 时永远不执行 ⇒ 子设备扫描也永远不起。
 *   所以台面模式必须由 app_main 直接排程（与上行是否可用无关）。 */
static void bench_task(void *arg)
{
    (void)arg;
    oneye_dev_creds_t c;

    vTaskDelay(pdMS_TO_TICKS(3000));

    memset(&c, 0, sizeof(c));
    oneye_dev_sdk_err_t rc = oneye_dev_creds_load(&c);
    if (rc == ONEYE_DEV_SDK_OK) {
        oneye_dev_creds_free(&c);
        ESP_LOGW(TAG, "[bench] creds 可用 ⇒ 走正常路径（台面模式不启用）");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGW(TAG, "[bench] 无可用凭据 ⇒ 起台面模式：只扫子设备、不联网（验证广播/播报用）");
    bench_link_only();

    /* 台面自证：注入一次 1→0 边沿，验证「判据 → 队列 → 播报任务 → 模组 TTS」整条链
     * （真传感器开门时走的是同一条路；这里只是不用等现场动作就能看到结果） */
    vTaskDelay(pdMS_TO_TICKS(8000));
    ESP_LOGW(TAG, "[bench] 注入边沿：bench-inject 1→0");
    gw_announce_on_hall("bench-inject", 1);
    vTaskDelay(pdMS_TO_TICKS(300));
    gw_announce_on_hall("bench-inject", 0);
    vTaskDelete(NULL);
}
#endif

static void cloud_start_task(void *arg)
{
    static oneye_dev_creds_t s_creds;          /* SDK **借用**其中的指针直到 base_init 结束 */
    oneye_dev_base_config_t cfg;
    oneye_dev_caps_t caps;
    oneye_dev_sdk_err_t rc;
    oneye_dev_creds_source_t cred_src = ONEYE_DEV_CREDS_SOURCE_UNKNOWN;
    char shadow[GW_STATE_MAX];

    (void)arg;

    ESP_LOGI(TAG, "上云路径：%s（BLE 宽限窗=%d s）",
             s_ble_fresh_prov ? "BLE 配网成功（已过宽限窗）" : "4G 直连（未走宽限窗）",
             (int)CONFIG_ONEYE_T31_PROV_GRACE_SEC);

    memset(&cfg, 0, sizeof(cfg));
    ONEYE_DEV_STRUCT_INIT(cfg);
    oneye_dev_base_config_defaults(&cfg);

    /* ---- 身份（甲型的**唯一**来源）：creds 分区 ---------------------------------- */
    rc = oneye_dev_creds_load(&s_creds);
    if (rc == ONEYE_DEV_SDK_OK) {
        if (oneye_dev_creds_apply(&cfg, &s_creds) != ONEYE_DEV_SDK_OK) {
            ESP_LOGE(TAG, "凭据写入 base 配置失败（缺私钥 / 身份不合法）⇒ **不联网**");
            #if CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK
            ESP_LOGW(TAG, "[bench] 无可用凭据 ⇒ 起台面模式（只扫子设备、不联网）");
            bench_link_only();
            #endif
            vTaskDelete(NULL);
            return;
        }
        cred_src = ONEYE_DEV_CREDS_SOURCE_PARTITION;
        ESP_LOGI(TAG, "凭据来源：**creds 分区** node=%s（cert %u B / key %u B / CA %u B）",
                 s_creds.node_id, (unsigned)s_creds.cert_len, (unsigned)s_creds.key_len,
                 (unsigned)s_creds.ca_len);
    } else if (oneye_dev_creds_is_absent(rc)) {
        ESP_LOGE(TAG, "甲型无 creds 分区（%s）→ **不联网**（fail-closed）",
                 oneye_dev_sdk_strerror(rc));
        #if CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK
        ESP_LOGW(TAG, "[bench] 无可用凭据 ⇒ 起台面模式（只扫子设备、不联网）");
        bench_link_only();
        #endif
        vTaskDelete(NULL);
        return;
    } else {
        ESP_LOGE(TAG, "creds 分区损坏（%s）→ **不联网**（⛔ 坏了不回退）",
                 oneye_dev_sdk_strerror(rc));
        #if CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK
        ESP_LOGW(TAG, "[bench] 无可用凭据 ⇒ 起台面模式（只扫子设备、不联网）");
        bench_link_only();
        #endif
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
    cfg.tls_insecure_skip_verify = true;
#else
    cfg.tls_insecure_skip_verify = false;
#endif
    cfg.enable_status_topic = true;
    cfg.status_interval_s = ONEYE_STATUS_INTERVAL_SEC();
    cfg.event_cb = on_dev_event;
    cfg.user_ctx = NULL;

    rc = oneye_dev_base_init(&cfg);
    if (rc != ONEYE_DEV_SDK_OK) {
        ESP_LOGE(TAG, "base init 失败：%s ⇒ 不联网", oneye_dev_sdk_strerror(rc));
        vTaskDelete(NULL);
        return;
    }

    /* 能力集：**严格口径**（本工程无音视频/显示 ⇒ NONE 是如实声明）
     * ⚠️ 喇叭播报走的是 4G 模组的模拟音频输出，不经 oneye-dev-sdk 的媒体面，
     *    故能力集仍然不含 CAP_AUDIO。 */
    memset(&caps, 0, sizeof(caps));
    ONEYE_DEV_STRUCT_INIT(caps);
    caps.caps = (uint32_t)ONEYE_DEV_CAP_NONE;
    caps.model_version = "1";
    caps.fw_version = CONFIG_ONEYE_FW_VERSION;
    if (oneye_dev_base_set_caps(&caps) != ONEYE_DEV_SDK_OK) {
        ESP_LOGW(TAG, "set_caps 失败（仅告警：不影响影子/遥测上报）");
    }

    res_report("pre-base-start（creds 已装载、MQTT 将申请 RX/TXQ）");
    rc = oneye_dev_base_start();
    if (rc != ONEYE_DEV_SDK_OK) {
        ESP_LOGE(TAG, "base start 失败：%s ⇒ 不联网", oneye_dev_sdk_strerror(rc));
        vTaskDelete(NULL);
        return;
    }
    if (oneye_dev_base_wait_event(3000) != ONEYE_DEV_SDK_OK) {
        ESP_LOGW(TAG, "3 s 内未等到首个云事件（链路可能仍在建；影子会在 LINK_UP 时补报）");
    }

    /* ---- 影子上报任务（要早于 link-sdk 事件，否则首帧会丢通知）-------------------- */
    if (xTaskCreate(state_task, "gw_state", GW_STATE_TASK_STACK, NULL, GW_STATE_TASK_PRIO,
                    &s_state_task) != pdPASS) {
        s_state_task = NULL;
        ESP_LOGE(TAG, "影子任务创建失败（内存不足）⇒ 子设备帧只进缓存、不上云");
    }

    /* ---- 初始影子（**逐字**按云端 TSL 的键）-------------------------------------- */
    {
        char src_json[64];
        if (oneye_dev_creds_state_json(cred_src, src_json, sizeof(src_json)) == ONEYE_DEV_SDK_OK) {
            const char *inner = (src_json[0] == '{') ? src_json + 1 : "\"credSource\":\"unknown\"}";
            (void)snprintf(shadow, sizeof(shadow),
                           "{\"firmwareVersion\":\"%s\",\"model\":\"%s\",\"power\":true,%s",
                           CONFIG_ONEYE_FW_VERSION, CONFIG_ONEYE_GAW02_SHADOW_MODEL, inner);
        } else {
            (void)snprintf(shadow, sizeof(shadow),
                           "{\"firmwareVersion\":\"%s\",\"model\":\"%s\",\"power\":true}",
                           CONFIG_ONEYE_FW_VERSION, CONFIG_ONEYE_GAW02_SHADOW_MODEL);
            ESP_LOGW(TAG, "凭据来源未知 ⇒ 初始影子省略 credSource");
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
     * ★ BLE 双角色**移交**：此时 NimBLE 已被 deinit（on_uplink_work 里做的），
     *   这里让 oneye-link-sdk **重新起 NimBLE 作中心**。⛔ 顺序不可换。
     * ======================================================================== */
    if (!preview_mode_get()) {
    res_report("pre-link-init（NimBLE central 申请内部 RAM 前）");
    s_cloud_reserve = heap_caps_malloc(CLOUD_RESERVE_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_cloud_reserve != NULL) {
        ESP_LOGI(TAG, "cloud-start 预留块：%u B 内部 RAM 已占（link-init 前），cloud-start 前释放",
                 (unsigned)CLOUD_RESERVE_BYTES);
    } else {
        ESP_LOGW(TAG, "cloud-start 预留块分配失败（%u B）⇒ 不预留，闸门按原状判",
                 (unsigned)CLOUD_RESERVE_BYTES);
    }
    {
        oneye_link_config_t lcfg;

        memset(&lcfg, 0, sizeof(lcfg));
        ONEYE_LINK_STRUCT_INIT(lcfg);
        lcfg.node_id = s_creds.node_id;
        lcfg.max_links = 5;
        /* 扫描占空比只由 Kconfig 决定（⛔ 本文件不再二次覆盖 —— GAW01 的 RC=-4 成因之一） */
        lcfg.scan_interval_ms = CONFIG_ONEYE_LINK_SCAN_ITVL_MS;
        lcfg.scan_window_ms = CONFIG_ONEYE_LINK_SCAN_WINDOW_MS;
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
            lcfg.cache_entries = cache_n;
            ESP_LOGI(TAG, "断网缓存策略（按资源自适应）：psram_free=%u B / internal_free=%u B "
                          "⇒ cache_entries=%u（0=关闭，断网数据丢弃靠云侧影子兜底）",
                     (unsigned)psram_free, (unsigned)int_free, (unsigned)cache_n);
        }
        /* 产品口径"只接自己的子设备"：⛔ 不认识机型就别连 */
        lcfg.passthrough_unknown = false;

        if (oneye_link_init(&lcfg) != ONEYE_LINK_OK) {
            ESP_LOGE(TAG, "oneye_link_init 失败 ⇒ **子设备接入不可用**"
                          "（云端仍在线，但不会有子设备数据；检查 BLE deinit 是否早于本调用）");
            res_report("link-init-FAILED（NimBLE 没起来）");
        } else {
            res_report("post-link-init（NimBLE central 已起）");
            const char *t31 = oneye_link_profile_builtin_t31();
            if (oneye_link_profile_register_json(t31, strlen(t31)) != ONEYE_LINK_OK) {
                ESP_LOGE(TAG, "内置 T31 档案注册失败");
            }

            /* 顺序（与 GAW01 一致，硬要求：注册必须早于 link_start）：
             *   ① 内置 t31.json ② NVS/云端下发档 ③ 本仓模拟器自洽档（同 model 覆盖） */
            gw_child_restore_profiles();
            {
                const char *sim = gw_child_sim_profile_t31();
                if (oneye_link_profile_register_json(sim, strlen(sim)) == ONEYE_LINK_OK) {
                    ESP_LOGI(TAG, "已注册**模拟器** T31 档案覆盖（cmd 0x01: temp i16le@0 → TLV 0x10；%u B）",
                             (unsigned)strlen(sim));
                } else {
                    ESP_LOGW(TAG, "模拟器档案注册失败 ⇒ 退回内置档案（温度只能靠透传原始帧）");
                }
                gw_child_profile_selftest();
            }

            if (oneye_link_register_event_cb(on_link_event, NULL) != ONEYE_LINK_OK) {
                ESP_LOGE(TAG, "link 事件回调注册失败 ⇒ 收不到子设备数据");
            }

            /* event 库：**必须先于 link_start**（largest 更大才装得下），
             * 但**必须晚于 link_init**（它先起会把连续块吃到 7.6 KB ⇒ link_start 失败）。 */
#if 0   /* 2026-12-09 预览唤醒优先：event 库占 ~15 KB，先把 BLE 扫描拉起来 */
            {
                oneye_dev_event_config_t ev_cfg;
                oneye_dev_sdk_err_t erc;

                memset(&ev_cfg, 0, sizeof(ev_cfg));
                ONEYE_DEV_STRUCT_INIT(ev_cfg);
                ev_cfg.enabled = true;
                ev_cfg.track_enabled = false;
                ev_cfg.queue_bytes = 1u * 1024u;
                ev_cfg.offline_bytes = 1u * 1024u;
                ev_cfg.batch_window_ms = 1000;
                ev_cfg.max_items_per_frame = 4;
                ev_cfg.item_bytes = 1u * 1024u;
                ev_cfg.event_cb = on_dev_event;
                ev_cfg.user_ctx = NULL;

                erc = oneye_dev_event_init(&ev_cfg);
                if (erc == ONEYE_DEV_SDK_OK) {
                    ESP_LOGI(TAG, "event 库已起（queue=%u B / offline=%u B / track=off）⇒ sub.* 可上行",
                             (unsigned)ev_cfg.queue_bytes, (unsigned)ev_cfg.offline_bytes);
                } else {
                    ESP_LOGE(TAG, "event 库初始化失败（%s）⇒ 子设备事件不会上行（影子与回执不受影响）",
                             oneye_dev_sdk_strerror(erc));
                }
                res_report("event-init（link_start 之前）");
            }
#endif

            res_report("pre-link-start");
            if (oneye_link_start() != ONEYE_LINK_OK) {
                ESP_LOGE(TAG, "oneye_link_start 失败 ⇒ 起轻量唤醒扫描（只收 7F 01 01）");
                preview_wake_start();
            } else {
                ESP_LOGI(TAG, "★ 子设备接入已启动（扫描 %d/%d ms、最多 5 链路）",
                         (int)CONFIG_ONEYE_LINK_SCAN_ITVL_MS, (int)CONFIG_ONEYE_LINK_SCAN_WINDOW_MS);
                gw_adv_start();
                res_report("post-link-start（扫描已启动）");
            }

            if (!gw_child_report_start()) {
                ESP_LOGE(TAG, "子设备任务未起 ⇒ child.pair 与 sub.* 都不可用");
            }
        }
    }
    } else {
        ESP_LOGW(TAG, "预览模式：跳过 BLE central / 子设备扫描，但**命令面照起**");
        /* 🔴 2026-12-14〔TTS 播报服务批〕：预览模式原来把 `gw_child_report_start()` 一起跳过了，
         * 于是 `s_cmd_q == NULL` ⇒ 云端 `announce` 命令到设备后只会打
         * 「命令队列未就绪 ⇒ 本次下发丢弃」（真机实测 2026-12-14 11:44）。
         * 命令面（队列 + 工作任务的 MQTT 回调投递口）必须**与 BLE 扫描无关**地起来，
         * 否则"预览模式"下的播报/child.pair 全部静默失效。
         * ⚠️ 这里只起命令面；子设备扫描仍由 link_start 决定（本分支没起 ⇒ 回调注册失败只 WARN）。 */
        if (!gw_child_report_start()) {
            ESP_LOGE(TAG, "命令面未起 ⇒ 云端命令（announce/child.pair）收不到");
        }
    }

    if (xTaskCreate(stats_task, "gw_stats", GW_STATS_TASK_STACK, NULL, GW_STATS_TASK_PRIO,
                    NULL) != pdPASS) {
        ESP_LOGW(TAG, "统计任务创建失败（仅影响日志，不影响上云）");
    }

    if (s_cloud_reserve != NULL) {
        heap_caps_free(s_cloud_reserve);
        s_cloud_reserve = NULL;
        ESP_LOGI(TAG, "cloud-start 预留块已释放（给闸门一块连续内部 RAM）");
    }
    res_report("cloud-start（SDK + link 都已起步）");
    cloud_gate_after_cloud_start();

    ESP_LOGI(TAG, "云链路 + 子设备接入均已就绪；本任务退出（栈让给 BLE/TLS）");
    vTaskDelete(NULL);
}

/* ============================================================================
 * 10. 上行后的收敛点（**唯一**触发边：4G 拿到 IP）
 * ============================================================================ */
static TaskHandle_t s_ready_task;
static bool s_cloud_started;
static volatile bool s_prov_boot_mode;

static void on_uplink_ready(void)
{
    s_prov_boot_mode = false;

    /* 本次是"经 BLE 配网"刚入网？4G 机型没有 Wi-Fi 凭据 ⇒ 判据退化为"BLE 是否在广播"，
     * 只影响日志与宽限窗的取舍。 */
    s_ble_fresh_prov = wifi_prov_ble_active();

    if (s_ready_task != NULL) {
        if (xTaskNotifyGive(s_ready_task) != pdPASS) {
            ESP_LOGW(TAG, "通知 uplink_ready 失败（本次不入网后流程）");
        }
        return;
    }
    ESP_LOGW(TAG, "[diag] uplink_ready 未起步 ⇒ 退化路径（⚠️ 有溢出风险）");
}

static void on_uplink_down(void)
{
    ESP_LOGW(TAG, "[4g] 上行断开 ⇒ SDK 自动重连；BLE 子设备接入不受影响");
}

/* 宽限窗：App 还在与设备交互时，把 BLE 多留一会儿；否则尽快让位给 link-sdk。
 * 判据（与 GAW01 的"会话断开即提前结束"同一思路）：
 *   · 观察不到配网会话 ⇒ 5 s 后结束（不白等）；
 *   · 看到过会话且已断开 ⇒ 2 s 后结束；
 *   · 否则最多 CONFIG_ONEYE_T31_PROV_GRACE_SEC。 */
static void uplink_prov_grace(void)
{
#if CONFIG_ONEYE_T31_PROV_GRACE_SEC > 0
    const int total = (int)CONFIG_ONEYE_T31_PROV_GRACE_SEC;
    const int MIN_S = 5;
    bool seen_conn = false;
    int disc_polls = 0;

    if (!wifi_prov_ble_active()) {
        ESP_LOGI(TAG, "[prov-grace] BLE 配网通道未启用 ⇒ 无需宽限");
        return;
    }

    ESP_LOGI(TAG, "[prov-grace] 进入宽限窗 ≤%d s：BLE 保持可连接、⛔ 不 deinit、⛔ 不启动云链路",
             total);
    for (int elapsed = 1; elapsed <= total; elapsed++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (wifi_prov_ble_session_connected()) {
            disc_polls = 0;
            if (!seen_conn) {
                seen_conn = true;
                ESP_LOGI(TAG, "[prov-grace] 检测到配网会话（App 正在交互）");
            }
        } else if (seen_conn) {
            disc_polls++;
            if (disc_polls >= 2 && elapsed >= MIN_S) {
                ESP_LOGI(TAG, "[prov-grace] 会话断开 ⇒ 提前结束（已等 %d s / 上限 %d s）",
                         elapsed, total);
                return;
            }
        } else if (elapsed >= MIN_S) {
            ESP_LOGI(TAG, "[prov-grace] 未观察到配网会话 ⇒ 提前结束（已等 %d s / 上限 %d s）",
                     elapsed, total);
            return;
        }
    }
    ESP_LOGI(TAG, "[prov-grace] 宽限窗满 %d s", total);
#endif
}

static void on_uplink_work(void)
{
    if (s_cloud_started) {
        return;                        /* 上云链路只启动一次（重连不重建） */
    }
    s_cloud_started = true;

    net_4g_status_t net;
    net_4g_get_status(&net);
    ESP_LOGI(TAG, "4G 已入网：ip=%s 运营商=%s csq=%d apn=%s（上行来源 = 4G）",
             net.ip[0] ? net.ip : "-", net.op[0] ? net.op : "-", net.csq,
             net.apn[0] ? net.apn : "-");

    /* ---- ① 先把配网结果交给 App（若会话在），再进宽限窗 ------------------------- */
    if (wifi_prov_ble_active()) {
        esp_err_t prc = wifi_prov_ble_report_prov_connected(wifi_prov_ssid(), wifi_prov_ip(),
                                                            wifi_prov_source());
        if (prc == ESP_OK) {
            ESP_LOGI(TAG, "★ prov.status{state=connected, ip=%s} 已交给 BLE 发送路径",
                     wifi_prov_ip());
        } else if (prc == ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "prov.status 未发出（link 未 init/未 start）");
        } else {
            ESP_LOGW(TAG, "prov.status 发送失败（%s）", esp_err_to_name(prc));
        }
        uplink_prov_grace();
    }

    /* ---- ② 释放 NimBLE 整栈：把 BLE 让给 link-sdk 作中心 ------------------------- */
    res_report("pre-ble-deinit");
    {
        esp_err_t ble_rc = wifi_prov_ble_deinit_after_provisioned();
        if (ble_rc == ESP_OK) {
            ESP_LOGI(TAG, "★ NimBLE 整栈已释放（配网外设使命结束）⇒ 交由 oneye-link-sdk 重建作中心");
        } else {
            ESP_LOGW(TAG, "NimBLE deinit 未成功（%s）⇒ link-sdk 可能起不来",
                     esp_err_to_name(ble_rc));
        }
    }
    res_report("post-ble-deinit");

    /* ---- ③ 授时：严格 TLS 必须"先有钟再建链" ----------------------------------- */
    if (!sntp_boot_sync()) {
        ESP_LOGW(TAG, "SNTP 授时未成功（仅 WARN）⇒ 严格 TLS 下可能 BADCERT_FUTURE");
    }

    /* ---- ④ 不在这里做喇叭自检：自检会**真的说话**（AT+CTTS），
     *         每次开机都播一句"围栏被解锁"是错的 ⇒ 只在 BENCH_TEST 构建里由
     *         app_main 的 gw_announce_bench_start() 排程一次（见 gw_announce.c）。 */

    /* ---- ⑤ 建上云任务 ---------------------------------------------------------- */
    if (xTaskCreate(cloud_start_task, "gw_cloud", GW_CLOUD_TASK_STACK, NULL, GW_CLOUD_TASK_PRIO,
                    NULL) != pdPASS) {
        s_cloud_started = false;
        ESP_LOGE(TAG, "上云任务创建失败（内存不足）—— 设备已联网但不会上平台");
        return;
    }
    ESP_LOGI(TAG, "已联网 → 启动上云（oneye-dev-sdk）");
}

static void ready_worker_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        on_uplink_work();
    }
}

static void ready_worker_start(void)
{
    if (xTaskCreate(ready_worker_task, "uplink_ready", GW_READY_TASK_STACK, NULL,
                    GW_READY_TASK_PRIO, &s_ready_task) != pdPASS) {
        s_ready_task = NULL;
        ESP_LOGE(TAG, "入网后处理器（8192 B）创建失败 ⇒ 入网后重活退回事件任务（⚠️ 有溢出风险）");
        return;
    }
    ESP_LOGI(TAG, "入网后处理器已起步（task=uplink_ready stack=%d）", (int)GW_READY_TASK_STACK);
}

/* ============================================================================
 * 11. 启动：4G 起链 + （可选）BLE 配网通道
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
    ESP_LOGW(TAG, "已置位：下次启动进入 BLE 配网广播（NVS %s/%s，rc=%d）",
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

/* 配网广播模式兜底：10 min 内没入网 ⇒ 重启回正常 4G 直连（否则设备一直不上云） */
static void prov_boot_fallback_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(10u * 60u * 1000u));
    if (s_prov_boot_mode) {
        ESP_LOGW(TAG, "配网广播 10 min 未完成 ⇒ 重启回正常 4G 直连");
        esp_restart();
    }
    vTaskDelete(NULL);
}

static void gw_net_boot(void)
{
    const bool force_prov = prov_boot_request_take();
#if CONFIG_ONEYE_GAW02_PROV_ON_BOOT
    const bool want_ble = true;
#else
    const bool want_ble = force_prov;
#endif

    ESP_LOGI(TAG, "[boot] force_prov=%d ⇒ BLE 配网通道：%s",
             (int)force_prov,
             want_ble ? "开启" : "跳过（长按 BOOT 可重启进入）");

    /* ① 4G 起链（异步；拿到 IP 时走 on_uplink_ready） */
    res_report("pre-4g-init");
    if (wifi_prov_init() != ESP_OK) {
        ESP_LOGE(TAG, "4G 上行初始化失败 ⇒ 本机不会上云");
    }
    if (net_4g_start() != ESP_OK) {
        ESP_LOGE(TAG, "4G 监管任务未起 ⇒ 本机不会上云");
    }
    res_report("post-4g-init");

    if (!want_ble) {
        return;
    }

    /* ② BLE 配网通道（App 通道）。4G 起来后由 on_uplink_work 释放整栈交给 link-sdk。 */
#if CONFIG_ONEYE_FW_ENABLE_BLE_PROV
    wifi_prov_ble_set_autostart(true);
    if (wifi_prov_ble_start() == ESP_OK) {
        s_prov_boot_mode = true;
        if (xTaskCreate(prov_boot_fallback_task, "gw_prov_fb", 3072, NULL, 3, NULL) != pdPASS) {
            ESP_LOGW(TAG, "配网兜底任务创建失败 ⇒ 需手动复位退出配网模式");
        }
        ESP_LOGW(TAG, "BLE 配网通道已就绪：App 可扫描 **ONEYE-<后缀>**（窗口 %d s；"
                      "4G 入网后宽限 %d s 再让位给子设备扫描）",
                 (int)CONFIG_ONEYE_FW_BLE_PROV_PAIRING_WINDOW_S,
                 (int)CONFIG_ONEYE_T31_PROV_GRACE_SEC);
        res_report("ble-ready");
        return;
    }
    ESP_LOGE(TAG, "BLE 配网通道启动失败 ⇒ 仍可用 4G 上云，但 App 无法在本机配网/绑定");
#else
    ESP_LOGW(TAG, "本构建未启用 BLE 配网通道（CONFIG_ONEYE_FW_ENABLE_BLE_PROV=n）");
#endif
}

/* ============================================================================
 * 12. 按键：BOOT 长按 ≥3 s = 重启进入 BLE 配网广播
 *
 * 为什么必须重启（与 GAW01 同一条硬约束）：oneye-link-sdk 没有 stop/deinit ⇒ 一旦
 * NimBLE 被它接管作中心，就无法在运行期退回 peripheral。⇒ 置一次性请求 + `esp_restart()`。
 * ============================================================================ */
static void key_gate_task(void *arg)
{
    bool pressed = false;
    bool long_fired = false;
    int64_t t0 = 0;
#if CONFIG_ONEYE_GAW02_BLE_ADV_BTN_GPIO >= 0
    bool adv_pressed = false;
    int64_t adv_t0 = 0;
#endif

    (void)arg;
    for (;;) {
        const bool down = (gpio_get_level(GW_BOOT_GPIO) == 0);
        const int64_t now = esp_timer_get_time();

#if CONFIG_ONEYE_GAW02_BLE_ADV_BTN_GPIO >= 0
        /* 独立蓝牙广播键：低有效、内部上拉；**松开即触发**（≥80 ms 防抖）
         * ⇒ 置一次性请求 + 重启进 BLE 广播（App 可扫描并添加到账户）。 */
        {
            const bool adv_down = (gpio_get_level(GW_ADV_BTN_GPIO) == 0);
            if (adv_down && !adv_pressed) {
                adv_pressed = true;
                adv_t0 = now;
                ESP_LOGI(TAG, "[key] 蓝牙广播键(GPIO%d) 按下：松开即重启进 BLE 广播（供 App 扫描添加）",
                         (int)GW_ADV_BTN_GPIO);
            } else if (!adv_down && adv_pressed) {
                adv_pressed = false;
                const int64_t held_ms = (now - adv_t0) / 1000;
                if (held_ms >= (int64_t)GW_ADV_BTN_RELEASE_MS) {
                    ESP_LOGW(TAG, "[key] 蓝牙广播键短按（%lld ms）⇒ 置位并重启进 BLE 广播",
                             (long long)held_ms);
                    prov_boot_request_set();
                    vTaskDelay(pdMS_TO_TICKS(300));
                    esp_restart();
                } else {
                    ESP_LOGI(TAG, "[key] 蓝牙广播键抖动（%lld ms < %u ms）⇒ 忽略",
                             (long long)held_ms, (unsigned)GW_ADV_BTN_RELEASE_MS);
                }
            }
        }
#endif

        if (down && !pressed) {
            pressed = true;
            long_fired = false;
            t0 = now;
            ESP_LOGI(TAG, "[key] BOOT(GPIO0) 按下：按住 ≥ %u ms = 重启进 BLE 配网广播",
                     (unsigned)GW_KEY_HOLD_MS);
        } else if (!down && pressed) {
            pressed = false;
            if (!long_fired) {
                ESP_LOGI(TAG, "[key] BOOT 短按（%lld ms < %u ms）⇒ 无动作",
                         (long long)((now - t0) / 1000), (unsigned)GW_KEY_HOLD_MS);
            }
        } else if (down && pressed && !long_fired &&
                   (now - t0) >= (int64_t)GW_KEY_HOLD_MS * 1000) {
            long_fired = true;
            ESP_LOGW(TAG, "[key] 长按 BOOT ≥ %u ms ⇒ 置位并重启进 BLE 配网广播",
                     (unsigned)GW_KEY_HOLD_MS);
            prov_boot_request_set();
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
        ESP_LOGW(TAG, "BOOT 键（GPIO%d）配置失败 ⇒ 长按不可用", (int)GW_BOOT_GPIO);
    } else {
        ESP_LOGI(TAG, "按键就绪：长按 BOOT(GPIO0) ≥ %u ms = 重启进 BLE 配网广播",
                 (unsigned)GW_KEY_HOLD_MS);
    }
#if CONFIG_ONEYE_GAW02_BLE_ADV_BTN_GPIO >= 0
    {
        gpio_config_t adv = { 0 };
        adv.pin_bit_mask = (1ULL << (int)GW_ADV_BTN_GPIO);
        adv.mode = GPIO_MODE_INPUT;
        adv.pull_up_en = GPIO_PULLUP_ENABLE;
        adv.pull_down_en = GPIO_PULLDOWN_DISABLE;
        adv.intr_type = GPIO_INTR_DISABLE;
        if (gpio_config(&adv) != ESP_OK) {
            ESP_LOGW(TAG, "蓝牙广播键（GPIO%d）配置失败 ⇒ 该键不可用", (int)GW_ADV_BTN_GPIO);
        } else {
            ESP_LOGI(TAG, "蓝牙广播键就绪：GPIO%d 短按（≥%u ms）= 重启进 BLE 广播，App 可扫描添加",
                     (int)GW_ADV_BTN_GPIO, (unsigned)GW_ADV_BTN_RELEASE_MS);
        }
    }
#endif
    if (xTaskCreate(key_gate_task, "gw_key", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "按键任务创建失败（内存不足）⇒ 长按不可用");
        return;
    }
}

/* ============================================================================
 * 13. 自愈看门狗（GAW02：只看 4G 与云链路，⛔ 没有 Wi-Fi 那一套）
 * ============================================================================ */
static void net_heal_task(void *arg)
{
    (void)arg;
    int down_s = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));

        net_4g_status_t net;
        net_4g_get_status(&net);

        if (s_prov_boot_mode && !net.up) {
            /* 配网广播模式下没有 4G 是预期状态：⛔ 不要触发重启，否则打断配网窗口 */
            down_s = 0;
            continue;
        }

        if (net.up) {
            if (down_s >= 60) {
                ESP_LOGI(TAG, "[net-heal] 4G 已恢复（断链 %d s 后）", down_s);
            }
            down_s = 0;
            continue;
        }

        down_s += 5;
        if (down_s == 120) {
            ESP_LOGW(TAG, "[net-heal] 4G 断 %d s ⇒ 主动重拨一次（模组可能卡在旧数据态）", down_s);
            net_4g_reconnect("net-heal");
        } else if (down_s >= 600 && (down_s % 60) == 0) {
            ESP_LOGE(TAG, "[net-heal] 4G 断 %d s ⇒ 整机重启（凭据/绑定均在 NVS，不丢配置）", down_s);
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        } else if ((down_s % 60) == 0) {
            ESP_LOGW(TAG, "[net-heal] 4G 未连：已 %d s（120 s 重拨 / 600 s 整机重启）", down_s);
        }
    }
}

/* 裸 TCP 探测：区分 DNS/TLS/运营商 与 设备协议栈问题（判据只看云链路） */
static void tcp_probe(const char *ip, uint16_t port, uint32_t timeout_ms)
{
    struct sockaddr_in sa;
    int fd;
    int flags;
    int rc;
    int64_t t0;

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
        ESP_LOGI(TAG, "[probe] %s:%u TCP 直连成功（%lld ms）", ip, (unsigned)port,
                 (long long)((esp_timer_get_time() - t0) / 1000));
    } else if (errno == EINPROGRESS) {
        fd_set wf;
        struct timeval tv;
        int sel;

        FD_ZERO(&wf);
        FD_SET(fd, &wf);
        tv.tv_sec = (time_t)(timeout_ms / 1000u);
        tv.tv_usec = (suseconds_t)((timeout_ms % 1000u) * 1000u);
        sel = select(fd + 1, NULL, &wf, NULL, &tv);
        if (sel > 0) {
            int soerr = 0;
            socklen_t slen = (socklen_t)sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 && soerr == 0) {
                ESP_LOGI(TAG, "[probe] %s:%u TCP 直连成功（%lld ms）", ip, (unsigned)port,
                         (long long)((esp_timer_get_time() - t0) / 1000));
            } else {
                ESP_LOGW(TAG, "[probe] %s:%u TCP 失败 so_error=%d", ip, (unsigned)port, soerr);
            }
        } else if (sel == 0) {
            ESP_LOGW(TAG, "[probe] %s:%u TCP 超时（%u ms 未完成三次握手）", ip, (unsigned)port,
                     (unsigned)timeout_ms);
        } else {
            ESP_LOGW(TAG, "[probe] %s:%u select 失败 errno=%d", ip, (unsigned)port, errno);
        }
    } else {
        ESP_LOGW(TAG, "[probe] %s:%u connect 立即失败 errno=%d", ip, (unsigned)port, errno);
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
            ESP_LOGW(TAG, "[cloud-heal] 云已断 30 s ⇒ 裸 TCP 探测（区分 DNS/TLS/运营商）");
            tcp_probe("8.136.141.88", 443, 4000);
            tcp_probe("8.136.141.88", 18886, 4000);
        }

        if (down_s >= 180) {
            /* 只在**4G 在线**时才重启：4G 本身断着由 net_heal 负责，
             * 两套同时重启会互相打断。 */
            net_4g_status_t net;
            net_4g_get_status(&net);
            if (!net.up) {
                if ((down_s % 60) == 0) {
                    ESP_LOGW(TAG, "[cloud-heal] 云断 %d s 但 4G 也断 ⇒ 交给 net_heal，本任务先不重启",
                             down_s);
                }
                continue;
            }
            ESP_LOGE(TAG, "[cloud-heal] ★ 云连续断 %d s 且 4G 在线 ⇒ 整机重启（凭据/绑定均在 NVS）",
                     down_s);
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
    }
}

static void heal_start(void)
{
    if (xTaskCreate(net_heal_task, "net_heal", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "4G 自愈任务创建失败（内存不足）⇒ 断链只能靠手动复位");
    }
    if (xTaskCreate(cloud_heal_task, "cloud_heal", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "云端自愈任务创建失败（内存不足）⇒ 云掉线只能靠手动复位");
    }
    ESP_LOGI(TAG, "自愈看门狗已启动（4G：120 s 重拨 / 600 s 重启；云：30 s 探测 / 180 s 重启）");
}

/* ============================================================================
 * 14. app_main
 * ============================================================================ */
void app_main(void)
{
    esp_err_t err = boot_nvs_init();

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS 初始化失败（%s）⇒ 停止启动", esp_err_to_name(err));
        return;
    }

    /* ① 自证（身份 / creds / 云端点 / 上行类型）——只读，不影响行为 */
    boot_identity_report();

    /* ② 子设备绑定表：从 NVS 恢复（档案注册要等 oneye_link_init 之后） */
    gw_child_boot();

    /* ③ 喇叭播报任务（只在霍尔边沿时工作；⛔ 不占 UART，AT 走 net_4g 的窗口） */
    gw_announce_start();
#if CONFIG_ONEYE_GAW02_ANNOUNCE_BENCH_TEST
    /* 台面自检：没有 SIM/没上云时也能验证模组 TTS/文件播放能力（⛔ 量产必须关） */
    gw_announce_bench_start();
#endif

    res_report("pre-prov");

    /* ④ 入网后处理器**必须先于** ready_cb 与 gw_net_boot */
    ready_worker_start();

    /* ⑤ 收敛点注册（**唯一**注册点） */
    wifi_prov_set_ready_cb(on_uplink_ready);
    wifi_prov_set_disconnected_cb(on_uplink_down);

    /* ⑥ 按键（长按 = 重启进 BLE 配网广播） */
    key_gate_start();

    /* ⑦ 自愈看门狗 */
    heal_start();

    /* ⑧ 4G 起链 + 可选 BLE 配网通道 */
    gw_net_boot();

    /* ⑨ 摄像头局域网预览只由 preview 模式启动；常态不建 AP。 */
    if (preview_mode_get()) {
        ESP_LOGW(TAG, "★ 预览模式：启动 AP + camera，同时保持 4G/云在线");
        (void)camera_lan_start();
    }

#if CONFIG_ONEYE_GAW02_BENCH_NO_CREDS_LINK
    /* ⑨ 台面模式（仅调试构建）：与上行无关地起 BLE 扫描，用于验证子设备广播→播报 */
    if (xTaskCreate(bench_task, "gw_bench", 8192, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "[bench] 台面任务创建失败");
    }
#endif

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
