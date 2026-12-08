/*
 * camera_lan.h —— GAW02 板载摄像头局域网取流（SoftAP + MJPEG/JPEG HTTP）
 *
 * 边界（与云端设备面无关）：
 *   · 本模块只服务**局域网预览**（手机连设备 SoftAP 后取流），不改云端 topic/影子/能力位；
 *   · 不参与云端公网取流（本期不做，规划见 docs/Iot-platform/摄像头局域网取流与云端规划.md）。
 *
 * 线程：`camera_lan_start()` 只创建任务，立即返回；任务先把 AP 起起来，
 * 摄像头 + httpd 由 Wi-Fi 事件按需启动（手机连上才起，断开即停）。
 */

#ifndef CAMERA_LAN_H
#define CAMERA_LAN_H

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 启动局域网预览面（幂等：重复调用只创建一次任务）。 */
esp_err_t camera_lan_start(void);

/** 是否已就绪（AP + 摄像头 + HTTP 均成功）——仅供串口/诊断用。 */
bool camera_lan_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* CAMERA_LAN_H */
