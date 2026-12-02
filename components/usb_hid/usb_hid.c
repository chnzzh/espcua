#include "usb_hid.h"
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
// Undefine button macros from usb_hid.h before TinyUSB hid.h defines the identical enum values
#undef MOUSE_BUTTON_LEFT
#undef MOUSE_BUTTON_RIGHT
#undef MOUSE_BUTTON_MIDDLE
#undef MOUSE_BUTTON_FORWARD
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "class/hid/hid_device.h"
#include "device/dcd.h"
#include "soc/usb_dwc_struct.h"
#include "esp_private/usb_phy.h"
#if CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_ESP32P4_SELECTS_REV_LESS_V3
#include "soc/lp_system_struct.h"
#endif

#ifdef CONFIG_KVM_USB_HID_SIDE_HEADER
#define USB_HID_DEFAULT_PORT USB_HID_PORT_SIDE_HEADER
#else
#define USB_HID_DEFAULT_PORT USB_HID_PORT_USB_A
#endif

static const struct {
    tinyusb_port_t controller_port;
    usb_dwc_dev_t *registers;
    uint8_t full_speed_devspd;
} s_usb_port_routes[] = {
    [USB_HID_PORT_USB_A] = {TINYUSB_PORT_HIGH_SPEED_0, &USB_DWC_HS, 1}, // UTMI at full speed
    [USB_HID_PORT_SIDE_HEADER] = {TINYUSB_PORT_FULL_SPEED_0, &USB_DWC_FS, 3}, // Native full-speed PHY
};

static usb_hid_port_t s_usb_port = USB_HID_DEFAULT_PORT;
#define USB_HID_DWC (*s_usb_port_routes[s_usb_port].registers)

static const char *TAG = "USB_HID";
static const char *USB_HID_NVS_NAMESPACE = "kvm_usb";
static const char *USB_HID_NVS_KEY_PORT = "port";

static usb_hid_port_t usb_hid_load_port(void)
{
    nvs_handle_t handle;
    uint8_t port = 0;
    esp_err_t ret = nvs_open(USB_HID_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (ret == ESP_OK) {
        ret = nvs_get_u8(handle, USB_HID_NVS_KEY_PORT, &port);
        nvs_close(handle);
        if (ret == ESP_OK && (port == USB_HID_PORT_USB_A || port == USB_HID_PORT_SIDE_HEADER)) {
            return (usb_hid_port_t)port;
        }
    }
    if (ret != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "USB port setting unavailable (port=%u, %s), using default Port %u",
                 (unsigned)port, esp_err_to_name(ret), (unsigned)USB_HID_DEFAULT_PORT);
    }
    return USB_HID_DEFAULT_PORT;
}

// Interface Indexes
#define ITF_NUM_KEYBOARD      0
#define ITF_NUM_ABS_MOUSE     1
#define ITF_NUM_REL_MOUSE     2
#define TOTAL_HID_INSTANCES   3

// -----------------------------------------------------------------------------
// HID Report Descriptors
// -----------------------------------------------------------------------------

// Interface 0: Standard Boot Keyboard (Fixed 8-byte input, 1-byte LED output, No Report ID)
static const uint8_t desc_hid_keyboard_report[] = {
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
    HID_USAGE(HID_USAGE_DESKTOP_KEYBOARD),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
        // Modifier byte (8 bits: Left Ctrl .. Right GUI)
        HID_USAGE_PAGE(HID_USAGE_PAGE_KEYBOARD),
        HID_USAGE_MIN(224),
        HID_USAGE_MAX(231),
        HID_LOGICAL_MIN(0),
        HID_LOGICAL_MAX(1),
        HID_REPORT_COUNT(8),
        HID_REPORT_SIZE(1),
        HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        // Reserved byte
        HID_REPORT_COUNT(1),
        HID_REPORT_SIZE(8),
        HID_INPUT(HID_CONSTANT),
        // LED output report (5 bits LEDs + 3 bits padding)
        HID_USAGE_PAGE(HID_USAGE_PAGE_LED),
        HID_USAGE_MIN(1),
        HID_USAGE_MAX(5),
        HID_REPORT_COUNT(5),
        HID_REPORT_SIZE(1),
        HID_OUTPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
        HID_REPORT_COUNT(1),
        HID_REPORT_SIZE(3),
        HID_OUTPUT(HID_CONSTANT),
        // Keycode array (6 keys, 6x8 bits for 6KRO)
        HID_USAGE_PAGE(HID_USAGE_PAGE_KEYBOARD),
        HID_USAGE_MIN(0),
        HID_USAGE_MAX_N(255, 2),
        HID_LOGICAL_MIN(0),
        HID_LOGICAL_MAX_N(255, 2),
        HID_REPORT_COUNT(6),
        HID_REPORT_SIZE(8),
        HID_INPUT(HID_DATA | HID_ARRAY | HID_ABSOLUTE),
    HID_COLLECTION_END
};

// Interface 1: Dedicated Absolute Pointer (0..32767 for X and Y, No Report ID)
static const uint8_t desc_hid_abs_mouse_report[] = {
    HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
    HID_USAGE(HID_USAGE_DESKTOP_MOUSE),
    HID_COLLECTION(HID_COLLECTION_APPLICATION),
        HID_USAGE(HID_USAGE_DESKTOP_POINTER),
        HID_COLLECTION(HID_COLLECTION_PHYSICAL),
            // 5 Buttons (Left, Right, Middle, Back, Forward)
            HID_USAGE_PAGE(HID_USAGE_PAGE_BUTTON),
            HID_USAGE_MIN(1),
            HID_USAGE_MAX(5),
            HID_LOGICAL_MIN(0),
            HID_LOGICAL_MAX(1),
            HID_REPORT_COUNT(5),
            HID_REPORT_SIZE(1),
            HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
            // Button padding (3 bits)
            HID_REPORT_COUNT(1),
            HID_REPORT_SIZE(3),
            HID_INPUT(HID_CONSTANT),
            // Absolute X, Y (16 bits each, 0..32767)
            HID_USAGE_PAGE(HID_USAGE_PAGE_DESKTOP),
            HID_USAGE(HID_USAGE_DESKTOP_X),
            HID_USAGE(HID_USAGE_DESKTOP_Y),
            HID_LOGICAL_MIN_N(0, 2),
            HID_LOGICAL_MAX_N(0x7FFF, 2),
            HID_REPORT_SIZE(16),
            HID_REPORT_COUNT(2),
            HID_INPUT(HID_DATA | HID_VARIABLE | HID_ABSOLUTE),
            // Vertical Scroll Wheel (-127..127)
            HID_USAGE(HID_USAGE_DESKTOP_WHEEL),
            HID_LOGICAL_MIN(0x81),
            HID_LOGICAL_MAX(0x7F),
            HID_REPORT_SIZE(8),
            HID_REPORT_COUNT(1),
            HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE),
            // Horizontal Pan (-127..127)
            HID_USAGE_PAGE(HID_USAGE_PAGE_CONSUMER),
            HID_USAGE_N(HID_USAGE_CONSUMER_AC_PAN, 2),
            HID_LOGICAL_MIN(0x81),
            HID_LOGICAL_MAX(0x7F),
            HID_REPORT_SIZE(8),
            HID_REPORT_COUNT(1),
            HID_INPUT(HID_DATA | HID_VARIABLE | HID_RELATIVE),
        HID_COLLECTION_END,
    HID_COLLECTION_END
};

// Interface 2: Dedicated Relative Mouse (No Report ID)
static const uint8_t desc_hid_rel_mouse_report[] = {
    TUD_HID_REPORT_DESC_MOUSE()
};

// Packed 7-byte absolute mouse HID report payload
typedef struct __attribute__((packed)) {
    uint8_t buttons;
    uint16_t x;
    uint16_t y;
    int8_t wheel;
    int8_t pan;
} espcua_abs_mouse_report_t;

// USB 1.1 Full-Speed Device Descriptor (eliminates HS Device_Qualifier probes at 12M)
static const tusb_desc_device_t s_hid_device_descriptor = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0110,
    .bDeviceClass       = 0x00,
    .bDeviceSubClass    = 0x00,
    .bDeviceProtocol    = 0x00,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A,
    .idProduct          = 0x400C,
    .bcdDevice          = 0x0101,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

// USB Composite String & Configuration Descriptors (3 Separate HID Interfaces)
static const char *s_hid_string_descriptor[] = {
    (const char[]){0x09, 0x04}, // 0: English (0x0409)
    "ESPCUA",                   // 1: Manufacturer
    "ESP32-P4 IP-KVM",          // 2: Product
    "ESPCUA-0002",              // 3: Serial Number
    "ESPCUA Boot Keyboard",     // 4: Keyboard HID Interface
    "ESPCUA Absolute Pointer",  // 5: Absolute Mouse HID Interface
    "ESPCUA Relative Mouse",    // 6: Relative Mouse HID Interface
};

#define TUSB_DESC_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TOTAL_HID_INSTANCES * TUD_HID_DESC_LEN)

#if (TUD_OPT_HIGH_SPEED)
static const uint8_t s_hid_hs_config_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, TOTAL_HID_INSTANCES, 0, TUSB_DESC_TOTAL_LEN,
                          TUSB_DESC_CONFIG_ATT_SELF_POWERED | TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 0),
    TUD_HID_DESCRIPTOR(ITF_NUM_KEYBOARD, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(desc_hid_keyboard_report), 0x81, CFG_TUD_HID_EP_BUFSIZE, 4),
    TUD_HID_DESCRIPTOR(ITF_NUM_ABS_MOUSE, 5, HID_ITF_PROTOCOL_NONE, sizeof(desc_hid_abs_mouse_report), 0x82, CFG_TUD_HID_EP_BUFSIZE, 4),
    TUD_HID_DESCRIPTOR(ITF_NUM_REL_MOUSE, 6, HID_ITF_PROTOCOL_NONE, sizeof(desc_hid_rel_mouse_report), 0x83, CFG_TUD_HID_EP_BUFSIZE, 4),
};
#endif

