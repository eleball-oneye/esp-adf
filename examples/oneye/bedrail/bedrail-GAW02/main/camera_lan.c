/*
 * camera_lan.c —— GAW02 板载摄像头（OV5640 / V2 板）局域网取流
 *
 * 组成：
 *   ① SoftAP（默认 SSID=ONEYE-CAM / WPA2 / 192.168.71.1）—— 手机直连设备，不依赖路由器；
 *   ② esp32-camera（工程内组件，来源见 components/esp32-camera/LICENSE）—— V2 引脚；
 *   ③ 独立 httpd（:81）：GET /stream（MJPEG）、GET /snapshot.jpg、GET /api/camera/status、GET /。
 *
 * 与云端的关系：本模块**不**新增 topic / 影子键 / 能力位；4G PPP 仍是默认联网口。
 * 安全边界：AP 密码是构建期缺省值，仅用于本期局域网联调；量产必须改为一机一密（见方案文档 §6）。
 *
 * 真机口径（2026-12-08）：
 *   · 板 = ESP32-S3-A7670E-4G V2.0（2026 年后）+ OV5640；摄像头排线 24pin；CAM 拨码必须 ON；
 *   · V2 引脚 = XCLK 39 / SIOD 15 / SIOC 16 / D7..D0 14,13,12,11,10,9,8,7 / VSYNC 42 / HREF 41 / PCLK 46；
 *   · PSRAM = Octal（sdkconfig.defaults.esp32s3 已开）⇒ 摄像头数据脚避开 33..37。
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_camera.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "img_converters.h"
#include "lwip/ip4_addr.h"

#include "camera_lan.h"

static const char *TAG = "cam_lan";

/* ------------------------------------------------------------------ 板级引脚 */
#if CONFIG_ONEYE_GAW02_CAM_BOARD_V2
#define CAM_PIN_PWDN   -1
#define CAM_PIN_RESET  -1
#define CAM_PIN_XCLK   39
#define CAM_PIN_SIOD   15
#define CAM_PIN_SIOC   16
#define CAM_PIN_D7     14
#define CAM_PIN_D6     13
#define CAM_PIN_D5     12
#define CAM_PIN_D4     11
#define CAM_PIN_D3     10
#define CAM_PIN_D2      9
#define CAM_PIN_D1      8
#define CAM_PIN_D0      7
#define CAM_PIN_VSYNC  42
#define CAM_PIN_HREF   41
#define CAM_PIN_PCLK   46
#else /* V1：OV2640，摄像头脚在 33..37，必须同时把 PSRAM 改成 QSPI */
#define CAM_PIN_PWDN   -1
#define CAM_PIN_RESET  -1
#define CAM_PIN_XCLK   34
#define CAM_PIN_SIOD   15
#define CAM_PIN_SIOC   16
#define CAM_PIN_D7     14
#define CAM_PIN_D6     13
#define CAM_PIN_D5     12
#define CAM_PIN_D4     11
#define CAM_PIN_D3     10
#define CAM_PIN_D2      9
#define CAM_PIN_D1      8
#define CAM_PIN_D0      7
#define CAM_PIN_VSYNC  36
#define CAM_PIN_HREF   35
#define CAM_PIN_PCLK   37
#endif

/* ------------------------------------------------------------------ 可调常量 */
#define CAM_HTTP_PORT        CONFIG_ONEYE_GAW02_CAM_HTTP_PORT
#define CAM_STREAM_BOUNDARY  "oneyeframe"
#define CAM_GRAB_TRIES       1
#define CAM_STREAM_DELAY_MS  30
#define CAM_TASK_STACK       6144

#if defined(CONFIG_ONEYE_GAW02_CAM_FRAMESIZE_VGA)
#define CAM_FRAME_SIZE FRAMESIZE_VGA
#elif defined(CONFIG_ONEYE_GAW02_CAM_FRAMESIZE_QQVGA)
#define CAM_FRAME_SIZE FRAMESIZE_QQVGA
#else
#define CAM_FRAME_SIZE FRAMESIZE_QVGA
#endif

/* ------------------------------------------------------------------ 状态 */
static bool             s_task_started;
static bool             s_ap_ready;
static bool             s_cam_ready;
static bool             s_jpeg;
static volatile bool    s_stop;
static volatile bool    s_client_connected;
static esp_netif_t     *s_ap_netif;
static httpd_handle_t   s_httpd;
static volatile int     s_clients;
static uint32_t         s_frames;
static uint32_t         s_errors;
static char             s_sensor[16] = "UNKNOWN";
static int              s_pid = -1;
static int              s_width;
static int              s_height;

