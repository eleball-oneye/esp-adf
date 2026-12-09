#include "preview_mode.h"

#include <stdint.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "preview_mode";
static const char *NVS_NS = "oneye_cam";
static const char *NVS_KEY = "preview";

bool preview_mode_get(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_get_u8(h, NVS_KEY, &v);
    nvs_close(h);
    return err == ESP_OK && v == 1u;
}

void preview_mode_set(bool on)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (on) {
        (void)nvs_set_u8(h, NVS_KEY, 1u);
    } else {
        (void)nvs_erase_key(h, NVS_KEY);
    }
    (void)nvs_commit(h);
    nvs_close(h);
    ESP_LOGW(TAG, "preview_mode=%d", (int)on);
}
