/*
 * net_4g.c —— 4G 上行（A7670E / SIMCom AT + PPPoS），GAW02 的承载层
 * =============================================================================
 * 设计要点（与 GAW01 的 wifi_prov.c 对照看）：
 *
 * 1) **单一 UART 所有者**：UART1（GPIO18→RXD / GPIO17←TXD，115200）只由本模块的
 *    「模组任务」读写。别的任务想发 AT ⇒ 只能 `net_4g_at_window()` 借会话，避免
 *    "PPP 字节流里插进一行 AT" 这种把链路打死的经典事故。
 *
 * 2) **AT ↔ PPP 的切换点收敛在一处**：
 *      数据态（UART 归 lwIP PPPoS）
 *        ──(有窗口请求 | IP 掉线 | PPP 相位异常)──►
 *      命令态（`+++` 退回，AT 可控）──► 拨号 ──► 数据态
 *    窗口 API 因此是**同步**的：调用方拿到结果时，数据面已被重新拉起（或明确失败）。
 *
 * 3) **失败方向明确**：没 SIM / 没注册 / 拨号失败 / PPP 拿不到 IP 都只影响"上云"，
 *    BLE（子设备扫描）与串口诊断不受影响；监管任务按退避一直重试。
 *
 * 4) ⛔ 不引入 esp_modem（managed component）：本工程沿用 GAW01「零 registry 依赖」的
 *    口径，AT 状态机与 PPPoS 都在本文件里，便于按现场固件改 AT 细节。
 * =============================================================================
 */
#include "net_4g.h"
#include "gw_adv.h"          /* gw_adv_flush_now()：断链前把待发遥测推出去 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_netif_ppp.h"
#include "esp_event.h"
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

/* ------------------------------------------------------------------ 可调参数 */

#ifndef CONFIG_ONEYE_GAW02_4G_UART_TX_GPIO
#define CONFIG_ONEYE_GAW02_4G_UART_TX_GPIO 18
#endif
#ifndef CONFIG_ONEYE_GAW02_4G_UART_RX_GPIO
#define CONFIG_ONEYE_GAW02_4G_UART_RX_GPIO 17
#endif
#ifndef CONFIG_ONEYE_GAW02_4G_UART_BAUD
#define CONFIG_ONEYE_GAW02_4G_UART_BAUD 115200
#endif
#ifndef CONFIG_ONEYE_GAW02_4G_DIAL_NUM
#define CONFIG_ONEYE_GAW02_4G_DIAL_NUM "*99***1#"
#endif
#ifndef CONFIG_ONEYE_GAW02_4G_REG_TIMEOUT_S
#define CONFIG_ONEYE_GAW02_4G_REG_TIMEOUT_S 180
#endif
#ifndef CONFIG_ONEYE_GAW02_4G_DIAL_RETRY_S
#define CONFIG_ONEYE_GAW02_4G_DIAL_RETRY_S 10
#endif
#ifndef CONFIG_ONEYE_GAW02_4G_AT_LOG
#define CONFIG_ONEYE_GAW02_4G_AT_LOG 1
#endif

#define NET4G_UART          UART_NUM_1
#define NET4G_RX_BUF        4096
#define NET4G_TASK_STACK    6144
#define NET4G_TASK_PRIO     5
#define NET4G_IP_WAIT_MS    60000   /* 拨号 CONNECT 之后等 PPP 拿到 IP 的上限 */
#define NET4G_ESC_GUARD_MS  1100    /* ATD 数据态的 `+++` 保护时间（SIMCom 典型 1 s） */

static const char *TAG = "net4g";

/* ------------------------------------------------------------------ 内部状态 */

typedef struct {
    int (*fn)(void *arg);
    void *arg;
    SemaphoreHandle_t done;
    int rc;
} at_win_req_t;

static esp_netif_t        *s_ppp;
static TaskHandle_t        s_task;
static QueueHandle_t       s_win_q;
static net_4g_edge_cb_t    s_up_cb;
static net_4g_edge_cb_t    s_down_cb;
static portMUX_TYPE        s_mux = portMUX_INITIALIZER_UNLOCKED;
static net_4g_status_t     s_st;
/* 数据态标记：true = UART 字节流归 PPP，⛔ 此时绝不能往里写 AT */
static volatile bool       s_in_data;
static volatile bool       s_ppp_up;
static volatile bool       s_reconnect_req;
static char                s_reconnect_why[32];

/* ------------------------------------------------------------------ 小工具 */

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void status_lock(void)
{
    taskENTER_CRITICAL(&s_mux);
}

static void status_unlock(void)
{
    taskEXIT_CRITICAL(&s_mux);
}

void net_4g_set_edge_cb(net_4g_edge_cb_t on_up, net_4g_edge_cb_t on_down)
{
    s_up_cb = on_up;
    s_down_cb = on_down;
}

void net_4g_get_status(net_4g_status_t *out)
{
    if (out == NULL) {
        return;
    }
    status_lock();
    *out = s_st;
    out->up = s_ppp_up;
    status_unlock();
}

void net_4g_reconnect(const char *reason)
{
    (void)snprintf(s_reconnect_why, sizeof(s_reconnect_why), "%s", (reason != NULL) ? reason : "-");
    s_reconnect_req = true;
    ESP_LOGW(TAG, "[4g] 收到重拨请求：%s", s_reconnect_why);
}

/* ------------------------------------------------------------------ UART */