/* 0=QVGA 流畅, 1=VGA 高清；只允许 /stream?profile= 改它。 */
static volatile int     s_profile;
static volatile bool    s_cam_busy;
static portMUX_TYPE     s_cam_lock = portMUX_INITIALIZER_UNLOCKED;
static framesize_t      s_frame_size = CAM_FRAME_SIZE;
static uint8_t          s_xclk_mhz = CONFIG_ONEYE_GAW02_CAM_XCLK_MHZ;
static uint8_t          s_fb_count = 2;

static const char *cam_pid_name(int pid)
{
    switch (pid) {
    case 0x3660: return "OV3660";
    case 0x2640: return "OV2640";
    case 0x5640: return "OV5640";
    case 0x7725: return "OV7725";
    case 0x2145: return "GC2145";
    case 0x232a: return "GC032A";
    case 0x9b:   return "GC0308";
    case 0x1410: return "NT99141";
    case 0x30:   return "BF3005";
    default:     return "UNKNOWN";
    }
}

/* PSRAM-DMA 抓帧后的 cache 可见性兜底（与 korvo2 同口径） */
static void cam_invalidate_psram(const void *addr, size_t len)
{
    if (addr == NULL || len == 0) {
        return;
    }
    const size_t line = 32;
    uintptr_t start = (uintptr_t)addr & ~(uintptr_t)(line - 1);
    size_t head = (uintptr_t)addr - start;
    size_t sync_len = (len + head + line - 1) & ~(size_t)(line - 1);
    esp_cache_msync((void *)start, sync_len,
                    ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
}

/* ------------------------------------------------------------------ SoftAP */
static esp_err_t ap_start(void)
{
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

    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    if (ap == NULL) {
        ESP_LOGE(TAG, "创建 AP netif 失败");
        return ESP_FAIL;
    }
    s_ap_netif = ap;

    /* 固定网段，避免与家里路由器 192.168.4.x 冲突；App 侧按同一地址取流。 */
    (void)esp_netif_dhcps_stop(ap);
    esp_netif_ip_info_t ip = { 0 };
    IP4_ADDR(&ip.ip, 192, 168, 71, 1);
    IP4_ADDR(&ip.gw, 192, 168, 71, 1);
    IP4_ADDR(&ip.netmask, 255, 255, 255, 0);
    err = esp_netif_set_ip_info(ap, &ip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置 AP 静态 IP 失败：%s", esp_err_to_name(err));
        return err;
    }
    (void)esp_netif_dhcps_start(ap);

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&wcfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init 失败：%s", esp_err_to_name(err));
        return err;
    }

    wifi_config_t wc = { 0 };
    snprintf((char *)wc.ap.ssid, sizeof(wc.ap.ssid), "%s", CONFIG_ONEYE_GAW02_CAM_AP_SSID);
    wc.ap.ssid_len = (uint8_t)strlen((char *)wc.ap.ssid);
    snprintf((char *)wc.ap.password, sizeof(wc.ap.password), "%s", CONFIG_ONEYE_GAW02_CAM_AP_PASSWORD);
    wc.ap.channel = (uint8_t)CONFIG_ONEYE_GAW02_CAM_AP_CHANNEL;
    wc.ap.max_connection = 2;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    wc.ap.pmf_cfg.required = false;

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode 失败：%s", esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_set_config(WIFI_IF_AP, &wc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config 失败：%s", esp_err_to_name(err));
        return err;
    }
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start 失败：%s", esp_err_to_name(err));
        return err;
    }
    (void)esp_wifi_set_ps(WIFI_PS_NONE);

    s_ap_ready = true;
    ESP_LOGI(TAG, "★ SoftAP 已启动：SSID=%s 密码=%s IP=192.168.71.1 信道=%d",
             CONFIG_ONEYE_GAW02_CAM_AP_SSID, CONFIG_ONEYE_GAW02_CAM_AP_PASSWORD,
             CONFIG_ONEYE_GAW02_CAM_AP_CHANNEL);
    return ESP_OK;
}

