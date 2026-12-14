/*
 * gw_announce.c —— 霍尔 1→0 边沿 → 喇叭播报"围栏被解锁"（GAW02 新增）
 * =============================================================================
 * 一、为什么播报必须走模组
 *   微雪 ESP32-S3-A7670E-4G 的喇叭（REC_SPK_P/N）与咪头（MIC_P/N）**直接接在 A7670E
 *   的模拟音频脚**上；ESP32-S3 侧没有 I2S/DAC/功放通路，模组的 PCM 脚在原理图上悬空。
 *   ⇒ "让喇叭说话"的唯一办法是让**模组自己播**（AT 命令）。
 *   ⇒ 而模组的数据面（PPPoS）会独占 UART，所以播报要借 `net_4g_at_window()`
 *     把数据面挂起几秒（见 net_4g.c 的 AT 仲裁）。**代价如实写在这里**：
 *      播报期间 4G 数据面中断 ≈4–8 s，云链路（TLS/MQTT）会断开并由 SDK 自动重连；
 *      一次开门播一次，且去抖窗内不重复 ⇒ 对业务可接受。
 *
 * 二、命令选择（**已按真机实测收敛，⛔ 不要再凭猜测改**）
 *   2026-12-03 COM11 实测（模组 A7670E-FASE / 固件 A011B05A7670M7_F）：
 *     AT+CSCS?                            → +CSCS: "IRA"
 *     AT+CTTS=1,"hello"                   → ERROR       ← IRA 字符集下 TTS 直接拒
 *     AT+CSCS="UCS2"                      → OK
 *     AT+CTTS=1,"00680065006C006C006F"    → +CTTS: OK   ← **UCS2 + 十六进制才说话**
 *     AT+CAUDPLAY=? / AT+CPCMREG=?        → ERROR       ← 该固件没有这两条
 *     AT+CREC=?                           → OK（录音）
 *     AT+FSMEM                            → C:(4194304,925696)
 *   ⇒ **本机型的播报方式 = UCS2 编码的 AT+CTTS**；`AT+CAUDPLAY` 只保留给换固件的机型，
 *     在本固件上必然 ERROR（日志里会明说，⛔ 不当成"神秘失败"）。
 *     开机自检（含 BENCH_TEST）会把上面每一条的**原始响应**打进串口，换固件后可复核。
 *
 * 三、判据（与 oneye_link_adv_v5.h 的 TLV 定义逐字对齐）
 *    · `mask & ONEYE_LINK_ADV_V5_HAS_HALL` 才采信；帧里没带 0x57 ⇒ ⛔ 不改变已知状态。
 *    · `hall==1` 记住；下一次 `hall==0` 且**已知上一次是 1** ⇒ 触发。
 *    · 首帧/重启后第一次看到 hall==0 ⇒ **不播**（没有"从有磁变无磁"这个事实）。
 * =============================================================================
 */
#include "gw_announce.h"

#include <stdio.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include "net_4g.h"
#include "gw_announce_local.h"   /* 本地 I2S 播报（模式 4；⛔ 不占 AT） */

#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE
#define CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE 1
#endif

/* Kconfig 的 choice 产出的是互斥布尔，这里折成整数，便于 #if 判读：
 *   0 = OFF / 1 = 只 TTS / 2 = 只文件 / 3 = 先 TTS 后文件 / 4 = 本地 I2S */
#if defined(CONFIG_ONEYE_GAW02_ANNOUNCE_MODE_LOCAL)
#define GW_ANN_MODE 4
#elif defined(CONFIG_ONEYE_GAW02_ANNOUNCE_MODE_OFF)
#define GW_ANN_MODE 0
#elif defined(CONFIG_ONEYE_GAW02_ANNOUNCE_MODE_TTS)
#define GW_ANN_MODE 1
#elif defined(CONFIG_ONEYE_GAW02_ANNOUNCE_MODE_FILE)
#define GW_ANN_MODE 2
#elif defined(CONFIG_ONEYE_GAW02_ANNOUNCE_MODE_BOTH)
#define GW_ANN_MODE 3
#else
#define GW_ANN_MODE 3
#endif
#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT
#define CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT "围栏被解锁"
#endif
#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_FILE
#define CONFIG_ONEYE_GAW02_ANNOUNCE_FILE "/unlock.mp3"
#endif
#ifndef CONFIG_ONEYE_GAW02_ANNOUNCE_DEBOUNCE_MS
#define CONFIG_ONEYE_GAW02_ANNOUNCE_DEBOUNCE_MS 3000
#endif

