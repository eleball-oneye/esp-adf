#ifndef PREVIEW_MODE_H
#define PREVIEW_MODE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 预览模式一次性标志：常态 false（BLE+云），true 时只起 AP+camera。 */
bool preview_mode_get(void);
void preview_mode_set(bool on);

#ifdef __cplusplus
}
#endif

#endif