static void uart_apply_level(void)
{
    /* 模组 UART 是 1.8V 经 TXB0104 转到 3.3V，无需外部流控；RTS/CTS 原理图未接。 */
    const uart_config_t cfg = {
        .baud_rate = CONFIG_ONEYE_GAW02_4G_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(NET4G_UART, NET4G_RX_BUF, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(NET4G_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(NET4G_UART, CONFIG_ONEYE_GAW02_4G_UART_TX_GPIO,
                                 CONFIG_ONEYE_GAW02_4G_UART_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    uart_flush_input(NET4G_UART);
}

/* ------------------------------------------------------------------ PPP netif */

/* lwIP → 模组串口（PPP 帧原样写出） */
static volatile uint32_t s_ppp_tx_bytes;

static esp_err_t ppp_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    if (!s_in_data) {
        return ESP_FAIL;
    }
    int n = uart_write_bytes(NET4G_UART, buffer, len);
    if (n > 0) {
        s_ppp_tx_bytes += (uint32_t)n;   /* 用于证明"lwIP 到底发没发 LCP" */
    }
    return (n == (int)len) ? ESP_OK : ESP_FAIL;
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;

    if (id == IP_EVENT_PPP_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;

        char ip[20] = { 0 };
        char apn[32] = { 0 };
        int csq = -1;

        (void)snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ev->ip_info.ip));
        status_lock();
        (void)snprintf(s_st.ip, sizeof(s_st.ip), "%s", ip);
        s_st.up_since_ms = now_ms();
        (void)snprintf(apn, sizeof(apn), "%s", s_st.apn);
        csq = s_st.csq;
        status_unlock();
        s_ppp_up = true;
        ESP_LOGI(TAG, "[4g] ★ PPP 已拿到 IP：%s（APN=%s，CSQ=%d）", ip, apn, csq);
        if (s_up_cb != NULL) {
            s_up_cb();
        }
    } else if (id == IP_EVENT_PPP_LOST_IP) {
        if (s_ppp_up) {
            status_lock();
            s_st.drops++;
            status_unlock();
            ESP_LOGW(TAG, "[4g] PPP 掉线（IP 丢失），累计 %u 次 ⇒ 监管任务会重拨",
                     (unsigned)s_st.drops);
        }
        s_ppp_up = false;
        status_lock();
        s_st.ip[0] = '\0';
        s_st.up_since_ms = 0;
        status_unlock();
        if (s_down_cb != NULL) {
            s_down_cb();
        }
    } else if (base == NETIF_PPP_STATUS) {
        /* PPP 相位事件（`ppp_phase_event_enabled` 已开）：拨号 CONNECT 之后卡在
         * LCP / AUTH / IPCP 哪一步，全靠这几行 —— 否则只看到"30 s 没拿到 IP"。
         * ⚠️ 这里判的是 **base**（`NETIF_PPP_STATUS` 是事件基，相位是 `id`），
         *    早先写 `id == NETIF_PPP_STATUS` 所以一条相位都没打出来。 */
        const int phase = (int)id;
        const char *name = "?";
        switch (phase) {
        case NETIF_PPP_PHASE_DEAD: name = "DEAD"; break;
        case NETIF_PPP_PHASE_HOLDOFF: name = "HOLDOFF"; break;
        case NETIF_PPP_PHASE_INITIALIZE: name = "INITIALIZE"; break;
        case NETIF_PPP_PHASE_SERIALCONN: name = "SERIALCONN"; break;
        case NETIF_PPP_PHASE_DORMANT: name = "DORMANT"; break;
        case NETIF_PPP_PHASE_ESTABLISH: name = "ESTABLISH"; break;
        case NETIF_PPP_PHASE_AUTHENTICATE: name = "AUTHENTICATE"; break;
        case NETIF_PPP_PHASE_CALLBACK: name = "CALLBACK"; break;
        case NETIF_PPP_PHASE_NETWORK: name = "NETWORK"; break;
        case NETIF_PPP_PHASE_RUNNING: name = "RUNNING"; break;
        case NETIF_PPP_PHASE_TERMINATE: name = "TERMINATE"; break;
        case NETIF_PPP_PHASE_DISCONNECT: name = "DISCONNECT"; break;
        default: break;
        }
        if (strcmp(name, "?") == 0) {
            ESP_LOGW(TAG, "[4g] PPP 事件 id=%d 数据=%p", phase, data);
        } else {
            ESP_LOGW(TAG, "[4g] PPP 相位：%s(%d)", name, phase);
        }
    }
}

static esp_err_t ppp_build(void)
{
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_PPP();
    s_ppp = esp_netif_new(&cfg);
    if (s_ppp == NULL) {
        ESP_LOGE(TAG, "esp_netif_new(PPP) 失败");
        return ESP_FAIL;
    }

    esp_netif_ppp_config_t ppp_cfg = {
        .ppp_phase_event_enabled = true,
        .ppp_error_event_enabled = true,
    };
    (void)esp_netif_ppp_set_params(s_ppp, &ppp_cfg);

    esp_netif_driver_ifconfig_t drv = {
        .handle = s_ppp,
        .transmit = ppp_transmit,
        .transmit_wrap = NULL,
        .driver_free_rx_buffer = NULL,
    };
    esp_err_t err = esp_netif_set_driver_config(s_ppp, &drv);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_netif_set_driver_config(PPP) 失败：%s", esp_err_to_name(err));
        return err;
    }

    err = esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_GOT_IP, on_ip_event, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_PPP_LOST_IP, on_ip_event, NULL);
    }
    /* 🔴 2026-12-03：`NETIF_PPP_STATUS`（LCP/AUTH/IPCP 相位）**必须单独注册** —— 漏了它，
     * 拨号 CONNECT 之后 PPP 卡住时日志里一片空白，看不出卡在鉴权还是 IPCP。 */
    if (err == ESP_OK) {
        err = esp_event_handler_register(NETIF_PPP_STATUS, ESP_EVENT_ANY_ID, on_ip_event, NULL);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "PPP 事件注册失败：%s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ AT 状态机 */

/* 把累计文本里的 URC 噪声去掉再进日志（单行，够定位） */
static void log_at(const char *dir, const char *text)
{
#if CONFIG_ONEYE_GAW02_4G_AT_LOG
    if (text == NULL || text[0] == '\0') {
        return;
    }
    char one[256];
    size_t o = 0;
    for (size_t i = 0; text[i] != '\0' && o + 1 < sizeof(one); i++) {
        char c = text[i];
        if (c == '\r' || c == '\n') {
            if (o > 0 && one[o - 1] != ' ') {
                one[o++] = ' ';
            }
            continue;
        }
        one[o++] = c;
    }
    while (o > 0 && one[o - 1] == ' ') {
        o--;
    }
    one[o] = '\0';
    ESP_LOGI(TAG, "[at] %s %s", dir, one);
#else
    (void)dir;
    (void)text;
#endif
}

/**
 * 发一条 AT 并等结果（**必须在命令态**）。
 * @param want_connect true = 这是拨号命令，成功标志是 "CONNECT" 而不是 "OK"
 * @return 0 OK/CONNECT；-1 ERROR；-2 超时
 */
static int at_xfer(const char *cmd, char *out, size_t cap, uint32_t timeout_ms, bool want_connect)
{
    char sink[512];
    char *acc = (out != NULL && cap > 0) ? out : sink;
    const size_t acc_cap = (out != NULL && cap > 0) ? cap : sizeof(sink);
    size_t used = 0;

    if (acc_cap > 0) {
        acc[0] = '\0';
    }

    log_at(">>", cmd);
    uart_write_bytes(NET4G_UART, cmd, strlen(cmd));
    uart_write_bytes(NET4G_UART, "\r\n", 2);

    const int64_t t0 = now_ms();
    while ((now_ms() - t0) < (int64_t)timeout_ms) {
        char rx[256];
        int n = uart_read_bytes(NET4G_UART, rx, sizeof(rx), pdMS_TO_TICKS(50));

        if (n > 0) {
            if (used + (size_t)n + 1 < acc_cap) {
                memcpy(acc + used, rx, (size_t)n);
                used += (size_t)n;
                acc[used] = '\0';
            } else if (used + 1 < acc_cap) {
                /* 缓冲满：保留尾部，避免把 "OK" 截掉后永远等不到 */
                memmove(acc, acc + used / 2, used - used / 2);
                used -= used / 2;
                size_t room = acc_cap - used - 1;
                size_t take = ((size_t)n < room) ? (size_t)n : room;
                memcpy(acc + used, rx + ((size_t)n - take), take);
                used += take;
                acc[used] = '\0';
            }

            if (strstr(acc, "\r\nOK") != NULL || strcmp(acc, "OK\r\n") == 0 ||
                strstr(acc, "\nOK") != NULL) {
                log_at("<<", acc);
                return 0;
            }
            if (want_connect && strstr(acc, "CONNECT") != NULL) {
                log_at("<<", acc);
                return 0;
            }
            if (strstr(acc, "ERROR") != NULL) {
                log_at("<<", acc);
                return -1;
            }
        }
    }

    log_at("<<(超时)", acc);
    return -2;
}

int net_4g_at(const char *cmd, char *out, size_t cap, uint32_t timeout_ms)
{
    if (s_in_data) {
        ESP_LOGE(TAG, "[at] 拒绝在数据态发 AT（'%s'）⇒ 必须走 net_4g_at_window()", cmd);
        return -3;
    }
    return at_xfer(cmd, out, cap, timeout_ms, false);
}

int net_4g_wait_token(const char *token, char *out, size_t cap, uint32_t timeout_ms)
{
    char sink[256];
    char *acc = (out != NULL && cap > 0) ? out : sink;
    const size_t acc_cap = (out != NULL && cap > 0) ? cap : sizeof(sink);
    size_t used = 0;

    if (token == NULL || token[0] == '\0') {
        return -1;
    }
    if (s_in_data) {
        return -3;
    }

    acc[0] = '\0';
    const int64_t t0 = now_ms();
    while ((now_ms() - t0) < (int64_t)timeout_ms) {
        char rx[128];
        int n = uart_read_bytes(NET4G_UART, rx, sizeof(rx), pdMS_TO_TICKS(50));
        if (n <= 0) {
            continue;
        }
        if (used + (size_t)n + 1 < acc_cap) {
            memcpy(acc + used, rx, (size_t)n);
            used += (size_t)n;
            acc[used] = '\0';
        } else {
            /* 缓冲满：保留尾部，保证 token 不会被截断 */
            const size_t keep = acc_cap / 2;
            memmove(acc, acc + (used - keep), keep);
            used = keep;
            size_t room = acc_cap - used - 1;
            size_t take = ((size_t)n < room) ? (size_t)n : room;
            memcpy(acc + used, rx + ((size_t)n - take), take);
            used += take;
            acc[used] = '\0';
        }
        if (strstr(acc, token) != NULL) {
            log_at("<<(urc)", acc);
            return 0;
        }
    }
    log_at("<<(urc 超时)", acc);
    return -1;
}

/* 从响应里取第一处引号内的字符串（AT+COPS? → "CHINA MOBILE"） */
static bool pick_quoted(const char *s, char *out, size_t cap)
{
    const char *a = strchr(s, '"');
    if (a == NULL) {
        return false;
    }
    const char *b = strchr(a + 1, '"');
    if (b == NULL || b == a + 1) {
        return false;
    }
    size_t n = (size_t)(b - a - 1);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, a + 1, n);
    out[n] = '\0';
    return true;
}

