/*
 * Copyright (c) 2026 The TOTEM ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * KeyBeacon: the keyboard's live state for a desktop app, on one GATT service (and, with
 * ZMK_KEYBEACON_USB, a vendor HID interface). Each payload is notified when it changes:
 *   - AA1 (KBP 1.0): active layer index, held mods, layer name.
 *   - AA2 (KBP 1.1/1.3): capabilities, host link, active profile, split links, output endpoint,
 *     charging flags; KBP 1.3 adds the open-profile mask.
 *   - AA3 (KBP 1.1): battery, overall or per half.
 *   - AA4 (KBP 1.2): read only, each bonded host's own profile slot, so it can tell "in use here"
 *     from "active on another computer".
 *   - AA5 (KBP 1.3): WPM, layer count, Caps Word and Caps Lock.
 * The wire format is in protocol/README.md of the KeyBeacon app repository.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <string.h>

#include <zmk/keymap.h>
#include <zmk/hid.h>
#include <zmk/event_manager.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/keycode_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY) || IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY) ||   \
    IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY) || IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
#include <zmk/endpoints.h>
#include <zmk/events/endpoint_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY) || IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
#include <zmk/battery.h>
#include <zmk/events/battery_state_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE) &&                            \
    IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/split/central.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ESB_TRANSPORT)
#include <zmk_split_esb/events/peripheral_link_changed.h>
/* Halves with a zmk,split-esb-charger line report charging, in zmk-split-esb versions that have
 * this event. */
#if __has_include(<zmk_split_esb/events/peripheral_charging_changed.h>)
#include <zmk_split_esb/events/peripheral_charging_changed.h>
#define KBP_ESB_CHARGING 1
#endif
#endif
#ifndef KBP_ESB_CHARGING
#define KBP_ESB_CHARGING 0
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY) && IS_ENABLED(CONFIG_ZMK_WPM)
#include <zmk/wpm.h>
#include <zmk/events/wpm_state_changed.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY) && IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
#include <zmk/hid_indicators.h>
#include <zmk/events/hid_indicators_changed.h>
#include <dt-bindings/zmk/hid_indicators.h>
#endif

/* Upstream ZMK has no caps-word event; a ZMK tree or module that adds one gets it reported. */
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY) && __has_include(<zmk/events/caps_word_state_changed.h>)
#include <zmk/events/caps_word_state_changed.h>
#define KBP_HAS_CAPS_WORD_EVENT 1
#endif

#include "keybeacon_usb.h"

#define KBP_UUID(n)                                                                                \
    BT_UUID_DECLARE_128(                                                                           \
        BT_UUID_128_ENCODE((0xAA440AA0 + (n)), 0xF5ED, 0x4C48, 0x84A1, 0x8062D20D3D55))

#define KEYBEACON_SERVICE_UUID KBP_UUID(0)
#define KEYBEACON_CHRC_UUID KBP_UUID(1)
#define KEYBEACON_CONN_UUID KBP_UUID(2)
#define KEYBEACON_BATT_UUID KBP_UUID(3)
#define KEYBEACON_LINK_UUID KBP_UUID(4)
#define KEYBEACON_ACTIVITY_UUID KBP_UUID(5)
#define KEYBEACON_LAYER_NAME_UUID KBP_UUID(6)

/* Attribute indexes for bt_gatt_notify: 0 service, 1-3 AA1, 4-6 AA2, then AA3 at 7, or at 4
 * without AA2. AA4 and AA5 come last, so they never move these; AA5 is notified by UUID. */
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
#define KBP_ATTR_AA2 4
#define KBP_ATTR_AA3 7
#else
#define KBP_ATTR_AA3 4
#endif

/* AA1: [layer_index, mods, layer_name...] */

#define PAYLOAD_HEADER_LEN 2
#define LAYER_NAME_MAX 32
#define PAYLOAD_MAX (PAYLOAD_HEADER_LEN + LAYER_NAME_MAX)
BUILD_ASSERT(PAYLOAD_MAX <= KBP_PAYLOAD_MAX, "kbp_snapshot's buffer must hold any payload");

/* The caches change in ZMK's event threads and are read from the USB stack's (kbp_snapshot). */
static struct k_spinlock cache_lock;