#define ANNOUNCE_NODES      8      /* 与 gw_adv 的 TELE_MAX_DEV 同量级 */
#define ANNOUNCE_Q_DEPTH    4
#define ANNOUNCE_TASK_STACK 6144   /* TTS 的 UCS2 十六进制串缓冲变大（云端文本最多 768 B） */
#define ANNOUNCE_TASK_PRIO  4
#define ANNOUNCE_WIN_MS     40000  /* 一次 AT 窗口的等待上限（含挂起 PPP + 重拨） */

/**
 * 播报文本上限（UTF-8 字节）。
 *
 * <p>与 App 侧的文案限制对齐：`播报内容（≤64 字）` ⇒ 最多 64 个汉字 = 192 B。
 * TTS 的 UCS2 十六进制串是它的 4 倍（每个 UTF-16 码元 4 个 hex 字符），
 * 所以 `utf8_to_ucs2_hex` 的缓冲也按 `ANNOUNCE_TEXT_MAX * 4 + 1` 给。
 */
#define ANNOUNCE_TEXT_MAX   192

static const char *TAG = "announce";

typedef struct {
    char     node[18];
    int8_t   last_hall;      /* -1 = 还没见过（首帧不播） */
    bool     used;
    int64_t  last_fire_ms;
} hall_slot_t;

typedef struct {
    char    node[18];
    int     hall;            /* 触发时的目标值（固定 0） */
    int64_t ms;
    /**
     * 🔴 2026-12-14〔TTS 自定义文本批〕：**云端命令带来的文本**（UTF-8，空 = 用编译期默认）。
     *
     * 上限按 App 文案（≤64 字）取 192 B：64 个汉字 = 192 B，正好放下；
     * ⛔ 不放堆、⛔ 不放指针 —— 队列项被复制进队列，指针会指向已回收的 MQTT 载荷。
     */
    char    text[ANNOUNCE_TEXT_MAX];
} fire_ev_t;

static hall_slot_t s_slots[ANNOUNCE_NODES];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t s_q;
static uint32_t s_fired;
static uint32_t s_dropped;
static uint32_t s_play_fail;

/* ------------------------------------------------------------------ 槽位 */

/* 在临界区里做：只比较/赋值，不做格式化、不分配 */
static hall_slot_t *slot_locked(const char *node, bool create)
{
    hall_slot_t *free_slot = NULL;
    hall_slot_t *oldest = NULL;

    for (int i = 0; i < ANNOUNCE_NODES; i++) {
        hall_slot_t *s = &s_slots[i];
        if (s->used && strcmp(s->node, node) == 0) {
            return s;
        }
        if (!s->used && free_slot == NULL) {
            free_slot = s;
        }
        if (s->used && (oldest == NULL || s->last_fire_ms < oldest->last_fire_ms)) {
            oldest = s;
        }
    }
    if (!create) {
        return NULL;
    }
    hall_slot_t *s = (free_slot != NULL) ? free_slot : oldest;
    if (s != NULL) {
        memset(s, 0, sizeof(*s));
        /* ⛔ 这里在**临界区**内：不用 snprintf（会拿 stdio 锁 ⇒ abort），只做定长拷贝 */
        size_t nl = strlen(node);
        if (nl >= sizeof(s->node)) {
            nl = sizeof(s->node) - 1;
        }
        memcpy(s->node, node, nl);
        s->node[nl] = '\0';
        s->used = true;
        s->last_hall = -1;
    }
    return s;
}

/* ------------------------------------------------------------------ 播报 */

/**
 * UTF-8 → **UCS2 十六进制串**（TTS 的硬要求）。
 *
 * 🔴 为什么必须转换（2026-12-03 COM11 真机实测，A7670E-FASE / A011B05A7670M7_F）：
 *     `AT+CSCS?`               → `+CSCS: "IRA"`
 *     `AT+CTTS=1,"hello"`      → **ERROR**（IRA 字符集下 TTS 直接拒）
 *     `AT+CSCS="UCS2"`         → OK
 *     `AT+CTTS=1,"00680065006C006C006F"` → `+CTTS:` OK ← **这句真的会说话（hello）**
 *   ⇒ 文本必须先按 UCS2 编码成十六进制（每个 UTF-16 码元 4 位十六进制）。
 *   ⚠️ 播报后把字符集复原成 IRA：别的 AT 命令（COPS 运营商名等）按 IRA 解析更省事。
 */