/* AT+CSQ → +CSQ: <rssi>,<ber> */
static int pick_csq(const char *s)
{
    const char *p = strstr(s, "+CSQ:");
    if (p == NULL) {
        return -1;
    }
    int rssi = -1;
    if (sscanf(p + 5, " %d", &rssi) != 1) {
        return -1;
    }
    return (rssi >= 0 && rssi <= 31) ? rssi : -1;
}

/* AT+CEREG?/CREG? → ...,<stat>；1 = 本地注册，5 = 漫游 */
static int pick_reg_stat(const char *s)
{
    const char *p = strstr(s, "REG:");
    if (p == NULL) {
        return -1;
    }
    int n = -1, stat = -1;
    if (sscanf(p, "REG: %d,%d", &n, &stat) != 2) {
        /* 部分固件回 "+CEREG: 0"（只带 stat） */
        if (sscanf(p, "REG: %d", &stat) != 1) {
            return -1;
        }
    }
    return stat;
}

/* IMSI → 国内三大运营商默认 APN（Kconfig 显式给了 APN 时不用这个） */
static const char *apn_from_imsi(const char *imsi)
{
    if (imsi == NULL || strlen(imsi) < 5) {
        return NULL;
    }
    if (strncmp(imsi, "46000", 5) == 0 || strncmp(imsi, "46002", 5) == 0 ||
        strncmp(imsi, "46004", 5) == 0 || strncmp(imsi, "46007", 5) == 0 ||
        strncmp(imsi, "46008", 5) == 0) {
        return "cmnet";     /* 中国移动 */
    }
    if (strncmp(imsi, "46001", 5) == 0 || strncmp(imsi, "46006", 5) == 0 ||
        strncmp(imsi, "46009", 5) == 0) {
        return "3gnet";     /* 中国联通 */
    }
    if (strncmp(imsi, "46003", 5) == 0 || strncmp(imsi, "46005", 5) == 0 ||
        strncmp(imsi, "46011", 5) == 0 || strncmp(imsi, "46012", 5) == 0) {
        return "ctnet";     /* 中国电信 */
    }
    return NULL;
}

