/*
 * bedrail-GAW01 —— 床护栏传感器广播接收（v5 TLV）
 *
 * 与 gw_child.c 的分工：
 *   - gw_child 负责「连接式」子设备（T31 那套：连上后读 TLV）与云事件出口；
 *   - 本模块负责「纯广播式」传感器（PB-03F 床护栏）：只在 BLE 扫描报告里解析 v5 TLV，
 *     然后把一帧 `sub.telemetry` 交给 gw_child 的事件出口上报。
 *
 * 身份口径：`node` = 传感器 **MAC**（小写六段）；`model` 由 MODEL_ID 映射；⛔ 不用 SN。
 */
#ifndef GW_ADV_H
#define GW_ADV_H

#ifdef __cplusplus
extern "C" {
#endif

/** 注册 v5 广播回调（幂等；在 oneye_link_start() 之后调用）。 */
void gw_adv_start(void);

/**
 * 🔴 **2026-12-07〔播报抢链路 · 子设备状态迟到批〕**：**立刻**把本窗口待发的批量遥测发出去。
 *
 * <p>为什么必须有它：喇叭播报（TTS）走 AT 命令，而 A7670E 在 PPP 数据态下不能收 AT ⇒
 * 每次播报都要 `+++` 退回命令态、**整条 4G 链路中断约 15~20 s 再重拨**。
 * 若播报发生在批量窗口（500 ms）之前，那一帧"霍尔=0"就会被压在断链窗口里，
 * 表现 = 喇叭响了、云端状态十几秒后才变（实测日志：拿到 IP 后 1 s 就下发 `+++`）。
 *
 * <p>调用点：`net_4g.c` 的 `ppp_teardown_and_escape()` **入口**（所有退链路路径都经过它）
 * ⇒ 先把待发遥测交给 SDK 事件队列，再断链，尽量不让状态卡在断链窗口里。
 */
void gw_adv_flush_now(void);

#ifdef __cplusplus
}
#endif

#endif /* GW_ADV_H */