static int utf8_to_ucs2_hex(const char *utf8, char *out, size_t cap)
{
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)utf8;

    if (out == NULL || cap < 5) {
        return -1;
    }
    while (*p != 0) {
        uint32_t cp;
        if (*p < 0x80u) {
            cp = *p++;
        } else if ((*p & 0xE0u) == 0xC0u && p[1] != 0) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
            p += 2;
        } else if ((*p & 0xF0u) == 0xE0u && p[1] != 0 && p[2] != 0) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) |
                 (uint32_t)(p[2] & 0x3Fu);
            p += 3;
        } else if ((*p & 0xF8u) == 0xF0u && p[1] != 0 && p[2] != 0 && p[3] != 0) {
            cp = ((uint32_t)(p[0] & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
                 ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
            p += 4;
        } else {
            return -1;              /* 非法 UTF-8：⛔ 不猜 */
        }

        if (cp <= 0xFFFFu) {
            if (o + 5 > cap) {
                return -1;
            }
            (void)snprintf(out + o, cap - o, "%04X", (unsigned)cp);
            o += 4;
        } else {
            /* BMP 外：转代理对（UCS2 严格说没有，但 SIMCom 按 UTF-16 代理对处理） */
            cp -= 0x10000u;
            const unsigned hi = 0xD800u + (unsigned)(cp >> 10);
            const unsigned lo = 0xDC00u + (unsigned)(cp & 0x3FFu);
            if (o + 9 > cap) {
                return -1;
            }
            (void)snprintf(out + o, cap - o, "%04X%04X", hi, lo);
            o += 8;
        }
    }
    out[o] = '\0';
    return 0;
}

/** 一次播报请求：`text` 非空 = 念云端文本，空 = 念编译期默认文案。 */
typedef struct {
    const char *why;
    const char *text;
} play_req_t;

static int play_at_fn(void *arg)
{
    const play_req_t *req = (const play_req_t *)arg;
    const char *why = (req != NULL && req->why != NULL) ? req->why : "?";
    /* 🔴 云端给了文本就念云端的；没给才回退编译期默认（⛔ 不是反过来） */
    const char *text = (req != NULL && req->text != NULL && req->text[0] != '\0')
                           ? req->text
                           : CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT;
    char cmd[ANNOUNCE_TEXT_MAX * 4 + 32];
    char hex[ANNOUNCE_TEXT_MAX * 4 + 1];
    char resp[384];

    ESP_LOGW(TAG, "▶ 播报开始（%s），AT 会话已独占，PPP 已挂起", why);

#if GW_ANN_MODE == 1 || GW_ANN_MODE == 3
    if (utf8_to_ucs2_hex(text, hex, sizeof(hex)) != 0) {
        ESP_LOGE(TAG, "播报文本无法编码成 UCS2（非法 UTF-8？）");
    } else {
        resp[0] = '\0';
        int rc_cs = net_4g_at("AT+CSCS=\"UCS2\"", resp, sizeof(resp), 3000);
        ESP_LOGI(TAG, "AT+CSCS=\"UCS2\" ⇒ rc=%d", rc_cs);

        (void)snprintf(cmd, sizeof(cmd), "AT+CTTS=1,\"%s\"", hex);
        resp[0] = '\0';
        int rc_tts = net_4g_at(cmd, resp, sizeof(resp), 8000);
        ESP_LOGI(TAG, "TTS(\"%s\" → %s) ⇒ rc=%d 响应=%s", text, hex,
                 rc_tts, (resp[0] != '\0') ? resp : "(空)");

        if (rc_tts == 0) {
            /* 等播完的 URC（`+CTTS: 0`）。⛔ 不等就发下一条命令 ⇒ 下一条会把这条 URC 的
             * "OK" 当成自己的成功（实测踩过）。超时也**不算失败**：语音已经在播了。 */
            int wait_rc = net_4g_wait_token("+CTTS: 0", NULL, 0, 8000);
            ESP_LOGI(TAG, "等播报结束（+CTTS: 0）⇒ rc=%d%s", wait_rc,
                     (wait_rc == 0) ? "（已播完）" : "（超时，语音可能仍在播）");
            (void)net_4g_at("AT+CSCS=\"IRA\"", NULL, 0, 2000);
            return 0;
        }

        /* 复原字符集（失败不影响：modem_probe 每次都会重设 IRA） */
        (void)net_4g_at("AT+CSCS=\"IRA\"", NULL, 0, 3000);
    }
#endif

#if GW_ANN_MODE == 2 || GW_ANN_MODE == 3
    (void)snprintf(cmd, sizeof(cmd), "AT+CAUDPLAY=0,1,\"%s\"", CONFIG_ONEYE_GAW02_ANNOUNCE_FILE);
    resp[0] = '\0';
    int rc_file = net_4g_at(cmd, resp, sizeof(resp), 8000);
    ESP_LOGI(TAG, "FILE(%s) ⇒ rc=%d 响应=%s（⚠️ A7670E-FASE 固件实测不支持 CAUDPLAY）",
             CONFIG_ONEYE_GAW02_ANNOUNCE_FILE, rc_file, (resp[0] != '\0') ? resp : "(空)");
    return (rc_file == 0) ? 0 : -1;
#else
    (void)cmd;
    (void)resp;
    return -1;
#endif
}

