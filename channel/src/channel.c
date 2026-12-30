/*
 * SPDX-License-Identifier: MIT
 *
 * Tells the computer the active layers and the keys that are down. The reports are described in ../README.md.
 *
 * Events only mark that there is something to send. The low priority queue looks at the state and sends it, so that
 * typing never waits for this.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/class/hid.h>

#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>
#include <zmk/workqueue.h>

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define REPORT_ID 0x10
#define VERSION 1
#define BODY_SIZE 15 /* and the id makes 16: what fits in one USB packet */
#define MAX_KEYS 64

BUILD_ASSERT(ZMK_KEYMAP_LEN <= MAX_KEYS, "The report has no room for so many keys");

struct state_body {
    uint8_t version;
    uint8_t layers[4];
    uint8_t keys[MAX_KEYS / 8];
    uint8_t modifiers;
    uint8_t reserved;
} __packed;

struct ask_body {
    uint8_t version;
    uint8_t listen;
} __packed;

BUILD_ASSERT(sizeof(struct state_body) == BODY_SIZE);

static const uint8_t report_desc[] = {
    HID_ITEM(HID_ITEM_TAG_USAGE_PAGE, HID_ITEM_TYPE_GLOBAL, 2), 0x42, 0xFF,
    HID_USAGE(0x01),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
    HID_REPORT_ID(REPORT_ID),
    HID_LOGICAL_MIN8(0x00),
    HID_LOGICAL_MAX16(0xFF, 0x00),
    HID_REPORT_SIZE(8),
    HID_REPORT_COUNT(BODY_SIZE),
    HID_USAGE(0x02),
    HID_INPUT(0x02), /* data, variable, absolute */
    HID_USAGE(0x03),
    HID_OUTPUT(0x02),
    HID_END_COLLECTION,
};

static ATOMIC_DEFINE(keys_down, MAX_KEYS);

/* For each place where the keys can go: when it last asked, in milliseconds, or 0 if it is not listening. */
static atomic_t asked_at[ZMK_ENDPOINT_COUNT];
static atomic_t answer_due;

static void send_work_cb(struct k_work *work);
static K_WORK_DEFINE(send_work, send_work_cb);

static void send_soon(void) { k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &send_work); }

static void asked(struct zmk_endpoint_instance endpoint, const uint8_t *data, size_t len) {
    const struct ask_body *ask = (const struct ask_body *)data;

    if (len < sizeof(*ask) || ask->version != VERSION) {
        return;
    }

    /* The | 1 is because 0 means that nobody listens. */
    atomic_set(&asked_at[zmk_endpoint_instance_to_index(endpoint)],
               ask->listen ? (atomic_val_t)(k_uptime_get_32() | 1) : 0);
    atomic_set(&answer_due, 1);
    send_soon();
}

static bool is_listening(int index) {
    const uint32_t at = (uint32_t)atomic_get(&asked_at[index]);

    if (at == 0) {
        return false;
    }
    /* Signed on both sides: the | 1 can leave the time of the question a millisecond ahead of the clock. */
    const int32_t limit = CONFIG_TOUCAN_CHANNEL_LISTEN_SECONDS * MSEC_PER_SEC;
    if ((int32_t)(k_uptime_get_32() - at) > limit) {
        atomic_cas(&asked_at[index], (atomic_val_t)at, 0);
        return false;
    }
    return true;
}

/* USB */

#if IS_ENABLED(CONFIG_ZMK_USB)

#include <zephyr/usb/class/usb_hid.h>
#include <zephyr/usb/usb_device.h>

BUILD_ASSERT(CONFIG_USB_HID_DEVICE_COUNT >= 2, "The channel needs CONFIG_USB_HID_DEVICE_COUNT=2");

#define SET_REPORT_TYPE(setup) ((setup)->wValue >> 8)
#define REPORT_TYPE_OUTPUT 0x02

static const struct device *usb_dev;

/* The computer took the last report: there may be a newer state, that did not fit then. */
static void usb_in_ready(const struct device *dev) { send_soon(); }

static int usb_set_report(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                          uint8_t **data) {
    if (SET_REPORT_TYPE(setup) != REPORT_TYPE_OUTPUT || *len < 1 || (*data)[0] != REPORT_ID) {
        return -ENOTSUP;
    }
    asked((struct zmk_endpoint_instance){.transport = ZMK_TRANSPORT_USB}, *data + 1, *len - 1);
    return 0;
}

static const struct hid_ops usb_ops = {
    .int_in_ready = usb_in_ready,
    .set_report = usb_set_report,
};

static int usb_send(const struct state_body *body) {
    /* The USB hardware reads from the buffer by itself, so the one of the last report is left alone. */
    static uint8_t buffers[2][1 + BODY_SIZE] __aligned(4);
    static uint8_t next;

    if (usb_dev == NULL) {
        return -ENODEV;
    }

    buffers[next][0] = REPORT_ID;
    memcpy(&buffers[next][1], body, BODY_SIZE);

    int err = hid_int_ep_write(usb_dev, buffers[next], sizeof(buffers[next]), NULL);
    if (err == 0) {
        next ^= 1;
    }
    return err;
}

static int usb_channel_init(void) {
    usb_dev = device_get_binding(CONFIG_USB_HID_DEVICE_NAME "_1");
    if (usb_dev == NULL) {
        LOG_ERR("There is no second USB HID device");
        return -ENODEV;
    }
    usb_hid_register_device(usb_dev, report_desc, sizeof(report_desc), &usb_ops);
    return usb_hid_init(usb_dev);
}

SYS_INIT(usb_channel_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);

#endif /* IS_ENABLED(CONFIG_ZMK_USB) */

/* Bluetooth: a second HID service, as the one that ZMK has for the keys. */