static uint8_t payload_cache[PAYLOAD_MAX];
static uint8_t payload_len_cache;

static uint8_t payload_buf[PAYLOAD_MAX];
static uint8_t payload_len_buf;

static ssize_t read_status(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                           uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, payload_cache, payload_len_cache);
}

static void ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

/* Peripherals, for split links (AA2) and batteries (AA3). */

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
#ifdef CONFIG_ZMK_SPLIT_BLE_CENTRAL_PERIPHERALS
#define KBP_PERIPHERAL_SLOT_COUNT CONFIG_ZMK_SPLIT_BLE_CENTRAL_PERIPHERALS
#else
#define KBP_PERIPHERAL_SLOT_COUNT 1
#endif
#else
#define KBP_PERIPHERAL_SLOT_COUNT 0
#endif

/* Only AA2 and AA3 read the peripherals. */
#if !IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY) && !IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
#undef KBP_PERIPHERAL_SLOT_COUNT
#define KBP_PERIPHERAL_SLOT_COUNT 0
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_SPLIT_DONGLE)
BUILD_ASSERT(KBP_PERIPHERAL_SLOT_COUNT >= 2,
             "ZMK_KEYBEACON_SPLIT_DONGLE needs two peripherals, the left and right halves");
#endif

/* ZMK's BLE split raises a 0 % battery event when a peripheral disconnects, and its real level
 * on connect: the link edge, with no timeout. A connected peripheral at a genuine 0 % reads as
 * gone, which it soon is. zmk-split-esb has no such sentinel and reports links itself. */
#define KBP_LINK_FROM_BATTERY !IS_ENABLED(CONFIG_ZMK_SPLIT_ESB_TRANSPORT)

#if KBP_PERIPHERAL_SLOT_COUNT > 0
struct peripheral_battery_slot {
    uint8_t last_percent;
    int64_t last_seen_ms; /* 0 until a level arrives */
    bool connected;
    bool charging;
    bool charging_known; /* it has reported charging at least once */
};
static struct peripheral_battery_slot peripheral_slots[KBP_PERIPHERAL_SLOT_COUNT];

static void track_peripheral_battery(const zmk_event_t *eh) {
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(eh);
    if (ev == NULL || ev->source >= KBP_PERIPHERAL_SLOT_COUNT) {
        return;
    }
    struct peripheral_battery_slot *slot = &peripheral_slots[ev->source];
    bool connected = ev->state_of_charge > 0;
    if (KBP_LINK_FROM_BATTERY) {
        slot->connected = connected;
    }
    if (connected) {
        slot->last_percent = ev->state_of_charge;
        slot->last_seen_ms = k_uptime_get();
    }
}
#endif

/* AA2 Connectivity (KBP 1.1 §14.3, open-profile mask KBP 1.3) */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)

#define KEYBEACON_CAP_IS_SPLIT (IS_ENABLED(CONFIG_ZMK_SPLIT) ? 0x01u : 0u)
#define KEYBEACON_CAP_HAS_HOST_CONN 0x02u
#define KEYBEACON_CAP_HAS_PROFILE 0x04u
#define KEYBEACON_CAP_HAS_SPLIT_LINK                                                               \
    ((IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)) ? 0x08u : 0u)
#define KEYBEACON_CAP_HAS_OUT_ENDPOINT 0x10u

/* The charging capabilities (0x20 left or overall, 0x40 right) are added once a dongle's half
 * reports charging, in conn_build_payload. */
static const uint8_t keybeacon_cap_bits = KEYBEACON_CAP_IS_SPLIT | KEYBEACON_CAP_HAS_HOST_CONN |
                                          KEYBEACON_CAP_HAS_PROFILE | KEYBEACON_CAP_HAS_SPLIT_LINK |
                                          KEYBEACON_CAP_HAS_OUT_ENDPOINT;

struct __packed conn_payload {
    uint8_t capability_bits;
    uint8_t host_state;
    uint8_t profile_index;
    uint8_t profile_max_slots;
    uint8_t split_link_flags;
    uint8_t output_endpoint;
    uint8_t charging_flags;
    uint8_t open_profiles;
};
BUILD_ASSERT(sizeof(struct conn_payload) == 8, "KBP 1.3 §14.3.1: Connectivity is 8 bytes");

