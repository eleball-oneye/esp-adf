#include "ble_mouse.h"

#include <string.h>

#include "esp_log.h"
#include "esp_hidd.h"

#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "services/bas/ble_svc_bas.h"
#include "host/ble_store.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
extern void ble_store_config_init(void);
extern int ble_store_clear(void);

static const char *TAG = "ble_mouse";

/* Standard HOGP mouse report map (ESP-IDF esp_hid_device example). */
static const uint8_t s_report_map[] = {0x05, 0x01,                    // USAGE_PAGE (Generic Desktop)
    0x09, 0x02,                    // USAGE (Mouse)
    0xa1, 0x01,                    // COLLECTION (Application)

    0x09, 0x01,                    //   USAGE (Pointer)
    0xa1, 0x00,                    //   COLLECTION (Physical)

    0x05, 0x09,                    //     USAGE_PAGE (Button)
    0x19, 0x01,                    //     USAGE_MINIMUM (Button 1)
    0x29, 0x03,                    //     USAGE_MAXIMUM (Button 3)
    0x15, 0x00,                    //     LOGICAL_MINIMUM (0)
    0x25, 0x01,                    //     LOGICAL_MAXIMUM (1)
    0x95, 0x03,                    //     REPORT_COUNT (3)
    0x75, 0x01,                    //     REPORT_SIZE (1)
    0x81, 0x02,                    //     INPUT (Data,Var,Abs)
    0x95, 0x01,                    //     REPORT_COUNT (1)
    0x75, 0x05,                    //     REPORT_SIZE (5)
    0x81, 0x03,                    //     INPUT (Cnst,Var,Abs)

    0x05, 0x01,                    //     USAGE_PAGE (Generic Desktop)
    0x09, 0x30,                    //     USAGE (X)
    0x09, 0x31,                    //     USAGE (Y)
    0x09, 0x38,                    //     USAGE (Wheel)
    0x15, 0x81,                    //     LOGICAL_MINIMUM (-127)
    0x25, 0x7f,                    //     LOGICAL_MAXIMUM (127)
    0x75, 0x08,                    //     REPORT_SIZE (8)
    0x95, 0x03,                    //     REPORT_COUNT (3)
    0x81, 0x06,                    //     INPUT (Data,Var,Rel)

    0xc0,                          //   END_COLLECTION
    0xc0                           // END_COLLECTION
};

static esp_hid_raw_report_map_t s_report_maps[] = {
    { .data = s_report_map, .len = sizeof(s_report_map) },
};

static esp_hid_device_config_t s_hid_config = {
    .vendor_id = 0x16C0,
    .product_id = 0x05DF,
    .version = 0x0100,
    .device_name = "clawbot-mouse",
    .manufacturer_name = "clawbot",
    .serial_number = "0001",
    .report_maps = s_report_maps,
    .report_maps_len = 1,
};

static ble_mouse_callbacks_t s_cb;
static esp_hidd_dev_t *s_hid_dev;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static int s_last_reason = -1;
static uint8_t s_own_addr_type;
static ble_uuid16_t s_hid_uuid = BLE_UUID16_INIT(0x1812);


/* ---- vendor config service 0xFFF0 / 0xFFF1 (app -> firmware) ---- */
static uint16_t s_gain_x10 = 10;
static uint8_t s_action;

static void cfg_load(void)
{
    nvs_handle_t h;
    if (nvs_open("clawbot", NVS_READONLY, &h) == ESP_OK) {
        uint16_t g = 0;
        uint8_t a = 0;
        if (nvs_get_u16(h, "gain", &g) == ESP_OK && g >= 5 && g <= 100) s_gain_x10 = g;
        if (nvs_get_u8(h, "action", &a) == ESP_OK) s_action = a;
        nvs_close(h);
    }
}

static void cfg_save(void)
{
    nvs_handle_t h;
    if (nvs_open("clawbot", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u16(h, "gain", s_gain_x10);
        nvs_set_u8(h, "action", s_action);
        nvs_commit(h);
        nvs_close(h);
    }
}

uint16_t ble_mouse_get_gain_x10(void) { return s_gain_x10; }
uint8_t ble_mouse_get_action(void) { return s_action; }

static int cfg_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn; (void)attr; (void)arg;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t out[3] = { (uint8_t)(s_gain_x10 & 0xff), (uint8_t)(s_gain_x10 >> 8), s_action };
        return os_mbuf_append(ctxt->om, out, sizeof(out)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t buf[8];
    if (len > sizeof(buf)) len = sizeof(buf);
    if (os_mbuf_copydata(ctxt->om, 0, len, buf) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (len >= 3 && buf[0] == 0x01) {
        s_gain_x10 = (uint16_t)(buf[1] | (buf[2] << 8));
    } else if (len >= 2 && buf[0] == 0x02) {
        s_action = buf[1];
    } else {
        return BLE_ATT_ERR_UNLIKELY;
    }
    cfg_save();
    ESP_LOGI(TAG, "cfg gain=%u action=%u (saved)", s_gain_x10, s_action);
    if (s_cb.on_config) s_cb.on_config(s_gain_x10, s_action);
    return 0;
}



static const struct ble_gatt_svc_def s_vendor_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0xFFF0),
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = BLE_UUID16_DECLARE(0xFFF1), .access_cb = cfg_access,
              .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
            { 0 }
        }
    },
    { 0 }
};

static void advertise(void);
static void hidd_event(void *handler_args, esp_event_base_t base, int32_t id, void *event_data);
static int gap_event(struct ble_gap_event *event, void *arg);