#if IS_ENABLED(CONFIG_ZMK_BLE)

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/gatt.h>

#include <zmk/ble.h>

static const struct {
    uint16_t version;
    uint8_t country;
    uint8_t flags;
} __packed ble_info = {.version = 0x0111, .flags = BIT(1) /* normally connectable */};

struct report_ref {
    uint8_t id;
    uint8_t type;
} __packed;

static const struct report_ref ble_input = {.id = REPORT_ID, .type = 0x01};
static const struct report_ref ble_output = {.id = REPORT_ID, .type = 0x02};

static ssize_t ble_read_info(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                             uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &ble_info, sizeof(ble_info));
}

static ssize_t ble_read_map(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                            uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, report_desc, sizeof(report_desc));
}

static ssize_t ble_read_ref(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                            uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, attr->user_data,
                             sizeof(struct report_ref));
}

/* The profile says that reports can be read. Nobody has asked by reading, so there is nothing in it. */
static ssize_t ble_read_empty(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                              uint16_t len, uint16_t offset) {
    static const struct state_body empty = {.version = VERSION};
    return bt_gatt_attr_read(conn, attr, buf, len, offset, &empty, sizeof(empty));
}

static ssize_t ble_write_ask(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
                             uint16_t len, uint16_t offset, uint8_t flags) {
    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }

    const int profile = zmk_ble_profile_index(bt_conn_get_dst(conn));
    if (profile >= 0) {
        asked((struct zmk_endpoint_instance){.transport = ZMK_TRANSPORT_BLE,
                                             .ble = {.profile_index = profile}},
              buf, len);
    }
    return len;
}

static ssize_t ble_write_control(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                 const void *buf, uint16_t len, uint16_t offset, uint8_t flags) {
    return len;
}

BT_GATT_SERVICE_DEFINE(
    channel_svc, BT_GATT_PRIMARY_SERVICE(BT_UUID_HIDS),
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_INFO, BT_GATT_CHRC_READ, BT_GATT_PERM_READ, ble_read_info,
                           NULL, NULL),
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT_MAP, BT_GATT_CHRC_READ, BT_GATT_PERM_READ_ENCRYPT,
                           ble_read_map, NULL, NULL),

    /* To the computer. Its place, 5, is used below. */
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, ble_read_empty, NULL, NULL),
    BT_GATT_CCC(NULL, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ_ENCRYPT, ble_read_ref, NULL,
                       (void *)&ble_input),

    /* From the computer. */
    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_REPORT,
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT, ble_read_empty,
                           ble_write_ask, NULL),
    BT_GATT_DESCRIPTOR(BT_UUID_HIDS_REPORT_REF, BT_GATT_PERM_READ_ENCRYPT, ble_read_ref, NULL,
                       (void *)&ble_output),

    BT_GATT_CHARACTERISTIC(BT_UUID_HIDS_CTRL_POINT, BT_GATT_CHRC_WRITE_WITHOUT_RESP,
                           BT_GATT_PERM_WRITE_ENCRYPT, NULL, ble_write_control, NULL));

static int ble_send(const struct state_body *body) {
    struct bt_conn *conn = zmk_ble_active_profile_conn();
    if (conn == NULL) {
        return -ENOTCONN;
    }

    int err = bt_gatt_notify(conn, &channel_svc.attrs[5], body, BODY_SIZE);
    bt_conn_unref(conn);
    return err;
}

#endif /* IS_ENABLED(CONFIG_ZMK_BLE) */

static void read_state(struct state_body *body) {
    *body = (struct state_body){
        .version = VERSION,
        .modifiers = zmk_hid_get_explicit_mods(),
    };
    /* The default layer is always active, but ZMK does not always mark it. */
    sys_put_le32(zmk_keymap_layer_state() | BIT(zmk_keymap_layer_default()), body->layers);
    for (int i = 0; i < ZMK_KEYMAP_LEN; i++) {
        if (atomic_test_bit(keys_down, i)) {
            body->keys[i / 8] |= BIT(i % 8);
        }
    }
}

static void send_work_cb(struct k_work *work) {
    static struct state_body last;
    static int last_index = -1;

    const struct zmk_endpoint_instance endpoint = zmk_endpoints_selected();
    const int index = zmk_endpoint_instance_to_index(endpoint);

    if (!is_listening(index)) {
        last_index = -1;
        return;
    }

    const bool answer = atomic_clear(&answer_due);
    struct state_body body;
    read_state(&body);
    if (!answer && index == last_index && memcmp(&body, &last, sizeof(body)) == 0) {
        return;
    }

    int err = -ENOTSUP;
    switch (endpoint.transport) {
#if IS_ENABLED(CONFIG_ZMK_USB)
    case ZMK_TRANSPORT_USB:
        err = usb_send(&body);
        break;
#endif
#if IS_ENABLED(CONFIG_ZMK_BLE)
    case ZMK_TRANSPORT_BLE:
        err = ble_send(&body);
        break;
#endif
    default:
        break;
    }

    if (err == 0) {
        last = body;
        last_index = index;
    } else {
        /* It goes with the next change, the next question, or when USB is ready for another. */
        last_index = -1;
        LOG_DBG("The channel could not send: %d", err);
    }
}

static int channel_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *key = as_zmk_position_state_changed(eh);
    if (key != NULL && key->position < MAX_KEYS) {
        atomic_set_bit_to(keys_down, key->position, key->state);
    }
    send_soon();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(toucan_channel, channel_listener);
ZMK_SUBSCRIPTION(toucan_channel, zmk_position_state_changed);
ZMK_SUBSCRIPTION(toucan_channel, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(toucan_channel, zmk_keycode_state_changed);
ZMK_SUBSCRIPTION(toucan_channel, zmk_endpoint_changed);
