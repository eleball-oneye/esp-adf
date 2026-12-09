/*
 * bedrail-GAW02 —— 床护栏传感器 v5 TLV 广播接收 + 子设备影子**批量快照**上报
 *
 * ★ 本文件 = GAW01 同名文件的**逐字复制** + 一处新增（搜索 `GAW02 新增`）：
 *   把 v5 里的 **0x57 HALL_STATE** 转交 `gw_announce_on_hall()`（它只做比较 + 入队，
 *   不阻塞），由 `gw_announce.c` 在**自己的任务**里借 AT 会话让模组喇叭播报
 *   "围栏被解锁"。批量出口/seq 判据/节流口径**一字未改**。
 *
 * 2026-11-19 方案 A（云端契约同步改造）：
 *   · 传感器侧 seq = **采样版本号**，每 2 s +1；
 *   · 网关只比较 1 B 的 seq（不再对整段 TLV 做 memcmp）；
 *   · 网关以 **2 s 周期把有变化的设备合并成一条** `sub.telemetry.batch` 上报；
 *   · 6 s 收不到新 seq ⇒ 判定 stale，上报一次 `online:false`；
 *   · 60 s 未上报过 ⇒ 心跳补一帧（影子不老化）。
 *
 * ⚠️ 2026-12-02 裁定：**无新数据不发**（上面 stale / 心跳两条**已停用**，原文逐字留痕在上）。
 *   旧行为 = 无新数据时用缓存重发 `online=true` + **旧 seq** ⇒ 云端按 (node,seq) 判重、
 *   只续期在线键却不写属性/不投 Kafka ⇒ 在线键永不过期、子设备永远判不了离线。
 *   新语义：只有本轮收到新 seq（pending）的设备才进批；⛔ 不造 seq、⛔ 不发 online=false、
 *   ⛔ 不加去抖计数/新字段/新 Topic、⛔ 不改批周期与 Topic 契约。
 *
 * 出口 JSON（一条消息包含多台）：
 *   {"ts":1732070000,"n":2,"devs":[
 *      {"node":"12:23:34:45:56:88","seq":42,"rssi":-58,
 *       "tlv":"0101...","online":true,"hb":false}, ...]}
 */
#include "gw_adv.h"
#include "preview_mode.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_coexist.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "oneye_link.h"
#include "oneye_link_adv_v5.h"

/* GAW02 新增：霍尔边沿 → 喇叭播报（本回调只做比较 + 入队，⛔ 不阻塞） */
#include "gw_announce.h"

extern bool gw_child_emit_json(const char *type, const char *json);

#ifndef CONFIG_ONEYE_GAW02_TELE_MAX_DEV
#define CONFIG_ONEYE_GAW02_TELE_MAX_DEV            8
#endif

#define GW_TELE_TLV_MAX     64
#define GW_TELE_NODE_MAX    18
#define GW_BATCH_MS         500     /* 批量出口周期 */
/* 🔴 2026-12-07〔子设备状态滞后批〕：2000 ms → 500 ms。用户逐字：
 *   「是上报链路很慢，状态变化等很久才能在 app 看到」。
 *   子设备新 seq ≈ 2 s 一帧 ⇒ 窗口内本就没有更多新数据，缩短窗口**不增加上行流量**
 *   （每条消息仍只带"有新数据的设备"），却把"最后一段静默"从 ≤2 s 压到 ≤0.5 s。
 *   **旧值逐字留痕（⛔ 不抹）**：`#define GW_BATCH_MS         2000` */
#define GW_STALE_MS         6000    /* 旧值留痕：stale 补帧已停用（2026-12-02 无新数据不发） */
#define GW_HB_MS            60000   /* 旧值留痕：心跳补帧已停用（2026-12-02 无新数据不发） */
#define GW_REARM_MS         60000   /* 兜底重扫：60 s 一次（原 10 s，减少扫描空窗） */

