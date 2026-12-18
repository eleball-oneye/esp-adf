# =============================================================================
# bedrail-GAW02 · main 组件
#
# 与 GAW01 的差异（逐条）：
#   ＋ net_4g.c        4G 上行（A7670E：AT 状态机 + PPPoS + AT 会话仲裁）
#   ＋ gw_announce.c   霍尔 1→0 → 喇叭播报「围栏被解锁」
#   ↻ wifi_prov.c      **重写为 4G 版**（同名 API：收敛点契约不变）
#   － wifi_prov（原 Wi-Fi 生命周期版）/ board_lcd.c / board_key.c / t31_sim.c /
#     gnss_atgm336x.c —— 本板没有屏/AD-C 按键/GNSS 子设备角色，且上行不再是 Wi-Fi
#   ＝ main.c / gw_adv.c / gw_child.c / wifi_prov_ble.c / adv_identity.c /
#     prov_identity.c / ble_sig_material.c / sntp_boot.c —— 业务逻辑复用
#
# ⛔ 不加 EMBED_TXTFILES/EMBED_FILES：甲型一机一密材料只来自 creds 分区。
# =============================================================================
idf_component_register(
    SRCS "main.c"
         "net_4g.c"
         "gw_announce.c"
         "gw_announce_local.c"
         "gw_adv.c"
         "gw_child.c"
         "wifi_prov.c"
         "wifi_prov_ble.c"
         "adv_identity.c"
         "prov_identity.c"
         "ble_sig_material.c"
         "sntp_boot.c"
         "camera_lan.c"
         "preview_mode.c"
         "preview_wake.c"
    INCLUDE_DIRS "."
    REQUIRES oneye_link_sdk
             oneye_dev_sdk
             esp_netif
             esp_event
             nvs_flash
             mbedtls
             json
             bt
             driver
             esp_timer
             esp_coex
             esp_partition
             lwip
             esp_wifi
             esp_http_server
             esp_mm
             esp32-camera)