static const uint8_t s_hid_fs_config_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, TOTAL_HID_INSTANCES, 0, TUSB_DESC_TOTAL_LEN,
                          TUSB_DESC_CONFIG_ATT_SELF_POWERED | TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 0),
    TUD_HID_DESCRIPTOR(ITF_NUM_KEYBOARD, 4, HID_ITF_PROTOCOL_KEYBOARD, sizeof(desc_hid_keyboard_report), 0x81, CFG_TUD_HID_EP_BUFSIZE, 1),
    TUD_HID_DESCRIPTOR(ITF_NUM_ABS_MOUSE, 5, HID_ITF_PROTOCOL_NONE, sizeof(desc_hid_abs_mouse_report), 0x82, CFG_TUD_HID_EP_BUFSIZE, 1),
    TUD_HID_DESCRIPTOR(ITF_NUM_REL_MOUSE, 6, HID_ITF_PROTOCOL_NONE, sizeof(desc_hid_rel_mouse_report), 0x83, CFG_TUD_HID_EP_BUFSIZE, 1),
};

typedef enum {
    HID_CMD_KEYBOARD_REPORT,
    HID_CMD_MOUSE_ABS,
    HID_CMD_MOUSE_REL,
    HID_CMD_LIVENESS_PROBE,
    HID_CMD_HARD_REATTACH,
    HID_CMD_LOG_EVENT,
} hid_cmd_type_t;

typedef enum {
    USB_LOG_ATTACHED,
    USB_LOG_DETACHED,
    USB_LOG_SUSPENDED,
    USB_LOG_RESUMED,
    USB_LOG_LEDS,
    USB_LOG_HW_STATE,
    USB_LOG_ZOMBIE,
    USB_LOG_SE0_DETACH,
    USB_LOG_NO_VIDEO_DETACH,
    USB_LOG_UNARMED_SUSP_DETACH,
    USB_LOG_WATCHDOG_DEFER,
    USB_LOG_DMA_SETUP_ERR,
} usb_log_kind_t;

typedef struct {
    hid_cmd_type_t type;
    union {
        struct {
            uint8_t modifiers;
            uint8_t keycodes[6];
        } kbd;
        struct {
            uint16_t x;
            uint16_t y;
            uint8_t buttons;
            int8_t wheel;
            int8_t pan;
        } mouse_abs;
        struct {
            int8_t dx;
            int8_t dy;
            uint8_t buttons;
            int8_t wheel;
            int8_t pan;
        } mouse_rel;
        struct {
            usb_log_kind_t kind;
            uint8_t u8_a;
            uint8_t u8_b;
            uint32_t u32_a;
            const char *tag;
        } log;
    };
} hid_event_t;

static QueueHandle_t s_hid_queue = NULL;
static SemaphoreHandle_t s_hid_mutex = NULL;

static volatile uint32_t s_hid_desc_reqs = 0;
static uint32_t s_last_desc_reqs = 0;
static volatile uint32_t s_mount_desc_reqs = 0;
static volatile uint32_t s_kbd_report_ok = 0;
static esp_timer_handle_t s_watchdog_timer = NULL;
static esp_timer_handle_t s_bus_mon_timer = NULL;
static int s_watchdog_try = 0;
static int s_watchdog_defer_count = 0;
static volatile bool s_was_mounted = false;
static volatile bool s_reattaching = false;
static volatile bool s_hard_reattach_pending = false;
static volatile bool s_sof_recent = false;
static volatile bool s_hid_driver_alive = false;
static volatile bool s_probe_in_flight = false;
static volatile bool s_kbd_any_key_down = false;
static uint8_t s_abs_btn_held = 0;
static uint16_t s_last_abs_x = 0;
static uint16_t s_last_abs_y = 0;
static uint8_t s_rel_btn_held = 0;
static volatile bool s_pending_kbd_up = false;
static volatile bool s_pending_kbd_state = false;
static uint8_t s_pending_kbd_report[8] = {0};
static volatile bool s_pending_abs_up = false;
static volatile bool s_pending_rel_up = false;
static volatile bool s_overflow_kbd_up = false;
static volatile bool s_overflow_abs_up = false;
static volatile uint16_t s_overflow_abs_x = 0;
static volatile uint16_t s_overflow_abs_y = 0;
static volatile bool s_overflow_rel_up = false;
static volatile bool s_host_video_present = false;
static volatile bool s_ever_saw_host_video = false;
static volatile int64_t s_mount_ts_us = 0;
static volatile int64_t s_kbd_busy_since_us = 0;
static volatile int64_t s_last_zombie_reattach_us = 0;
static volatile uint32_t s_dma_setup_err_count = 0;
static volatile bool s_dma_err_since_install = false;
static volatile int64_t s_dma_err_reattach_due_us = 0;
static volatile bool s_remote_wakeup_en = false;
static uint16_t s_unarmed_susp_ticks = 0;
static volatile int64_t s_last_input_reattach_us = 0;
static int s_zombie_reattach_tries = 0;
static uint16_t s_last_fnsof = 0;
static uint16_t s_se0_ticks = 0;
static uint16_t s_no_video_idle_ticks = 0;
static volatile uint8_t s_led_mask = 0;
static volatile uint32_t s_led_update_seq = 0;

static void usb_clear_input_hold_state(void)
{
    s_kbd_any_key_down = false;
    s_abs_btn_held = 0;
    s_rel_btn_held = 0;
    s_pending_kbd_up = false;
    s_pending_kbd_state = false;
    memset(s_pending_kbd_report, 0, sizeof(s_pending_kbd_report));
    s_pending_abs_up = false;
    s_pending_rel_up = false;
    s_overflow_kbd_up = false;
    s_overflow_abs_up = false;
    s_overflow_rel_up = false;
}

static void usb_enqueue_log(usb_log_kind_t kind, uint8_t a, uint8_t b, uint32_t u32, const char *tag)
{
    if (!s_hid_queue) {
        return;
    }
    hid_event_t ev = {
        .type = HID_CMD_LOG_EVENT,
        .log = {
            .kind = kind,
            .u8_a = a,
            .u8_b = b,
            .u32_a = u32,
            .tag = tag,
        },
    };
    (void)xQueueSend(s_hid_queue, &ev, 0);
}

static void clear_led_status_on_detach(void)
{
    if (__atomic_exchange_n(&s_led_mask, 0, __ATOMIC_SEQ_CST) != 0) {
        __atomic_fetch_add(&s_led_update_seq, 1, __ATOMIC_SEQ_CST);
    }
}

static void usb_notify_host_unplugged(void)
{
    s_sof_recent = false;
    usb_clear_input_hold_state();
    clear_led_status_on_detach();
    if (tud_inited() && (tud_mounted() || tud_connected())) {
        dcd_event_bus_signal(s_usb_port_routes[s_usb_port].controller_port, DCD_EVENT_UNPLUGGED, false);
    }
}

static void usb_mark_kbd_driver_alive(void)
{
    __atomic_fetch_add(&s_kbd_report_ok, 1, __ATOMIC_SEQ_CST);
    s_hid_driver_alive = true;
    s_probe_in_flight = false;
    s_kbd_busy_since_us = 0;
    s_zombie_reattach_tries = 0;
    s_watchdog_try = 0;
    s_watchdog_defer_count = 0;
}

static void usb_prepare_detached_phy(void)
{
    if (s_usb_port != USB_HID_PORT_USB_A) {
        return;
    }
    usb_phy_set_otg_suspend_state(false);
#if (TUD_OPT_HIGH_SPEED)
    // Keep TinyUSB default GUSBCFG.usbtrdtim=5 for 16-bit 30MHz UTMI+ PHY
    USB_HID_DWC.dcfg_reg.devspd = s_usb_port_routes[s_usb_port].full_speed_devspd;
#endif
#if CONFIG_IDF_TARGET_ESP32P4 && !CONFIG_ESP32P4_SELECTS_REV_LESS_V3
    // Briefly pulse UTMI 15k pulldowns while SDIS=1 to bleed residual pad charge on floating lines
    LP_SYS.hp_usb_otghs_phy_ctrl.hp_utmiotg_dppulldown = 1;
    LP_SYS.hp_usb_otghs_phy_ctrl.hp_utmiotg_dmpulldown = 1;
    vTaskDelay(pdMS_TO_TICKS(2));
    LP_SYS.hp_usb_otghs_phy_ctrl.hp_utmiotg_dppulldown = 0;
    LP_SYS.hp_usb_otghs_phy_ctrl.hp_utmiotg_dmpulldown = 0;
#endif
}

