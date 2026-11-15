/*
 * Copyright (c) 2026 The TOTEM ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * KBP over USB HID (KBP 1.3 §16, 1.4 §17). Each report is the report ID and 15 bytes: the
 * payload's length, the payload, then zeros. That fits the HID interrupt endpoint's 16-byte
 * packets, which ZMK's keyboard interface shares, so layer names are cut to 12 bytes here.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/usb/usb_device.h>
#include <zephyr/usb/class/usb_hid.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include <zmk/event_manager.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/usb.h>

#include "keybeacon_usb.h"

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

BUILD_ASSERT(CONFIG_USB_HID_DEVICE_COUNT >= 2,
             "ZMK_KEYBEACON_USB needs its own HID interface: set CONFIG_USB_HID_DEVICE_COUNT=2");

#define KBP_USB_USAGE_PAGE 0xFFAA
#define KBP_USB_USAGE 0x44
#define KBP_USB_BODY_LEN 15
#define KBP_USB_REPORT_LEN (1 + KBP_USB_BODY_LEN)
#define KBP_USB_REPORTS 4

BUILD_ASSERT(KBP_USB_REPORT_LEN <= CONFIG_HID_INTERRUPT_EP_MPS,
             "a KBP report must fit one HID interrupt packet");

#define KBP_USB_REPORT(id)                                                                         \
    HID_REPORT_ID(id), HID_USAGE(id), HID_INPUT(0x02), HID_USAGE(id), HID_FEATURE(0x02)
#define KBP_USB_FEATURE_REPORT(id) HID_REPORT_ID(id), HID_USAGE(id), HID_FEATURE(0x02)

static const uint8_t kbp_report_desc[] = {
    HID_ITEM(HID_ITEM_TAG_USAGE_PAGE, HID_ITEM_TYPE_GLOBAL, 2),
    (KBP_USB_USAGE_PAGE & 0xFF),
    (KBP_USB_USAGE_PAGE >> 8),
    HID_USAGE(KBP_USB_USAGE),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
    HID_LOGICAL_MIN8(0x00),
    HID_LOGICAL_MAX16(0xFF, 0x00),
    HID_REPORT_SIZE(8),
    HID_REPORT_COUNT(KBP_USB_BODY_LEN),
    KBP_USB_REPORT(KBP_USB_REPORT_STATUS),
    KBP_USB_REPORT(KBP_USB_REPORT_CONNECTIVITY),
    KBP_USB_REPORT(KBP_USB_REPORT_BATTERY),
    KBP_USB_REPORT(KBP_USB_REPORT_ACTIVITY),
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_LAYER_NAMES)
    KBP_USB_FEATURE_REPORT(KBP_USB_REPORT_LAYER_NAME),
#endif
    HID_END_COLLECTION,
};

static const struct device *kbp_hid_dev;

/* Static: the nRF USB device DMAs straight out of these, after the call that queues them. */
static uint8_t tx_report[KBP_USB_REPORT_LEN];
static uint8_t feature_report[KBP_USB_REPORT_LEN];

static ATOMIC_DEFINE(pending, KBP_USB_REPORTS + 1);
static atomic_t tx_busy;

/* How long a transfer may stay in flight before it is taken for lost. */
#define KBP_USB_TX_TIMEOUT_MS 250

static void send_work_cb(struct k_work *work);
static void tx_timeout_cb(struct k_work *work);

static K_WORK_DEFINE(send_work, send_work_cb);
static K_WORK_DELAYABLE_DEFINE(tx_timeout_work, tx_timeout_cb);

/* A report from the payload's current value; false if the payload isn't exposed. */
static bool fill_report(uint8_t *report, uint8_t report_id) {
    uint8_t data[KBP_PAYLOAD_MAX];
    uint8_t len = kbp_snapshot(report_id, data);
    if (len == 0) {
        return false;
    }
    if (len > KBP_USB_BODY_LEN - 1) {
        len = KBP_USB_BODY_LEN - 1;
        /* Cut a layer name at a character boundary, not inside a UTF-8 sequence. */
        bool named = report_id == KBP_USB_REPORT_STATUS || report_id == KBP_USB_REPORT_LAYER_NAME;
        while (named && len > 2 && (data[len] & 0xC0) == 0x80) {
            len--;
        }
    }
    memset(report, 0, KBP_USB_REPORT_LEN);
    report[0] = report_id;
    report[1] = len;
    memcpy(&report[2], data, len);
    return true;
}

