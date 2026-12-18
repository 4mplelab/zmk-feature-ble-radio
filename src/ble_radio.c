// SPDX-License-Identifier: MIT
//
// zmk-feature-ble-radio: the keyboard's BLE name, its transmit power, and how strong each link is.
//
// Custom settings, namespace "simplelab__ble_radio" (reading is free, writing needs Studio unlock):
//   name          string  the name hosts see when pairing (central only). Empty: the build's
//                         CONFIG_BT_DEVICE_NAME. At most CONFIG_BT_DEVICE_NAME_MAX bytes (UTF-8).
//   tx_power_dbm  int32   this half's transmit power, CONFIG_ZMK_BLE_RADIO_TX_POWER_MIN up to the
//                         build's CONFIG_BT_CTLR_TX_PWR_DBM (also the default). The controller uses
//                         the nearest level at or below it. Applied to advertising, scanning and
//                         every connection, at once and on each new connection.
//
// Studio subsystem "simplelab__ble_radio" (central): request payload, byte 0 = operation.
//   1  links: response = 1 (version), count, then per link 4 bytes:
//        kind      0 a host (this keyboard is its peripheral), 1 the split peripheral (another half)
//        rssi      int8 dBm as heard here, 127 when it could not be read
//        tx        int8 dBm this half transmits with on the link (the setting, after flooring)
//        profile   the BLE profile index of a host, 255 otherwise
//      Measured on the central: both directions of a link are about as strong, so one side is enough.

#include <stdio.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>

#include <zmk/ble.h>
#include <zmk/event_manager.h>
#include <cormoran/zmk/custom_settings.h>

LOG_MODULE_REGISTER(zmk_ble_radio, CONFIG_ZMK_LOG_LEVEL);

#define SUBSYSTEM "simplelab__ble_radio"
#define IS_CENTRAL (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

#define TX_MAX CONFIG_BT_CTLR_TX_PWR_DBM
#define RSSI_UNKNOWN 127

ZMK_CUSTOM_SETTING_DEFINE(ble_radio_tx_power, SUBSYSTEM, "tx_power_dbm",
                          ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, ZMK_CUSTOM_SETTING_VALUE_INT32(TX_MAX),
                          ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,
                          ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE, ZMK_CUSTOM_SETTING_PERMISSION_SECURE,
                          ZMK_CUSTOM_SETTING_RANGE_INT32(CONFIG_ZMK_BLE_RADIO_TX_POWER_MIN, TX_MAX));

#if IS_CENTRAL
ZMK_CUSTOM_SETTING_DEFINE(ble_radio_name, SUBSYSTEM, "name", ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING,
                          ZMK_CUSTOM_SETTING_VALUE_STRING(""),
                          ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PERSONAL,
                          ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE, ZMK_CUSTOM_SETTING_PERMISSION_SECURE,
                          ZMK_CUSTOM_SETTING_NO_CONSTRAINT);
#endif

/* ---- Transmit power ---- */

/* The level last applied (after the controller's flooring), for the links answer. */
static int8_t applied_tx = TX_MAX;

static int8_t tx_setting(void) {
    int32_t dbm;

    if (zmk_custom_setting_get_int32(&ble_radio_tx_power, &dbm) != 0 ||
        dbm < CONFIG_ZMK_BLE_RADIO_TX_POWER_MIN || dbm > TX_MAX) {
        return TX_MAX;
    }
    return dbm;
}

static int write_tx(uint8_t handle_type, uint16_t handle, int8_t dbm) {
    struct bt_hci_cp_vs_write_tx_power_level *cp;
    struct net_buf *buf, *rsp = NULL;

    buf = bt_hci_cmd_create(BT_HCI_OP_VS_WRITE_TX_POWER_LEVEL, sizeof(*cp));
    if (!buf) {
        return -ENOBUFS;
    }
    cp = net_buf_add(buf, sizeof(*cp));
    cp->handle_type = handle_type;
    cp->handle = sys_cpu_to_le16(handle);
    cp->tx_power_level = dbm;

    int err = bt_hci_cmd_send_sync(BT_HCI_OP_VS_WRITE_TX_POWER_LEVEL, buf, &rsp);
    if (!err && rsp) {
        const struct bt_hci_rp_vs_write_tx_power_level *rp = (void *)rsp->data;
        applied_tx = rp->selected_tx_power;
    }
    if (rsp) {
        net_buf_unref(rsp);
    }
    return err;
}

static void apply_tx_conn(struct bt_conn *conn, void *data) {
    uint16_t handle;
    struct bt_conn_info info;

    if (bt_conn_get_info(conn, &info) || info.state != BT_CONN_STATE_CONNECTED ||
        bt_hci_get_conn_handle(conn, &handle)) {
        return;
    }
    int err = write_tx(BT_HCI_VS_LL_HANDLE_TYPE_CONN, handle, *(int8_t *)data);
    if (err) {
        LOG_WRN("TX power on connection %u: %d", handle, err);
    }
}

/* Advertising and scanning keep their level; connections start at the build's default. */
static void apply_tx_work_handler(struct k_work *work) {
    int8_t dbm = tx_setting();

    write_tx(BT_HCI_VS_LL_HANDLE_TYPE_ADV, 0, dbm);
#if IS_ENABLED(CONFIG_BT_OBSERVER)
    write_tx(BT_HCI_VS_LL_HANDLE_TYPE_SCAN, 0, dbm);
#endif
    bt_conn_foreach(BT_CONN_TYPE_LE, apply_tx_conn, &dbm);
    LOG_INF("TX power %d dBm (applied %d dBm)", dbm, applied_tx);
}