static void advertise(void)
{
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &s_hid_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.appearance = 0x03C2;
    fields.appearance_is_present = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc) ESP_LOGE(TAG, "adv fields rc=%d", rc);

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.name = (uint8_t *)"clawbot-mouse";
    rsp.name_len = strlen("clawbot-mouse");
    rsp.name_is_complete = 1;
    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc) ESP_LOGE(TAG, "rsp fields rc=%d", rc);

    struct ble_gap_adv_params params;
    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = 0x20;
    params.itvl_max = 0x30;
    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(TAG, "adv start rc=%d", rc);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn = event->connect.conn_handle;
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(s_conn, &d) == 0) {
                ESP_LOGW(TAG, "peer %02x:%02x:%02x:%02x:%02x:%02x bonded=%d",
                         d.peer_id_addr.val[5], d.peer_id_addr.val[4], d.peer_id_addr.val[3],
                         d.peer_id_addr.val[2], d.peer_id_addr.val[1], d.peer_id_addr.val[0],
                         d.sec_state.bonded);
            }
        } else {
            advertise();
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        s_last_reason = event->disconnect.reason;
        ESP_LOGW(TAG, "disconnect reason=%d", event->disconnect.reason);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        advertise();
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status != 0) {
            /* Stale bond (host deleted its keys): drop it so the next
               connection can pair from scratch. */
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &d) == 0) {
                ble_store_util_delete_peer(&d.peer_id_addr);
                ESP_LOGW(TAG, "enc failed %d, bond deleted", event->enc_change.status);
            }
            ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_AUTH_FAIL);
        }
        return 0;
    default:
        return 0;
    }
}

static void hidd_event(void *handler_args, esp_event_base_t base, int32_t id, void *event_data)
{
    (void)handler_args; (void)base; (void)event_data;
    switch ((esp_hidd_event_t)id) {
    case ESP_HIDD_CONNECT_EVENT:
        esp_hidd_dev_battery_set(s_hid_dev, 100);
        if (s_cb.on_connect) s_cb.on_connect(true);
        break;
    case ESP_HIDD_DISCONNECT_EVENT:
        if (s_cb.on_connect) s_cb.on_connect(false);
        advertise();
        break;
    default:
        break;
    }
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ensure addr rc=%d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "infer addr rc=%d", rc);
        return;
    }
    advertise();
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_mouse_init(ble_mouse_callbacks_t cb)
{
    s_cb = cb;
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble init err=%d", err);
        return;
    }
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;

    ble_store_config_init();
    cfg_load();

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_bas_init();
    ble_svc_bas_battery_level_set(100);
    ble_svc_gap_device_name_set("clawbot-mouse");
    ble_svc_gap_device_appearance_set(0x03C2);

    if (ble_gatts_count_cfg(s_vendor_svcs) == 0) {
        int vrc = ble_gatts_add_svcs(s_vendor_svcs);
        ESP_LOGI(TAG, "vendor svc rc=%d", vrc);
    }
    esp_err_t herr = esp_hidd_dev_init(&s_hid_config, ESP_HID_TRANSPORT_BLE, hidd_event, &s_hid_dev);
    ESP_LOGI(TAG, "esp_hidd init=%d", herr);
    ble_uuid16_t u1 = BLE_UUID16_INIT(0x1812), u2 = BLE_UUID16_INIT(0xFFF0);
    uint16_t v1 = 0, v2 = 0;
    int q1 = ble_gatts_find_svc(&u1.u, &v1);
    int q2 = ble_gatts_find_svc(&u2.u, &v2);
    ESP_LOGI(TAG, "svc 1812=%u(rc=%d) FFF0=%u(rc=%d)", v1, q1, v2, q2);

    nimble_port_freertos_init(host_task);
}

void ble_mouse_poll_link(void)
{
    if (s_conn == BLE_HS_CONN_HANDLE_NONE) return;
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(s_conn, &d) != 0) {
        ESP_LOGW(TAG, "link lost, re-advertising");
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        if (s_cb.on_connect) s_cb.on_connect(false);
        advertise();
    }
}

bool ble_mouse_connected(void)
{
    return s_conn != BLE_HS_CONN_HANDLE_NONE;
}

void ble_mouse_send(uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel)
{
    if (!s_hid_dev) return;
    uint8_t buf[4] = { buttons, (uint8_t)(int8_t)dx, (uint8_t)(int8_t)dy, (uint8_t)wheel };
    esp_hidd_dev_input_set(s_hid_dev, 0, 0, buf, sizeof(buf));
}

int ble_mouse_last_disconnect_reason(void) { return s_last_reason; }

void ble_mouse_drop_link(void)
{
    int rc = BLE_HS_ENOTCONN;
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        rc = ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    ESP_LOGW(TAG, "drop: conn=%u terminate_rc=%d", s_conn, rc);
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    ble_gap_adv_stop();
    ble_store_clear();          /* forget bonds so the host can pair fresh */
    advertise();
    ESP_LOGW(TAG, "link dropped, bonds cleared, advertising");
}

void ble_mouse_forget_bonds(void)
{
    ble_store_clear();
    ESP_LOGW(TAG, "bonds cleared");
}

void ble_mouse_set_battery(uint8_t level)
{
    /* No battery / USB powered reads 0: report full instead of 0. */
    if (level == 0) level = 100;
    if (s_hid_dev) esp_hidd_dev_battery_set(s_hid_dev, level);
}
void ble_mouse_stop_advertising(void) { ble_gap_adv_stop(); }
void ble_mouse_start_advertising(void) { advertise(); }