static uint8_t conn_payload_cache[8];
static uint8_t conn_payload_buf[8];

static void conn_build_payload(uint8_t *buf) {
    uint8_t host_state = 0;
    uint8_t split_link = 0;
    uint8_t output_endpoint = 0;

    if (zmk_ble_active_profile_is_connected()) {
        host_state |= 0x01u;
    }

    uint8_t profile_max = (uint8_t)ZMK_BLE_PROFILE_COUNT;
    uint8_t profile_byte = (uint8_t)MIN(MAX(zmk_ble_active_profile_index(), 0) + 1, profile_max);
    profile_byte &= 0x7Fu;
    if (zmk_ble_active_profile_is_open()) {
        profile_byte |= 0x80u;
    }

#if IS_ENABLED(CONFIG_ZMK_SPLIT) && IS_ENABLED(CONFIG_ZMK_SPLIT_BLE)
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_SPLIT_DONGLE)
    /* Both halves are peripherals of the dongle. */
    if (peripheral_slots[0].connected) {
        split_link |= 0x01u;
    }
    if (peripheral_slots[1].connected) {
        split_link |= 0x02u;
    }
#else
    /* The left half is the central, so it is always online. */
    split_link |= 0x01u;
    if (peripheral_slots[0].connected) {
        split_link |= 0x02u;
    }
#endif
#endif

    uint8_t caps = keybeacon_cap_bits;
    uint8_t charging_flags = 0;
#if KBP_ESB_CHARGING && IS_ENABLED(CONFIG_ZMK_KEYBEACON_SPLIT_DONGLE)
    /* A dongle's halves: slot 0 is bit 0 (left), slot 1 bit 1 (right). Both capability bits are
     * set once either half reports, as P-C5 allows the right's only with the left's. A central
     * half reads no charger of its own, so only a dongle reports charging. */
    if (peripheral_slots[0].charging_known || peripheral_slots[1].charging_known) {
        caps |= 0x20u | 0x40u;
        charging_flags = (peripheral_slots[0].charging ? BIT(0) : 0) |
                         (peripheral_slots[1].charging ? BIT(1) : 0);
    }
#endif

    /* zmk_endpoints_selected() was renamed in ZMK 6e7e0de2; cmake/zmk_compat.cmake picks one. */
#if defined(ZMK_KEYBEACON_HAS_LEGACY_ENDPOINT)
    struct zmk_endpoint_instance ep = zmk_endpoints_selected();
#else
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();
#endif
    switch (ep.transport) {
    case ZMK_TRANSPORT_USB:
        output_endpoint = 1;
        break;
    case ZMK_TRANSPORT_BLE:
        output_endpoint = 2;
        break;
    default:
        output_endpoint = 0;
        break;
    }

    uint8_t open_profiles = 0;
    for (int i = 0; i < MIN(ZMK_BLE_PROFILE_COUNT, 8); i++) {
        if (zmk_ble_profile_is_open(i)) {
            open_profiles |= BIT(i);
        }
    }

    buf[0] = caps;
    buf[1] = host_state;
    buf[2] = profile_byte;
    buf[3] = profile_max;
    buf[4] = split_link;
    buf[5] = output_endpoint;
    buf[6] = charging_flags;
    buf[7] = open_profiles;
}

static ssize_t conn_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                         uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, conn_payload_cache,
                             sizeof(conn_payload_cache));
}

static void conn_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

#endif /* CONFIG_ZMK_KEYBEACON_CONNECTIVITY */

/* AA3 Battery (KBP 1.1 §14.4): [overall] or [left, right]; 255 = no reading */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)

#define KBP_BATT_PAYLOAD_LEN (IS_ENABLED(CONFIG_ZMK_SPLIT) ? 2 : 1)

static uint8_t batt_payload_cache[KBP_BATT_PAYLOAD_LEN];
static uint8_t batt_payload_buf[KBP_BATT_PAYLOAD_LEN];
static int64_t batt_last_emit_ms;
static uint8_t central_battery_percent = 255;

static inline uint8_t kbp_clamp_percent(uint8_t v) {
    return (v == 255) ? 255 : MIN((uint8_t)100, v);
}

