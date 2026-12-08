/*
 * wifi_prov.c（GAW02 · 4G 版）—— 「入网后收敛点」的**同一套对外契约**，换掉承载
 * =============================================================================
 * 为什么还叫 wifi_prov / 为什么保留同名 API：
 *   GAW01 的 BLE 配网通道（`wifi_prov_ble.c`，72 KB 的 prov.* 协议实现）与 `main.c`
 *   的收敛点全部按 `wifi_prov.h` 的契约写的。GAW02 只需要**换承载**，不想把这两处
 *   （协议 + 启动顺序）一起重写 ⇒ 本文件就是那份契约在 4G 机型上的实现。
 *
 * 语义映射（逐条对照 GAW01 的 wifi_prov.c）：
 *   · `wifi_prov_init()`        → `net_4g_init()`（UART + PPP netif）
 *   · IP_EVENT_STA_GOT_IP       → `IP_EVENT_PPP_GOT_IP`（在 net_4g.c 里）
 *   · `s_ready_cb()`            → 同一份回调：4G 拿到 IP 时调用（`net_4g_set_edge_cb`）
 *   · SSID/密码                 → **没有**：本机型不接 Wi-Fi，凭据来自 creds 分区
 *   · AP 扫描                   → 不支持（返回空列表，App 侧看到"无可用 Wi-Fi"是如实结果）
 *   · `wifi_prov_forget_wifi()` → 无 Wi-Fi 可忘；保留函数只为 BOOT 长按那条路径能编过
 *
 * ⚠️ 唯一"感觉怪"的一条（有意为之，写在最显眼处）：
 *   `wifi_prov_submit_credentials()` 在 4G 机型上**忽略 ssid/password**，只把
 *   "App 请求联网"当成**一次上行就绪确认**：4G 已 up ⇒ 立刻返回 OK（App 照旧能走完
 *   配网流程并收到 `prov.status{connected, ip}`）；4G 没 up ⇒ 最多等 20 s 再给超时。
 *   这样 App 侧协议**不需要改**，而设备本来也不存在"让用户填 Wi-Fi"这件事。
 * =============================================================================
 */
#include "wifi_prov.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"               /* ESP_ERR_NVS_NOT_FOUND（"没记住 Wi-Fi" 的规范错误码） */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "net_4g.h"

static const char *TAG = "prov4g";

static wifi_prov_ready_cb_t        s_ready_cb;
static wifi_prov_disconnected_cb_t s_disc_cb;
static bool                        s_init_done;
static char                        s_src[24] = "4g";

/* ------------------------------------------------------------------ 内部 */

static void on_uplink_up(void)
{
    ESP_LOGI(TAG, "[prov] 上行 up 边 ⇒ 触发收敛点（ready_cb）");
    if (s_ready_cb != NULL) {
        s_ready_cb();
    }
}

static void on_uplink_down(void)
{
    ESP_LOGW(TAG, "[prov] 上行 down 边 ⇒ 通知会话结束（disconnected_cb）");
    if (s_disc_cb != NULL) {
        s_disc_cb();
    }
}

static bool uplink_up(void)
{
    net_4g_status_t st;
    net_4g_get_status(&st);
    return st.up;
}

/* ------------------------------------------------------------------ 生命周期 */

esp_err_t wifi_prov_init(void)
{
    if (s_init_done) {
        return ESP_OK;
    }
    esp_err_t err = net_4g_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "[prov] 4G 初始化失败：%s", esp_err_to_name(err));
        return err;
    }
    net_4g_set_edge_cb(on_uplink_up, on_uplink_down);
    s_init_done = true;
    ESP_LOGI(TAG, "[prov] 收敛点已挂在 **4G 上行**（不是 Wi-Fi）上");
    return ESP_OK;
}