/* ------------------------------------------------------------------ 摄像头 */
static esp_err_t cam_init_once(pixformat_t fmt)
{
    camera_config_t c = { 0 };
    c.pin_pwdn = CAM_PIN_PWDN;
    c.pin_reset = CAM_PIN_RESET;
    c.pin_xclk = CAM_PIN_XCLK;
    c.pin_sccb_sda = CAM_PIN_SIOD;
    c.pin_sccb_scl = CAM_PIN_SIOC;
    c.pin_d7 = CAM_PIN_D7;
    c.pin_d6 = CAM_PIN_D6;
    c.pin_d5 = CAM_PIN_D5;
    c.pin_d4 = CAM_PIN_D4;
    c.pin_d3 = CAM_PIN_D3;
    c.pin_d2 = CAM_PIN_D2;
    c.pin_d1 = CAM_PIN_D1;
    c.pin_d0 = CAM_PIN_D0;
    c.pin_vsync = CAM_PIN_VSYNC;
    c.pin_href = CAM_PIN_HREF;
    c.pin_pclk = CAM_PIN_PCLK;
    c.xclk_freq_hz = s_xclk_mhz * 1000000;
    c.ledc_timer = LEDC_TIMER_0;
    c.ledc_channel = LEDC_CHANNEL_0;
    c.pixel_format = fmt;
    c.frame_size = s_frame_size;
    c.jpeg_quality = CONFIG_ONEYE_GAW02_CAM_JPEG_QUALITY;
    c.fb_count = s_fb_count;
    c.fb_location = CAMERA_FB_IN_PSRAM;
    c.grab_mode = CAMERA_GRAB_LATEST;

    /* 🔴 必须在 esp_camera_init **之前**设置：cam_config 在 init 内读 g_psram_dma_mode 决定
     * 是否额外申请 30 KB 内部 DMA 缓冲。本固件同时跑 4G/BLE/SoftAP，内部最大连续块只有
     * ~3.5 KB（真机 2026-12-08），先 init 再 set 会直接 "DMA buffer 30720 Byte malloc failed"。
     * 放到 init 之后 = 摄像头永远起不来（korvo2 那台内部 RAM 更宽裕，才能成立）。 */
    (void)esp_camera_set_psram_mode(true);

    esp_err_t err = esp_camera_init(&c);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_camera_init(%s) 失败：%s",
                 fmt == PIXFORMAT_JPEG ? "jpeg" : "rgb565", esp_err_to_name(err));
        return err;
    }

    /* PSRAM DMA 模式已在 init 前设置（g_psram_dma_mode）；⛔ 不要在这里再调
     * esp_camera_set_psram_mode()：它会用保存的配置再 reconfigure 一次（deinit+init），
     * 白白多花约 1 s，并可能让 sensor 状态在两次 init 之间抖动。 */

    sensor_t *s = esp_camera_sensor_get();
    s_pid = (s != NULL) ? s->id.PID : -1;
    snprintf(s_sensor, sizeof(s_sensor), "%s", cam_pid_name(s_pid));
    if (s != NULL) {
        (void)s->set_whitebal(s, 1);
        (void)s->set_awb_gain(s, 1);
        (void)s->set_exposure_ctrl(s, 1);
        (void)s->set_gain_ctrl(s, 1);
        (void)s->set_brightness(s, 0);
        (void)s->set_saturation(s, 0);
    }

    s_jpeg = (fmt == PIXFORMAT_JPEG);
    s_width = (s_frame_size == FRAMESIZE_VGA) ? 640 :
              (s_frame_size == FRAMESIZE_QQVGA) ? 160 : 320;
    s_height = (s_frame_size == FRAMESIZE_VGA) ? 480 :
               (s_frame_size == FRAMESIZE_QQVGA) ? 120 : 240;

    /* 暖机 + 验证真能出帧：OV5640 的 JPEG 直出在本板可能不成立（korvo2 有 NO-SOI 前科），
     * 因此这里允许失败后由调用方回退 RGB565。 */
    for (int i = 0; i < 5; i++) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb != NULL) {
            ESP_LOGI(TAG, "摄像头出帧 OK：%s PID=0x%04x %ux%u fmt=%s len=%u",
                     s_sensor, (unsigned)s_pid, (unsigned)fb->width, (unsigned)fb->height,
                     fmt == PIXFORMAT_JPEG ? "jpeg" : "rgb565", (unsigned)fb->len);
            s_width = (int)fb->width;
            s_height = (int)fb->height;
            esp_camera_fb_return(fb);
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    ESP_LOGW(TAG, "摄像头初始化成功但 5 次抓帧均为空（NO-SOI?）⇒ 回退另一种像素格式");
    (void)esp_camera_deinit();
    return ESP_FAIL;
}