typedef struct {
    char     node[GW_TELE_NODE_MAX];
    bool     used;
    bool     seen;
    bool     pending;           /* 本轮有变化，待批量出口 */
    bool     stale_reported;    /* 旧字段留痕：2026-12-02 起恒 false（stale 补帧停用） */
    uint8_t  last_seq;
    uint8_t  last_tlv[GW_TELE_TLV_MAX];
    uint8_t  last_tlv_len;
    /**
     * 🔴 **2026-12-07〔子设备状态不更新 · 霍尔帧被覆盖批〕**：本 2 s 窗口内**按标签合并**后的 TLV。
     *
     * <p>为什么需要它（真机缺陷）：子设备把「温度/电池」(`cmd=0x02`) 与「霍尔」(`cmd=0x03`)
     * 分成**不同广播帧**发；而本文件的出口每 2 s 只发 `last_tlv`（= **最后一帧**）。
     * 霍尔帧是**边沿触发**（只在 1→0 时发一帧）⇒ 它后面只要再来一帧温度，就会被覆盖掉，
     * 云端永远收不到 `hallState=0`（实测影子恒 1、网关本地却照常播报 —— 播报走的是
     * 逐帧的 [gw_announce_on_hall]，与批量出口无关）。
     * ⇒ 现改为：窗口内**同标签覆盖、新标签追加**，到点发合并结果；发完清空。
     */
    uint8_t  merged_tlv[GW_TELE_TLV_MAX];
    uint8_t  merged_tlv_len;
    int8_t   last_rssi;
    int64_t  last_rx_ms;
    int64_t  last_report_ms;
    uint32_t frames;
} gw_tele_dev_t;

static gw_tele_dev_t s_devs[CONFIG_ONEYE_GAW02_TELE_MAX_DEV];

/* 2026-11-19[观测] 10 s 一行的窗口统计：不刷屏，但能看清到达率与 seq 连续性。 */
static uint32_t s_win_recv;      /* 窗口内收到的有效广播帧 */
static uint32_t s_win_dup;       /* 其中 seq 未变（重复帧） */
static uint32_t s_win_new_seq;   /* 其中 seq 变化（新版本） */
static uint32_t s_win_missed;    /* 按 seq 缺口估算的丢失包数 */
static uint32_t s_win_batch_msg; /* 窗口内发出的批量消息数 */
static uint32_t s_win_batch_dev; /* 窗口内批量消息包含的设备数 */
static int64_t  s_gap_last_ms;   /* 最近两次到达间隔 */
static int64_t  s_gap_max_ms;    /* 窗口内最大到达间隔 */
static int64_t  s_last_rx_ms;
/* 2026-12-01〔⛔ 不静默丢〕批量出口的丢帧计数（累计量，不随 10 s 窗口清零）：
 *   s_batch_emit_fail = 入队失败（事件队列满 / 链路不在线）而没上云的帧数；
 *   s_batch_overflow  = 单条消息 900 B 装不下、被截掉台数的次数（正常恒 0）。 */
static uint32_t s_batch_emit_fail;
static uint32_t s_batch_overflow;
static const char *TAG = "gw_adv";

static int64_t now_ms(void)
{
    return (int64_t)(esp_timer_get_time() / 1000);
}

static void hex_encode(const uint8_t *in, size_t len, char *out, size_t cap)
{
    static const char *kHex = "0123456789ABCDEF";
    size_t o = 0;
    for (size_t i = 0; i < len && (o + 2u) < cap; i++) {
        out[o++] = kHex[(in[i] >> 4) & 0x0Fu];
        out[o++] = kHex[in[i] & 0x0Fu];
    }
    out[o] = '\0';
}

/**
 * 🔴 **2026-12-07〔子设备状态不更新 · 霍尔帧被覆盖批〕**：把一帧 TLV 按**标签**并进
 * [gw_tele_dev_t.merged_tlv]（同标签覆盖、新标签追加）。
 *
 * <p>为什么必须合并（真机缺陷复现链）：
 * ① 子设备把温度/电池（`cmd=0x02`）与霍尔（`cmd=0x03`）分成不同广播帧；
 * ② 本文件出口每 2 s 只发**最后一帧** `last_tlv`；
 * ③ 霍尔是边沿触发（只在 1→0 发一帧）⇒ 之后来一帧温度就把它覆盖；
 * ④ 云端收不到 `hallState=0`，影子恒为 1（网关本地播报照常，因为播报走逐帧路径）。
 *
 * <p>⚠️ TLV 形状 = `tag(1) len(1) value(len)` 的顺序拼接；本函数对畸形输入**静默截断**
 * （与 `on_adv_v5` 的边界校验同一口径），⛔ 不因一帧坏数据整轮丢弃。
 */
