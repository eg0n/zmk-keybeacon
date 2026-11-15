/*
 * Copyright (c) 2026 The TOTEM ZMK Contributors
 * SPDX-License-Identifier: MIT
 *
 * KBP over USB HID: the AA1-AA3, AA5 and AA6 payloads on a vendor-defined HID interface, one report
 * ID per characteristic. An input report carries a payload when it changes (NOTIFY); a feature
 * report returns its current value (READ), and AA6's also takes the layer index (WRITE). See
 * protocol/README.md §16-17 in the KeyBeacon app repository.
 */

#pragma once

#include <stdint.h>
#include <zephyr/sys/util_macro.h>

#define KBP_USB_REPORT_STATUS 1       /* AA1 */
#define KBP_USB_REPORT_CONNECTIVITY 2 /* AA2 */
#define KBP_USB_REPORT_BATTERY 3      /* AA3 */
#define KBP_USB_REPORT_ACTIVITY 4     /* AA5 */
#define KBP_USB_REPORT_LAYER_NAME 5   /* AA6, feature only */

/* The longest payload: AA1 and AA6, two bytes and a 32-byte layer name. */
#define KBP_PAYLOAD_MAX 34

/* Copies the report's current payload into buf, which holds KBP_PAYLOAD_MAX bytes, and returns
 * its length; 0 if not exposed. The copy is whole: never part old and part new. */
uint8_t kbp_snapshot(uint8_t report_id, uint8_t *buf);

/* Picks the layer whose name the AA6 payload carries. */
#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_LAYER_NAMES)
void kbp_select_layer_name(uint8_t index);
#else
static inline void kbp_select_layer_name(uint8_t index) {}
#endif

#if IS_ENABLED(CONFIG_ZMK_KEYBEACON_USB)
/* Queues an input report with the payload's current value. */
void kbp_usb_notify(uint8_t report_id);
#else
static inline void kbp_usb_notify(uint8_t report_id) {}
#endif