int gw_announce_play(const char *why)
{
    return gw_announce_play_text(why, NULL);
}

int gw_announce_play_text(const char *why, const char *text)
{
#if CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE && GW_ANN_MODE == 4
    /* 🔴 2026-12-07〔播报抢链路批〕：本地 I2S 播报 —— **不申请 AT 窗口、不动 PPP**。
     * 这条路径永远不会让 4G 数据面断链（对比模式 1/2/3 都要 `+++` 退命令态）。
     * ⚠️ 本地 PCM 是**固定那一句**：自定义文本只有模组 TTS 路径（模式 1/3）支持，
     *    模式 4 下给了 text 也念不出来 ⇒ 这里直接告知，不静默忽略。 */
    ESP_LOGW(TAG, "▶ 播报开始（%s），本地 I2S（⛔ 不占 AT、不断链）", why);
    if (text != NULL && text[0] != '\0') {
        ESP_LOGW(TAG, "⚠️ 本地 PCM 只支持固定文案，本次忽略云端文本「%s」", text);
    }
    if (!gw_announce_local_ready()) {
        s_play_fail++;
        ESP_LOGE(TAG, "✗ 本地播报不可用（I2S 未初始化/引脚被占）⇒ 本次不播");
        return -1;
    }
    const int rc = gw_announce_local_play();
    if (rc != 0) {
        s_play_fail++;
        ESP_LOGE(TAG, "✗ 本地播报写失败（rc=%d）", rc);
    }
    return rc;
#elif CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE
    play_req_t req = { .why = why, .text = text };
    esp_err_t rc = net_4g_at_window(play_at_fn, &req, ANNOUNCE_WIN_MS);
    if (rc != ESP_OK) {
        s_play_fail++;
        ESP_LOGE(TAG, "✗ 播报失败（%s）⇒ AT 窗口不可用或模组不支持该命令（见上一条原始响应）",
                 esp_err_to_name(rc));
        return -1;
    }
    return 0;
#else
    (void)why;
    (void)text;
    ESP_LOGW(TAG, "播报功能已关闭（CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE=n）");
    return -1;
#endif
}

/**
 * 🔴 **2026-12-07〔云端联动命令批〕**：把"播一次"排进播报任务（非阻塞）。
 *
 * <p>触发条件由**云端规则引擎**判定（`hallState 1→0` 等），本函数不再判边沿；
 * 可在 MQTT 回调上下文调用（只做 `xQueueSend(...,0)`，不阻塞）。
 * 与 [[gw_announce_on_hall]] 共用同一个队列与去抖槽位（node 用 `cloud` 占位）。
 */
int gw_announce_request(const char *why)
{
    return gw_announce_request_text(why, NULL);
}

int gw_announce_request_text(const char *why, const char *text)
{
#if CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE
    fire_ev_t ev;

    if (s_q == NULL) {
        ESP_LOGW(TAG, "云端命令播报：播报任务未起 ⇒ 丢弃（%s）", why ? why : "?");
        return -1;
    }
    memset(&ev, 0, sizeof(ev));
    (void)snprintf(ev.node, sizeof(ev.node), "%s", "cloud");
    ev.hall = 0;
    ev.ms = (int64_t)(esp_timer_get_time() / 1000);
    /* 文本随队列复制：MQTT 载荷在回调返回后就被释放，⛔ 不能只存指针 */
    if (text != NULL && text[0] != '\0') {
        (void)snprintf(ev.text, sizeof(ev.text), "%s", text);
    }
    if (xQueueSend(s_q, &ev, 0) != pdTRUE) {
        s_dropped++;
        ESP_LOGW(TAG, "云端命令播报：队列满 ⇒ 丢弃（累计 %u）", (unsigned)s_dropped);
        return -1;
    }
    ESP_LOGI(TAG, "云端命令触发播报已入队（%s）文本=「%s」", why ? why : "?",
             (ev.text[0] != '\0') ? ev.text : CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT);
    return 0;
#else
    (void)why;
    (void)text;
    return -1;
#endif
}