#if KBP_PERIPHERAL_SLOT_COUNT > 0
/* The last level heard, even while the link is down: AA2 says whether it is live. */
static uint8_t peripheral_percent(int slot) {
    return peripheral_slots[slot].last_seen_ms > 0
               ? kbp_clamp_percent(peripheral_slots[slot].last_percent)
               : 255;
}
#endif

static void batt_build_payload(uint8_t *buf) {
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_SPLIT_DONGLE)
    /* The dongle's own battery is no half's; the halves are peripherals 0 and 1. */
    buf[0] = peripheral_percent(0);
    buf[1] = peripheral_percent(1);
#else
    buf[0] = kbp_clamp_percent(central_battery_percent);
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
#if KBP_PERIPHERAL_SLOT_COUNT > 0
    buf[1] = peripheral_percent(0);
#else
    buf[1] = 255;
#endif
#endif
#endif
}

static ssize_t batt_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                         uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, batt_payload_cache,
                             sizeof(batt_payload_cache));
}

static void batt_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

#endif /* CONFIG_ZMK_KEYBEACON_BATTERY */

/* AA4 Host-Link (KBP 1.2 §15): read only. A read carries its connection, so each bonded host
 * gets its own profile slot (1-based, 0 = not resolved), which a notify could not do. */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)

static ssize_t link_slot_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                              uint16_t len, uint16_t offset) {
    uint8_t slot = 0;

    const bt_addr_le_t *peer = conn != NULL ? bt_conn_get_dst(conn) : NULL;
    int idx = peer != NULL ? zmk_ble_profile_index(peer) : -1;
    if (idx >= 0 && idx < ZMK_BLE_PROFILE_COUNT) {
        slot = (uint8_t)(idx + 1) & 0x7Fu;
    }

    if (slot == 0) {
        LOG_DBG("hostlink.unresolved: conn peer not bonded to any profile slot");
    }

    return bt_gatt_attr_read(conn, attr, buf, len, offset, &slot, sizeof(slot));
}

#endif /* CONFIG_ZMK_KEYBEACON_HOST_LINK */

/* AA5 Activity (KBP 1.3): [wpm (255 = none), layer_count, flags] */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY)

#define KBP_ACTIVITY_CAPS_WORD BIT(0)
#define KBP_ACTIVITY_CAPS_LOCK BIT(1)

static uint8_t activity_payload_cache[3];
static uint8_t activity_payload_buf[3];
#ifdef KBP_HAS_CAPS_WORD_EVENT
static bool caps_word_active;
#endif

static void activity_build_payload(uint8_t *buf) {
#if IS_ENABLED(CONFIG_ZMK_WPM)
    buf[0] = (uint8_t)CLAMP(zmk_wpm_get_state(), 0, 254);
#else
    buf[0] = 255;
#endif
    buf[1] = (uint8_t)MIN(ZMK_KEYMAP_LAYERS_LEN, 255);

    uint8_t flags = 0;
#ifdef KBP_HAS_CAPS_WORD_EVENT
    if (caps_word_active) {
        flags |= KBP_ACTIVITY_CAPS_WORD;
    }
#endif
#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    /* The Caps Lock LED of whichever host the keyboard is typing to. */
    if (zmk_hid_indicators_get_current_profile() & HID_INDICATOR_CAPS_LOCK) {
        flags |= KBP_ACTIVITY_CAPS_LOCK;
    }
#endif
    buf[2] = flags;
}

static ssize_t activity_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                             uint16_t len, uint16_t offset) {
    return bt_gatt_attr_read(conn, attr, buf, len, offset, activity_payload_cache,
                             sizeof(activity_payload_cache));
}

static void activity_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value) {}

#endif /* CONFIG_ZMK_KEYBEACON_ACTIVITY */

/* AA6 Layer Name (KBP 1.3): the host writes a layer index, then reads [layer_index, layer_count,
 * name...] for it; an index past the last layer reads back with an empty name. */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_LAYER_NAMES)

static uint8_t layer_name_index;