static void tlv_merge(gw_tele_dev_t *d, const uint8_t *tlv, size_t len)
{
    size_t o = 0;
    while (o + 2u <= len) {
        const uint8_t tag = tlv[o];
        const uint8_t vlen = tlv[o + 1u];
        const size_t need = 2u + (size_t)vlen;
        if (o + need > len) {
            break;                              /* 尾字节残缺：丢弃剩余 */
        }
        /* 在已合并缓冲里找同标签（顺序扫描；条目极少，成本可忽略） */
        size_t m = 0;
        size_t found = (size_t)-1;
        size_t found_len = 0;
        while (m + 2u <= (size_t)d->merged_tlv_len) {
            const uint8_t mt = d->merged_tlv[m];
            const uint8_t ml = d->merged_tlv[m + 1u];
            if (m + 2u + (size_t)ml > (size_t)d->merged_tlv_len) {
                break;
            }
            if (mt == tag) {
                found = m;
                found_len = 2u + (size_t)ml;
                break;
            }
            m += 2u + (size_t)ml;
        }
        if (found != (size_t)-1) {
            if (found_len == need && memcmp(&d->merged_tlv[found], &tlv[o], need) == 0) {
                o += need;                      /* 同标签同值：什么都不用做 */
                continue;
            }
            /* 同标签不同值/不同长：先摘掉旧的，再按新值追加到末尾 */
            const size_t tail = (size_t)d->merged_tlv_len - (found + found_len);
            memmove(&d->merged_tlv[found], &d->merged_tlv[found + found_len], tail);
            d->merged_tlv_len = (uint8_t)((size_t)d->merged_tlv_len - found_len);
        }
        if ((size_t)d->merged_tlv_len + need <= sizeof(d->merged_tlv)) {
            memcpy(&d->merged_tlv[d->merged_tlv_len], &tlv[o], need);
            d->merged_tlv_len = (uint8_t)((size_t)d->merged_tlv_len + need);
        }
        o += need;
    }
}

static gw_tele_dev_t *dev_get(const char *node){
    gw_tele_dev_t *slot = NULL;
    for (size_t i = 0; i < (size_t)CONFIG_ONEYE_GAW02_TELE_MAX_DEV; i++) {
        gw_tele_dev_t *d = &s_devs[i];
        if (d->used && strcmp(d->node, node) == 0) {
            return d;
        }
        if (!d->used && slot == NULL) {
            slot = d;
        }
    }
    if (slot != NULL) {
        memset(slot, 0, sizeof(*slot));
        (void)snprintf(slot->node, sizeof(slot->node), "%s", node);
        slot->used = true;
    }
    return slot;
}

/* ---------------------------------------------------------------- 广播回调 */