static void log_usb_hw_state_raw(const char *ctx)
{
    if (!tud_inited()) {
        return;
    }
    uint32_t gotgctl = USB_HID_DWC.gotgctl_reg.val;
    uint32_t gusbcfg = USB_HID_DWC.gusbcfg_reg.val;
    uint32_t dcfg = USB_HID_DWC.dcfg_reg.val;
    uint32_t dctl = USB_HID_DWC.dctl_reg.val;
    uint32_t dsts = USB_HID_DWC.dsts_reg.val;
    uint32_t gintsts = USB_HID_DWC.gintsts_reg.val;
    uint32_t doepctl0 = USB_HID_DWC.doepctl0_reg.val;
    uint32_t doeptsiz0 = USB_HID_DWC.doeptsiz0_reg.val;
    uint32_t doepdma0 = USB_HID_DWC.doepdma0_reg.val;
    uint32_t diepctl0 = USB_HID_DWC.diepctl0_reg.val;
    const char *label = ctx ? ctx : "?";
    ESP_LOGI(TAG,
             "USB state [%s]: c=%d m=%d a=%d sof=%d req=%lu ok=%lu GOTG=0x%08lX "
             "GCFG=0x%08lX(t=%u) DCFG=0x%08lX(s=%u,ad=%u) DCTL=0x%08lX DSTS=0x%08lX(ln=%u,es=%u,sp=%u,fn=%u)",
             label,
             (int)tud_connected(),
             (int)tud_mounted(),
             (int)s_hid_driver_alive,
             (int)s_sof_recent,
             (unsigned long)s_hid_desc_reqs,
             (unsigned long)s_kbd_report_ok,
             (unsigned long)gotgctl,
             (unsigned long)gusbcfg,
             (unsigned)((gusbcfg >> 10) & 0xFU),
             (unsigned long)dcfg,
             (unsigned)(dcfg & 0x3U),
             (unsigned)((dcfg >> 4) & 0x7FU),
             (unsigned long)dctl,
             (unsigned long)dsts,
             (unsigned)((dsts >> 22) & 0x3U),
             (unsigned)((dsts >> 1) & 0x3U),
             (unsigned)(dsts & 0x1U),
             (unsigned)((dsts >> 8) & 0x3FFFU));
    ESP_LOGI(TAG,
             "USB EP0 [%s]: DOEPCTL0=0x%08lX DOEPTSIZ0=0x%08lX DOEPDMA0=0x%08lX DIEPCTL0=0x%08lX GINTSTS=0x%08lX",
             label,
             (unsigned long)doepctl0,
             (unsigned long)doeptsiz0,
             (unsigned long)doepdma0,
             (unsigned long)diepctl0,
             (unsigned long)gintsts);
}

static void log_usb_hw_state(const char *ctx)
{
    if (s_reattaching || !tud_inited()) {
        return;
    }
    log_usb_hw_state_raw(ctx);
}

static void usb_request_hard_reattach(void)
{
    if (!s_hid_queue) {
        return;
    }
    if (__atomic_exchange_n(&s_reattaching, true, __ATOMIC_SEQ_CST)) {
        return;
    }
    s_hid_driver_alive = false;
    s_probe_in_flight = false;
    s_kbd_busy_since_us = 0;
    s_hard_reattach_pending = true;
    hid_event_t ev = { .type = HID_CMD_HARD_REATTACH };
    (void)xQueueSendToFront(s_hid_queue, &ev, 0);
}

static int64_t usb_watchdog_next_delay_us(void)
{
    if (s_watchdog_try < 3) {
        return 12000000LL;
    }
    if (s_host_video_present || !s_ever_saw_host_video) {
        return 30000000LL;
    }
    return 90000000LL;
}

static void usb_check_unmount_and_arm_watchdog(void)
{
    bool mounted_now = tud_mounted();
    if (s_was_mounted && !mounted_now) {
        s_hid_driver_alive = false;
        s_probe_in_flight = false;
        s_kbd_busy_since_us = 0;
    }
    s_was_mounted = mounted_now;

    if (!mounted_now && !s_reattaching && s_watchdog_timer && !esp_timer_is_active(s_watchdog_timer)) {
        s_last_desc_reqs = s_hid_desc_reqs;
        s_watchdog_defer_count = 0;
        int64_t delay_us = (s_watchdog_try < 3) ? 10000000LL : usb_watchdog_next_delay_us();
        (void)esp_timer_start_once(s_watchdog_timer, delay_us);
    }
}

static void usb_bus_monitor_cb(void *arg)
{
    (void)arg;
    if (s_reattaching || !tud_inited()) {
        s_sof_recent = false;
        s_se0_ticks = 0;
        s_no_video_idle_ticks = 0;
        s_unarmed_susp_ticks = 0;
        return;
    }

    int64_t dma_due_us = s_dma_err_reattach_due_us;
    if (dma_due_us != 0 && esp_timer_get_time() >= dma_due_us) {
        s_dma_err_reattach_due_us = 0;
        if (s_watchdog_try < 1000) {
            s_watchdog_try++;
        }
        usb_request_hard_reattach();
        return;
    }

    if ((USB_HID_DWC.dctl_reg.val & 0x2U) != 0) {
        s_sof_recent = false;
        s_se0_ticks = 0;
        s_no_video_idle_ticks = 0;
        s_unarmed_susp_ticks = 0;
        return;
    }

    uint32_t dsts = USB_HID_DWC.dsts_reg.val;
    uint16_t fnsof = (uint16_t)((dsts >> 8) & 0x3FFFU);
    bool susp = (dsts & 0x1U) != 0;
    uint8_t lnsts = (uint8_t)((dsts >> 22) & 0x3U);

    if (fnsof != s_last_fnsof && !susp) {
        s_last_fnsof = fnsof;
        s_sof_recent = true;
        s_se0_ticks = 0;
        s_no_video_idle_ticks = 0;
        s_unarmed_susp_ticks = 0;

        if (tud_mounted() && !tud_suspended()) {
            int64_t now_us = esp_timer_get_time();
            uint32_t desc_delta = s_hid_desc_reqs - s_mount_desc_reqs;
            int64_t probe_grace_us = (desc_delta >= TOTAL_HID_INSTANCES) ? 20000000LL : 4500000LL;

            if (s_hid_driver_alive && s_kbd_report_ok == 0 && !s_probe_in_flight &&
                !s_kbd_any_key_down && s_hid_queue && (now_us - s_mount_ts_us) >= probe_grace_us) {
                hid_event_t ev = { .type = HID_CMD_LIVENESS_PROBE };
                (void)xQueueSend(s_hid_queue, &ev, 0);
            }

            bool ep_stuck = s_probe_in_flight || !tud_hid_n_ready(ITF_NUM_KEYBOARD);
            if (ep_stuck) {
                if (s_kbd_busy_since_us == 0) {
                    s_kbd_busy_since_us = now_us;
                } else if ((now_us - s_kbd_busy_since_us) >= 3000000LL) {
                    if (s_hid_driver_alive) {
                        s_hid_driver_alive = false;
                        usb_enqueue_log(USB_LOG_ZOMBIE, (uint8_t)s_zombie_reattach_tries, 0,
                                        desc_delta, NULL);
                    }
                    static const int64_t backoff_us[5] = { 0, 15000000LL, 30000000LL, 60000000LL, 60000000LL };
                    int idx = s_zombie_reattach_tries < 4 ? s_zombie_reattach_tries : 4;
                    if ((now_us - s_last_zombie_reattach_us) >= backoff_us[idx]) {
                        if (s_zombie_reattach_tries < 1000) {
                            s_zombie_reattach_tries++;
                        }
                        s_last_zombie_reattach_us = now_us;
                        usb_request_hard_reattach();
                    } else if (!s_reattaching) {
                        usb_enqueue_log(USB_LOG_HW_STATE, 0, 0, 0, "zombie_mount");
                    }
                }
            } else {
                s_kbd_busy_since_us = 0;
            }
        }
        usb_check_unmount_and_arm_watchdog();
        return;
    }

    s_last_fnsof = fnsof;
    s_sof_recent = false;

    if (susp && (tud_mounted() || tud_connected()) && !s_remote_wakeup_en) {
        if (s_unarmed_susp_ticks < 1000) {
            s_unarmed_susp_ticks++;
        }
        if (s_unarmed_susp_ticks >= 4) { // 2.0s at 500ms period
            s_unarmed_susp_ticks = 0;
            usb_enqueue_log(USB_LOG_UNARMED_SUSP_DETACH, 0, 0, 0, NULL);
            usb_notify_host_unplugged();
            usb_check_unmount_and_arm_watchdog();
            return;
        }
    } else {
        s_unarmed_susp_ticks = 0;
    }

    if (lnsts == 0) {
        if (s_se0_ticks < 1000) {
            s_se0_ticks++;
        }
    } else {
        s_se0_ticks = 0;
    }

    if (s_ever_saw_host_video && !s_host_video_present) {
        if (s_no_video_idle_ticks < 1000) {
            s_no_video_idle_ticks++;
        }
    } else {
        s_no_video_idle_ticks = 0;
    }

    if (s_se0_ticks >= 3 && (tud_mounted() || tud_connected())) {
        usb_enqueue_log(USB_LOG_SE0_DETACH, 0, 0, 0, NULL);
        usb_notify_host_unplugged();
        usb_check_unmount_and_arm_watchdog();
        return;
    }

    if (s_no_video_idle_ticks >= 10 && (tud_mounted() || tud_connected()) && !s_remote_wakeup_en) {
        usb_enqueue_log(USB_LOG_NO_VIDEO_DETACH, 0, 0, 0, NULL);
        usb_notify_host_unplugged();
    }

    usb_check_unmount_and_arm_watchdog();
}

