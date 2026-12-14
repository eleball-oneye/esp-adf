/*
 * gw_announce.h —— 床护栏"围栏被解锁"喇叭播报（GAW02 新增功能）
 * =============================================================================
 * 触发口径（用户 2026-12-03 逐字）：
 *   「收到子设备 TLV 数据中 hallstate 从**有磁**变**无磁**时触发喇叭播报"围栏被解锁"」
 *   ⇒ TLV 0x57 HALL_STATE：1 = 有磁/闭合，0 = 无磁/打开（见 oneye_link_adv_v5.h）。
 *   ⇒ 只在 **1 → 0** 的边沿播一次；首帧（还没有"上一次"）**不播**；
 *     同一台设备在去抖窗内重复上报只播一次。
 *
 * 线程模型（与 GAW01 的纪律一致）：
 *   `gw_announce_on_hall()` 跑在 **link-sdk 的 BLE 回调上下文**（不得阻塞 >20 ms）
 *   ⇒ 只做"比较 + 入队"，播报在 `gw_announce` 任务里做（那里可以阻塞几十秒）。
 *
 * 播报路径（硬件决定，见 net_4g.h 头注释）：
 *   喇叭挂在 **A7670E 的模拟音频输出**上，ESP32 没有音频通路 ⇒ 必须让**模组自己播**：
 *   借 `net_4g_at_window()` 拿 AT 会话（数据面在跑时先挂起 PPP、播完再拨回来）。
 *   具体命令按模组固件能力选（Kconfig：TTS / 音频文件 / 两者依次尝试 / 关闭）。
 * =============================================================================
 */
#ifndef GW_ANNOUNCE_H
#define GW_ANNOUNCE_H

#ifdef __cplusplus
extern "C" {
#endif

/** 起播报任务（幂等；⛔ 不建 UART/不拨号，那两件事属于 net_4g）。 */
void gw_announce_start(void);

/**
 * 霍尔状态上报（**BLE 回调上下文**，非阻塞）。
 * @param node 子设备 MAC（做去重/去抖的键）
 * @param hall 0 = 无磁/打开，1 = 有磁/闭合；其它值忽略
 */
void gw_announce_on_hall(const char *node, int hall);

/**
 * 开机自检：在 AT 会话里问一遍模组支持哪些播放命令（字符集/TTS/文件/录音），
 * 把**原始响应**打进串口，供现场判断"这台模组的固件到底会不会说话"。
 * ⚠️ **会真的说一句 "hello"**（TTS 路径）；只在 BENCH_TEST 构建里调用，
 *     ⛔ 不要放进正常启动路径（否则每次开机都会莫名其妙说一句）。
 */
void gw_announce_selftest(void);

/** 直接播一次（诊断/后续云端 command 复用）；返回 0 = 成功。 */
int gw_announce_play(const char *why);

/** 同 [gw_announce_play]，但**念给定文本**（`text` 空 ⇒ 回退编译期默认）。 */
int gw_announce_play_text(const char *why, const char *text);

/**
 * 🔴 **2026-12-07〔云端联动命令批〕**：**云端命令触发的一次播报**（非阻塞，只入队）。
 *
 * <p>与 [gw_announce_on_hall] 的区别：本函数**不做** 1→0 边沿判断（触发条件由云端规则
 * 引擎判定），只把"播一次"排进播报任务；可在 MQTT 回调上下文安全调用。
 *
 * @param why 触发来源（只进日志，如 `cloud-command`）
 * @return 0 = 已入队；<0 = 播报任务未起/队列满
 */
int gw_announce_request(const char *why);

/**
 * 🔴 **2026-12-14〔TTS 自定义文本批〕**：云端命令自带文本的一次播报（非阻塞，只入队）。
 *
 * <p>为什么加：`announce` 服务的 `params.text` 是**用户在 App 里填的**（≤64 字），
 * 固件不能只念编译期常量 `CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT` —— 那样"自定义文本"就是假的。
 * 本函数把文本随队列一起交给播报任务，由 TTS（`AT+CTTS`，UCS2 十六进制）念出来。
 *
 * @param why  触发来源（只进日志）
 * @param text UTF-8 文本；NULL/空串 ⇒ 回退到 `CONFIG_ONEYE_GAW02_ANNOUNCE_TEXT`
 * @return 0 = 已入队；<0 = 播报任务未起/队列满
 */
int gw_announce_request_text(const char *why, const char *text);

/**
 * 台面自检（`CONFIG_ONEYE_GAW02_ANNOUNCE_BENCH_TEST=y` 时由 app_main 调）：
 * 开机 15 s 后在**命令态**跑一遍 `AT+CTTS=?` / `AT+CAUDPLAY=?` 并**真播一次**。
 * ⚠️ 量产必须关：没有 SIM/没上云时它也会让喇叭说话。
 */
void gw_announce_bench_start(void);

#ifdef __cplusplus
}
#endif

#endif /* GW_ANNOUNCE_H */