static esp_err_t cam_start(void)
{
    /* 🔴 默认先走 RGB565 + 软件 JPEG：OV5640 在本板 JPEG 直出会 NO-EOI（真机 2026-12-08，
     * 且第一次 JPEG 失败后 sensor 可能仍停在 JPEG 输出，切回 RGB565 也不可靠）。
     * 只有 RGB565 起不来才试 JPEG；⛔ 不要反过来（会把启动拖进 5 次取帧超时）。 */
    if (cam_init_once(PIXFORMAT_RGB565) == ESP_OK) {
        s_cam_ready = true;
        return ESP_OK;
    }
    ESP_LOGW(TAG, "RGB565 路径失败 ⇒ 最后尝试 JPEG 直出");
    if (cam_init_once(PIXFORMAT_JPEG) == ESP_OK) {
        s_cam_ready = true;
        return ESP_OK;
    }
    ESP_LOGE(TAG, "摄像头不可用：SCCB 未探测到 sensor 或取帧失败（检查 CAM 拨码/排线/板版本 %s）",
             CONFIG_ONEYE_GAW02_CAM_BOARD_V2 ? "V2" : "V1");
    return ESP_FAIL;
}

/* 抓一帧并就地编码为 JPEG（不落盘）；成功时 *out 由调用方 free。 */
static esp_err_t cam_grab_jpeg(uint8_t **out, size_t *out_len)
{
    if (!s_cam_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    *out = NULL;
    *out_len = 0;

    for (int i = 0; i < CAM_GRAB_TRIES; i++) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb == NULL) {
            s_errors++;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        cam_invalidate_psram(fb->buf, fb->len);

        uint8_t *jpg = NULL;
        size_t len = 0;
        bool ok;
        if (fb->format == PIXFORMAT_JPEG) {
            jpg = (uint8_t *)malloc(fb->len);
            if (jpg != NULL) {
                memcpy(jpg, fb->buf, fb->len);
                len = fb->len;
            }
            ok = (jpg != NULL);
        } else {
            ok = frame2jpg(fb, CONFIG_ONEYE_GAW02_CAM_JPEG_QUALITY, &jpg, &len);
        }
        if (ok && jpg != NULL && len > 0) {
            s_width = (int)fb->width;
            s_height = (int)fb->height;
            esp_camera_fb_return(fb);
            s_frames++;
            *out = jpg;
            *out_len = len;
            return ESP_OK;
        }
        free(jpg);
        s_errors++;
        esp_camera_fb_return(fb);
    }
    return ESP_FAIL;
}

/* ------------------------------------------------------------------ HTTP */
static esp_err_t h_status(httpd_req_t *req)
{
    char body[320];
    int n = snprintf(body, sizeof(body),
                     "{\"ready\":%s,\"ap\":%s,\"ssid\":\"%s\",\"ip\":\"192.168.71.1\","
                     "\"port\":%d,\"sensor\":\"%s\",\"pid\":%d,\"width\":%d,\"height\":%d,"
                     "\"format\":\"%s\",\"frames\":%u,\"errors\":%u,\"clients\":%d}\n",
                     s_cam_ready ? "true" : "false", s_ap_ready ? "true" : "false",
                     CONFIG_ONEYE_GAW02_CAM_AP_SSID, CAM_HTTP_PORT, s_sensor, s_pid,
                     s_width, s_height, s_jpeg ? "jpeg" : "rgb565",
                     (unsigned)s_frames, (unsigned)s_errors, s_clients);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, (size_t)n);
}