static void usb_watchdog_cb(void *arg)
{
    (void)arg;
    if (s_reattaching || !tud_inited()) {
        return;
    }
    if (usb_hid_is_mounted()) {
        s_watchdog_defer_count = 0;
        if (s_kbd_report_ok > 0) {
            s_watchdog_try = 0;
        }
        return;
    }

    uint32_t cur_reqs = s_hid_desc_reqs;
    if (cur_reqs != s_last_desc_reqs && s_watchdog_defer_count < 2) {
        s_last_desc_reqs = cur_reqs;
        s_watchdog_defer_count++;
        usb_enqueue_log(USB_LOG_HW_STATE, 0, 0, 0, "watchdog");
        usb_enqueue_log(USB_LOG_WATCHDOG_DEFER, (uint8_t)tud_connected(), (uint8_t)s_watchdog_defer_count, 0, NULL);
        (void)esp_timer_start_once(s_watchdog_timer, 5000000LL);
        return;
    }
    if (s_sof_recent && tud_connected() && s_watchdog_defer_count < 2) {
        s_watchdog_defer_count++;
        usb_enqueue_log(USB_LOG_HW_STATE, 0, 0, 0, "watchdog");
        usb_enqueue_log(USB_LOG_WATCHDOG_DEFER, (uint8_t)tud_connected(), (uint8_t)s_watchdog_defer_count, 0, NULL);
        (void)esp_timer_start_once(s_watchdog_timer, 5000000LL);
        return;
    }
    if (s_sof_recent && !tud_connected() && s_watchdog_defer_count < 1) {
        s_watchdog_defer_count++;
        usb_enqueue_log(USB_LOG_HW_STATE, 0, 0, 0, "watchdog");
        usb_enqueue_log(USB_LOG_WATCHDOG_DEFER, (uint8_t)tud_connected(), (uint8_t)s_watchdog_defer_count, 0, NULL);
        (void)esp_timer_start_once(s_watchdog_timer, 5000000LL);
        return;
    }
    s_watchdog_defer_count = 0;

    if (s_watchdog_try < 1000) {
        s_watchdog_try++;
    }
    usb_request_hard_reattach();
}

static void usb_hid_event_cb(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    if (!event) return;
    if (event->id == TINYUSB_EVENT_ATTACHED) {
        s_sof_recent = true;
        s_se0_ticks = 0;
        s_no_video_idle_ticks = 0;
        s_remote_wakeup_en = false;
        s_unarmed_susp_ticks = 0;
        s_watchdog_try = 0;
        s_watchdog_defer_count = 0;
        s_was_mounted = true;
        s_mount_ts_us = esp_timer_get_time();
        s_mount_desc_reqs = s_hid_desc_reqs;
        s_kbd_report_ok = 0;
        s_probe_in_flight = false;
        usb_clear_input_hold_state();
        s_kbd_busy_since_us = 0;
        s_hid_driver_alive = true;
        s_last_fnsof = (uint16_t)((USB_HID_DWC.dsts_reg.val >> 8) & 0x3FFFU);
        usb_enqueue_log(USB_LOG_ATTACHED, event->rhport, (uint8_t)tud_speed_get(), 0, NULL);
    } else if (event->id == TINYUSB_EVENT_DETACHED) {
        s_sof_recent = false;
        s_was_mounted = false;
        s_remote_wakeup_en = false;
        s_unarmed_susp_ticks = 0;
        s_hid_driver_alive = false;
        s_probe_in_flight = false;
        usb_clear_input_hold_state();
        s_kbd_busy_since_us = 0;
        clear_led_status_on_detach();
        usb_enqueue_log(USB_LOG_DETACHED, 0, 0, 0, NULL);
#ifdef CONFIG_TINYUSB_SUSPEND_CALLBACK
    } else if (event->id == TINYUSB_EVENT_SUSPENDED) {
        s_probe_in_flight = false;
        s_kbd_busy_since_us = 0;
        s_remote_wakeup_en = event->suspended.remote_wakeup;
        s_unarmed_susp_ticks = 0;
        usb_enqueue_log(USB_LOG_SUSPENDED, (uint8_t)event->suspended.remote_wakeup, 0, 0, NULL);
#endif
#ifdef CONFIG_TINYUSB_RESUME_CALLBACK
    } else if (event->id == TINYUSB_EVENT_RESUMED) {
        s_kbd_busy_since_us = 0;
        s_unarmed_susp_ticks = 0;
        if (tud_mounted()) {
            s_sof_recent = true;
            s_se0_ticks = 0;
            s_no_video_idle_ticks = 0;
            s_last_fnsof = (uint16_t)((USB_HID_DWC.dsts_reg.val >> 8) & 0x3FFFU);
        }
        usb_enqueue_log(USB_LOG_RESUMED, 0, 0, 0, NULL);
#endif
    }
}

// -----------------------------------------------------------------------------
// TinyUSB Callback Implementations
// -----------------------------------------------------------------------------

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    s_hid_desc_reqs++;
    if (instance == ITF_NUM_KEYBOARD) {
        return desc_hid_keyboard_report;
    } else if (instance == ITF_NUM_ABS_MOUSE) {
        return desc_hid_abs_mouse_report;
    } else if (instance == ITF_NUM_REL_MOUSE) {
        return desc_hid_rel_mouse_report;
    }
    return NULL;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer, uint16_t reqlen)
{
    (void)report_id;
    if (!buffer || reqlen == 0) {
        return 0;
    }
    if (report_type == HID_REPORT_TYPE_OUTPUT && instance == ITF_NUM_KEYBOARD) {
        buffer[0] = __atomic_load_n(&s_led_mask, __ATOMIC_SEQ_CST);
        usb_mark_kbd_driver_alive();
        return 1;
    }
    if (report_type == HID_REPORT_TYPE_INPUT) {
        uint16_t rep_sz = 0;
        if (instance == ITF_NUM_KEYBOARD) {
            rep_sz = 8;
        } else if (instance == ITF_NUM_ABS_MOUSE) {
            rep_sz = sizeof(espcua_abs_mouse_report_t);
        } else if (instance == ITF_NUM_REL_MOUSE) {
            rep_sz = 5;
        }
        if (rep_sz > 0) {
            uint16_t n = reqlen < rep_sz ? reqlen : rep_sz;
            memset(buffer, 0, n);
            if (instance == ITF_NUM_KEYBOARD) {
                usb_mark_kbd_driver_alive();
            }
            return n;
        }
    }
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer, uint16_t bufsize)
{
    (void)report_id;
    (void)report_type;
    if (instance == ITF_NUM_KEYBOARD && bufsize > 0) {
        usb_mark_kbd_driver_alive();
        uint8_t leds = buffer[0] & 0x07U;
        uint8_t prev = __atomic_exchange_n(&s_led_mask, leds, __ATOMIC_SEQ_CST);
        if (prev != leds) {
            __atomic_fetch_add(&s_led_update_seq, 1, __ATOMIC_SEQ_CST);
            usb_enqueue_log(USB_LOG_LEDS, leds, 0, 0, NULL);
        }
    }
}

void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report, uint16_t len)
{
    (void)report;
    (void)len;
    if (instance == ITF_NUM_KEYBOARD) {
        usb_mark_kbd_driver_alive();
    }
}

void tud_dwc2_setup_dma_error_cb(uint8_t rhport)
{
    (void)rhport;
    uint32_t cnt = __atomic_add_fetch(&s_dma_setup_err_count, 1, __ATOMIC_SEQ_CST);
    s_dma_err_since_install = true;
    s_hid_driver_alive = false;
    s_was_mounted = false;
    // Defer hard reattach >=150ms so dma_setup_recover() completes dcd_init()+dcd_int_enable() before uninstall
    s_dma_err_reattach_due_us = esp_timer_get_time() + 150000LL;
    usb_enqueue_log(USB_LOG_DMA_SETUP_ERR, 0, 0, cnt, NULL);
}

// -----------------------------------------------------------------------------
// Event Queue & Worker Thread
// -----------------------------------------------------------------------------

static esp_err_t usb_install_tinyusb_fs(uint32_t se0_ms)
{
    esp_log_level_set("tusb_desc", ESP_LOG_WARN);
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_hid_event_cb);
    tusb_cfg.port = s_usb_port_routes[s_usb_port].controller_port;
    tusb_cfg.task.xCoreID = 0;
    tusb_cfg.task.priority = 10;
    tusb_cfg.descriptor.device = &s_hid_device_descriptor;
    tusb_cfg.descriptor.full_speed_config = s_hid_fs_config_descriptor;
    tusb_cfg.descriptor.string = s_hid_string_descriptor;
    tusb_cfg.descriptor.string_count = sizeof(s_hid_string_descriptor) / sizeof(s_hid_string_descriptor[0]);
#if (TUD_OPT_HIGH_SPEED)
    tusb_cfg.descriptor.qualifier = NULL;
    tusb_cfg.descriptor.high_speed_config = s_hid_hs_config_descriptor;
#endif
    s_dma_err_since_install = false;

    // Preempt TinyUSB task (prio 10) right after tusb_rhport_init() so HS connect never exceeds USB hub debounce
    UBaseType_t orig_prio = uxTaskPriorityGet(NULL);
    if (orig_prio <= tusb_cfg.task.priority) {
        vTaskPrioritySet(NULL, tusb_cfg.task.priority + 1);
    }

    esp_err_t ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        if (orig_prio <= tusb_cfg.task.priority) {
            vTaskPrioritySet(NULL, orig_prio);
        }
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(ret));
        return ret;
    }

    tud_disconnect();
    usb_notify_host_unplugged();
    usb_prepare_detached_phy();
    if (orig_prio <= tusb_cfg.task.priority) {
        vTaskPrioritySet(NULL, orig_prio);
    }

    vTaskDelay(pdMS_TO_TICKS(se0_ms));
    log_usb_hw_state_raw("se0_passive_init");
    USB_HID_DWC.gintsts_reg.val = (1U << 23);
    s_last_fnsof = (uint16_t)((USB_HID_DWC.dsts_reg.val >> 8) & 0x3FFFU);
    s_sof_recent = false;
    s_se0_ticks = 0;
    s_no_video_idle_ticks = 0;
    s_remote_wakeup_en = false;
    s_unarmed_susp_ticks = 0;
    s_was_mounted = false;
    s_reattaching = false;
    tud_connect();
    return ESP_OK;
}