esp_err_t wifi_prov_prepare_scan(void)
{
    ESP_LOGW(TAG, "[prov] 本机型无 Wi-Fi 射频 ⇒ 不支持 AP 扫描");
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t wifi_prov_scan_json(char *out, size_t cap)
{
    /* 空数组 = 如实回答"周边没有可配的 Wi-Fi"。⛔ 不要伪造列表让 App 选一个连不上。 */
    if (out != NULL && cap >= 3) {
        (void)snprintf(out, cap, "[]");
    }
    ESP_LOGW(TAG, "[prov] AP 扫描请求：返回空列表（上行 = 4G）");
    return ESP_OK;
}

int wifi_prov_call_on_internal_stack(int (*fn)(void *arg), void *arg, uint32_t stack_bytes)
{
    /* GAW01 里这套"内部栈任务"是为了避开 flash 操作落在 NVS 回调栈上；
     * 4G 机型没有擦写 Wi-Fi 配置的动作，直接在调用方上下文执行即可。 */
    (void)stack_bytes;
    return (fn != NULL) ? fn(arg) : -1;
}

/* ------------------------------------------------------------------ 凭据来源 */

esp_err_t wifi_prov_load_file(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap,
                              char *src_path, size_t path_cap)
{
    (void)ssid;
    (void)ssid_cap;
    (void)pass;
    (void)pass_cap;
    (void)src_path;
    (void)path_cap;
    return ESP_ERR_NOT_FOUND;
}

esp_err_t wifi_prov_load_nvs(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    (void)ssid;
    (void)ssid_cap;
    (void)pass;
    (void)pass_cap;
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t wifi_prov_submit_credentials(const char *ssid, const char *pass, wifi_prov_channel_t ch)
{
    return wifi_prov_submit_credentials_src(ssid, pass, ch, wifi_prov_channel_source(ch));
}

esp_err_t wifi_prov_submit_credentials_src(const char *ssid, const char *pass,
                                           wifi_prov_channel_t ch, const char *src_override)
{
    (void)ssid;
    (void)pass;

    ESP_LOGW(TAG, "[prov] 通道 %s 请求联网：本机型上行 = 4G ⇒ **忽略 Wi-Fi 凭据**，只做上行就绪确认",
             (src_override != NULL) ? src_override : wifi_prov_channel_source(ch));

    if (uplink_up()) {
        ESP_LOGI(TAG, "[prov] 4G 已在线（ip=%s）⇒ 回 OK，App 会收到 prov.status{connected}",
                 wifi_prov_ip());
        return ESP_OK;
    }

    /* 给一次宽限：模组可能正在注册/拨号（现场常见 5–15 s） */
    const int64_t t0 = esp_timer_get_time() / 1000;
    while ((esp_timer_get_time() / 1000 - t0) < 20000) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (uplink_up()) {
            ESP_LOGI(TAG, "[prov] 4G 在 %lld ms 内就绪 ⇒ 回 OK",
                     (long long)(esp_timer_get_time() / 1000 - t0));
            return ESP_OK;
        }
    }
    ESP_LOGE(TAG, "[prov] 20 s 内 4G 仍未就绪 ⇒ 回超时（App 会看到配网失败）");
    return ESP_ERR_TIMEOUT;
}

void wifi_prov_release_held(const char *reason)
{
    ESP_LOGI(TAG, "[prov] release_held(%s)：4G 机型无采信槽，空操作",
             (reason != NULL) ? reason : "-");
}

esp_err_t wifi_prov_set_source(const char *src)
{
    (void)snprintf(s_src, sizeof(s_src), "%s", (src != NULL) ? src : "4g");
    return ESP_OK;
}

void wifi_prov_forget(void)
{
    ESP_LOGI(TAG, "[prov] forget()：4G 机型无 Wi-Fi 采信态，空操作");
}

esp_err_t wifi_prov_forget_wifi(const char *reason)
{
    ESP_LOGW(TAG, "[prov] forget_wifi(%s)：本机型没有 Wi-Fi 凭据可忘 ⇒ 改为重拨 4G",
             (reason != NULL) ? reason : "-");
    net_4g_reconnect("forget_wifi");
    return ESP_OK;
}

/* ------------------------------------------------------------------ 状态 */

void wifi_prov_set_ready_cb(wifi_prov_ready_cb_t cb)
{
    s_ready_cb = cb;
}

void wifi_prov_set_disconnected_cb(wifi_prov_disconnected_cb_t cb)
{
    s_disc_cb = cb;
}

bool wifi_prov_is_connected(void)
{
    return uplink_up();
}

const char *wifi_prov_ip(void)
{
    static char ip[20];
    net_4g_status_t st;

    net_4g_get_status(&st);
    (void)snprintf(ip, sizeof(ip), "%s", st.ip);
    return ip;
}

const char *wifi_prov_ssid(void)
{
    static char ssid[32];
    net_4g_status_t st;

    net_4g_get_status(&st);
    (void)snprintf(ssid, sizeof(ssid), "4G:%s", (st.op[0] != '\0') ? st.op : "unknown");
    return ssid;
}

const char *wifi_prov_source(void)
{
    return s_src;
}

const char *wifi_prov_channel_source(wifi_prov_channel_t ch)
{
    switch (ch) {
    case WIFI_PROV_CHAN_BLE:
        return "ble";
    case WIFI_PROV_CHAN_NVS:
        return "nvs";
    case WIFI_PROV_CHAN_FILE:
        return "file";
    case WIFI_PROV_CHAN_API:
        return "api";
    case WIFI_PROV_CHAN_KCONFIG:
        return "kconfig";
    default:
        return "4g";
    }
}