/* Into the caller's buffer of PAYLOAD_MAX bytes: BLE and USB reads can overlap. */
static uint8_t layer_name_build_payload(uint8_t *buf) {
    uint8_t index = layer_name_index;
    buf[0] = index;
    buf[1] = (uint8_t)MIN(ZMK_KEYMAP_LAYERS_LEN, 255);
    uint8_t name_len = 0;
    if (index < ZMK_KEYMAP_LAYERS_LEN) {
        const char *name = zmk_keymap_layer_name(zmk_keymap_layer_index_to_id(index));
        if (name && name[0]) {
            name_len = (uint8_t)strnlen(name, LAYER_NAME_MAX);
            memcpy(buf + PAYLOAD_HEADER_LEN, name, name_len);
        }
    }
    return PAYLOAD_HEADER_LEN + name_len;
}

void kbp_select_layer_name(uint8_t index) { layer_name_index = index; }

static ssize_t layer_name_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                               uint16_t len, uint16_t offset) {
    uint8_t payload[PAYLOAD_MAX];
    uint8_t payload_len = layer_name_build_payload(payload);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, payload, payload_len);
}

static ssize_t layer_name_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                const void *buf, uint16_t len, uint16_t offset, uint8_t flags) {
    if (offset != 0 || len < 1) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }
    kbp_select_layer_name(((const uint8_t *)buf)[0]);
    return len;
}

#endif /* CONFIG_ZMK_KEYBEACON_LAYER_NAMES */

/* Every characteristic, write and CCC needs an encrypted link (KBP 1.3 §8 rule 5): only a bonded
 * host reads the keyboard's state, and hosts that type on it are bonded already. */