static void perform_hard_reattach(void)
{
    s_hard_reattach_pending = false;
    s_dma_err_reattach_due_us = 0;
    s_reattaching = true;
    s_hid_driver_alive = false;
    s_probe_in_flight = false;
    usb_clear_input_hold_state();
    s_kbd_busy_since_us = 0;
    s_sof_recent = false;
    s_remote_wakeup_en = false;
    s_unarmed_susp_ticks = 0;
    s_was_mounted = false;
    clear_led_status_on_detach();

    if (s_watchdog_timer) {
        (void)esp_timer_stop(s_watchdog_timer);
    }

    bool need_full_reinstall = !tud_inited() || s_dma_err_since_install ||
                               (USB_HID_DWC.dcfg_reg.devspd != s_usb_port_routes[s_usb_port].full_speed_devspd) ||
                               (s_watchdog_try > 0 && (s_watchdog_try % 4) == 0);

    ESP_LOGW(TAG,
             "Performing USB %s re-attach (watchdog_try=%d, zombie_try=%d, dma_err=%lu)...",
             need_full_reinstall ? "DWC2 + PHY hardware reset &" : "Full-Speed SE0",
             s_watchdog_try, s_zombie_reattach_tries, (unsigned long)s_dma_setup_err_count);

    if (need_full_reinstall) {
        if (tud_inited()) {
            log_usb_hw_state_raw("pre_reattach");
            tud_disconnect();
            vTaskDelay(pdMS_TO_TICKS(50));
            esp_err_t uerr = tinyusb_driver_uninstall();
            if (uerr != ESP_OK) {
                ESP_LOGW(TAG, "tinyusb_driver_uninstall returned %s", esp_err_to_name(uerr));
            }
        }

        // Let the PHY settle before installing the driver and reattaching.
        vTaskDelay(pdMS_TO_TICKS(200));

        esp_err_t ierr = usb_install_tinyusb_fs(1000);
        s_reattaching = false;
        if (ierr != ESP_OK) {
            ESP_LOGE(TAG, "USB hardware re-attach failed: %s", esp_err_to_name(ierr));
        } else {
            ESP_LOGI(TAG, "USB HID hardware re-attach complete (devspd=%u)",
                     (unsigned)USB_HID_DWC.dcfg_reg.devspd);
        }
    } else {
        log_usb_hw_state_raw("pre_reattach");
        tud_disconnect();
        usb_notify_host_unplugged();
        usb_prepare_detached_phy();
        vTaskDelay(pdMS_TO_TICKS(1000));
        log_usb_hw_state_raw("se0_passive_init");
        USB_HID_DWC.gintsts_reg.val = (1U << 23);
        s_last_fnsof = (uint16_t)((USB_HID_DWC.dsts_reg.val >> 8) & 0x3FFFU);
        s_se0_ticks = 0;
        s_no_video_idle_ticks = 0;
        s_reattaching = false;
        tud_connect();
        ESP_LOGI(TAG, "USB HID Full-Speed SE0 re-attach complete (devspd=%u)",
                 (unsigned)USB_HID_DWC.dcfg_reg.devspd);
    }

    if (s_watchdog_timer) {
        s_watchdog_defer_count = 0;
        s_last_desc_reqs = s_hid_desc_reqs;
        (void)esp_timer_start_once(s_watchdog_timer, usb_watchdog_next_delay_us());
    }
}

static void handle_deferred_log_event(const hid_event_t *event)
{
    if (!event) {
        return;
    }
    switch (event->log.kind) {
    case USB_LOG_ATTACHED:
        ESP_LOGI(TAG, "USB HID mounted by target host (port=%u, speed=%s)",
                 event->log.u8_a,
                 event->log.u8_b == TUSB_SPEED_HIGH ? "High-Speed 480M" : "Full-Speed 12M");
        break;
    case USB_LOG_DETACHED:
        ESP_LOGW(TAG, "USB HID detached from target host");
        break;
    case USB_LOG_SUSPENDED:
        ESP_LOGW(TAG, "USB bus suspended by host (remote_wakeup=%d)", (int)event->log.u8_a);
        break;
    case USB_LOG_RESUMED:
        ESP_LOGI(TAG, "USB bus resumed by host");
        break;
    case USB_LOG_LEDS:
        ESP_LOGI(TAG, "Keyboard LEDs: NumLock=%d, CapsLock=%d, ScrollLock=%d",
                 (event->log.u8_a & 0x01) != 0,
                 (event->log.u8_a & 0x02) != 0,
                 (event->log.u8_a & 0x04) != 0);
        break;
    case USB_LOG_HW_STATE:
        log_usb_hw_state(event->log.tag);
        break;
    case USB_LOG_ZOMBIE:
        ESP_LOGW(TAG,
                 "USB HID zombie mount detected (EP0x81 unpolled 2.0s, desc_delta=%lu, tries=%u) -> marking unmounted",
                 (unsigned long)event->log.u32_a, (unsigned)event->log.u8_a);
        break;
    case USB_LOG_SE0_DETACH:
        ESP_LOGW(TAG, "USB bus held in SE0 for 1.5s (host powered off) -> detaching");
        break;
    case USB_LOG_NO_VIDEO_DETACH:
        ESP_LOGW(TAG, "HDMI power/signal lost and USB bus idle for 5.0s -> detaching");
        break;
    case USB_LOG_UNARMED_SUSP_DETACH:
        ESP_LOGW(TAG, "USB bus in unarmed suspend for 2.0s (unplugged or port dropped) -> detaching");
        break;
    case USB_LOG_WATCHDOG_DEFER:
        ESP_LOGI(TAG, "USB host enumeration active (connected=%u, defer=%u); deferring re-attach 5s",
                 (unsigned)event->log.u8_a, (unsigned)event->log.u8_b);
        break;
    case USB_LOG_DMA_SETUP_ERR:
        ESP_LOGW(TAG, "USB DWC2 SETUP DMA underflow #%lu (corrupted/short wire SETUP packet) -> restoring Full-Speed 12M",
                 (unsigned long)event->log.u32_a);
        break;
    default:
        break;
    }
}

static bool kbd_report_has_any_down(uint8_t modifiers, const uint8_t keycodes[6])
{
    if (modifiers != 0) {
        return true;
    }
    if (keycodes) {
        for (int i = 0; i < 6; i++) {
            if (keycodes[i] != 0) {
                return true;
            }
        }
    }
    return false;
}

static void hid_latch_unsent_release(const hid_event_t *event)
{
    if (!event || !tud_mounted() || s_reattaching) {
        return;
    }
    if (event->type == HID_CMD_KEYBOARD_REPORT) {
        if (!kbd_report_has_any_down(event->kbd.modifiers, event->kbd.keycodes)) {
            s_pending_kbd_up = true;
            s_pending_kbd_state = false;
        } else if (s_kbd_any_key_down) {
            s_pending_kbd_report[0] = event->kbd.modifiers;
            s_pending_kbd_report[1] = 0;
            memcpy(&s_pending_kbd_report[2], event->kbd.keycodes, 6);
            s_pending_kbd_state = true;
        }
    } else if (event->type == HID_CMD_MOUSE_ABS) {
        s_last_abs_x = event->mouse_abs.x;
        s_last_abs_y = event->mouse_abs.y;
        if (event->mouse_abs.buttons == 0 && s_abs_btn_held != 0) {
            s_pending_abs_up = true;
        }
    } else if (event->type == HID_CMD_MOUSE_REL) {
        if (event->mouse_rel.buttons == 0 && s_rel_btn_held != 0) {
            s_pending_rel_up = true;
        }
    }
}

