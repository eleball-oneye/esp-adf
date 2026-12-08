/*
 * net_4g.h —— GAW02 的 **4G 上行**（A7670E：AT 命令 + PPPoS），替代 GAW01 的 Wi-Fi 上行
 * =============================================================================
 * 为什么换上行：GAW01 的根因是 **BLE（扫描/连接子设备）与 Wi-Fi 抢同一个 2.4 GHz 射频**
 *   ⇒ MQTT 写超时 rc=-4 / 链路反复 DOWN。GAW02 用 4G 承载上云，射频只剩 BLE 一家，
 *   共存竞争从物理上消失。
 *
 * 分层（⛔ 不要打穿）：
 *   · 本模块 = 「链路层 + 承载层」：UART1 ↔ A7670E 的 AT 会话、拨号、PPPoS、重拨/自愈、
 *     **以及唯一的 AT 会话仲裁**（AT 窗口，见下）。
 *   · 收敛点 = `wifi_prov.c`（4G 版）：只把本模块的 up/down 边转成 GAW01 那套
 *     `wifi_prov_set_ready_cb()` 回调，上云链路的启动逻辑**一行不用改**。
 *   · 喇叭播报 = `gw_announce.c`：**必须**经 `net_4g_at_window()` 拿 AT 会话
 *     （数据面在跑时先挂起 PPP，命令发完再拨回来）。
 *
 * ⚠️ 硬件事实（微雪 ESP32-S3-A7670E-4G，原理图 `ESP32-S3-A-SIM7670X-4G原理图.pdf`）：
 *   · ESP32-S3 **GPIO17 ← modem TXD**、**GPIO18 → modem RXD**（经 0 Ω R59/R61 + TXB0104
 *     1.8V↔3.3V 电平转换），即 **UART1 @ 115200**；与官方例程 `RX_PIN 17 / TX_PIN 18` 一致。
 *   · **模组音频（喇叭/咪头）直接接在 A7670E 的模拟音频脚**（REC_SPK_P/N、MIC_P/N），
 *     ESP32 侧**没有**任何 I2S/DAC 通路，PCM 脚原理图上悬空 ⇒ 想"让喇叭说话"只能让
 *     **模组自己播**（AT+CTTS / AT+CAUDPLAY……具体命令取决于模组固件，见 gw_announce.c）。
 *   · 模组 PWRKEY 由板上上电电路自动拉，**ESP32 不需要也不能**控制上电；
 *     拨码开关 SW2 的第 4 位控 4G 模组供电（❌ 拨错位置时 AT 必然无响应）。
 * =============================================================================
 */
#ifndef NET_4G_H
#define NET_4G_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- 上行状态 */

typedef struct {
    bool     up;            /* PPP 已拿到 IP */
    char     ip[20];        /* "10.x.x.x"；未连接为 "" */
    int      csq;           /* AT+CSQ 的 rssi（0–31，99 = 未知）；-1 = 还没测到 */
    char     op[24];        /* 运营商名（AT+COPS?）或 IMSI 推导的短名 */
    char     apn[32];       /* 实际使用的 APN */
    char     imsi[20];      /* 只用于选 APN/诊断，⛔ 不进日志明文以外的地方 */
    uint32_t redials;       /* 拨号次数（含首次） */
    uint32_t drops;         /* PPP 掉线次数 */
    int64_t  up_since_ms;   /* 本次 up 的时刻（esp_timer，0 = 未 up） */
    int      last_at_rc;    /* 最近一次 AT 命令返回码（诊断用） */
} net_4g_status_t;

/* ---------------------------------------------------------------- 生命周期 */

/** 初始化 UART1 / PPP netif / 事件（幂等；只建资源，不拨号）。 */
esp_err_t net_4g_init(void);

/** 起监管任务：探测模组 → 等注册 → 拨号 → PPP → 断线自动重拨。非阻塞。 */
esp_err_t net_4g_start(void);

/** 读状态快照（任意任务上下文，只读）。 */
void net_4g_get_status(net_4g_status_t *out);

/** 主动重拨（内部自愈用；也可被按键/诊断触发）。 */
void net_4g_reconnect(const char *reason);

/** 上行 up/down 通知（由 wifi_prov.c 注册，转成 GAW01 的 ready/disconnected 回调边）。 */
typedef void (*net_4g_edge_cb_t)(void);
void net_4g_set_edge_cb(net_4g_edge_cb_t on_up, net_4g_edge_cb_t on_down);

/* ---------------------------------------------------------------- AT 会话仲裁 */

/**
 * ★ **唯一的"借用 AT 会话"入口**（喇叭播报用它）。
 *
 * 语义：把 `fn(arg)` 放到**模组任务**上下文里执行，且执行期间**保证处于 AT 命令态**：
 *   · 若当时 PPP 数据面在跑 ⇒ 先停 PPP、`+++` 退回命令态，`fn` 返回后**重新拨号**把
 *     数据面拉起来（⚠️ 这一来一回 ≈ 4–8 s，期间云链路会断开并自动重连）；
 *   · 若当时不在数据面（启动中/已断线）⇒ 直接在命令态执行，不额外拨号。
 *
 * `fn` 内部只许用 `net_4g_at()` 发命令（它已在命令态里）。
 *
 * @param fn          在模组任务上下文执行的函数；返回 0 = 成功
 * @param arg         透传
 * @param timeout_ms  调用方最多等多久（建议 20000–40000；超时返回 ESP_ERR_TIMEOUT）
 */
esp_err_t net_4g_at_window(int (*fn)(void *arg), void *arg, uint32_t timeout_ms);

/**
 * 发一条 AT 命令并等 `OK` / `ERROR`。
 * ⚠️ **只允许在 `net_4g_at_window()` 的 `fn` 里调用**（别的上下文没有串口所有权）。
 *
 * @param cmd        不含 "\r\n" 的命令原文
 * @param out        可选：原始响应（含 URC）落点，用于诊断
 * @param cap        out 容量（0 = 不要响应）
 * @param timeout_ms 等 OK 的上限
 * @return 0 = OK；-1 = ERROR/+CME ERROR；-2 = 超时；-3 = 未在命令态
 */
int net_4g_at(const char *cmd, char *out, size_t cap, uint32_t timeout_ms);

/**
 * 等一条**主动上报（URC）**出现，例如 TTS 播完的 `+CTTS: 0`。
 *
 * 为什么需要它：模组在语音合成期间会把 AT 应答推迟到播完之后，若不等 URC 就发下一条命令，
 * 那条命令会**误把 "OK"（其实是上一条的尾巴）当成自己的成功** ⇒ 状态机错位。
 * 用法：`AT+CTTS=1,...` 成功后调用本函数等 `+CTTS: 0`，再恢复字符集 / 让出 AT 窗口。
 *
 * @param token     要等的字面量（如 "+CTTS: 0"）
 * @param out       可选：命中的原始文本
 * @param timeout_ms 上限（建议 8000–20000）
 * @return 0 = 命中；-1 = 超时；-3 = 未在命令态
 */
int net_4g_wait_token(const char *token, char *out, size_t cap, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* NET_4G_H */
