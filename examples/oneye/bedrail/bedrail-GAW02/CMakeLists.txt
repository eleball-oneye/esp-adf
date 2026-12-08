# =============================================================================
# bedrail/GAW02 —— 床护栏网关例程（微雪 ESP32-S3-A7670E-4G，COM11）
#
#   定位（与 GAW01 的差异，见 README §1）：
#     · 上行：Wi-Fi → **4G（A7670E，AT + PPPoS）** —— 解除 BLE/Wi-Fi 共存竞争；
#     · 新增：子设备 TLV 0x57 由「有磁」变「无磁」时，喇叭播报「围栏被解锁」；
#     · 其余（BLE 中心接子设备 / child.pair / sub.* 上报 / 影子 / creds 分区）**复用 GAW01**。
#
# 两个组件（**按路径**挂，不是注册表组件；本工程 `managed_components/` 恒为空）：
#   · oneye-link-sdk  —— BLE 中心接入（网关用）
#   · oneye-dev-sdk   —— 云链路 / 影子 / creds 分区
#
# ⛔ 本工程**不 include ADF**（与 GAW01 同口径）：零音频依赖（喇叭由 4G 模组自己播）。
#
# 构建（ESP-IDF 5.5.5）：
#   set ADF_PATH=<repo>/embedded/esp-adf
#   idf.py set-target esp32s3
#   idf.py build
#   idf.py -p COM11 -b 460800 flash monitor
# =============================================================================
cmake_minimum_required(VERSION 3.16)

# ★ 组件根目录：优先 ADF_PATH（本仓约定），否则按相对路径 ../../../../ 定位。
if(DEFINED ENV{ADF_PATH})
    set(_oneye_root "$ENV{ADF_PATH}")
else()
    get_filename_component(_oneye_root "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
endif()

set(_oneye_link_dir    "${_oneye_root}/components/oneye-link-sdk")
set(_oneye_dev_sdk_dir "${_oneye_root}/components/oneye-dev-sdk")

if(NOT EXISTS "${_oneye_link_dir}/CMakeLists.txt")
    message(FATAL_ERROR
        "找不到 oneye-link-sdk：${_oneye_link_dir}\n"
        "  → 请设置 ADF_PATH=<repo>/embedded/esp-adf，或确认组件目录存在。")
endif()
if(NOT EXISTS "${_oneye_dev_sdk_dir}/CMakeLists.txt")
    message(FATAL_ERROR
        "找不到 oneye-dev-sdk：${_oneye_dev_sdk_dir}\n"
        "  → 甲型网关要用 creds 分区凭据 + 影子/status 面上云，缺该组件无法构建。")
endif()

list(APPEND EXTRA_COMPONENT_DIRS "${_oneye_link_dir}" "${_oneye_dev_sdk_dir}")

# =============================================================================
# 缺省叠加板级链（16 MB flash / 自定义分区表 / Octal PSRAM / 4G 内存口径）
#
# ⚠️ IDF 5.x **不会**自动把 `sdkconfig.defaults.<target>` 加进 SDKCONFIG_DEFAULTS
#    ⇒ 只写 sdkconfig.defaults 会掉回 2 MB flash 且没有 creds 分区（甲型读不到凭据）。
#    这里给出**可被 -D 覆盖**的缺省链。
# =============================================================================
if(NOT SDKCONFIG_DEFAULTS)
    set(_oneye_target "$ENV{IDF_TARGET}")
    if(_oneye_target STREQUAL "")
        set(_oneye_target "esp32s3")
    endif()
    set(SDKCONFIG_DEFAULTS
        "sdkconfig.defaults;sdkconfig.defaults.${_oneye_target};sdkconfig.defaults.${_oneye_target}.mem")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(bedrail_GAW02)

# =============================================================================
# MQTT 收发缓冲注入（与 GAW01 逐字同口径，⛔ 不改 SDK 源码）
#
# `components/oneye-dev-sdk/src/internal/oneye_mqtt.c` 里两处 `#ifndef` 守卫缺省
# RX = 65568 B / TXQ = 16384 B —— 本板按 GAW01 的实测口径取 2048 / 4096（键在
# main/Kconfig.projbuild，唯一事实源）。
# ⚠️ 目标名写错必须构建期失败（⛔ 不 `if(TARGET)` 静默跳过）。
# =============================================================================
if(NOT TARGET __idf_oneye-dev-sdk)
    message(FATAL_ERROR
        "找不到 SDK 组件目标 `__idf_oneye-dev-sdk` ⇒ MQTT RX/TXQ 编译定义注入点失效。\n"
        "  检查 EXTRA_COMPONENT_DIRS 是否仍把 oneye-dev-sdk 作为组件挂上。")
endif()
target_compile_definitions(__idf_oneye-dev-sdk PRIVATE
    ONEYE_MQTT_RX_BUF_BYTES=${CONFIG_ONEYE_FW_MQTT_RX_BUF_BYTES}
    ONEYE_MQTT_TXQ_BYTES=${CONFIG_ONEYE_FW_MQTT_TXQ_BYTES}
    ONEYE_MQTT_SEND_FAIL_LIMIT=${CONFIG_ONEYE_FW_MQTT_SEND_FAIL_LIMIT}
    ONEYE_MQTT_RETRY_BASE_MS=${CONFIG_ONEYE_FW_MQTT_RETRY_BASE_MS})
message(STATUS "bedrail_GAW02: MQTT RX=${CONFIG_ONEYE_FW_MQTT_RX_BUF_BYTES} B / "
               "TXQ=${CONFIG_ONEYE_FW_MQTT_TXQ_BYTES} B（注入 oneye-dev-sdk；⛔ 未改 SDK 源码）")
message(STATUS "bedrail_GAW02: 上行 = 4G（A7670E）；摄像头局域网预览 = SoftAP（可选，CONFIG_ONEYE_GAW02_CAM_ENABLE）")

# =============================================================================
# 4G 上行：Project Configuration 里必须开着 lwIP PPP（否则 esp_netif_ppp 编不出来）
# ⚠️ 构建期硬检查 —— 配置掉了要在 configure 阶段就说清楚，而不是编到一半报符号缺失。
# =============================================================================
if(NOT CONFIG_LWIP_PPP_SUPPORT)
    message(FATAL_ERROR
        "CONFIG_LWIP_PPP_SUPPORT 未开启 ⇒ 4G 的 PPPoS 无法工作。\n"
        "  修复：确认 sdkconfig.defaults 里有 `CONFIG_LWIP_PPP_SUPPORT=y`，并删除旧 sdkconfig 重建。")
endif()