/* 命令态下把排队的窗口请求跑掉（非阻塞；没有就立刻返回） */
static void service_windows_cmd_mode(void)
{
    at_win_req_t *req = NULL;
    while (xQueueReceive(s_win_q, &req, 0) == pdTRUE) {
        if (req != NULL) {
            ESP_LOGI(TAG, "[at] 执行 AT 窗口（命令态直通）");
            req->rc = (req->fn != NULL) ? req->fn(req->arg) : -1;
            xSemaphoreGive(req->done);
        }
    }
}

/* 命令态下的"可被打断"等待：分片睡 + 每片服务一次窗口。
 * 🔴 为什么必须有它（2026-12-03 真机实测）：没插 SIM 时模组任务在退避里一睡 20 s，
 *    而喇叭自检/播报的窗口请求**只能被这个任务消费** ⇒ 请求活活等到 40 s 超时。
 *    凡是"命令态 + 要等一段时间"的地方都要走这里。 */
static void delay_service_ms(uint32_t ms)
{
    while (ms > 0u) {
        const uint32_t slice = (ms > 500u) ? 500u : ms;
        vTaskDelay(pdMS_TO_TICKS(slice));
        ms -= slice;
        service_windows_cmd_mode();
    }
}

/* 等注册（本地登记 = 1 / 漫游 = 5）；期间服务 AT 窗口 */
static esp_err_t wait_registration(void)
{
    const int64_t t0 = now_ms();
    const int64_t limit = (int64_t)CONFIG_ONEYE_GAW02_4G_REG_TIMEOUT_S * 1000;
    int log_div = 0;

    for (;;) {
        service_windows_cmd_mode();

        char r[192];
        int rc = at_xfer("AT+CEREG?", r, sizeof(r), 3000, false);
        int stat = (rc == 0) ? pick_reg_stat(r) : -1;

        if (stat != 1 && stat != 5) {
            rc = at_xfer("AT+CREG?", r, sizeof(r), 3000, false);
            stat = (rc == 0) ? pick_reg_stat(r) : -1;
        }
        if (stat == 1 || stat == 5) {
            ESP_LOGI(TAG, "[4g] 网络已注册（stat=%d%s）", stat, stat == 5 ? "，漫游" : "");
            return ESP_OK;
        }

        if ((now_ms() - t0) > limit) {
            ESP_LOGE(TAG, "[4g] %d s 内未注册（最后 stat=%d）⇒ 检查天线 / SIM / 该位置信号",
                     CONFIG_ONEYE_GAW02_4G_REG_TIMEOUT_S, stat);
            return ESP_ERR_TIMEOUT;
        }
        if (++log_div % 4 == 0) {
            char c[96];
            if (at_xfer("AT+CSQ", c, sizeof(c), 2000, false) == 0) {
                int csq = pick_csq(c);
                if (csq >= 0) {
                    status_lock();
                    s_st.csq = csq;
                    status_unlock();
                }
                ESP_LOGI(TAG, "[4g] 等待注册中…（已 %lld s，CSQ=%d）",
                         (long long)((now_ms() - t0) / 1000), csq);
            }
        }
        delay_service_ms(3000);
    }
}

/* 把 PPP 停掉并退回 AT 命令态（`+++` + 保护时间） */
static void ppp_teardown_and_escape(void)
{
    const bool was_up = s_ppp_up;

    /* 🔴 2026-12-07〔播报抢链路批〕：**断链前先把待发的子设备遥测推出去**。
     * A7670E 在 PPP 数据态下不能收 AT ⇒ 每次 TTS 播报都必须 `+++` 退命令态，
     * 数据面要断 ~15~20 s 再重拨。若正好有一帧"霍尔=0"还没出口，它就会被压在这个
     * 断链窗口里 ⇒ 用户看到"喇叭响了、云端状态十几秒后才变"。
     * 这里先 flush（未发送的设备会被出口发掉，见 gw_adv_flush_now），再断链。 */
    gw_adv_flush_now();

    s_in_data = false;          /* 先断输出，避免 lwIP 的收尾帧又被写进 UART */
    s_ppp_up = false;
    (void)esp_netif_action_disconnected(s_ppp, NULL, 0, NULL);

    vTaskDelay(pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(NET4G_ESC_GUARD_MS));   /* 保护时间：前后各 1 s */
    ESP_LOGW(TAG, "[4g] 下发 `+++` 退回 AT 命令态（数据面中断，稍后重拨）");
    uart_write_bytes(NET4G_UART, "+++", 3);
    vTaskDelay(pdMS_TO_TICKS(NET4G_ESC_GUARD_MS));

    /* 读掉 "OK" / "NO CARRIER"，确认真的回到命令态 */
    char r[128];
    size_t used = 0;
    const int64_t t0 = now_ms();
    r[0] = '\0';
    while ((now_ms() - t0) < 1500) {
        char rx[64];
        int n = uart_read_bytes(NET4G_UART, rx, sizeof(rx), pdMS_TO_TICKS(50));
        if (n > 0) {
            if (used + (size_t)n + 1 < sizeof(r)) {
                memcpy(r + used, rx, (size_t)n);
                used += (size_t)n;
                r[used] = '\0';
            }
        }
    }
    log_at("<<(esc)", r);

    if (was_up) {
        status_lock();
        s_st.ip[0] = '\0';
        s_st.up_since_ms = 0;
        status_unlock();
        if (s_down_cb != NULL) {
            s_down_cb();
        }
    }
}

/* ------------------------------------------------------------------ 拨号 */

