#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Report IDs for Interface 1
#define REPORT_ID_MOUSE_REL   0x01
#define REPORT_ID_MOUSE_ABS   0x02
#define REPORT_ID_CONSUMER    0x03

// Mouse Button Bitmasks
#define MOUSE_BUTTON_LEFT     0x01
#define MOUSE_BUTTON_RIGHT    0x02
#define MOUSE_BUTTON_MIDDLE   0x04
#define MOUSE_BUTTON_BACK     0x08
#define MOUSE_BUTTON_FORWARD  0x10

// Keyboard Modifier Bitmasks
#define KEYBOARD_MOD_LCTRL    0x01
#define KEYBOARD_MOD_LSHIFT   0x02
#define KEYBOARD_MOD_LALT     0x04
#define KEYBOARD_MOD_LGUI     0x08
#define KEYBOARD_MOD_RCTRL    0x10
#define KEYBOARD_MOD_RSHIFT   0x20
#define KEYBOARD_MOD_RALT     0x40
#define KEYBOARD_MOD_RGUI     0x80

// Absolute Pointer Coordinate Boundaries
#define HID_ABS_MIN_COORD     0
#define HID_ABS_MAX_COORD     32767

typedef struct {
    bool num_lock;
    bool caps_lock;
    bool scroll_lock;
} hid_led_status_t;

/**
 * @brief Initialize USB TinyUSB composite device (Boot Keyboard + Absolute/Relative Mouse).
 *
 * @return ESP_OK on success, or an error code
 */
esp_err_t usb_hid_init(void);

typedef enum {
    USB_HID_PORT_USB_A = 1,
    USB_HID_PORT_SIDE_HEADER = 2,
} usb_hid_port_t;

/** Get the port selected for this boot. */
usb_hid_port_t usb_hid_get_port(void);

/** Save the port to use at the next boot. */
esp_err_t usb_hid_save_port(usb_hid_port_t port);

/**
 * @brief Send a momentary key press (down, delay, up).
 *
 * @param keycode USB HID Keycode (0x04..0xE7)
 * @param modifiers Modifier bitmask (Ctrl, Shift, Alt, GUI)
 * @param hold_ms Duration to hold key in milliseconds (default ~30ms)
 * @return ESP_OK on success
 */
esp_err_t usb_hid_keyboard_press(uint8_t keycode, uint8_t modifiers, uint32_t hold_ms);

/**
 * @brief Send a single-key down report (replaces active non-modifier key slots with keycode).
 *
 * @param keycode USB HID Keycode
 * @param modifiers Modifier bitmask
 * @return ESP_OK on success
 */
esp_err_t usb_hid_keyboard_down(uint8_t keycode, uint8_t modifiers);

/**
 * @brief Release all held keys and modifiers.
 *
 * @return ESP_OK on success
 */
esp_err_t usb_hid_keyboard_up(void);

/**
 * @brief Type a sequence of ASCII characters via keyboard simulation.
 *
 * Automatically resolves uppercase/symbols to Shift + Keycode.
 *
 * @param text Null-terminated ASCII string
 * @param delay_ms Inter-character delay in milliseconds (e.g. 10ms)
 * @return ESP_OK on success
 */
esp_err_t usb_hid_keyboard_type(const char *text, uint32_t delay_ms);

/**
 * @brief Inject simultaneous hotkey combinations (e.g. Ctrl + Alt + Delete).
 *
 * @param keycodes Array of HID keycodes (up to 6 keys)
 * @param count Number of keycodes in array
 * @param modifiers Modifier bitmask
 * @param hold_ms Hold duration in milliseconds
 * @return ESP_OK on success
 */
esp_err_t usb_hid_keyboard_hotkey(const uint8_t *keycodes, size_t count, uint8_t modifiers, uint32_t hold_ms);

/**
 * @brief Send a raw 8-byte boot keyboard report directly.
 *
 * @param modifiers 1-byte modifier mask
 * @param keycodes 6-byte keycode array
 * @return ESP_OK on success
 */
esp_err_t usb_hid_keyboard_raw(uint8_t modifiers, const uint8_t keycodes[6]);