static esp_err_t h_snapshot(httpd_req_t *req)
{
    uint8_t *jpg = NULL;
    size_t len = 0;
    if (cam_grab_jpeg(&jpg, &len) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera not ready");
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t rc = httpd_resp_send(req, (const char *)jpg, len);
    free(jpg);
    return rc;
}

static void camera_apply_quality(int p)
{
    portENTER_CRITICAL(&s_cam_lock);
    if (s_cam_busy) {
        portEXIT_CRITICAL(&s_cam_lock);
        return;
    }
    s_cam_busy = true;
    portEXIT_CRITICAL(&s_cam_lock);

    s_profile = p;
    if (p == 1) {
        s_frame_size = FRAMESIZE_VGA;
        s_xclk_mhz = 15;
        s_fb_count = 1;
    } else {
        s_frame_size = FRAMESIZE_QVGA;
        s_xclk_mhz = 20;
        s_fb_count = 2;
    }
    if (s_cam_ready) {
        (void)esp_camera_deinit();
        s_cam_ready = false;
    }
    if (s_client_connected) {
        (void)cam_start();
    }
    portENTER_CRITICAL(&s_cam_lock);
    s_cam_busy = false;
    portEXIT_CRITICAL(&s_cam_lock);
    ESP_LOGW(TAG, "quality switch profile=%d xclk=%u fb=%u", p,
             (unsigned)s_xclk_mhz, (unsigned)s_fb_count);
}

static esp_err_t h_stream(httpd_req_t *req)
{
    char q[32] = { 0 };
    size_t qlen = httpd_req_get_url_query_len(req) + 1u;
    if (qlen > 1u && qlen <= sizeof(q)) {
        (void)httpd_req_get_url_query_str(req, q, qlen);
        int p = (strstr(q, "profile=vga") != NULL) ? 1 : 0;
        if (p != s_profile) {
            camera_apply_quality(p);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }
    if (!s_cam_ready) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera not ready");
    }
    if (s_clients > 0) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "one client only");
    }
    s_clients++;

    esp_err_t rc = httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=" CAM_STREAM_BOUNDARY);
    if (rc == ESP_OK) {
        rc = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    }
    if (rc == ESP_OK) {
        rc = httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    }

    uint32_t sent = 0;
    uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
    while (rc == ESP_OK && !s_stop) {
        uint8_t *jpg = NULL;
        size_t len = 0;
        if (cam_grab_jpeg(&jpg, &len) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char head[128];
        int n = snprintf(head, sizeof(head),
                         "--" CAM_STREAM_BOUNDARY "\r\nContent-Type: image/jpeg\r\n"
                         "Content-Length: %u\r\n\r\n", (unsigned)len);
        rc = httpd_resp_send_chunk(req, head, (size_t)n);
        if (rc == ESP_OK) {
            rc = httpd_resp_send_chunk(req, (const char *)jpg, len);
        }
        if (rc == ESP_OK) {
            rc = httpd_resp_send_chunk(req, "\r\n", 2);
        }
        free(jpg);
        if (rc != ESP_OK) {
            break;
        }
        sent++;
        vTaskDelay(pdMS_TO_TICKS(CAM_STREAM_DELAY_MS));
    }

    s_clients--;
    uint32_t el = (uint32_t)(esp_timer_get_time() / 1000) - t0;
    ESP_LOGI(TAG, "预览流结束：%u 帧 / %u ms（send=%s）", (unsigned)sent, (unsigned)el,
             esp_err_to_name(rc));
    return ESP_OK;
}

static esp_err_t h_root(httpd_req_t *req)
{
    static const char page[] =
        "<!doctype html><html><head><meta charset=utf-8><meta name=viewport "
        "content=\"width=device-width,initial-scale=1\"><title>ONEYE CAM</title></head>"
        "<body style=\"margin:0;background:#000;color:#fff;font-family:sans-serif\">"
        "<div style=\"padding:8px 12px;font-size:14px\">ONEYE 局域网预览</div>"
        "<img src=\"/stream\" style=\"width:100%;display:block\">"
        "</body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = CAM_HTTP_PORT;
    cfg.max_uri_handlers = 6;
    /* 🔴 本固件 4G/PPP/BLE 已占掉部分 lwIP socket；HTTPD 内部还要 3 个，
     * 默认 max_open_sockets=7 会直接 ESP_ERR_INVALID_ARG（真机 2026-12-08）。 */
    cfg.max_open_sockets = 5;
    cfg.stack_size = 4096;          /* 抓帧 + JPEG 编码 + 分块发送（内部 RAM 紧，4096 实测可起） */
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 5;
    cfg.send_wait_timeout = 30;     /* 手机 Wi-Fi 短暂卡顿不要掐断 */
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd 启动失败：%s（端口 %d）", esp_err_to_name(err), CAM_HTTP_PORT);
        s_httpd = NULL;
        return err;
    }

    static const httpd_uri_t u_status = { .uri = "/api/camera/status", .method = HTTP_GET, .handler = h_status };
    static const httpd_uri_t u_snap   = { .uri = "/snapshot.jpg",        .method = HTTP_GET, .handler = h_snapshot };
    static const httpd_uri_t u_stream = { .uri = "/stream",             .method = HTTP_GET, .handler = h_stream };
    static const httpd_uri_t u_root   = { .uri = "/",                   .method = HTTP_GET, .handler = h_root };
    httpd_register_uri_handler(s_httpd, &u_status);
    httpd_register_uri_handler(s_httpd, &u_snap);
    httpd_register_uri_handler(s_httpd, &u_stream);
    httpd_register_uri_handler(s_httpd, &u_root);

    ESP_LOGI(TAG, "httpd 已启动：http://192.168.71.1:%d/ （摄像头就绪后 /stream 可用）", CAM_HTTP_PORT);
    return ESP_OK;
}