static esp_err_t modem_probe(void)
{
    char r[256];
    int rc = -2;

    /* 模组上电到响应 AT 需要 ~1–3 s；冷启动/刚复位时多一点耐心 */
    for (int i = 0; i < 10; i++) {
        rc = at_xfer("AT", r, sizeof(r), 2000, false);
        if (rc == 0) {
            break;
        }
        /* 可能是上一次数据态没退干净：再补一次 `+++` */
        if (i == 3) {
            ESP_LOGW(TAG, "[4g] AT 无响应 ⇒ 补发 `+++` 尝试退出数据态");
            vTaskDelay(pdMS_TO_TICKS(NET4G_ESC_GUARD_MS));
            uart_write_bytes(NET4G_UART, "+++", 3);
            vTaskDelay(pdMS_TO_TICKS(NET4G_ESC_GUARD_MS));
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "[4g] 模组无 AT 响应（UART1 TX=%d RX=%d %d bps）⇒ 检查 SW2 第 4 位（4G 供电）"
                     " 与模组是否已上电",
                 CONFIG_ONEYE_GAW02_4G_UART_TX_GPIO, CONFIG_ONEYE_GAW02_4G_UART_RX_GPIO,
                 CONFIG_ONEYE_GAW02_4G_UART_BAUD);
        return ESP_ERR_NOT_FOUND;
    }

    (void)at_xfer("ATE0", NULL, 0, 1000, false);       /* 关回显，后面好解析 */
    (void)at_xfer("AT+CMEE=1", NULL, 0, 1000, false);  /* 错误码用 +CME ERROR */
    /* 字符集强制回 IRA：喇叭播报会把模组切到 UCS2（TTS 要求），
     * 若不复位，后面的 COPS/CPIN 文本会以 UCS2 十六进制回显，日志难读。 */
    (void)at_xfer("AT+CSCS=\"IRA\"", NULL, 0, 1000, false);

    /* 模组型号/固件（只读诊断） */
    char ver[192];
    if (at_xfer("AT+CGMM", ver, sizeof(ver), 2000, false) == 0) {
        char one[64] = { 0 };
        for (size_t i = 0, o = 0; ver[i] != '\0' && o + 1 < sizeof(one); i++) {
            if (ver[i] != '\r' && ver[i] != '\n') {
                one[o++] = ver[i];
            }
        }
        ESP_LOGI(TAG, "[4g] 模组型号：%s", one);
    }
    if (at_xfer("AT+CGMR", ver, sizeof(ver), 2000, false) == 0) {
        /* 只取 "+CGMR:" 后面那一段，压成单行（原始响应里带 CR/LF，多行日志不好读） */
        const char *p = strstr(ver, "+CGMR:");
        const char *q = (p != NULL) ? p + 6 : ver;
        char one[64] = { 0 };
        size_t o = 0;
        for (size_t i = 0; q[i] != '\0' && o + 1 < sizeof(one); i++) {
            if (q[i] == '\r' || q[i] == '\n') {
                if (q[i] == '\n') {
                    break;          /* 版本号在第一行，后面的 OK 不要 */
                }
                continue;
            }
            one[o++] = q[i];
        }
        while (o > 0 && one[o - 1] == ' ') {
            one[--o] = '\0';
        }
        ESP_LOGI(TAG, "[4g] 固件版本：%s", one);
    }

    /* SIM */
    rc = at_xfer("AT+CPIN?", r, sizeof(r), 3000, false);
    if (rc != 0 || strstr(r, "READY") == NULL) {
        /* 换卡/热插后模块常常仍按"无卡"缓存（实测：插入手机 SIM 后 CPIN? 回 CME ERROR 10）。
         * 模块不支持热插拔 ⇒ 这里软复位一次模块（AT+CFUN=1,1），等它重新识别 SIM 再判。 */
        ESP_LOGW(TAG, "[4g] SIM 首读不可用（%s）⇒ 软复位模块 AT+CFUN=1,1 后重读",
                 (r[0] != '\0') ? r : "(无响应)");
        (void)at_xfer("AT+CFUN=1,1", NULL, 0, 2000, false);
        for (int i = 0; i < 12; i++) {          /* 最多等 12 s 模块重启完 */
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (at_xfer("AT", r, sizeof(r), 1000, false) == 0) {
                break;
            }
        }
        (void)at_xfer("ATE0", NULL, 0, 1000, false);
        (void)at_xfer("AT+CMEE=1", NULL, 0, 1000, false);
        (void)at_xfer("AT+CSCS=\"IRA\"", NULL, 0, 1000, false);
        rc = at_xfer("AT+CPIN?", r, sizeof(r), 5000, false);
        if (rc != 0 || strstr(r, "READY") == NULL) {
            ESP_LOGE(TAG, "[4g] SIM 仍不可用：%s ⇒ 插入有效数据 SIM（eSIM/贴片卡同样要激活）",
                     (r[0] != '\0') ? r : "(无响应)");
            return ESP_ERR_INVALID_STATE;
        }
        ESP_LOGI(TAG, "[4g] 软复位后 SIM 就绪");
    }

    /* 信号 */
    if (at_xfer("AT+CSQ", r, sizeof(r), 2000, false) == 0) {
        int csq = pick_csq(r);
        status_lock();
        s_st.csq = csq;
        status_unlock();
        ESP_LOGI(TAG, "[4g] 信号 CSQ=%d（0–31，越大越好；99=未知）", csq);
    }

    /* IMSI（选 APN 用） */
    if (at_xfer("AT+CIMI", r, sizeof(r), 3000, false) == 0) {
        char imsi[20] = { 0 };
        for (size_t i = 0, o = 0; r[i] != '\0' && o + 1 < sizeof(imsi); i++) {
            if (r[i] >= '0' && r[i] <= '9') {
                imsi[o++] = r[i];
            }
        }
        status_lock();
        (void)snprintf(s_st.imsi, sizeof(s_st.imsi), "%s", imsi);
        status_unlock();
        ESP_LOGI(TAG, "[4g] IMSI=%s", imsi);
    }

    /* 运营商名 */
    if (at_xfer("AT+COPS?", r, sizeof(r), 3000, false) == 0) {
        char op[24] = { 0 };
        if (pick_quoted(r, op, sizeof(op))) {
            status_lock();
            (void)snprintf(s_st.op, sizeof(s_st.op), "%s", op);
            status_unlock();
            ESP_LOGI(TAG, "[4g] 运营商：%s", op);
        }
    }
    return ESP_OK;
}