/* clang-format off */
BT_GATT_SERVICE_DEFINE(keybeacon_svc,
    BT_GATT_PRIMARY_SERVICE(KEYBEACON_SERVICE_UUID),
    BT_GATT_CHARACTERISTIC(KEYBEACON_CHRC_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, read_status, NULL, NULL),
    BT_GATT_CCC(ccc_cfg_changed, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
    BT_GATT_CHARACTERISTIC(KEYBEACON_CONN_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, conn_read, NULL, NULL),
    BT_GATT_CCC(conn_ccc_cfg_changed, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
    BT_GATT_CHARACTERISTIC(KEYBEACON_BATT_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, batt_read, NULL, NULL),
    BT_GATT_CCC(batt_ccc_cfg_changed, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_HOST_LINK)
    BT_GATT_CHARACTERISTIC(KEYBEACON_LINK_UUID, BT_GATT_CHRC_READ,
                           BT_GATT_PERM_READ_ENCRYPT, link_slot_read, NULL, NULL),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY)
    BT_GATT_CHARACTERISTIC(KEYBEACON_ACTIVITY_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,
                           BT_GATT_PERM_READ_ENCRYPT, activity_read, NULL, NULL),
    BT_GATT_CCC(activity_ccc_cfg_changed, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_LAYER_NAMES)
    BT_GATT_CHARACTERISTIC(KEYBEACON_LAYER_NAME_UUID, BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT, layer_name_read,
                           layer_name_write, NULL),
#endif
);
/* clang-format on */

/* AA1 build + notify */

static void build_payload(uint8_t *buf, uint8_t *len) {
    zmk_keymap_layer_index_t idx = zmk_keymap_highest_layer_active();
    zmk_keymap_layer_id_t id = zmk_keymap_layer_index_to_id(idx);
    const char *name = zmk_keymap_layer_name(id);
    zmk_mod_flags_t mods = zmk_hid_get_explicit_mods();

    buf[0] = (uint8_t)idx;
    buf[1] = (uint8_t)mods;

    uint8_t name_len = 0;
    if (name && name[0]) {
        name_len = (uint8_t)strnlen(name, LAYER_NAME_MAX);
        memcpy(buf + PAYLOAD_HEADER_LEN, name, name_len);
    }
    *len = PAYLOAD_HEADER_LEN + name_len;
}

static void update_and_notify(void) {
    build_payload(payload_buf, &payload_len_buf);

    if (payload_len_buf == payload_len_cache &&
        memcmp(payload_buf, payload_cache, payload_len_buf) == 0) {
        return;
    }

    K_SPINLOCK(&cache_lock) {
        memcpy(payload_cache, payload_buf, payload_len_buf);
        payload_len_cache = payload_len_buf;
    }

    bt_gatt_notify(NULL, &keybeacon_svc.attrs[1], payload_cache, payload_len_cache);
    kbp_usb_notify(KBP_USB_REPORT_STATUS);
}

static int keybeacon_cb(const zmk_event_t *eh) {
    update_and_notify();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(keybeacon, keybeacon_cb);
ZMK_SUBSCRIPTION(keybeacon, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(keybeacon, zmk_keycode_state_changed);

/* AA2 update + notify */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)

static void conn_update_and_notify(void) {
    conn_build_payload(conn_payload_buf);
    if (memcmp(conn_payload_buf, conn_payload_cache, sizeof(conn_payload_cache)) == 0) {
        return;
    }
    K_SPINLOCK(&cache_lock) {
        memcpy(conn_payload_cache, conn_payload_buf, sizeof(conn_payload_cache));
    }
    bt_gatt_notify(NULL, &keybeacon_svc.attrs[KBP_ATTR_AA2], conn_payload_cache,
                   sizeof(conn_payload_cache));
    kbp_usb_notify(KBP_USB_REPORT_CONNECTIVITY);
}

static int conn_cb(const zmk_event_t *eh) {
#if KBP_PERIPHERAL_SLOT_COUNT > 0
    track_peripheral_battery(eh);
#endif
    conn_update_and_notify();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(conn_listener, conn_cb);
ZMK_SUBSCRIPTION(conn_listener, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(conn_listener, zmk_endpoint_changed);
#if KBP_PERIPHERAL_SLOT_COUNT > 0
ZMK_SUBSCRIPTION(conn_listener, zmk_peripheral_battery_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ESB_TRANSPORT) && KBP_PERIPHERAL_SLOT_COUNT > 0
static int esb_link_cb(const zmk_event_t *eh) {
    const struct zmk_split_esb_peripheral_link_changed *ev =
        as_zmk_split_esb_peripheral_link_changed(eh);
    if (ev != NULL && ev->source < KBP_PERIPHERAL_SLOT_COUNT) {
        peripheral_slots[ev->source].connected = ev->connected;
        conn_update_and_notify();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(esb_link_listener, esb_link_cb);
ZMK_SUBSCRIPTION(esb_link_listener, zmk_split_esb_peripheral_link_changed);
#endif

#if KBP_ESB_CHARGING && KBP_PERIPHERAL_SLOT_COUNT > 0
static int esb_charging_cb(const zmk_event_t *eh) {
    const struct zmk_split_esb_peripheral_charging_changed *ev =
        as_zmk_split_esb_peripheral_charging_changed(eh);
    if (ev != NULL && ev->source < KBP_PERIPHERAL_SLOT_COUNT) {
        peripheral_slots[ev->source].charging = ev->charging;
        peripheral_slots[ev->source].charging_known = true;
        conn_update_and_notify();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(esb_charging_listener, esb_charging_cb);
ZMK_SUBSCRIPTION(esb_charging_listener, zmk_split_esb_peripheral_charging_changed);
#endif

#endif /* CONFIG_ZMK_KEYBEACON_CONNECTIVITY */

/* AA3 update + notify: on every battery event, and at most once a second otherwise. */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)

static void batt_update_and_notify(bool event_driven) {
    batt_build_payload(batt_payload_buf);
    if (memcmp(batt_payload_buf, batt_payload_cache, sizeof(batt_payload_cache)) == 0) {
        return;
    }
    int64_t now = k_uptime_get();
    if (!event_driven && (now - batt_last_emit_ms) < 1000) {
        return;
    }
    K_SPINLOCK(&cache_lock) {
        memcpy(batt_payload_cache, batt_payload_buf, sizeof(batt_payload_cache));
    }
    batt_last_emit_ms = now;
    bt_gatt_notify(NULL, &keybeacon_svc.attrs[KBP_ATTR_AA3], batt_payload_cache,
                   sizeof(batt_payload_cache));
    kbp_usb_notify(KBP_USB_REPORT_BATTERY);
}

static int batt_cb(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *bev = as_zmk_battery_state_changed(eh);
    if (bev != NULL) {
        central_battery_percent = bev->state_of_charge;
    }
#if KBP_PERIPHERAL_SLOT_COUNT > 0
    track_peripheral_battery(eh);
#endif
    batt_update_and_notify(true);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(batt_listener, batt_cb);
ZMK_SUBSCRIPTION(batt_listener, zmk_battery_state_changed);
#if KBP_PERIPHERAL_SLOT_COUNT > 0
ZMK_SUBSCRIPTION(batt_listener, zmk_peripheral_battery_state_changed);
#endif

static void batt_floor_work_cb(struct k_work *work);
K_WORK_DELAYABLE_DEFINE(batt_floor_work, batt_floor_work_cb);

static void batt_floor_work_cb(struct k_work *work) {
    batt_update_and_notify(false);
    k_work_schedule(&batt_floor_work, K_SECONDS(1));
}

#endif /* CONFIG_ZMK_KEYBEACON_BATTERY */

/* AA5 update + notify */

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY)

static void activity_update_and_notify(void) {
    activity_build_payload(activity_payload_buf);
    if (memcmp(activity_payload_buf, activity_payload_cache, sizeof(activity_payload_cache)) == 0) {
        return;
    }
    K_SPINLOCK(&cache_lock) {
        memcpy(activity_payload_cache, activity_payload_buf, sizeof(activity_payload_cache));
    }
    bt_gatt_notify_uuid(NULL, KEYBEACON_ACTIVITY_UUID, keybeacon_svc.attrs, activity_payload_cache,
                        sizeof(activity_payload_cache));
    kbp_usb_notify(KBP_USB_REPORT_ACTIVITY);
}

static int activity_cb(const zmk_event_t *eh) {
#ifdef KBP_HAS_CAPS_WORD_EVENT
    const struct zmk_caps_word_state_changed *cw = as_zmk_caps_word_state_changed(eh);
    if (cw != NULL) {
        caps_word_active = cw->active;
    }
#endif
    activity_update_and_notify();
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(activity_listener, activity_cb);
#if IS_ENABLED(CONFIG_ZMK_WPM)
ZMK_SUBSCRIPTION(activity_listener, zmk_wpm_state_changed);
#endif
#ifdef KBP_HAS_CAPS_WORD_EVENT
ZMK_SUBSCRIPTION(activity_listener, zmk_caps_word_state_changed);
#endif
#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
/* The current host's LEDs change with its own reports and with the endpoint. */
ZMK_SUBSCRIPTION(activity_listener, zmk_hid_indicators_changed);
ZMK_SUBSCRIPTION(activity_listener, zmk_endpoint_changed);
#endif

#endif /* CONFIG_ZMK_KEYBEACON_ACTIVITY */

/* The current payloads, for the USB transport's reports. */
uint8_t kbp_snapshot(uint8_t report_id, uint8_t *buf) {
    const uint8_t *cache = NULL;
    uint8_t len = 0;

    switch (report_id) {
    case KBP_USB_REPORT_STATUS:
        cache = payload_cache;
        break;
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
    case KBP_USB_REPORT_CONNECTIVITY:
        cache = conn_payload_cache;
        len = sizeof(conn_payload_cache);
        break;
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
    case KBP_USB_REPORT_BATTERY:
        cache = batt_payload_cache;
        len = sizeof(batt_payload_cache);
        break;
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY)
    case KBP_USB_REPORT_ACTIVITY:
        cache = activity_payload_cache;
        len = sizeof(activity_payload_cache);
        break;
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_LAYER_NAMES)
    case KBP_USB_REPORT_LAYER_NAME:
        return layer_name_build_payload(buf);
#endif
    default:
        return 0;
    }

    K_SPINLOCK(&cache_lock) {
        if (cache == payload_cache) {
            len = payload_len_cache;
        }
        memcpy(buf, cache, len);
    }
    return len;
}

static int keybeacon_init(void) {
    build_payload(payload_cache, &payload_len_cache);
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_CONNECTIVITY)
    conn_build_payload(conn_payload_cache);
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_BATTERY)
    batt_build_payload(batt_payload_cache);
    k_work_schedule(&batt_floor_work, K_SECONDS(1));
#endif
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_ACTIVITY)
    activity_build_payload(activity_payload_cache);
#endif
    return 0;
}

SYS_INIT(keybeacon_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