static void hid_try_flush_pending_releases(void)
{
    if (s_hid_queue && uxQueueMessagesWaiting(s_hid_queue) == 0) {
        if (s_overflow_kbd_up) {
            s_overflow_kbd_up = false;
            s_pending_kbd_up = true;
            s_pending_kbd_state = false;
        }
        if (s_overflow_abs_up) {
            s_overflow_abs_up = false;
            s_last_abs_x = s_overflow_abs_x;
            s_last_abs_y = s_overflow_abs_y;
            if (s_abs_btn_held != 0) {
                s_pending_abs_up = true;
            }
        }
        if (s_overflow_rel_up) {
            s_overflow_rel_up = false;
            if (s_rel_btn_held != 0) {
                s_pending_rel_up = true;
            }
        }
    }

    if (!(s_pending_kbd_up || s_pending_kbd_state || s_pending_abs_up || s_pending_rel_up)) {
        return;
    }

    if (!tud_mounted() || s_reattaching) {
        usb_clear_input_hold_state();
        return;
    }

    if (!usb_hid_is_mounted()) {
        return;
    }

    if (tud_suspended() || (USB_HID_DWC.dsts_reg.val & 0x1U) != 0) {
        if (tud_suspended() && tud_remote_wakeup()) {
            for (int w = 0; w < 8 && (tud_suspended() || (USB_HID_DWC.dsts_reg.val & 0x1U) != 0); w++) {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
        if (tud_suspended() || (USB_HID_DWC.dsts_reg.val & 0x1U) != 0) {
            return;
        }
    }

    if (s_pending_kbd_up && tud_hid_n_ready(ITF_NUM_KEYBOARD)) {
        uint8_t zero_kbd[8] = {0};
        if (tud_hid_n_report(ITF_NUM_KEYBOARD, 0, zero_kbd, sizeof(zero_kbd))) {
            s_kbd_any_key_down = false;
            s_pending_kbd_up = false;
            s_pending_kbd_state = false;
        }
    } else if (s_pending_kbd_state && tud_hid_n_ready(ITF_NUM_KEYBOARD)) {
        if (tud_hid_n_report(ITF_NUM_KEYBOARD, 0, s_pending_kbd_report, sizeof(s_pending_kbd_report))) {
            s_kbd_any_key_down = kbd_report_has_any_down(s_pending_kbd_report[0], &s_pending_kbd_report[2]);
            s_pending_kbd_state = false;
        }
    }

    if (s_pending_abs_up && tud_hid_n_ready(ITF_NUM_ABS_MOUSE)) {
        espcua_abs_mouse_report_t rep = {
            .buttons = 0,
            .x = s_last_abs_x,
            .y = s_last_abs_y,
            .wheel = 0,
            .pan = 0,
        };
        if (tud_hid_n_report(ITF_NUM_ABS_MOUSE, 0, &rep, sizeof(rep))) {
            s_abs_btn_held = 0;
            s_pending_abs_up = false;
        }
    }

    if (s_pending_rel_up && tud_hid_n_ready(ITF_NUM_REL_MOUSE)) {
        int8_t rep[5] = {0, 0, 0, 0, 0};
        if (tud_hid_n_report(ITF_NUM_REL_MOUSE, 0, rep, sizeof(rep))) {
            s_rel_btn_held = 0;
            s_pending_rel_up = false;
        }
    }
}

static void hid_worker_task(void *pvParameters)
{
    ESP_LOGI(TAG, "USB HID event processor task started on core %d", xPortGetCoreID());

    hid_event_t event;
    while (1) {
        if (s_hard_reattach_pending) {
            perform_hard_reattach();
            continue;
        }

        hid_try_flush_pending_releases();
        bool has_pending_release = s_pending_kbd_up || s_pending_kbd_state ||
                                   s_pending_abs_up || s_pending_rel_up ||
                                   s_overflow_kbd_up || s_overflow_abs_up || s_overflow_rel_up;
        TickType_t rx_wait = has_pending_release ? pdMS_TO_TICKS(10) : portMAX_DELAY;

        if (xQueueReceive(s_hid_queue, &event, rx_wait) == pdTRUE) {
            if (event.type == HID_CMD_HARD_REATTACH || s_hard_reattach_pending) {
                perform_hard_reattach();
                continue;
            }
            if (event.type == HID_CMD_LOG_EVENT) {
                handle_deferred_log_event(&event);
                continue;
            }
            if (event.type == HID_CMD_LIVENESS_PROBE) {
                if (tud_mounted() && !s_reattaching && !tud_suspended() &&
                    !(USB_HID_DWC.dsts_reg.val & 0x1U) &&
                    s_kbd_report_ok == 0 && !s_kbd_any_key_down &&
                    !s_pending_kbd_up && !s_pending_kbd_state &&
                    tud_hid_n_ready(ITF_NUM_KEYBOARD)) {
                    uint8_t zero_rep[8] = {0};
                    s_probe_in_flight = true;
                    if (!tud_hid_n_report(ITF_NUM_KEYBOARD, 0, zero_rep, sizeof(zero_rep))) {
                        s_probe_in_flight = false;
                    }
                }
                continue;
            }
            if (!usb_hid_is_mounted()) {
                hid_latch_unsent_release(&event);
                if (!s_reattaching && !(tud_mounted() && tud_suspended() && s_remote_wakeup_en)) {
                    int64_t now_us = esp_timer_get_time();
                    if ((now_us - s_last_input_reattach_us) >= 8000000LL) {
                        s_last_input_reattach_us = now_us;
                        usb_request_hard_reattach();
                    }
                }
                continue;
            }

            if (tud_suspended() || (USB_HID_DWC.dsts_reg.val & 0x1U) != 0) {
                if (tud_suspended() && tud_remote_wakeup()) {
                    for (int w = 0; w < 12 && (tud_suspended() || (USB_HID_DWC.dsts_reg.val & 0x1U) != 0); w++) {
                        vTaskDelay(pdMS_TO_TICKS(5));
                    }
                }
            }
            if (tud_suspended() || (USB_HID_DWC.dsts_reg.val & 0x1U) != 0) {
                hid_latch_unsent_release(&event);
                int64_t now_us = esp_timer_get_time();
                if ((now_us - s_last_input_reattach_us) >= 5000000LL) {
                    s_last_input_reattach_us = now_us;
                    usb_request_hard_reattach();
                }
                continue;
            }

            if (event.type == HID_CMD_MOUSE_ABS && event.mouse_abs.wheel == 0 && event.mouse_abs.pan == 0) {
                hid_event_t next_ev;
                while (xQueuePeek(s_hid_queue, &next_ev, 0) == pdTRUE &&
                       next_ev.type == HID_CMD_MOUSE_ABS &&
                       next_ev.mouse_abs.buttons == event.mouse_abs.buttons &&
                       next_ev.mouse_abs.wheel == 0 &&
                       next_ev.mouse_abs.pan == 0) {
                    (void)xQueueReceive(s_hid_queue, &event, 0);
                }
            }

            uint8_t target_itf = ITF_NUM_KEYBOARD;
            bool is_release_report = false;
            bool kbd_any_down = false;
            if (event.type == HID_CMD_KEYBOARD_REPORT) {
                kbd_any_down = kbd_report_has_any_down(event.kbd.modifiers, event.kbd.keycodes);
                is_release_report = !kbd_any_down || s_kbd_any_key_down;
            } else if (event.type == HID_CMD_MOUSE_ABS) {
                target_itf = ITF_NUM_ABS_MOUSE;
                s_last_abs_x = event.mouse_abs.x;
                s_last_abs_y = event.mouse_abs.y;
                is_release_report = (event.mouse_abs.buttons == 0) && (s_abs_btn_held != 0 || s_pending_abs_up);
            } else if (event.type == HID_CMD_MOUSE_REL) {
                target_itf = ITF_NUM_REL_MOUSE;
                is_release_report = (event.mouse_rel.buttons == 0) && (s_rel_btn_held != 0 || s_pending_rel_up);
            }

            // Give key/button release reports 200ms (100 * 2ms); keep unheld mouse moves short (10ms) for BIOS/GRUB
            int max_wait = is_release_report ? 100 : ((target_itf == ITF_NUM_KEYBOARD) ? 30 : 5);
            int timeout_counter = 0;
            while (!tud_hid_n_ready(target_itf) && timeout_counter < max_wait) {
                vTaskDelay(pdMS_TO_TICKS(2));
                timeout_counter++;
            }

            if (!tud_hid_n_ready(target_itf)) {
                hid_latch_unsent_release(&event);
                continue;
            }

            if (event.type == HID_CMD_KEYBOARD_REPORT) {
                if (kbd_any_down && s_pending_kbd_up) {
                    uint8_t zero_kbd[8] = {0};
                    if (tud_hid_n_report(ITF_NUM_KEYBOARD, 0, zero_kbd, sizeof(zero_kbd))) {
                        s_kbd_any_key_down = false;
                        s_pending_kbd_up = false;
                        s_pending_kbd_state = false;
                    }
                    int w = 0;
                    while (!tud_hid_n_ready(ITF_NUM_KEYBOARD) && w < 30) {
                        vTaskDelay(pdMS_TO_TICKS(2));
                        w++;
                    }
                    if (!tud_hid_n_ready(ITF_NUM_KEYBOARD)) {
                        s_pending_kbd_report[0] = event.kbd.modifiers;
                        s_pending_kbd_report[1] = 0;
                        memcpy(&s_pending_kbd_report[2], event.kbd.keycodes, 6);
                        s_pending_kbd_state = true;
                        continue;
                    }
                }
                // Fixed 8-byte boot keyboard report
                uint8_t report[8];
                report[0] = event.kbd.modifiers;
                report[1] = 0; // Reserved
                memcpy(&report[2], event.kbd.keycodes, 6);
                if (tud_hid_n_report(ITF_NUM_KEYBOARD, 0, report, sizeof(report))) {
                    s_kbd_any_key_down = kbd_any_down;
                    s_pending_kbd_up = false;
                    s_pending_kbd_state = false;
                } else {
                    hid_latch_unsent_release(&event);
                }
            } else if (event.type == HID_CMD_MOUSE_ABS) {
                if (event.mouse_abs.buttons != 0 && s_pending_abs_up) {
                    espcua_abs_mouse_report_t up_rep = {
                        .buttons = 0,
                        .x = s_last_abs_x,
                        .y = s_last_abs_y,
                        .wheel = 0,
                        .pan = 0,
                    };
                    if (tud_hid_n_report(ITF_NUM_ABS_MOUSE, 0, &up_rep, sizeof(up_rep))) {
                        s_abs_btn_held = 0;
                        s_pending_abs_up = false;
                    }
                    int w = 0;
                    while (!tud_hid_n_ready(ITF_NUM_ABS_MOUSE) && w < 10) {
                        vTaskDelay(pdMS_TO_TICKS(2));
                        w++;
                    }
                    if (!tud_hid_n_ready(ITF_NUM_ABS_MOUSE)) {
                        continue;
                    }
                }
                espcua_abs_mouse_report_t rep = {
                    .buttons = event.mouse_abs.buttons,
                    .x = event.mouse_abs.x,
                    .y = event.mouse_abs.y,
                    .wheel = event.mouse_abs.wheel,
                    .pan = event.mouse_abs.pan,
                };
                if (tud_hid_n_report(ITF_NUM_ABS_MOUSE, 0, &rep, sizeof(rep))) {
                    s_abs_btn_held = event.mouse_abs.buttons;
                    s_pending_abs_up = false;
                } else {
                    hid_latch_unsent_release(&event);
                }
            } else if (event.type == HID_CMD_MOUSE_REL) {
                if (event.mouse_rel.buttons != 0 && s_pending_rel_up) {
                    int8_t up_rep[5] = {0, 0, 0, 0, 0};
                    if (tud_hid_n_report(ITF_NUM_REL_MOUSE, 0, up_rep, sizeof(up_rep))) {
                        s_rel_btn_held = 0;
                        s_pending_rel_up = false;
                    }
                    int w = 0;
                    while (!tud_hid_n_ready(ITF_NUM_REL_MOUSE) && w < 10) {
                        vTaskDelay(pdMS_TO_TICKS(2));
                        w++;
                    }
                    if (!tud_hid_n_ready(ITF_NUM_REL_MOUSE)) {
                        continue;
                    }
                }
                int8_t rep[5] = {
                    (int8_t)event.mouse_rel.buttons,
                    event.mouse_rel.dx,
                    event.mouse_rel.dy,
                    event.mouse_rel.wheel,
                    event.mouse_rel.pan
                };
                if (tud_hid_n_report(ITF_NUM_REL_MOUSE, 0, rep, sizeof(rep))) {
                    s_rel_btn_held = event.mouse_rel.buttons;
                    s_pending_rel_up = false;
                } else {
                    hid_latch_unsent_release(&event);
                }
            }
        }
    }
}

// -----------------------------------------------------------------------------
// ASCII to HID Mapping
// -----------------------------------------------------------------------------

typedef struct {
    uint8_t keycode;
    uint8_t shift;
} ascii_to_hid_t;

static const ascii_to_hid_t ascii_map[128] = {
    ['\n'] = {0x28, 0}, // Enter
    ['\r'] = {0x28, 0},
    ['\t'] = {0x2B, 0}, // Tab
    [' ']  = {0x2C, 0}, // Space
    ['!']  = {0x1E, 1}, // Shift + 1
    ['"']  = {0x34, 1}, // Shift + '
    ['#']  = {0x20, 1}, // Shift + 3
    ['$']  = {0x21, 1}, // Shift + 4
    ['%']  = {0x22, 1}, // Shift + 5
    ['&']  = {0x24, 1}, // Shift + 7
    ['\''] = {0x34, 0}, // '
    ['(']  = {0x26, 1}, // Shift + 9
    [')']  = {0x27, 1}, // Shift + 0
    ['*']  = {0x25, 1}, // Shift + 8
    ['+']  = {0x2E, 1}, // Shift + =
    [',']  = {0x36, 0}, // ,
    ['-']  = {0x2D, 0}, // -
    ['.']  = {0x37, 0}, // .
    ['/']  = {0x38, 0}, // /
    ['0']  = {0x27, 0},
    ['1']  = {0x1E, 0},
    ['2']  = {0x1F, 0},
    ['3']  = {0x20, 0},
    ['4']  = {0x21, 0},
    ['5']  = {0x22, 0},
    ['6']  = {0x23, 0},
    ['7']  = {0x24, 0},
    ['8']  = {0x25, 0},
    ['9']  = {0x26, 0},
    [':']  = {0x33, 1}, // Shift + ;
    [';']  = {0x33, 0}, // ;
    ['<']  = {0x36, 1}, // Shift + ,
    ['=']  = {0x2E, 0}, // =
    ['>']  = {0x37, 1}, // Shift + .
    ['?']  = {0x38, 1}, // Shift + /
    ['@']  = {0x1F, 1}, // Shift + 2
    ['A']  = {0x04, 1}, ['B'] = {0x05, 1}, ['C'] = {0x06, 1}, ['D'] = {0x07, 1},
    ['E']  = {0x08, 1}, ['F'] = {0x09, 1}, ['G'] = {0x0A, 1}, ['H'] = {0x0B, 1},
    ['I']  = {0x0C, 1}, ['J'] = {0x0D, 1}, ['K'] = {0x0E, 1}, ['L'] = {0x0F, 1},
    ['M']  = {0x10, 1}, ['N'] = {0x11, 1}, ['O'] = {0x12, 1}, ['P'] = {0x13, 1},
    ['Q']  = {0x14, 1}, ['R'] = {0x15, 1}, ['S'] = {0x16, 1}, ['T'] = {0x17, 1},
    ['U']  = {0x18, 1}, ['V'] = {0x19, 1}, ['W'] = {0x1A, 1}, ['X'] = {0x1B, 1},
    ['Y']  = {0x1C, 1}, ['Z'] = {0x1D, 1},
    ['[']  = {0x2F, 0},
    ['\\'] = {0x31, 0},
    [']']  = {0x30, 0},
    ['^']  = {0x23, 1}, // Shift + 6
    ['_']  = {0x2D, 1}, // Shift + -
    ['`']  = {0x35, 0},
    ['a']  = {0x04, 0}, ['b'] = {0x05, 0}, ['c'] = {0x06, 0}, ['d'] = {0x07, 0},
    ['e']  = {0x08, 0}, ['f'] = {0x09, 0}, ['g'] = {0x0A, 0}, ['h'] = {0x0B, 0},
    ['i']  = {0x0C, 0}, ['j'] = {0x0D, 0}, ['k'] = {0x0E, 0}, ['l'] = {0x0F, 0},
    ['m']  = {0x10, 0}, ['n'] = {0x11, 0}, ['o'] = {0x12, 0}, ['p'] = {0x13, 0},
    ['q']  = {0x14, 0}, ['r'] = {0x15, 0}, ['s'] = {0x16, 0}, ['t'] = {0x17, 0},
    ['u']  = {0x18, 0}, ['v'] = {0x19, 0}, ['w'] = {0x1A, 0}, ['x'] = {0x1B, 0},
    ['y']  = {0x1C, 0}, ['z'] = {0x1D, 0},
    ['{']  = {0x2F, 1},
    ['|']  = {0x31, 1},
    ['}']  = {0x30, 1},
    ['~']  = {0x35, 1},
};

// -----------------------------------------------------------------------------
// Public API Functions
// -----------------------------------------------------------------------------

esp_err_t usb_hid_init(void)
{
    s_usb_port = usb_hid_load_port();
    ESP_LOGI(TAG, "Initializing TinyUSB keyboard and mouse on Port %u...", (unsigned)s_usb_port);

    s_hid_mutex = xSemaphoreCreateMutex();
    s_hid_queue = xQueueCreate(64, sizeof(hid_event_t));
    if (!s_hid_mutex || !s_hid_queue) {
        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t watch_args = {
        .callback = usb_watchdog_cb,
        .name = "usb_watch",
    };
    (void)esp_timer_create(&watch_args, &s_watchdog_timer);

    const esp_timer_create_args_t mon_args = {
        .callback = usb_bus_monitor_cb,
        .name = "usb_bus_mon",
    };
    (void)esp_timer_create(&mon_args, &s_bus_mon_timer);

    esp_err_t ret = usb_install_tinyusb_fs(1000);
    if (ret != ESP_OK) {
        return ret;
    }

    if (s_bus_mon_timer) {
        (void)esp_timer_start_periodic(s_bus_mon_timer, 500000LL);
    }
    if (s_watchdog_timer) {
        s_watchdog_try = 0;
        s_watchdog_defer_count = 0;
        s_last_desc_reqs = s_hid_desc_reqs;
        (void)esp_timer_start_once(s_watchdog_timer, 10000000LL);
    }

    xTaskCreatePinnedToCore(hid_worker_task, "hid_worker", 6144, NULL, 6, NULL, 0);
    ESP_LOGI(TAG, "USB HID subsystem ready");
    return ESP_OK;
}

usb_hid_port_t usb_hid_get_port(void)
{
    return s_usb_port;
}

esp_err_t usb_hid_save_port(usb_hid_port_t port)
{
    if (port != USB_HID_PORT_USB_A && port != USB_HID_PORT_SIDE_HEADER) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t ret = nvs_open(USB_HID_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = nvs_set_u8(handle, USB_HID_NVS_KEY_PORT, (uint8_t)port);
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    nvs_close(handle);
    return ret;
}

esp_err_t usb_hid_keyboard_raw(uint8_t modifiers, const uint8_t keycodes[6])
{
    if (!s_hid_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    hid_event_t ev = {
        .type = HID_CMD_KEYBOARD_REPORT,
        .kbd.modifiers = modifiers,
    };
    if (keycodes) {
        memcpy(ev.kbd.keycodes, keycodes, 6);
    } else {
        memset(ev.kbd.keycodes, 0, 6);
    }
    bool any_down = kbd_report_has_any_down(ev.kbd.modifiers, ev.kbd.keycodes);
    if (xQueueSend(s_hid_queue, &ev, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (any_down) {
            s_overflow_kbd_up = false;
        }
        return ESP_OK;
    }
    if (!any_down) {
        s_overflow_kbd_up = true;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t usb_hid_keyboard_down(uint8_t keycode, uint8_t modifiers)
{
    uint8_t keys[6] = {keycode, 0, 0, 0, 0, 0};
    return usb_hid_keyboard_raw(modifiers, keys);
}

esp_err_t usb_hid_keyboard_up(void)
{
    uint8_t keys[6] = {0};
    return usb_hid_keyboard_raw(0, keys);
}

static esp_err_t keyboard_press_unlocked(uint8_t keycode, uint8_t modifiers, uint32_t hold_ms)
{
    if (hold_ms == 0) hold_ms = 30;
    else if (hold_ms > 5000) hold_ms = 5000;

    esp_err_t ret = usb_hid_keyboard_down(keycode, modifiers);
    if (ret != ESP_OK) return ret;
    if (usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(hold_ms));
    }
    esp_err_t up_ret = usb_hid_keyboard_up();
    if (up_ret == ESP_OK && usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return up_ret;
}

esp_err_t usb_hid_keyboard_press(uint8_t keycode, uint8_t modifiers, uint32_t hold_ms)
{
    if (!s_hid_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "usb_hid_keyboard_press: mutex acquisition timeout");
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = keyboard_press_unlocked(keycode, modifiers, hold_ms);
    xSemaphoreGive(s_hid_mutex);
    return ret;
}

esp_err_t usb_hid_keyboard_type(const char *text, uint32_t delay_ms)
{
    if (!text) return ESP_ERR_INVALID_ARG;
    if (delay_ms == 0) delay_ms = 10;
    else if (delay_ms > 2000) delay_ms = 2000;
    if (!s_hid_mutex) return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "usb_hid_keyboard_type: mutex acquisition timeout");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t last_err = ESP_OK;
    size_t len = strlen(text);
    for (size_t i = 0; i < len; i++) {
        uint8_t c = (uint8_t)text[i];
        if (c < 128 && ascii_map[c].keycode != 0) {
            uint8_t keycode = ascii_map[c].keycode;
            uint8_t mod = ascii_map[c].shift ? KEYBOARD_MOD_LSHIFT : 0;
            esp_err_t err = keyboard_press_unlocked(keycode, mod, 15);
            if (err != ESP_OK) {
                last_err = err;
                (void)usb_hid_keyboard_up();
                break;
            }
            if (usb_hid_is_mounted()) {
                vTaskDelay(pdMS_TO_TICKS(delay_ms));
            }
        }
    }
    xSemaphoreGive(s_hid_mutex);
    return last_err;
}

esp_err_t usb_hid_keyboard_hotkey(const uint8_t *keycodes, size_t count, uint8_t modifiers, uint32_t hold_ms)
{
    if (!s_hid_mutex) return ESP_ERR_INVALID_STATE;
    if (hold_ms == 0) hold_ms = 100;
    else if (hold_ms > 5000) hold_ms = 5000;

    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "usb_hid_keyboard_hotkey: mutex acquisition timeout");
        return ESP_ERR_TIMEOUT;
    }

    if (count > 6) count = 6;
    uint8_t keys[6] = {0};
    if (keycodes && count > 0) {
        memcpy(keys, keycodes, count);
    }
    esp_err_t ret = usb_hid_keyboard_raw(modifiers, keys);
    if (ret == ESP_OK) {
        if (usb_hid_is_mounted()) {
            vTaskDelay(pdMS_TO_TICKS(hold_ms));
        }
        ret = usb_hid_keyboard_up();
    }
    xSemaphoreGive(s_hid_mutex);
    return ret;
}

esp_err_t usb_hid_mouse_absolute(uint16_t x, uint16_t y, uint8_t buttons, int8_t wheel, int8_t pan)
{
    if (!s_hid_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    if (x > HID_ABS_MAX_COORD) x = HID_ABS_MAX_COORD;
    if (y > HID_ABS_MAX_COORD) y = HID_ABS_MAX_COORD;

    hid_event_t ev = {
        .type = HID_CMD_MOUSE_ABS,
        .mouse_abs = {
            .x = x,
            .y = y,
            .buttons = buttons,
            .wheel = wheel,
            .pan = pan
        }
    };
    if (xQueueSend(s_hid_queue, &ev, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (buttons != 0) {
            s_overflow_abs_up = false;
        }
        return ESP_OK;
    }
    if (buttons == 0 && wheel == 0 && pan == 0) {
        s_overflow_abs_x = x;
        s_overflow_abs_y = y;
        s_overflow_abs_up = true;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t usb_hid_mouse_relative(int8_t dx, int8_t dy, uint8_t buttons, int8_t wheel, int8_t pan)
{
    if (!s_hid_queue) {
        return ESP_ERR_INVALID_STATE;
    }
    hid_event_t ev = {
        .type = HID_CMD_MOUSE_REL,
        .mouse_rel = {
            .dx = dx,
            .dy = dy,
            .buttons = buttons,
            .wheel = wheel,
            .pan = pan
        }
    };
    if (xQueueSend(s_hid_queue, &ev, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (buttons != 0) {
            s_overflow_rel_up = false;
        }
        return ESP_OK;
    }
    if (buttons == 0 && wheel == 0 && pan == 0) {
        s_overflow_rel_up = true;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t usb_hid_mouse_click(uint16_t x, uint16_t y, uint8_t button, uint8_t count)
{
    if (!s_hid_mutex) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "usb_hid_mouse_click: mutex acquisition timeout");
        return ESP_ERR_TIMEOUT;
    }

    if (count == 0) count = 1;
    // Move pointer to target position before asserting button-down so compositor updates hover focus
    usb_hid_mouse_absolute(x, y, 0, 0, 0);
    if (usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    esp_err_t up_ret = ESP_OK;
    for (uint8_t i = 0; i < count; i++) {
        // Button down
        usb_hid_mouse_absolute(x, y, button, 0, 0);
        if (usb_hid_is_mounted()) {
            vTaskDelay(pdMS_TO_TICKS(35));
        }
        // Button up
        up_ret = usb_hid_mouse_absolute(x, y, 0, 0, 0);
        if (i + 1 < count && usb_hid_is_mounted()) {
            vTaskDelay(pdMS_TO_TICKS(55));
        }
    }
    if (usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    xSemaphoreGive(s_hid_mutex);
    return up_ret;
}

esp_err_t usb_hid_mouse_drag(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2, uint8_t button, uint8_t steps, uint32_t delay_ms)
{
    if (!s_hid_mutex) return ESP_ERR_INVALID_STATE;
    if (x1 > HID_ABS_MAX_COORD) x1 = HID_ABS_MAX_COORD;
    if (y1 > HID_ABS_MAX_COORD) y1 = HID_ABS_MAX_COORD;
    if (x2 > HID_ABS_MAX_COORD) x2 = HID_ABS_MAX_COORD;
    if (y2 > HID_ABS_MAX_COORD) y2 = HID_ABS_MAX_COORD;
    if (steps < 2) steps = 2;
    if (delay_ms == 0) delay_ms = 15;
    else if (delay_ms > 2000) delay_ms = 2000;

    if (xSemaphoreTake(s_hid_mutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ESP_LOGE(TAG, "usb_hid_mouse_drag: mutex acquisition timeout");
        return ESP_ERR_TIMEOUT;
    }

    // 1. Move to drag start with buttons released before pressing
    usb_hid_mouse_absolute(x1, y1, 0, 0, 0);
    if (usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    // 2. Press button down at start point
    usb_hid_mouse_absolute(x1, y1, button, 0, 0);
    if (usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms > 25 ? delay_ms : 25));
    }

    // 3. Interpolate intermediate positions
    for (uint8_t i = 1; i < steps; i++) {
        uint16_t ix = x1 + (int32_t)(x2 - x1) * i / steps;
        uint16_t iy = y1 + (int32_t)(y2 - y1) * i / steps;
        usb_hid_mouse_absolute(ix, iy, button, 0, 0);
        if (usb_hid_is_mounted()) {
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
        }
    }

    // 4. Move to final position and release button
    usb_hid_mouse_absolute(x2, y2, button, 0, 0);
    if (usb_hid_is_mounted()) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
    esp_err_t up_ret = usb_hid_mouse_absolute(x2, y2, 0, 0, 0);

    xSemaphoreGive(s_hid_mutex);
    return up_ret;
}

esp_err_t usb_hid_get_led_status(hid_led_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    uint8_t leds = __atomic_load_n(&s_led_mask, __ATOMIC_SEQ_CST);
    status->num_lock = (leds & 0x01U) != 0;
    status->caps_lock = (leds & 0x02U) != 0;
    status->scroll_lock = (leds & 0x04U) != 0;
    return ESP_OK;
}

uint32_t usb_hid_get_led_seq(void)
{
    return __atomic_load_n(&s_led_update_seq, __ATOMIC_SEQ_CST);
}

bool usb_hid_wait_led_change(uint32_t prev_seq, uint32_t timeout_ms)
{
    uint32_t waited = 0;
    while (usb_hid_is_mounted() && __atomic_load_n(&s_led_update_seq, __ATOMIC_SEQ_CST) == prev_seq && waited < timeout_ms) {
        vTaskDelay(pdMS_TO_TICKS(5));
        waited += 5;
    }
    return __atomic_load_n(&s_led_update_seq, __ATOMIC_SEQ_CST) != prev_seq;
}

void usb_hid_set_host_video_present(bool present)
{
    if (present) {
        bool was_present = s_host_video_present;
        s_ever_saw_host_video = true;
        s_host_video_present = true;
        s_no_video_idle_ticks = 0;
        if (!was_present) {
            s_watchdog_try = 0;
            s_zombie_reattach_tries = 0;
            s_watchdog_defer_count = 0;
            if (!usb_hid_is_mounted() && !s_reattaching && s_watchdog_timer && !esp_timer_is_active(s_watchdog_timer)) {
                s_last_desc_reqs = s_hid_desc_reqs;
                (void)esp_timer_start_once(s_watchdog_timer, 5000000LL);
            }
        }
    } else {
        s_host_video_present = false;
    }
}

bool usb_hid_can_auto_reattach(void)
{
    if (!tud_inited() || s_reattaching) {
        return false;
    }
    return !tud_mounted() && !tud_connected();
}

esp_err_t usb_hid_reattach(void)
{
    if (!s_hid_queue || !s_watchdog_timer) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI(TAG, "USB HID hardware re-attach requested (mounted=%d, alive=%d, sof=%d)",
             (int)tud_mounted(), (int)s_hid_driver_alive, (int)s_sof_recent);
    s_watchdog_try = 0;
    s_watchdog_defer_count = 0;
    s_zombie_reattach_tries = 0;
    s_last_zombie_reattach_us = 0;
    s_dma_err_reattach_due_us = 0;
    s_last_desc_reqs = s_hid_desc_reqs;
    (void)esp_timer_stop(s_watchdog_timer);
    usb_request_hard_reattach();
    return ESP_OK;
}

bool usb_hid_is_mounted(void)
{
    return tud_mounted() && !s_reattaching && s_hid_driver_alive;
}