static void announce_task(void *arg)
{
    (void)arg;

    for (;;) {
        fire_ev_t ev;
        if (xQueueReceive(s_q, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        const char *text = (ev.text[0] != '\0') ? ev.text : CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT;
        if (strcmp(ev.node, "cloud") == 0) {
            ESP_LOGW(TAG, "★ 云端命令 ⇒ 播报「%s」（TTS）", text);
        } else {
            ESP_LOGW(TAG, "★ 子设备 %s 霍尔 1→0（围栏被解锁）⇒ 播报「%s」", ev.node, text);
        }
        (void)gw_announce_play_text(ev.node, ev.text);
    }
}

/* ------------------------------------------------------------------ 边沿 */

void gw_announce_on_hall(const char *node, int hall)
{
    if (node == NULL || node[0] == '\0' || (hall != 0 && hall != 1)) {
        return;
    }
    if (s_q == NULL) {
        return;
    }

    const int64_t now = esp_timer_get_time() / 1000;
    bool fire = false;
    bool first_see = false;
    int prev_hall = -2;

    taskENTER_CRITICAL(&s_mux);
    hall_slot_t *s = slot_locked(node, true);
    if (s != NULL) {
        prev_hall = (int)s->last_hall;
        s->last_hall = (int8_t)hall;
        /* 判据：**已知**上一次是"有磁(1)"，这一次是"无磁(0)" ⇒ 边沿成立 */
        if (prev_hall == 1 && hall == 0) {
            if (s->last_fire_ms == 0 ||
                (now - s->last_fire_ms) >= (int64_t)CONFIG_ONEYE_GAW02_ANNOUNCE_DEBOUNCE_MS) {
                s->last_fire_ms = now;
                fire = true;
            }
        } else if (prev_hall < 0) {
            first_see = true;
        }
    }
    taskEXIT_CRITICAL(&s_mux);

    /* 🔴 2026-12-03 真机崩溃根因：这里原来把 ESP_LOGx 写在**临界区内**，
     *    而 newlib 的 printf 会去拿 stdio 锁 ⇒ 在关中断/关调度的临界区里拿锁直接
     *    `abort()`（backtrace 打点：gw_announce_on_hall → vprintf → lock_acquire_generic）。
     *    ⇒ **临界区里只做赋值/比较，所有日志一律挪到临界区之后**。 */
    if (first_see) {
        if (hall == 1) {
            ESP_LOGI(TAG, "[hall] %s 首次观测 = 有磁（建立基线，不播）", node);
        } else {
            ESP_LOGW(TAG, "[hall] %s 首次观测 = 无磁（没有「有磁→无磁」边沿 ⇒ ⛔ 不播）", node);
        }
    }

    if (!fire) {
        return;
    }

    fire_ev_t ev;
    memset(&ev, 0, sizeof(ev));
    (void)snprintf(ev.node, sizeof(ev.node), "%s", node);
    ev.hall = hall;
    ev.ms = now;

    if (xQueueSend(s_q, &ev, 0) != pdTRUE) {
        s_dropped++;
        ESP_LOGW(TAG, "[hall] 播报队列已满 ⇒ 丢弃（累计 %u）", (unsigned)s_dropped);
        return;
    }
    s_fired++;
}

/* ------------------------------------------------------------------ 自检 */

static int selftest_at_fn(void *arg)
{
    (void)arg;
    char resp[384];

    /* 探针清单：**只问、只试着说一句**，不改配置、不写文件。
     * 2026-12-03 真机（A7670E-FASE / A011B05A7670M7_F）实测：
     *   AT+CTTS=? → OK（命令存在）  AT+CTTS=1,"围栏被解锁" → ERROR（中文或参数不合）
     *   AT+CAUDPLAY=? → ERROR（该固件没有这条）
     * ⇒ 于是一次性把"可能的替代路径"都问一遍，按原始响应决定最终方案，
     *   ⛔ 不凭猜测在代码里写死某条命令。 */
    static const char *kCmds[] = {
        "AT+CSCS?",                               /* 字符集：TTS 必须 UCS2（见 utf8_to_ucs2_hex 注释） */
        "AT+CSCS=\"UCS2\"",
        "AT+CTTS=?",                              /* 合成能力 */
        "AT+CTTS=1,\"00680065006C006C006F\"",     /* UCS2 的 "hello"：真机会先回 +CTTS: 再 OK */
        "AT+CTTS=0",                              /* 停止 */
        "AT+CSCS=\"IRA\"",                        /* 复原字符集 */
        "AT+CAUDPLAY=?",                          /* 本固件实测 ERROR（音频文件播放不可用） */
        "AT+CPCMREG=?",                           /* 本固件实测 ERROR；且本板 PCM 脚未接 ESP32 */
        "AT+CREC=?",                              /* 录音能力（对称诊断） */
        "AT+CMUT?",                               /* 静音状态 */
        "AT+FSMEM",                               /* 模组文件系统可用空间 */
    };
    for (size_t i = 0; i < sizeof(kCmds) / sizeof(kCmds[0]); i++) {
        resp[0] = '\0';
        int rc = net_4g_at(kCmds[i], resp, sizeof(resp), 5000);
        ESP_LOGI(TAG, "[selftest] %s ⇒ rc=%d 响应=%s", kCmds[i], rc,
                 (resp[0] != '\0') ? resp : "(空)");
    }
    return 0;
}

#if CONFIG_ONEYE_GAW02_ANNOUNCE_BENCH_TEST
static void bench_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(15000));
    ESP_LOGW(TAG, "=== 台面自检（BENCH_TEST）：问能力 + 真播一次 ===");
    (void)gw_announce_selftest();
    /* 🔴 台面自检念**自定义文本**（不是 Kconfig 默认）——这正是云端 `announce.params.text`
     * 走的那条路径：text → play_at_fn → AT+CTTS(UCS2)。念对了就说明"自定义文本"是真的。 */
    (void)gw_announce_play_text("bench-test", "床护栏已解锁请及时查看");
    vTaskDelete(NULL);
}

