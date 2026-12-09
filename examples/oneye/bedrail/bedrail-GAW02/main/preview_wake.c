/*
 * preview_wake.c —— 轻量 BLE 唤醒扫描
 *
 * 不经过 oneye-link-sdk 的 profile / 连接 / GATT 引擎：只做 ble_gap_disc +
 * manufacturer data 解析。用于 link_start 因内存不足失败时，仍能收到 App
 * 的 V5 控制广播（7F 01 01）并重启进 AP 预览模式。
 */

#include "preview_wake.h"

#include <string.h>

#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"

#include "preview_mode.h"

static const char *TAG = "preview_wake";
static bool s_started;

static bool has_preview_tlv(const uint8_t *mfg, uint8_t len)
{
    if (mfg == NULL || len < 2u || mfg[0] != 0x59u || mfg[1] != 0x4Fu) {
        return false;
    }
    for (uint8_t i = 2u; i + 2u < len; ++i) {
        if (mfg[i] == 0x7Fu && mfg[i + 1u] == 0x01u && mfg[i + 2u] == 0x01u) {
            return true;
        }
    }
    return false;
}

static int wake_gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type != BLE_GAP_EVENT_DISC) {
        return 0;
    }

    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) != 0) {
        return 0;
    }
    if (has_preview_tlv(fields.mfg_data, fields.mfg_data_len)) {
        ESP_LOGW(TAG, "收到 App 预览唤醒广播 ⇒ 重启进 AP 预览模式");
        preview_mode_set(true);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }
    return 0;
}

void preview_wake_start(void)
{
    if (s_started) {
        return;
    }

    struct ble_gap_disc_params params = {
        .itvl = 160,
        .window = 160,
        .filter_policy = 0,
        .limited = 0,
        .passive = 0,
        .filter_duplicates = 0,
    };
    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params, wake_gap_event, NULL);
    if (rc == 0 || rc == BLE_HS_EALREADY) {
        s_started = true;
        ESP_LOGI(TAG, "轻量唤醒扫描已启动（rc=%d）", rc);
    } else {
        ESP_LOGE(TAG, "轻量唤醒扫描启动失败: %d", rc);
    }
}