static void send_work_cb(struct k_work *work) {
    if (!zmk_usb_is_hid_ready()) {
        /* A host that attaches later reads the feature reports instead. */
        for (int id = 1; id <= KBP_USB_REPORTS; id++) {
            atomic_clear_bit(pending, id);
        }
        atomic_set(&tx_busy, 0);
        return;
    }
    /* A suspended host takes nothing; usb_listener sends every report once it resumes. */
    if (zmk_usb_get_status() == USB_DC_SUSPEND) {
        return;
    }
    if (!atomic_cas(&tx_busy, 0, 1)) {
        return; /* in_ready_cb resubmits once the current transfer is done */
    }
    for (int id = 1; id <= KBP_USB_REPORTS; id++) {
        if (!atomic_test_and_clear_bit(pending, id) || !fill_report(tx_report, id)) {
            continue;
        }
        int err = hid_int_ep_write(kbp_hid_dev, tx_report, sizeof(tx_report), NULL);
        if (err) {
            /* Most likely an earlier transfer is still queued: keep the report for a retry. */
            LOG_DBG("keybeacon.usb: report %d not sent (%d)", id, err);
            atomic_set_bit(pending, id);
            atomic_set(&tx_busy, 0);
        }
        k_work_reschedule(&tx_timeout_work, K_MSEC(KBP_USB_TX_TIMEOUT_MS));
        return;
    }
    atomic_set(&tx_busy, 0);
}

/* in_ready_cb never comes for a transfer the bus dropped, which would leave tx_busy set. */
static void tx_timeout_cb(struct k_work *work) {
    if (atomic_cas(&tx_busy, 1, 0)) {
        LOG_WRN("keybeacon.usb: transfer timed out");
    }
    k_work_submit(&send_work);
}

void kbp_usb_notify(uint8_t report_id) {
    if (kbp_hid_dev == NULL || report_id < 1 || report_id > KBP_USB_REPORTS) {
        return;
    }
    atomic_set_bit(pending, report_id);
    k_work_submit(&send_work);
}

static void in_ready_cb(const struct device *dev) {
    atomic_set(&tx_busy, 0);
    k_work_submit(&send_work);
}

/* A reset or replug drops a transfer in flight, and a host back from sleep has missed reports:
 * on any change of USB state, start over and send them all. */
static int usb_listener(const zmk_event_t *eh) {
    if (kbp_hid_dev == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    atomic_set(&tx_busy, 0);
    for (int id = 1; id <= KBP_USB_REPORTS; id++) {
        atomic_set_bit(pending, id);
    }
    k_work_submit(&send_work);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(keybeacon_usb, usb_listener);
ZMK_SUBSCRIPTION(keybeacon_usb, zmk_usb_conn_state_changed);

#define KBP_HID_REPORT_TYPE_FEATURE 0x03

static int get_report_cb(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    uint8_t type = setup->wValue >> 8;
    uint8_t id = setup->wValue & 0xFF;
    if (type != KBP_HID_REPORT_TYPE_FEATURE || !fill_report(feature_report, id)) {
        return -ENOTSUP;
    }
    /* For a request to the host *len comes in as 0; the stack trims the reply to wLength. */
    *data = feature_report;
    *len = sizeof(feature_report);
    return 0;
}

/* AA6's index: [length, layer_index], after the report ID if the host sends one. */
static int set_report_cb(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    uint8_t type = setup->wValue >> 8;
    uint8_t id = setup->wValue & 0xFF;
    if (!IS_ENABLED(CONFIG_ZMK_KEYBEACON_LAYER_NAMES) || type != KBP_HID_REPORT_TYPE_FEATURE ||
        id != KBP_USB_REPORT_LAYER_NAME) {
        return -ENOTSUP;
    }
    const uint8_t *body = *data;
    int32_t body_len = *len;
    if (body_len > 0 && body[0] == id) {
        body++;
        body_len--;
    }
    if (body_len < 2 || body[0] < 1) {
        return -EINVAL;
    }
    kbp_select_layer_name(body[1]);
    return 0;
}

static const struct hid_ops kbp_hid_ops = {
    .get_report = get_report_cb,
    .set_report = set_report_cb,
    .int_in_ready = in_ready_cb,
};

static int kbp_usb_init(void) {
    const struct device *dev = device_get_binding(CONFIG_ZMK_KEYBEACON_USB_DEVICE);
    if (dev == NULL) {
        LOG_ERR("keybeacon.usb: no HID device %s", CONFIG_ZMK_KEYBEACON_USB_DEVICE);
        return -ENODEV;
    }
    usb_hid_register_device(dev, kbp_report_desc, sizeof(kbp_report_desc), &kbp_hid_ops);
    int err = usb_hid_init(dev);
    if (err) {
        LOG_ERR("keybeacon.usb: HID init failed (%d)", err);
        return err;
    }
    kbp_hid_dev = dev;
    return 0;
}

/* Before ZMK enables USB, as every HID interface must be registered by then. */
SYS_INIT(kbp_usb_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
