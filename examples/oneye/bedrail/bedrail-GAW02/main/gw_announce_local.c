/*
 * gw_announce_local.c —— 本地 I2S 播报实现（见同目录 gw_announce_local.h 的来龙去脉）
 *
 * 设计取舍：
 *   · **不引入 esp-adf 的 pipeline**：只播一段内嵌 PCM，用 IDF 的 `driver/i2s_std` 直写最稳，
 *     少一层堆栈/缓冲/解码（这块板 PSRAM 多、内部 RAM 紧张，越少分配越好）；
 *   · **16 kHz / 16-bit / 单声道**：与 `announce_pcm.h` 的采样一致，功放（MAX98357A）直接吃；
 *   · **播放是阻塞的**：调用方是播报任务（`gw_announce.c` 的 worker），1.2 s 阻塞可接受；
 *     ⛔ 不要在 BLE 广播回调/定时器里调。
 */

#include "gw_announce_local.h"

#include <string.h>

#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "announce_pcm.h"

#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_BCLK_GPIO
#define CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_BCLK_GPIO 4
#endif
#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_LRCK_GPIO
#define CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_LRCK_GPIO 5
#endif
#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_DIN_GPIO
#define CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_DIN_GPIO 6
#endif
#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_VOLUME_PCT
#define CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_VOLUME_PCT 60
#endif

static const char *TAG = "announce_i2s";

static i2s_chan_handle_t s_tx;
static bool s_ready;
static bool s_started;

bool gw_announce_local_start(void)
{
    if (s_started) {
        return s_ready;
    }
    s_started = true;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel 失败：%s ⇒ 本地播报不可用", esp_err_to_name(err));
        s_ready = false;
        return false;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(ANNOUNCE_PCM_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_BCLK_GPIO,
            .ws = (gpio_num_t)CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_LRCK_GPIO,
            .dout = (gpio_num_t)CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_DIN_GPIO,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode 失败：%s（BCLK=%d LRCK=%d DIN=%d）",
                 esp_err_to_name(err), CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_BCLK_GPIO,
                 CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_LRCK_GPIO, CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_DIN_GPIO);
        (void)i2s_del_channel(s_tx);
        s_tx = NULL;
        s_ready = false;
        return false;
    }
    err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_enable 失败：%s", esp_err_to_name(err));
        (void)i2s_del_channel(s_tx);
        s_tx = NULL;
        s_ready = false;
        return false;
    }

    s_ready = true;
    ESP_LOGI(TAG, "本地播报通道就绪：I2S0 TX %d Hz/16-bit/mono，BCLK=%d LRCK=%d DIN=%d，"
                  "PCM %d 样本（%.2f s），音量=%d%%",
             ANNOUNCE_PCM_RATE_HZ, CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_BCLK_GPIO,
             CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_LRCK_GPIO, CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_DIN_GPIO,
             ANNOUNCE_PCM_SAMPLES, (double)ANNOUNCE_PCM_SAMPLES / (double)ANNOUNCE_PCM_RATE_HZ,
             CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_VOLUME_PCT);
    return true;
}

bool gw_announce_local_ready(void)
{
    if (!s_started) {
        return gw_announce_local_start();
    }
    return s_ready;
}

int gw_announce_local_play(void)
{
    if (!gw_announce_local_ready() || s_tx == NULL) {
        ESP_LOGE(TAG, "本地播报不可用（I2S 未初始化）⇒ 本次不播");
        return -1;
    }

    /* 音量：按百分比线性缩放（I2S 本身没有音量；功放也没有 I2C 控制）。
     * ⚠️ 逐样本乘会改缓冲区 ⇒ 拷到栈上不现实（19k 样本）⇒ 用静态缓冲分块处理。 */
    static int16_t chunk[512];
    const int vol = CONFIG_ONEYE_GAW02_ANNOUNCE_I2S_VOLUME_PCT;
    size_t off = 0;
    int rc = 0;

    while (off < (size_t)ANNOUNCE_PCM_SAMPLES) {
        size_t n = (size_t)ANNOUNCE_PCM_SAMPLES - off;
        if (n > (sizeof(chunk) / sizeof(chunk[0]))) {
            n = sizeof(chunk) / sizeof(chunk[0]);
        }
        if (vol >= 100) {
            memcpy(chunk, &kAnnouncePcm[off], n * sizeof(int16_t));
        } else {
            for (size_t i = 0; i < n; i++) {
                chunk[i] = (int16_t)(((int32_t)kAnnouncePcm[off + i] * vol) / 100);
            }
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, chunk, n * sizeof(int16_t), &written,
                                          pdMS_TO_TICKS(1000));
        if (err != ESP_OK || written != n * sizeof(int16_t)) {
            ESP_LOGE(TAG, "i2s_channel_write 失败：%s（written=%u/%u）", esp_err_to_name(err),
                     (unsigned)written, (unsigned)(n * sizeof(int16_t)));
            rc = -1;
            break;
        }
        off += n;
    }

    /* 让功放把最后一段缓冲放完（I2S 已 auto_clear，这里只是避免立刻下一段/断电） */
    vTaskDelay(pdMS_TO_TICKS(80));
    ESP_LOGI(TAG, "本地播报完成（%s）", (rc == 0) ? "已播完" : "写失败");
    return rc;
}
