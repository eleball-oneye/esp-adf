/*
 * gw_announce_local —— 「围栏被解锁」的**本地 I2S 播报**（不经过 A7670E 的 AT+TTS）
 *
 * 🔴 **2026-12-07〔播报抢链路批〕**（用户逐字裁定）：
 *   「播报改走本地音频」
 *
 * 为什么必须换：A7670E 在 PPP 数据态下收不了 AT，而 TTS 是 `AT+CTTS` ⇒ 每次播报都要
 *   `+++` 退回命令态，**整条 4G 数据面中断 15~50 s 再重拨**（实测：拿到 IP 后 1 s 就断）。
 *   表现 = 喇叭响了、云端子设备状态十几秒后才变。本模块把播报搬到 ESP32 侧 I2S，
 *   **完全不占 AT、不断链**。
 *
 * 硬件要求（这块 Waveshare 板 ESP32 侧没有音频输出，A7670E 的喇叭接口是模组自己的）：
 *   · 外接 I2S 功放（如 MAX98357A）＋ 8Ω 喇叭；
 *   · 三根信号线：BCLK / LRCK(WS) / DIN → 三个空闲 GPIO（Kconfig 可配，缺省 4/5/6）；
 *   · 功放 VIN 5V、GND 共地、SD 拉高（或接 GPIO 做静音控制）。
 *
 * 音频内容：`announce_pcm.h` 里内嵌的 16 kHz / 16-bit 单声道 PCM（SAPI 合成「围栏被解锁」，
 *   已裁首尾静音，约 1.2 s）。⛔ 不依赖网络、不依赖模组固件。
 */

#ifndef GW_ANNOUNCE_LOCAL_H
#define GW_ANNOUNCE_LOCAL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>

/** 幂等初始化 I2S（首次播放时自动调用；失败返回 false，后续播放直接失败并记日志）。 */
bool gw_announce_local_start(void);

/** @return true = 本次初始化/播放可用（已配置或在播）。 */
bool gw_announce_local_ready(void);

/**
 * 播放一段内置 PCM（阻塞到写完；约 1.2 s，调用方应在播报任务里调，⛔ 不要在 BLE 回调里调）。
 *
 * @return 0 = 成功；<0 = I2S 不可用/写失败
 */
int gw_announce_local_play(void);

#ifdef __cplusplus
}
#endif

#endif /* GW_ANNOUNCE_LOCAL_H */
