// SPDX-License-Identifier: BSD-2-Clause-Patent
// Baldur (TB323FU / SM8850P) Touch, Pen, Physical Buttons, Magnetic Folio Lid,
// and macOS 27.3 (26C5035r) IOHIDDevice bridge.
#ifndef BALDUR_TOUCH_H
#define BALDUR_TOUCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_TOUCH_MAX_FINGERS 10u
#define BALDUR_TOUCH_DEFAULT_X_MAX 19040u
#define BALDUR_TOUCH_DEFAULT_Y_MAX 30400u
#define BALDUR_PEN_PRESSURE_MAX 4095u

/* Report ID 1: 10-finger Touch Screen HID report (64 bytes):
 *   [0]     report_id = 1
 *   [1..60] 10 * 6 bytes: flags(tip|inrange|conf), id, x_lo, x_hi, y_lo, y_hi
 *   [61]    contact_count
 *   [62..63] scan_time (100us ticks, LE) */
#define BALDUR_HID_TOUCH_RPT_LEN 64u

/* Report ID 1 (on dedicated Pen IOHIDDevice): Stylus HID report (12 bytes):
 *   [0]     report_id = 1
 *   [1]     flags: bit0=tip, bit1=barrel1, bit2=barrel2, bit3=inrange
 *   [2..3]  x (0..19039 LE)
 *   [4..5]  y (0..30399 LE)
 *   [6..7]  pressure (0..4095 LE)
 *   [8]     tilt_x (-60..60 signed)
 *   [9]     tilt_y (-60..60 signed)
 *   [10..11] distance (0..1 LE) */
#define BALDUR_HID_PEN_RPT_LEN 12u

/* Report ID 2 (on dedicated Buttons IOHIDDevice): Consumer Control (2 bytes):
 *   [0]     report_id = 2
 *   [1]     mask: bit0=menu/home, bit1=power, bit2=vol_up, bit3=vol_down */
#define BALDUR_HID_BTN_RPT_LEN 2u

/* Virtual Keyboard (no Report ID, 8 bytes: modifiers, reserved, 6x Page 0x07 usages)
 * and Virtual Media Keys (no Report ID, 2 bytes: 16-bit LE Page 0x0C usage). */
#define BALDUR_HID_KBD_RPT_LEN   8u
#define BALDUR_HID_MEDIA_RPT_LEN 2u

struct baldur_touch_tap {
    uint64_t seq;
    uint64_t gen;
    uint64_t down_ms;
    uint64_t up_ms;
    uint32_t x_q32;
    uint32_t y_q32;
    uint16_t contact_id;
    uint16_t flags;
    uint32_t reserved;
};

#define BALDUR_BTN_MENU      (1u << 0)
#define BALDUR_BTN_POWER     (1u << 1)
#define BALDUR_BTN_VOL_UP    (1u << 2)
#define BALDUR_BTN_VOL_DOWN  (1u << 3)

struct baldur_touch_contact {
    uint8_t  id;
    uint8_t  active;
    uint16_t x;
    uint16_t y;
    uint8_t  width;
};

struct baldur_pen_state {
    uint8_t  present;
    uint8_t  tip;
    uint8_t  btn1;
    uint8_t  btn2;
    uint16_t x;
    uint16_t y;
    uint16_t pressure;
    int8_t   tilt_x;
    int8_t   tilt_y;
    uint16_t distance;
};

struct baldur_touch_frame {
    uint8_t count;
    struct baldur_touch_contact contacts[BALDUR_TOUCH_MAX_FINGERS];
    struct baldur_pen_state pen;
    uint8_t pen_valid;
};

/* Global magnetic folio Hall lid state (1 = cover closed over screen). */
extern volatile uint32_t native_keyboard_lid_closed;

/* Start NT36536 touch/pen + buttons + magnetic folio Hall lid subsystem. */
void baldur_touch_start(void);
void baldur_touch_set_panel_awake(bool awake);
void   baldur_touch_get_stats(uint32_t *touch_frames, uint32_t *pen_frames,
                              uint32_t *btn_events, uint32_t *lid_closed);
size_t baldur_touch_format_status(char *buf, size_t cap);
int    baldur_touch_get_sense_mode(void);
int    baldur_touch_set_sense_mode(int mode);

/* Internal HID publisher interface (BaldurHidInput.cpp). */
int  baldur_hid_init(bool panelEnabled);
void baldur_hid_cancel_touch(void);
void baldur_hid_cancel_pen(void);
void baldur_hid_poll_display_pairing(void);
void baldur_hid_poll_display_pairing_now(bool force);
int  baldur_hid_publish_touch(const struct baldur_touch_frame *frame, uint16_t scan_time, uint64_t ts_abs);
int  baldur_hid_publish_touch_ex(const struct baldur_touch_frame *frame, uint64_t ts_abs,
                                 bool dedup_enabled, bool *did_send, bool *changed);
int  baldur_hid_publish_pen(const struct baldur_pen_state *pen, uint64_t ts_abs);
int  baldur_hid_publish_buttons(uint32_t mask);
int  baldur_hid_publish_key_report(uint8_t modifiers, uint8_t usage);
int  baldur_hid_publish_key_report_ex(uint8_t modifiers, uint8_t usage, bool tickle);
int  baldur_hid_publish_media_report(uint16_t usage);
void baldur_hid_release_all_keys(void);
void baldur_hid_get_last_tap(struct baldur_touch_tap *out);
void baldur_hid_bump_tap_gen(void);
uint64_t baldur_touch_get_last_finger_ms(void);
void baldur_hid_notify_lid(bool closed);
void baldur_hid_tickle_user_activity(const char *reason);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_TOUCH_H */