static esp_err_t modem_setup_pdp(void)
{
    char r[192];
    char apn[32] = { 0 };

    if (strlen(CONFIG_ONEYE_GAW02_4G_APN) > 0) {
        (void)snprintf(apn, sizeof(apn), "%s", CONFIG_ONEYE_GAW02_4G_APN);
        ESP_LOGI(TAG, "[4g] APN 取自 Kconfig：%s", apn);
    } else {
        status_lock();
        const char *auto_apn = apn_from_imsi(s_st.imsi);
        status_unlock();
        if (auto_apn != NULL) {
            (void)snprintf(apn, sizeof(apn), "%s", auto_apn);
            ESP_LOGI(TAG, "[4g] APN 按 IMSI 前缀自动选择：%s", apn);
        } else {
            (void)snprintf(apn, sizeof(apn), "cmnet");
            ESP_LOGW(TAG, "[4g] 无法从 IMSI 判定运营商 ⇒ 先试通用 APN=%s", apn);
        }
    }

    status_lock();
    (void)snprintf(s_st.apn, sizeof(s_st.apn), "%s", apn);
    status_unlock();

    char cmd[96];
    (void)snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    if (at_xfer(cmd, r, sizeof(r), 4000, false) != 0) {
        ESP_LOGE(TAG, "[4g] 设置 APN 失败：%s", r);
        return ESP_FAIL;
    }

    /* 部分固件要显式激活 PDP；失败只告警（ATD 通常自己会激活）。
     * 🔴 2026-12-03 实测（A7670E + 联通 46001）：模块**跨复位保留了上一次的 PDP 激活**
     * ⇒ `AT+CGACT=1,1` 直接回 `+CME ERROR: 3`（"operation not allowed"），而 `AT+CGACT?`
     * 仍显示 `1,1` 已激活、`AT+CGPADDR=1` 已有 IP；此时 `ATD*99***1#` 也回 CME 3
     * （对已激活的上下文拒绝再拨）。修法：先 `AT+CGACT=0,1` 去激活，再重新激活/拨号。 */
    if (at_xfer("AT+CGACT?", r, sizeof(r), 2000, false) == 0 && strstr(r, "1,1") != NULL) {
        ESP_LOGW(TAG, "[4g] PDP 上下文 1 已是激活态（%s）⇒ 先 AT+CGACT=0,1 去激活再拨", r);
        if (at_xfer("AT+CGACT=0,1", r, sizeof(r), 8000, false) != 0) {
            ESP_LOGW(TAG, "[4g] AT+CGACT=0,1 失败（继续尝试激活）：%s", r);
        }
    }
    if (at_xfer("AT+CGACT=1,1", r, sizeof(r), 10000, false) != 0) {
        ESP_LOGW(TAG, "[4g] AT+CGACT=1,1 未成功（继续拨号，ATD 常会自行激活）：%s", r);
    }
    return ESP_OK;
}

/* 拨号失败时的取证：把模块自己认定的失败原因问出来（CME ERROR: 3 只是一个笼统码，
 * 真正的原因在 CEER / CGACT / CGATT / CGPADDR 里）。2026-12-03 实测：SIM 已 READY、
 * 已注册（CEREG stat=1）、APN=3gnet、CGDCONT/CGACT 都 OK，但 ATD 仍回 CME ERROR 3 ——
 * 没有这几行就只能瞎猜"APN 错了"还是"PDP 没激活"。 */
static void log_dial_diag(void)
{
    char r[192];
    if (at_xfer("AT+CEER", r, sizeof(r), 2000, false) == 0) {
        ESP_LOGW(TAG, "[4g] CEER：%s", r);
    }
    if (at_xfer("AT+CGATT?", r, sizeof(r), 2000, false) == 0) {
        ESP_LOGW(TAG, "[4g] CGATT：%s", r);
    }
    if (at_xfer("AT+CGACT?", r, sizeof(r), 2000, false) == 0) {
        ESP_LOGW(TAG, "[4g] CGACT：%s", r);
    }
    if (at_xfer("AT+CGPADDR=1", r, sizeof(r), 2000, false) == 0) {
        ESP_LOGW(TAG, "[4g] CGPADDR：%s", r);
    }
}

/* 一次拨号尝试（成功 = 模块已进数据态并回 CONNECT） */
static int dial_cmd(const char *cmd, char *r, size_t n)
{
    int rc = at_xfer(cmd, r, n, 60000, true);
    if (rc != 0) {
        ESP_LOGW(TAG, "[4g] %s 失败：%s", cmd, (r[0] != '\0') ? r : "无响应");
    }
    return rc;
}