/**
 * @brief Send an absolute mouse pointer report (Interface 1, No Report ID).
 *
 * @param x Absolute X coordinate in 0..32767
 * @param y Absolute Y coordinate in 0..32767
 * @param buttons Button bitmask (MOUSE_BUTTON_LEFT, etc.)
 * @param wheel Vertical scroll delta (-127..127)
 * @param pan Horizontal pan delta (-127..127)
 * @return ESP_OK on success
 */
esp_err_t usb_hid_mouse_absolute(uint16_t x, uint16_t y, uint8_t buttons, int8_t wheel, int8_t pan);

/**
 * @brief Send a relative mouse movement report (Interface 2, No Report ID).
 *
 * @param dx Relative X displacement (-127..127)
 * @param dy Relative Y displacement (-127..127)
 * @param buttons Button bitmask
 * @param wheel Vertical scroll delta (-127..127)
 * @param pan Horizontal pan delta (-127..127)
 * @return ESP_OK on success
 */
esp_err_t usb_hid_mouse_relative(int8_t dx, int8_t dy, uint8_t buttons, int8_t wheel, int8_t pan);

/**
 * @brief Execute a pixel-mapped mouse click using absolute pointer coordinates.
 *
 * @param x Absolute X coordinate (0..32767)
 * @param y Absolute Y coordinate (0..32767)
 * @param button Button bitmask (default MOUSE_BUTTON_LEFT)
 * @param count Number of clicks (1 for single click, 2 for double click)
 * @return ESP_OK on success
 */
esp_err_t usb_hid_mouse_click(uint16_t x, uint16_t y, uint8_t button, uint8_t count);

/**
 * @brief Execute an atomic mouse drag-and-drop gesture using absolute pointer coordinates.
 *
 * @param x1 Start X coordinate (0..32767)
 * @param y1 Start Y coordinate (0..32767)
 * @param x2 End X coordinate (0..32767)
 * @param y2 End Y coordinate (0..32767)
 * @param button Button bitmask (default MOUSE_BUTTON_LEFT)
 * @param steps Number of interpolation steps (minimum 2, default 10)
 * @param delay_ms Delay between steps in milliseconds (default 15ms)
 * @return ESP_OK on success, or ESP_ERR_TIMEOUT / error code
 */
esp_err_t usb_hid_mouse_drag(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2, uint8_t button, uint8_t steps, uint32_t delay_ms);

/**
 * @brief Query current keyboard LED state received from host PC.
 *
 * @param status Pointer to hid_led_status_t structure
 * @return ESP_OK on success
 */
esp_err_t usb_hid_get_led_status(hid_led_status_t *status);

/**
 * @brief Read monotonic counter incremented whenever host changes keyboard LED state.
 */
uint32_t usb_hid_get_led_seq(void);

/**
 * @brief Wait until host updates keyboard LEDs past prev_seq or timeout_ms elapses.
 */
bool usb_hid_wait_led_change(uint32_t prev_seq, uint32_t timeout_ms);

/**
 * @brief Update whether target host video (+5V or TMDS) is currently detected.
 *
 * Used by USB bus monitoring to distinguish live USB Selective Suspend from
 * host S5 power-off or cable unplugging.
 *
 * @param present true when HDMI +5V or TMDS clock lock is present
 */
void usb_hid_set_host_video_present(bool present);

/**
 * @brief Check whether USB HID is completely unenumerated and idle so an auto re-attach is safe.
 *
 * @return true when USB is neither mounted, connected, re-attaching, nor receiving active SOFs
 */
bool usb_hid_can_auto_reattach(void);

/**
 * @brief Force an active-SE0 USB soft disconnect/reconnect pulse and restart the mount watchdog.
 *
 * Pulls D+/D- low via UTMI PHY pulldowns while detached so a woken or stubborn USB host
 * reliably detects disconnect -> connect and re-enumerates the HID composite device.
 *
 * @return ESP_OK if the re-attach pulse was scheduled, ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t usb_hid_reattach(void);

/**
 * @brief Check whether the USB HID composite device is mounted by a target host PC.
 *
 * @return true when USB OTG is plugged into and enumerated by a host, false otherwise
 */
bool usb_hid_is_mounted(void);

#ifdef __cplusplus
}
#endif