/* HCI commands are sent from the system work queue, not from the Bluetooth callbacks. */
static K_WORK_DELAYABLE_DEFINE(apply_tx_work, apply_tx_work_handler);

static void connected(struct bt_conn *conn, uint8_t err) {
    if (!err) {
        k_work_reschedule(&apply_tx_work, K_MSEC(50));
    }
}

BT_CONN_CB_DEFINE(ble_radio_conn_cb) = {
    .connected = connected,
};

/* ---- Name ---- */

#if IS_CENTRAL
static void apply_name(void) {
    char name[CONFIG_BT_DEVICE_NAME_MAX + 1];
    struct zmk_custom_setting_value value;

    if (zmk_custom_setting_read(&ble_radio_name, &value) != 0 ||
        value.type != ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING || value.size == 0 ||
        value.size > CONFIG_BT_DEVICE_NAME_MAX) {
        strncpy(name, CONFIG_BT_DEVICE_NAME, sizeof(name) - 1);
        name[sizeof(name) - 1] = '\0';
    } else {
        memcpy(name, value.string_value, value.size);
        name[value.size] = '\0';
    }
    if (strcmp(name, bt_get_name()) == 0) {
        return;
    }
    int err = zmk_ble_set_device_name(name);
    if (err) {
        LOG_ERR("Could not set the name (%d)", err);
    }
}

static void apply_name_work_handler(struct k_work *work) { apply_name(); }
static K_WORK_DEFINE(apply_name_work, apply_name_work_handler);
#endif

static int ble_radio_listener(const zmk_event_t *eh) {
    const struct zmk_custom_setting_changed *changed = as_zmk_custom_setting_changed(eh);
    bool all = as_zmk_custom_settings_initialized(eh) != NULL;

    if (all || (changed && changed->setting == &ble_radio_tx_power)) {
        k_work_reschedule(&apply_tx_work, K_NO_WAIT);
    }
#if IS_CENTRAL
    if (all || (changed && changed->setting == &ble_radio_name)) {
        k_work_submit(&apply_name_work);
    }
#endif
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(ble_radio, ble_radio_listener);
ZMK_SUBSCRIPTION(ble_radio, zmk_custom_settings_initialized);
ZMK_SUBSCRIPTION(ble_radio, zmk_custom_setting_changed);

/* ---- Link strength (Studio subsystem, central) ---- */

#if IS_CENTRAL && IS_ENABLED(CONFIG_ZMK_CUSTOM_SETTINGS_STUDIO_RPC)
#include <zmk/studio/custom.h>
#include <pb_encode.h>

#define OP_LINKS 1
#define MAX_LINKS 8

static int8_t read_rssi(uint16_t handle) {
    struct bt_hci_cp_read_rssi *cp;
    struct net_buf *buf, *rsp = NULL;
    int8_t rssi = RSSI_UNKNOWN;

    buf = bt_hci_cmd_create(BT_HCI_OP_READ_RSSI, sizeof(*cp));
    if (!buf) {
        return rssi;
    }
    cp = net_buf_add(buf, sizeof(*cp));
    cp->handle = sys_cpu_to_le16(handle);
    if (bt_hci_cmd_send_sync(BT_HCI_OP_READ_RSSI, buf, &rsp) == 0 && rsp) {
        const struct bt_hci_rp_read_rssi *rp = (void *)rsp->data;
        if (rp->status == 0) {
            rssi = rp->rssi;
        }
    }
    if (rsp) {
        net_buf_unref(rsp);
    }
    return rssi;
}

static uint8_t links_response[2 + 4 * MAX_LINKS];
static size_t links_size;

static void add_link(struct bt_conn *conn, void *data) {
    struct bt_conn_info info;
    uint16_t handle;
    uint8_t *count = &links_response[1];

    if (*count >= MAX_LINKS || bt_conn_get_info(conn, &info) ||
        info.state != BT_CONN_STATE_CONNECTED || bt_hci_get_conn_handle(conn, &handle)) {
        return;
    }
    /* This keyboard is a host's peripheral; it is the central of its other halves. */
    const bool host = info.role == BT_CONN_ROLE_PERIPHERAL;
    const int profile = host ? zmk_ble_profile_index(info.le.dst) : -1;
    uint8_t *at = &links_response[2 + 4 * *count];

    at[0] = host ? 0 : 1;
    at[1] = (uint8_t)read_rssi(handle);
    at[2] = (uint8_t)applied_tx;
    at[3] = profile >= 0 ? profile : 255;
    (*count)++;
}

static bool encode_links(pb_ostream_t *stream, const pb_field_t *field, void *const *arg) {
    return pb_encode_tag_for_field(stream, field) &&
           pb_encode_string(stream, links_response, links_size);
}

static bool ble_radio_rpc_handle_request(const zmk_custom_CallRequest *request,
                                         pb_callback_t *encode_response) {
    if (request->payload.size < 1 || request->payload.bytes[0] != OP_LINKS) {
        return false;
    }
    links_response[0] = 1;
    links_response[1] = 0;
    bt_conn_foreach(BT_CONN_TYPE_LE, add_link, NULL);
    links_size = 2 + 4 * links_response[1];
    encode_response->funcs.encode = encode_links;
    encode_response->arg = NULL;
    return true;
}

static struct zmk_rpc_custom_subsystem_meta ble_radio_subsystem_meta = {
    .security = ZMK_STUDIO_RPC_HANDLER_UNSECURED,
};

ZMK_RPC_CUSTOM_SUBSYSTEM(simplelab__ble_radio, &ble_radio_subsystem_meta,
                         ble_radio_rpc_handle_request);
#endif