/* 拨号 → CONNECT → 起 PPP；成功返回时数据面已交给 lwIP */
static esp_err_t modem_dial(void)
{
    char cmd[64];
    char r[256];

    (void)snprintf(cmd, sizeof(cmd), "ATD%s", CONFIG_ONEYE_GAW02_4G_DIAL_NUM);
    int rc = dial_cmd(cmd, r, sizeof(r));
    int step = 1;
    if (rc != 0) {
        log_dial_diag();
    }
    /* 阶梯式排障：每步只改一个变量。手机 SIM 实测「网络/模块会自己把 PDN 激活」
     * （`+CGEV: ME PDN ACT` / `EPS PDN ACT`），而有活动 PDN 时 A7670E 拒绝 ATD（CME 3）。
     * 日志里的 `阶梯 N` 就是哪一步成立 —— 成立后 PPP 也一起走通，量产只留那一步。 */
    if (rc != 0) {
        char d[128];
        step = 2;
        /* 阶梯 ②：关自动 PDP（A76xx 的 CGAUTO=0；不支持就回 ERROR，忽略）→ 去激活 → 重拨。
         * 这是"网络自己建 PDN"的直接对策。 */
        (void)at_xfer("AT+CGAUTO=0", d, sizeof(d), 3000, false);
        if (at_xfer("AT+CGACT=0,1", d, sizeof(d), 8000, false) == 0) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            ESP_LOGW(TAG, "[4g] 阶梯 ②：CGAUTO=0 + 去激活 + 等 1.5 s 后重拨");
            rc = dial_cmd(cmd, r, sizeof(r));
        } else {
            ESP_LOGW(TAG, "[4g] 阶梯 ② 跳过（去激活失败）：%s", d);
        }
    }
    if (rc != 0) {
        char d[128];
        step = 3;
        /* 阶梯 ③：先 detach 再**直接**拨号（不先 attach）——让附着与拨号同一时刻发生，
         * 网络来不及在拨号前自己建 PDN。 */
        ESP_LOGW(TAG, "[4g] 阶梯 ③：CGATT=0 → 直接拨号（不预 attach）");
        (void)at_xfer("AT+CGATT=0", d, sizeof(d), 8000, false);
        vTaskDelay(pdMS_TO_TICKS(1000));
        rc = dial_cmd(cmd, r, sizeof(r));
        if (rc != 0) {
            (void)at_xfer("AT+CGATT=1", d, sizeof(d), 20000, false);   /* 复原，别把模块留在脱网态 */
        }
    }
    if (rc != 0) {
        char d[128];
        char c2[96];
        step = 4;
        status_lock();
        (void)snprintf(c2, sizeof(c2), "AT+CGDCONT=1,\"IPV4V6\",\"%s\"", s_st.apn);
        status_unlock();
        ESP_LOGW(TAG, "[4g] 阶梯 ④：%s（手机卡常用 IPV4V6）→ 拨号", c2);
        (void)at_xfer("AT+CGACT=0,1", d, sizeof(d), 8000, false);
        (void)at_xfer(c2, d, sizeof(d), 8000, false);
        rc = dial_cmd(cmd, r, sizeof(r));
    }
    if (rc != 0) {
        step = 5;
        ESP_LOGW(TAG, "[4g] 阶梯 ⑤：ATD*99#（不带 CID）");
        rc = dial_cmd("ATD*99#", r, sizeof(r));
    }
    if (rc != 0) {
        step = 6;
        ESP_LOGW(TAG, "[4g] 阶梯 ⑥：AT+CGDATA=\"PPP\",1");
        rc = dial_cmd("AT+CGDATA=\"PPP\",1", r, sizeof(r));
    }
    if (rc != 0) {
        char d[128];
        step = 7;
        /* 阶梯 ⑦：软复位模块再来一遍。实测**只有刚复位过的模块** ATD 才会回 CONNECT
         * （复位把网络侧"自动建的 PDN"清干净）；代价约 10~15 s，只在前六步都失败时走。 */
        ESP_LOGW(TAG, "[4g] 阶梯 ⑦：软复位模块（AT+CFUN=1,1）后重来");
        (void)at_xfer("AT+CFUN=1,1", NULL, 0, 2000, false);
        /* 等模块真正重启完：只有 `AT` 能通还不够（重启途中也会回 OK），必须等到 CPIN READY。 */
        bool sim_ready = false;
        for (int i = 0; i < 25; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (at_xfer("AT", d, sizeof(d), 1000, false) != 0) {
                continue;
            }
            if (i >= 3 && at_xfer("AT+CPIN?", d, sizeof(d), 2000, false) == 0 && strstr(d, "READY") != NULL) {
                sim_ready = true;
                break;
            }
        }
        (void)at_xfer("ATE0", NULL, 0, 1000, false);
        (void)at_xfer("AT+CMEE=1", NULL, 0, 1000, false);
        (void)at_xfer("AT+CSCS=\"IRA\"", NULL, 0, 1000, false);
        if (sim_ready) {
            char c2[96];
            status_lock();
            (void)snprintf(c2, sizeof(c2), "AT+CGDCONT=1,\"IP\",\"%s\"", s_st.apn);
            status_unlock();
            (void)at_xfer(c2, d, sizeof(d), 8000, false);
            vTaskDelay(pdMS_TO_TICKS(1500));
            rc = dial_cmd(cmd, r, sizeof(r));
        } else {
            ESP_LOGW(TAG, "[4g] 阶梯 ⑦ 跳过（复位后 SIM 未就绪）：%s", d);
        }
    }
    status_lock();
    s_st.redials++;
    status_unlock();
    if (rc != 0) {
        ESP_LOGE(TAG, "[4g] 拨号失败（阶梯 1~6 都试过）⇒ %d s 后重试", CONFIG_ONEYE_GAW02_4G_DIAL_RETRY_S);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "[4g] 拨号成功（阶梯 %d，%s）⇒ 启动 PPPoS", step, cmd);

    /* 从这里开始 UART 归 PPP；先清掉拨号残留，避免把 AT 尾巴当 PPP 帧 */
    uart_flush_input(NET4G_UART);
    s_in_data = true;
    /* 🔴 2026-12-03：只调 `action_connected` 实测 lwIP 一发不发（tx=0）⇒ PPP 根本没 start。
     * 显式先 `esp_netif_action_start()` 再 `action_connected()`（两者都幂等）。 */
    esp_netif_action_start(s_ppp, NULL, 0, NULL);
    esp_netif_action_connected(s_ppp, NULL, 0, NULL);   /* 返回 void（IDF 5.5） */

    /* 等 IP；PPP 自己会重传，给 60 s。
     * 🔴 2026-12-03 实测：**这段等待必须自己把 UART 字节喂给 lwIP** —— 早先这里只是
     *    sleep+看队列，PPP 帧没人读 ⇒ LCP 发不出去、连 `PPP 相位` 一条都不出现、
     *    最后只报"60 s 没拿到 IP"。ppp_pump() 是外层数据面的泵，此刻还没轮到它跑。 */
    const int64_t t0 = now_ms();
    uint8_t pbuf[512];
    uint32_t rx_total = 0;
    int64_t last_rx_log = 0;
    while ((now_ms() - t0) < NET4G_IP_WAIT_MS) {
        if (s_ppp_up) {
            return ESP_OK;
        }
        int rn = uart_read_bytes(NET4G_UART, pbuf, sizeof(pbuf), pdMS_TO_TICKS(20));
        if (rn > 0) {
            rx_total += (uint32_t)rn;
            (void)esp_netif_receive(s_ppp, pbuf, (size_t)rn, NULL);
        }
        if ((now_ms() - last_rx_log) > 3000) {
            last_rx_log = now_ms();
            ESP_LOGW(TAG, "[4g] PPP 观测：rx=%u B / tx=%u B", (unsigned)rx_total,
                     (unsigned)s_ppp_tx_bytes);
        }
        at_win_req_t *req = NULL;
        if (xQueueReceive(s_win_q, &req, 0) == pdTRUE && req != NULL) {
            /* 拨号中来了窗口请求：先把 PPP 停掉再执行，避免半残状态 */
            ppp_teardown_and_escape();
            req->rc = (req->fn != NULL) ? req->fn(req->arg) : -1;
            xSemaphoreGive(req->done);
            return ESP_FAIL;      /* 交给外层重拨 */
        }
    }
    ESP_LOGE(TAG, "[4g] PPP %d s 内未拿到 IP ⇒ 断开重拨", NET4G_IP_WAIT_MS / 1000);
    ppp_teardown_and_escape();
    return ESP_FAIL;
}