static void on_adv_v5(const char *addr, const oneye_link_adv_v5_t *v5,
                      const uint8_t *mfg, uint16_t mfg_len, int8_t rssi, void *ctx)
{
    (void)ctx;
    if (addr == NULL || v5 == NULL || mfg == NULL || mfg_len <= 2u) {
        return;
    }

    /* App 预览唤醒：V5 控制 TLV `7F 01 01` → 置 preview 模式并重启。
     * ⛔ 不在 BLE host 回调里拆链路/起 AP，只做一次性 NVS 标志 + 重启。 */
    for (uint16_t i = 0; i + 2u < mfg_len; ++i) {
        if (mfg[i] == 0x7Fu && mfg[i + 1] == 0x01u && mfg[i + 2] == 0x01u) {
            ESP_LOGW(TAG, "收到 App 预览请求 ⇒ 重启进 AP 预览模式");
            preview_mode_set(true);
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
    }

    gw_tele_dev_t *d = dev_get(addr);
    if (d == NULL) {
        ESP_LOGW(TAG, "[tele] 设备表已满（%d）⇒ 丢弃 mac=%s",
                 (int)CONFIG_ONEYE_GAW02_TELE_MAX_DEV, addr);
        return;
    }

    const uint8_t *tlv = &mfg[2];
    const size_t tlv_len = (size_t)(mfg_len - 2u);
    if (tlv_len == 0u || tlv_len > GW_TELE_TLV_MAX) {
        return;
    }

    {
        const int64_t now = now_ms();
        s_win_recv++;
        if (s_last_rx_ms > 0) {
            s_gap_last_ms = now - s_last_rx_ms;
            if (s_gap_last_ms > s_gap_max_ms) {
                s_gap_max_ms = s_gap_last_ms;
            }
        }
        s_last_rx_ms = now;
    }

    /* ★ GAW02 新增：把 0x57 HALL_STATE 转交播报模块（它自己判 "1→0" 边沿）。
     *   ⚠️ 放在 seq 去重**之前**：去重会把"同 seq 的重复帧"直接丢掉，而本判据只关心
     *      "上一次见到的是有磁、这一次是无磁"，不依赖帧是否重复；放在前面更稳。
     *   ⛔ 这里只做临界区里的比较 + 队列投递，不做格式化、不碰 UART。 */
    if ((v5->mask & ONEYE_LINK_ADV_V5_HAS_HALL) != 0u) {
        gw_announce_on_hall(addr, (int)v5->hall);
    }

    /* 判据：只比 1 B seq（seq 每采样 +1）。相同 ⇒ 重复帧，丢。 */
    if (d->seen) {
        const uint8_t delta = (uint8_t)(v5->seq - d->last_seq);   /* 模运算，兼容回绕 */
        if (delta == 0) {
            s_win_dup++;
            d->frames++;
            return;
        }
        s_win_new_seq++;
        if (delta > 1) {
            s_win_missed += (uint32_t)(delta - 1);   /* 中间漏掉的版本数 */
        }
    }

    if (!d->seen) {
        /* 2026-11-19[修复] 首帧就要建立心跳基线：last_report_ms 若留 0，
         * `t - 0 >= 60 s` 恒真 ⇒ 每 2 s 都被当成"心跳"重发（实测 5 条/10 s）。 */
        d->last_report_ms = now_ms();
    }
    d->seen = true;
    d->pending = true;
    d->stale_reported = false;
    d->last_seq = v5->seq;
    d->last_rssi = rssi;
    d->last_rx_ms = now_ms();
    d->last_tlv_len = (uint8_t)tlv_len;
    memcpy(d->last_tlv, tlv, tlv_len);
    /* 🔴 2026-12-07：按标签并进本窗口的合并缓冲（温度帧与霍尔帧都留得住）。 */
    tlv_merge(d, tlv, tlv_len);
    d->frames++;
}

/* ----------------------------------------------------------- 2 s 批量出口 */

static void flush_batch(void)
{
    /* 两段拼装：先算出本轮真实台数，再拼整条消息。
     * ⚠️ 旧值逐字留痕：头发一直是 `"n":0`（恒 0，契约瑕疵；2026-12-01 修为真实条数）。 */
    static char s_devs_json[900];
    static char s_body[1200];
    char dev[220];
    char hex[GW_TELE_TLV_MAX * 2 + 1];
    const int64_t t = now_ms();
    int n = 0;
    size_t doff = 0;

    for (size_t i = 0; i < (size_t)CONFIG_ONEYE_GAW02_TELE_MAX_DEV; i++) {
        gw_tele_dev_t *d = &s_devs[i];
        if (!d->used || !d->seen) {
            continue;
        }

        /* 2026-12-02 裁定：无新数据不发 —— 只有本轮收到新 seq（pending）的设备才出口。
         * 旧行为（逐字留痕，2026-12-02 之前）在无新数据时用缓存补帧：
         *   `const bool stale = (t - d->last_rx_ms) > GW_STALE_MS;`
         *   `const bool hb = !stale && (t - d->last_report_ms) >= GW_HB_MS;`
         *   `if (!d->pending && !(stale && !d->stale_reported) && !hb) { continue; }`
         *   `d->last_report_ms = t;`  ← 心跳基线，每 60 s 重发 online=true + 旧 seq；
         *   6 s 收不到新 seq 再补一帧 online=false（同样是旧 seq）。
         * 云端按 (node,seq) 判重：重发只续期在线键、不写属性 ⇒ 子设备永远判不了离线。
         * 故 stale/心跳补帧一律不发；⛔ 不造 seq、⛔ 不发 online=false、⛔ 不加去抖计数。 */
        if (!d->pending) {
            continue;
        }

        /* 🔴 2026-12-07〔霍尔帧被覆盖批〕：出口发**本窗口合并后**的 TLV，⛔ 不再只发最后一帧。
         * 合并为空（异常）⇒ 退回 last_tlv，保证行为至少与旧版一致。 */
        {
            const uint8_t *out_tlv = (d->merged_tlv_len > 0u) ? d->merged_tlv : d->last_tlv;
            const uint8_t out_len = (d->merged_tlv_len > 0u) ? d->merged_tlv_len : d->last_tlv_len;
            hex_encode(out_tlv, out_len, hex, sizeof(hex));
        }
        (void)snprintf(dev, sizeof(dev),
                       "%s{\"node\":\"%s\",\"seq\":%u,\"rssi\":%d,\"online\":true,"
                       "\"hb\":false,\"tlv\":\"%s\"}",
                       (n == 0) ? "" : ",", d->node, (unsigned)d->last_seq, (int)d->last_rssi, hex);

        if (doff + strlen(dev) + 4u >= sizeof(s_devs_json)) {
            s_batch_overflow++;
            break;
        }
        doff += (size_t)snprintf(s_devs_json + doff, sizeof(s_devs_json) - doff, "%s", dev);
        n++;
        /* 🔴 2026-12-07〔诊断〕：把**实际出口**的 TLV 打出来（node/seq/hex）。
         * 用途 = 一眼分清"网关没发 0x57"还是"发了云端没落库"；量产可关。 */
        ESP_LOGI(TAG, "[batch] %s seq=%u tlv=%s", d->node, (unsigned)d->last_seq, hex);

        d->pending = false;
        /* 本轮合并结果已进这条消息 ⇒ 清空，下一窗口重新累计（⛔ 清 pending 不清合并会重发旧值）。 */
        d->merged_tlv_len = 0;
        /* 这一轮真的发出去了 ⇒ 推进基线（仅观测用，不参与出口判据）。 */
        d->last_report_ms = t;
    }

    if (n == 0) {
        return;
    }
    (void)snprintf(s_body, sizeof(s_body), "{\"ts\":%lld,\"n\":%d,\"devs\":[%s]}", (long long)t, n,
                   s_devs_json);

    if (!gw_child_emit_json("sub.telemetry.batch", s_body)) {
        s_batch_emit_fail++;
        ESP_LOGW(TAG, "[batch] 入队失败（事件队列满？）n=%d ⇒ 累计 %u 帧", n,
                 (unsigned)s_batch_emit_fail);
        return;
    }
    s_win_batch_msg++;
    s_win_batch_dev += (uint32_t)n;
    ESP_LOGI(TAG, "[batch] 上报 %d 台（2 s 周期）", n);
}

/**
 * 🔴 **2026-12-07〔播报抢链路批〕**：断链前"抢发"——把本窗口还没出口的设备立刻发出去。
 *
 * <p>调用点只有一处：`net_4g.c` 的 `ppp_teardown_and_escape()` 入口（所有退链路路径都经过它）。
 * 播报（TTS）必须退命令态 ⇒ 数据面要断 15~20 s；先把"霍尔=0"交给 SDK 事件队列，
 * 才不会出现"喇叭响了、云端状态十几秒后才变"。
 *
 * <p>⚠️ 只在链路空闲/即将断开时调用：它不做节流、不改 seq，语义与 500 ms 窗口内的正常出口一致。
 */
void gw_adv_flush_now(void)
{
    flush_batch();
}

static void batch_task(void *arg){
    (void)arg;
    uint32_t ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(GW_BATCH_MS));
        flush_batch();

        if (++ticks >= 20u) {   /* 20 × 500 ms = 10 s（与窗口时长绑定：窗口改小，拍数同步放大） */
            ESP_LOGI(TAG,
                     "[stat] 10s recv=%u dup=%u newseq=%u missed=%u batch=%u devs=%u "
                     "gap_last=%lldms gap_max=%lldms | emit_fail=%u overflow=%u",
                     (unsigned)s_win_recv, (unsigned)s_win_dup,
                     (unsigned)s_win_new_seq, (unsigned)s_win_missed,
                     (unsigned)s_win_batch_msg, (unsigned)s_win_batch_dev,
                     (long long)s_gap_last_ms, (long long)s_gap_max_ms,
                     (unsigned)s_batch_emit_fail, (unsigned)s_batch_overflow);
            s_win_recv = 0;
            s_win_dup = 0;
            s_win_new_seq = 0;
            s_win_missed = 0;
            s_win_batch_msg = 0;
            s_win_batch_dev = 0;
            s_gap_max_ms = 0;
            ticks = 0;
        }
    }
}

/* 10 s 兜底重扫：保证动态占空比/共存偏好收敛 */
static void scan_rearm_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(GW_REARM_MS));
        oneye_link_scan_refresh();
    }
}

void gw_adv_start(void)
{
    if (oneye_link_register_adv_v5_cb(on_adv_v5, NULL) != ONEYE_LINK_OK) {
        ESP_LOGE(TAG, "注册 v5 广播回调失败 ⇒ 传感器广播不会被接收");
        return;
    }
    oneye_link_set_discovery(true);
    (void)esp_coex_preference_set(ESP_COEX_PREFER_BT);

    if (xTaskCreate(batch_task, "gw_adv_batch", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "批量出口任务创建失败 ⇒ 影子不会上云");
    }
    if (xTaskCreate(scan_rearm_task, "gw_adv_rearm", 3072, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "扫描兜底任务创建失败");
    }

    ESP_LOGI(TAG, "★ 广播接收已注册；出口=%d ms 批量（seq 判据），stale=%d ms，心跳=%d ms",
             GW_BATCH_MS, GW_STALE_MS, GW_HB_MS);
}
