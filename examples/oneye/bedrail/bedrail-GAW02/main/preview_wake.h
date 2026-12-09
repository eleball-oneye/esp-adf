#ifndef PREVIEW_WAKE_H
#define PREVIEW_WAKE_H

#ifdef __cplusplus
extern "C" {
#endif

/** 轻量 BLE 扫描：只收 OY manufacturer data 的 7F 01 01，命中即重启进预览。 */
void preview_wake_start(void);

#ifdef __cplusplus
}
#endif

#endif