/* 一次完整的"从命令态到数据面" */
static esp_err_t modem_bringup_once(void)
{
    char r[256];

    if (modem_probe() != ESP_OK) {
        return ESP_FAIL;
    }
    service_windows_cmd_mode();

    if (at_xfer("AT+CFUN?", r, sizeof(r), 2000, false) == 0) {
        ESP_LOGI(TAG, "[4g] CFUN：%s", r);
    }

    if (modem_setup_pdp() != ESP_OK) {
        return ESP_FAIL;
    }
    if (wait_registration() != ESP_OK) {
        return ESP_FAIL;
    }
    service_windows_cmd_mode();

    /* 注册后刷新一次信号（飞行模式/弱信号修复后读数会变） */
    if (at_xfer("AT+CSQ", r, sizeof(r), 2000, false) == 0) {
        status_lock();
        int csq = pick_csq(r);
        if (csq >= 0) {
            s_st.csq = csq;
        }
        status_unlock();
    }

    return modem_dial();
}

/* 数据面泵：UART → lwIP；同时是 AT 窗口请求的服务点 */
static void ppp_pump(void)
{
    uint8_t buf[512];
    int64_t lost_since_ms = 0;

    for (;;) {
        if (s_reconnect_req) {
            s_reconnect_req = false;
            ESP_LOGW(TAG, "[4g] 执行重拨请求（%s）", s_reconnect_why);
            ppp_teardown_and_escape();
            return;
        }

        int n = uart_read_bytes(NET4G_UART, buf, sizeof(buf), pdMS_TO_TICKS(20));
        if (n > 0 && s_in_data) {
            (void)esp_netif_receive(s_ppp, buf, (size_t)n, NULL);
        }

        at_win_req_t *req = NULL;
        if (xQueueReceive(s_win_q, &req, 0) == pdTRUE && req != NULL) {
            ESP_LOGI(TAG, "[at] 执行 AT 窗口（需挂起 PPP）");
            ppp_teardown_and_escape();
            req->rc = (req->fn != NULL) ? req->fn(req->arg) : -1;
            xSemaphoreGive(req->done);
            return;               /* 外层重拨把数据面拉回来 */
        }

        if (!s_ppp_up) {
            /* IP 丢了（LOST_IP 事件已把它置 false）⇒ 3 s 宽限后交给外层重拨 */
            if (lost_since_ms == 0) {
                lost_since_ms = now_ms();
            } else if ((now_ms() - lost_since_ms) > 3000) {
                ESP_LOGW(TAG, "[4g] 数据面已掉线 ⇒ 重拨");
                ppp_teardown_and_escape();
                return;
            }
        } else {
            lost_since_ms = 0;
        }
    }
}

static void net4g_task(void *arg)
{
    (void)arg;

    uint32_t fails = 0;
    for (;;) {
        esp_err_t err = modem_bringup_once();
        if (err == ESP_OK) {
            fails = 0;
            ppp_pump();
            /* 从 pump 出来一定是要重拨（窗口请求 / 掉线 / 主动重拨） */
            continue;
        }

        fails++;
        /* 失败退避：5 s → 10 s → 20 s 封顶；连续失败只加日志，不重启整机
         * （没插 SIM 时重启只会变成重启循环，现场更难判） */
        uint32_t backoff = 5u * (1u << (fails > 3 ? 3 : (fails - 1)));
        if (backoff > 30u) {
            backoff = 30u;
        }
        ESP_LOGW(TAG, "[4g] 链路未建立（第 %u 次失败）⇒ %u s 后重试", (unsigned)fails,
                 (unsigned)backoff);
        /* 🔴 用可打断等待：退避期间也要能服务 AT 窗口（没 SIM 时喇叭自检就靠这条） */
        delay_service_ms(backoff * 1000u);
    }
}

/* ------------------------------------------------------------------ 对外 API */

esp_err_t net_4g_init(void)
{
    if (s_ppp != NULL) {
        return ESP_OK;
    }

    uart_apply_level();

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init 失败：%s", esp_err_to_name(err));
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "事件循环创建失败：%s", esp_err_to_name(err));
        return err;
    }

    err = ppp_build();
    if (err != ESP_OK) {
        return err;
    }
    ESP_ERROR_CHECK(esp_netif_set_default_netif(s_ppp));

    s_win_q = xQueueCreate(4, sizeof(at_win_req_t *));
    if (s_win_q == NULL) {
        ESP_LOGE(TAG, "AT 窗口队列创建失败");
        return ESP_ERR_NO_MEM;
    }

    memset(&s_st, 0, sizeof(s_st));
    s_st.csq = -1;
    s_st.last_at_rc = -1;
    ESP_LOGI(TAG, "4G 上行已初始化：UART%d TX=%d RX=%d %d bps，PPP netif=%p",
             (int)NET4G_UART, CONFIG_ONEYE_GAW02_4G_UART_TX_GPIO,
             CONFIG_ONEYE_GAW02_4G_UART_RX_GPIO, CONFIG_ONEYE_GAW02_4G_UART_BAUD,
             (void *)s_ppp);
    return ESP_OK;
}

esp_err_t net_4g_start(void)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    if (xTaskCreate(net4g_task, "net4g", NET4G_TASK_STACK, NULL, NET4G_TASK_PRIO, &s_task) != pdPASS) {
        s_task = NULL;
        ESP_LOGE(TAG, "模组任务创建失败（内存不足）⇒ 本机无上行");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "模组任务已启动：探测 → 注册 → 拨号 → PPP → 断线重拨");
    return ESP_OK;
}

esp_err_t net_4g_at_window(int (*fn)(void *arg), void *arg, uint32_t timeout_ms)
{
    if (fn == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_win_q == NULL || s_task == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xTaskGetCurrentTaskHandle() == s_task) {
        /* 已经在模组任务里（不应发生）：直接执行，避免自锁 */
        return (fn(arg) == 0) ? ESP_OK : ESP_FAIL;
    }

    at_win_req_t req = {
        .fn = fn,
        .arg = arg,
        .done = xSemaphoreCreateBinary(),
        .rc = -1,
    };
    if (req.done == NULL) {
        return ESP_ERR_NO_MEM;
    }

    at_win_req_t *p = &req;
    if (xQueueSend(s_win_q, &p, pdMS_TO_TICKS(1000)) != pdTRUE) {
        vSemaphoreDelete(req.done);
        return ESP_ERR_TIMEOUT;
    }
    if (xSemaphoreTake(req.done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        vSemaphoreDelete(req.done);
        ESP_LOGE(TAG, "[at] AT 窗口等待超时（%u ms）", (unsigned)timeout_ms);
        return ESP_ERR_TIMEOUT;
    }
    vSemaphoreDelete(req.done);
    return (req.rc == 0) ? ESP_OK : ESP_FAIL;
}