/* ------------------------------------------------------------------ 任务 */
/* 只停摄像头/httpd，AP 保留：手机断开时把大块内部 RAM 还给云/BLE，下一次连上再起。 */
static void camera_stop(void)
{
    s_stop = true;
    if (s_httpd != NULL) {
        ESP_LOGI(TAG, "手机断开：停止 httpd");
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    if (s_cam_ready) {
        (void)esp_camera_deinit();
        s_cam_ready = false;
    }
    s_stop = false;
}

static void camera_start(void)
{
    if (s_cam_ready) {
        return;
    }
    esp_err_t err = cam_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "按需启动摄像头失败：%s", esp_err_to_name(err));
        return;
    }
    if (s_httpd == NULL) {
        (void)http_start();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base != WIFI_EVENT) {
        return;
    }
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        s_client_connected = true;
        ESP_LOGI(TAG, "★ 手机连上 SoftAP ⇒ 按需启动摄像头 + httpd");
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        s_client_connected = false;
        ESP_LOGI(TAG, "手机断开 SoftAP ⇒ 停止摄像头 + httpd（AP 保留）");
    }
}

/* AP 常开（占内存小），摄像头只在有客户端时启动：BLE/云初始化时不会和摄像头抢 RAM。 */
static void camera_ctl_task(void *arg)
{
    (void)arg;
    for (;;) {
        /* 事件可能在 handler 注册前就发生（PC/手机自动重连）⇒ 每 500 ms 直接查一次
         * AP 站点表，不能只依赖 WIFI_EVENT_AP_STACONNECTED。 */
        wifi_sta_list_t sta;
        if (esp_wifi_ap_get_sta_list(&sta) == ESP_OK) {
            s_client_connected = (sta.num > 0);
        }
        /* ⛔ 55 s 前不起摄像头：BLE central + cloud-start 还在初始化，此时起相机会把
         * 内部 RAM 抢光（真机 2026-12-08 已验证）。55 s 后 cloud 已 UP，再按需起。 */
        if (s_client_connected && !s_cam_ready && s_ap_ready && !s_cam_busy) {
            camera_start();
        } else if (!s_client_connected && s_cam_ready) {
            camera_stop();
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static void camera_lan_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(CONFIG_ONEYE_GAW02_CAM_START_DELAY_MS));

    ESP_LOGI(TAG, "启动局域网预览面（板版本=%s）", CONFIG_ONEYE_GAW02_CAM_BOARD_V2 ? "V2" : "V1");
    esp_err_t err = ap_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AP 启动失败：%s", esp_err_to_name(err));
    }
    if (s_ap_ready) {
        (void)esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                 &wifi_event_handler, NULL, NULL);
        if (xTaskCreate(camera_ctl_task, "cam_ctl", 4096, NULL, 4, NULL) != pdPASS) {
            ESP_LOGE(TAG, "camera_ctl 任务创建失败");
        }
    }
    vTaskDelete(NULL);
}

esp_err_t camera_lan_start(void)
{
    if (!CONFIG_ONEYE_GAW02_CAM_ENABLE) {
        return ESP_OK;
    }
    if (s_task_started) {
        return ESP_OK;
    }
    s_task_started = true;
    if (xTaskCreate(camera_lan_task, "cam_lan", CAM_TASK_STACK, NULL, 4, NULL) != pdPASS) {
        s_task_started = false;
        ESP_LOGE(TAG, "cam_lan 任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool camera_lan_ready(void)
{
    return s_ap_ready && s_cam_ready && s_httpd != NULL;
}