void gw_announce_bench_start(void)
{
    if (xTaskCreate(bench_task, "gw_ann_bench", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "台面自检任务创建失败");
    } else {
        ESP_LOGW(TAG, "台面自检已排程：15 s 后会播一次（⚠️ 量产必须关 BENCH_TEST）");
    }
}
#else
void gw_announce_bench_start(void)
{
}
#endif


void gw_announce_selftest(void)
{
#if CONFIG_ONEYE_GAW02_ANNOUNCE_ENABLE
    ESP_LOGI(TAG, "开机自检：问模组支持哪些播放命令（本结果决定 Kconfig 的 mode 怎么设）");
    esp_err_t rc = net_4g_at_window(selftest_at_fn, NULL, ANNOUNCE_WIN_MS);
    if (rc != ESP_OK) {
        ESP_LOGW(TAG, "开机自检未执行（%s）⇒ 上行可能还没起来", esp_err_to_name(rc));
    }
#endif
}

/* ------------------------------------------------------------------ 启动 */

void gw_announce_start(void)
{
    if (s_q != NULL) {
        return;
    }
    s_q = xQueueCreate(ANNOUNCE_Q_DEPTH, sizeof(fire_ev_t));
    if (s_q == NULL) {
        ESP_LOGE(TAG, "播报队列创建失败 ⇒ 霍尔边沿不会触发播报");
        return;
    }
    if (xTaskCreate(announce_task, "gw_ann", ANNOUNCE_TASK_STACK, NULL, ANNOUNCE_TASK_PRIO,
                    NULL) != pdPASS) {
        ESP_LOGE(TAG, "播报任务创建失败 ⇒ 无播报");
        vQueueDelete(s_q);
        s_q = NULL;
        return;
    }
    ESP_LOGI(TAG, "★ 播报已就绪：判据 = TLV 0x57 **1→0**；模式=%d（0 OFF/1 TTS/2 FILE/3 BOTH） 文本=\"%s\" 去抖=%d ms", GW_ANN_MODE, CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT,
             CONFIG_ONEYE_GAW02_ANNOUNCE_DEBOUNCE_MS);
}
