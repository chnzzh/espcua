#include "usb_console.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "driver/uart.h"
#if CONFIG_VFS_SUPPORT_IO && CONFIG_ESP_CONSOLE_UART
#include "driver/uart_vfs.h"
#endif
#include "driver/usb_serial_jtag.h"
#if CONFIG_VFS_SUPPORT_IO && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
#include "driver/usb_serial_jtag_vfs.h"
#endif
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb_hid.h"
#include "wifi_manager.h"

static const char *TAG = "USB_CLI";

#define CLI_RX_BUF_SIZE      512
#define CLI_TX_BUF_SIZE      512
#define CLI_LINE_MAX         224
#define CLI_MAX_ARGS         8
#define CLI_TX_TIMEOUT_TICKS pdMS_TO_TICKS(50)

#if defined(CONFIG_ESP_CONSOLE_UART_NUM) && (CONFIG_ESP_CONSOLE_UART_NUM >= 0)
#define CLI_UART_PORT ((uart_port_t)CONFIG_ESP_CONSOLE_UART_NUM)
#else
#define CLI_UART_PORT UART_NUM_0
#endif

typedef enum {
    CLI_CHAN_UART = 0,
    CLI_CHAN_USJ  = 1,
} cli_chan_t;

typedef struct {
    cli_chan_t chan;
    char line[CLI_LINE_MAX];
    size_t line_len;
    bool overflow;
    bool prev_cr;
} cli_line_ctx_t;

static bool s_cli_started = false;
static bool s_uart_ready = false;
static bool s_usj_ready = false;
static cli_chan_t s_active_chan = CLI_CHAN_UART;

static void cli_write_raw(const char *data, size_t len)
{
    if (!data || len == 0) {
        return;
    }

    if (s_active_chan == CLI_CHAN_UART) {
        if (!s_uart_ready) {
            return;
        }
        (void)uart_write_bytes(CLI_UART_PORT, data, len);
        return;
    }

    if (!s_usj_ready || !usb_serial_jtag_is_connected()) {
        return;
    }

    size_t offset = 0;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > 128) {
            chunk = 128;
        }
        int written = usb_serial_jtag_write_bytes(data + offset, chunk, CLI_TX_TIMEOUT_TICKS);
        if (written <= 0) {
            break;
        }
        offset += (size_t)written;
    }
}

static void cli_write_str(const char *str)
{
    if (!str) {
        return;
    }
    if (s_active_chan == CLI_CHAN_USJ && (!s_usj_ready || !usb_serial_jtag_is_connected())) {
        return;
    }

    const char *p = str;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        if (!nl) {
            cli_write_raw(p, strlen(p));
            break;
        }
        if (nl > p) {
            size_t seg_len = (size_t)(nl - p);
            if (nl[-1] == '\r') {
                cli_write_raw(p, seg_len + 1U);
            } else {
                cli_write_raw(p, seg_len);
                cli_write_raw("\r\n", 2);
            }
        } else {
            cli_write_raw("\r\n", 2);
        }
        p = nl + 1;
    }
}

static void cli_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void cli_printf(const char *fmt, ...)
{
    if (s_active_chan == CLI_CHAN_USJ && (!s_usj_ready || !usb_serial_jtag_is_connected())) {
        return;
    }
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    cli_write_str(buf);
}

/* In-place quote-aware tokenizer supporting "..." and '...' with backslash escapes */
static int tokenize_quoted_line(char *line, char *argv[], int max_args, bool *out_quote_err)
{
    if (out_quote_err) {
        *out_quote_err = false;
    }
    int argc = 0;
    char *src = line;

    while (*src != '\0') {
        while (*src != '\0' && isspace((unsigned char)*src)) {
            src++;
        }
        if (*src == '\0') {
            break;
        }
        if (argc >= max_args) {
            break;
        }

        char *dst = src;
        argv[argc++] = dst;
        char quote = '\0';

        while (*src != '\0') {
            char c = *src++;
            if (quote != '\0') {
                if (c == '\\' && *src != '\0') {
                    *dst++ = *src++;
                } else if (c == quote) {
                    quote = '\0';
                } else {
                    *dst++ = c;
                }
            } else {
                if (isspace((unsigned char)c)) {
                    break;
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == '\\' && *src != '\0') {
                    *dst++ = *src++;
                } else {
                    *dst++ = c;
                }
            }
        }

        if (quote != '\0') {
            if (out_quote_err) {
                *out_quote_err = true;
            }
            return -1;
        }
        *dst = '\0';
    }
    return argc;
}

static void print_help(void)
{
    cli_write_str(
        "ESPCUA USB-C Serial CLI Commands:\n"
        "  help                         Show this help message\n"
        "  wifi status                  Show Wi-Fi, SoftAP, and mDNS status\n"
        "  wifi ip                      Show active IPv4 addresses and mDNS URL\n"
        "  wifi list                    List saved Wi-Fi profiles (passwords masked)\n"
        "  wifi scan                    Scan nearby 2.4GHz/5GHz Wi-Fi networks\n"
        "  wifi add <ssid> [password]   Save a Wi-Fi profile to NVS without switching\n"
        "  wifi set <ssid> [password]   Connect to Wi-Fi and save to NVS on success\n"
        "  wifi del <ssid>              Delete a saved Wi-Fi profile from NVS\n"
        "  wifi clear                   Clear all saved Wi-Fi profiles from NVS\n"
        "  wifi ap on|off|direct        Control SoftAP ('ESPCUA-Setup' @ 192.168.4.1)\n"
        "  usb port [1|2]               Show or switch USB HID port (1=USB-A, 2=GPIO26/27)\n"
        "  reboot                       Restart ESP32-P4 firmware\n");
}

static void cmd_wifi_status(void)
{
    wifi_mgr_status_t ws;
    esp_err_t err = wifi_manager_get_status(&ws);
    if (err != ESP_OK) {
        cli_printf("ERR: wifi_manager_get_status failed (%s)\n", esp_err_to_name(err));
        return;
    }

    cli_printf("mode:           %s\n", ws.mode_str ? ws.mode_str : "unknown");
    cli_printf("sta_connected:  %s\n", ws.sta_connected ? "yes" : "no");
    cli_printf("sta_ssid:       %s\n", ws.sta_ssid[0] ? ws.sta_ssid : "-");
    cli_printf("sta_ip:         %s\n", ws.sta_ip[0] ? ws.sta_ip : "-");
    if (ws.sta_connected) {
        cli_printf("sta_rssi:       %d dBm\n", (int)ws.sta_rssi);
    }
    cli_printf("ap_active:      %s\n", ws.ap_active ? "yes" : "no");
    cli_printf("direct_ap_mode: %s\n", ws.direct_ap_mode ? "yes" : "no");
    cli_printf("ap_ssid:        %s (open)\n", ws.ap_ssid);
    cli_printf("ap_ip:          %s (clients=%u)\n", ws.ap_ip, (unsigned)ws.ap_clients);
    cli_printf("mdns:           http://%s/\n", ws.mdns_host);
    cli_printf("test_state:     %s", ws.test_state);
    if (ws.test_ssid[0] != '\0') {
        cli_printf(" (ssid='%s')", ws.test_ssid);
    }
    if (ws.last_error[0] != '\0') {
        cli_printf(" error='%s'", ws.last_error);
    }
    cli_write_str("\n");
    cli_printf("saved_profiles: %u/%u\n", (unsigned)ws.profile_count, (unsigned)WIFI_MGR_MAX_PROFILES);
}

static void cmd_wifi_ip(void)
{
    wifi_mgr_status_t ws;
    if (wifi_manager_get_status(&ws) != ESP_OK) {
        cli_write_str("ERR: Wi-Fi manager not initialized\n");
        return;
    }
    cli_printf("sta_ip: %s\n", (ws.sta_connected && ws.sta_ip[0]) ? ws.sta_ip : "none");
    cli_printf("ap_ip:  %s\n", ws.ap_active ? ws.ap_ip : "inactive");
    cli_printf("mdns:   http://%s/\n", ws.mdns_host);
}

static void cmd_wifi_list(void)
{
    wifi_mgr_status_t ws;
    if (wifi_manager_get_status(&ws) != ESP_OK) {
        cli_write_str("ERR: Wi-Fi manager not initialized\n");
        return;
    }
    if (ws.profile_count == 0) {
        cli_write_str("Saved Wi-Fi profiles: (none)\n");
        return;
    }
    cli_printf("Saved Wi-Fi profiles (%u/%u):\n",
               (unsigned)ws.profile_count, (unsigned)WIFI_MGR_MAX_PROFILES);
    for (size_t i = 0; i < ws.profile_count; ++i) {
        const wifi_mgr_profile_info_t *p = &ws.profiles[i];
        cli_printf("  [%u] %-32s  %-8s%s%s\n",
                   (unsigned)(i + 1),
                   p->ssid,
                   p->has_password ? "******" : "(open)",
                   p->is_current ? " [current]" : "",
                   (!p->is_current && p->is_last_used) ? " [last]" : "");
    }
}

static void cmd_wifi_scan(void)
{
    wifi_mgr_scan_ap_t *aps = (wifi_mgr_scan_ap_t *)calloc(WIFI_MGR_MAX_SCAN_APS, sizeof(wifi_mgr_scan_ap_t));
    if (!aps) {
        cli_write_str("ERR: Out of memory\n");
        return;
    }

    cli_write_str("Scanning nearby Wi-Fi networks...\n");
    size_t count = 0;
    esp_err_t err = wifi_manager_scan(aps, WIFI_MGR_MAX_SCAN_APS, &count);
    if (err != ESP_OK) {
        free(aps);
        cli_printf("ERR: Scan failed (%s)\n", esp_err_to_name(err));
        return;
    }

    if (count == 0) {
        free(aps);
        cli_write_str("No Wi-Fi networks found.\n");
        return;
    }

    cli_printf("Found %u network(s):\n", (unsigned)count);
    for (size_t i = 0; i < count; ++i) {
        cli_printf("  %2u. %4d dBm  ch%-3u  %-8s  %s\n",
                   (unsigned)(i + 1),
                   (int)aps[i].rssi,
                   (unsigned)aps[i].channel,
                   aps[i].open ? "(open)" : "secured",
                   aps[i].ssid);
    }
    free(aps);
}

static void handle_command(int argc, char *argv[])
{
    if (argc <= 0) {
        return;
    }

    if (strcmp(argv[0], "help") == 0 || strcmp(argv[0], "?") == 0) {
        print_help();
        return;
    }

    if (strcmp(argv[0], "reboot") == 0) {
        cli_write_str("OK: Rebooting ESP32-P4...\n");
        if (s_active_chan == CLI_CHAN_UART && s_uart_ready) {
            (void)uart_wait_tx_done(CLI_UART_PORT, CLI_TX_TIMEOUT_TICKS);
        } else if (s_usj_ready && usb_serial_jtag_is_connected()) {
            (void)usb_serial_jtag_wait_tx_done(CLI_TX_TIMEOUT_TICKS);
        }
        vTaskDelay(pdMS_TO_TICKS(80));
        esp_restart();
        return;
    }

    if (strcmp(argv[0], "usb") == 0) {
        if (argc == 1 || (argc == 2 && (strcmp(argv[1], "status") == 0 || strcmp(argv[1], "port") == 0))) {
            usb_hid_port_t cur = usb_hid_get_port();
            cli_printf("usb_port:    %u (%s)\n",
                       (unsigned)cur,
                       cur == USB_HID_PORT_SIDE_HEADER ? "GPIO26/27 FS OTG1.1" : "USB-A HS OTG2.0");
            cli_printf("usb_mounted: %s\n", usb_hid_is_mounted() ? "yes" : "no");
            return;
        }
        if (argc == 3 && strcmp(argv[1], "port") == 0) {
            int p = atoi(argv[2]);
            if ((p != USB_HID_PORT_USB_A && p != USB_HID_PORT_SIDE_HEADER) || argv[2][1] != '\0') {
                cli_write_str("ERR: Usage: usb port [1|2]\n");
                return;
            }
            usb_hid_port_t target = (usb_hid_port_t)p;
            bool restarting = (target != usb_hid_get_port());
            esp_err_t err = usb_hid_save_port(target);
            if (err != ESP_OK) {
                cli_printf("ERR: Failed to save USB port (%s)\n", esp_err_to_name(err));
                return;
            }
            if (!restarting) {
                cli_printf("OK: USB HID Port %u is already active\n", (unsigned)target);
                return;
            }
            cli_printf("OK: Saved USB HID Port %u; rebooting ESP32-P4...\n", (unsigned)target);
            if (s_active_chan == CLI_CHAN_UART && s_uart_ready) {
                (void)uart_wait_tx_done(CLI_UART_PORT, CLI_TX_TIMEOUT_TICKS);
            } else if (s_usj_ready && usb_serial_jtag_is_connected()) {
                (void)usb_serial_jtag_wait_tx_done(CLI_TX_TIMEOUT_TICKS);
            }
            vTaskDelay(pdMS_TO_TICKS(80));
            esp_restart();
            return;
        }
        cli_write_str("ERR: Usage: usb [status | port [1|2]]\n");
        return;
    }

    if (strcmp(argv[0], "wifi") != 0) {
        cli_printf("ERR: Unknown command '%s' (type 'help' for usage)\n", argv[0]);
        return;
    }

    if (argc < 2) {
        print_help();
        return;
    }

    const char *sub = argv[1];
    if (strcmp(sub, "status") == 0) {
        cmd_wifi_status();
    } else if (strcmp(sub, "ip") == 0) {
        cmd_wifi_ip();
    } else if (strcmp(sub, "list") == 0) {
        cmd_wifi_list();
    } else if (strcmp(sub, "scan") == 0) {
        cmd_wifi_scan();
    } else if (strcmp(sub, "add") == 0) {
        if (argc < 3) {
            cli_write_str("ERR: Usage: wifi add <ssid> [password]\n");
            return;
        }
        const char *pw = (argc >= 4) ? argv[3] : "";
        esp_err_t err = wifi_manager_save_profile(argv[2], pw);
        if (err == ESP_OK) {
            cli_printf("OK: Saved Wi-Fi profile '%s'\n", argv[2]);
        } else {
            cli_printf("ERR: Failed to save profile (%s)\n", esp_err_to_name(err));
        }
    } else if (strcmp(sub, "set") == 0) {
        if (argc < 3) {
            cli_write_str("ERR: Usage: wifi set <ssid> [password]\n");
            return;
        }
        const char *ssid = argv[2];
        const char *pw = NULL;
        if (argc >= 4) {
            pw = argv[3];
        } else {
            wifi_mgr_status_t ws;
            bool in_saved = false;
            if (wifi_manager_get_status(&ws) == ESP_OK) {
                for (size_t i = 0; i < ws.profile_count; ++i) {
                    if (strcmp(ws.profiles[i].ssid, ssid) == 0) {
                        in_saved = true;
                        break;
                    }
                }
            }
            pw = in_saved ? NULL : "";
        }

        esp_err_t err = wifi_manager_connect_async(ssid, pw, true);
        if (err == ESP_OK) {
            cli_printf("OK: Connecting to '%s' (check 'wifi status' or 'wifi ip' for result)\n", ssid);
        } else {
            cli_printf("ERR: Failed to start connection (%s)\n", esp_err_to_name(err));
        }
    } else if (strcmp(sub, "del") == 0) {
        if (argc < 3) {
            cli_write_str("ERR: Usage: wifi del <ssid>\n");
            return;
        }
        esp_err_t err = wifi_manager_delete_profile(argv[2]);
        if (err == ESP_OK) {
            cli_printf("OK: Deleted Wi-Fi profile '%s'\n", argv[2]);
        } else if (err == ESP_ERR_NOT_FOUND) {
            cli_printf("ERR: Profile '%s' not found\n", argv[2]);
        } else {
            cli_printf("ERR: Failed to delete profile (%s)\n", esp_err_to_name(err));
        }
    } else if (strcmp(sub, "clear") == 0) {
        esp_err_t err = wifi_manager_clear_profiles();
        if (err == ESP_OK) {
            cli_write_str("OK: Cleared all saved Wi-Fi profiles\n");
        } else {
            cli_printf("ERR: Failed to clear profiles (%s)\n", esp_err_to_name(err));
        }
    } else if (strcmp(sub, "ap") == 0) {
        if (argc < 3) {
            cli_write_str("ERR: Usage: wifi ap on|off|direct\n");
            return;
        }
        if (strcmp(argv[2], "on") == 0) {
            esp_err_t err = wifi_manager_start_ap_portal();
            if (err == ESP_OK) {
                cli_printf("OK: Enabling SoftAP portal '%s' at http://192.168.4.1/\n", WIFI_MGR_AP_SSID);
            } else {
                cli_printf("ERR: %s\n", esp_err_to_name(err));
            }
        } else if (strcmp(argv[2], "off") == 0) {
            esp_err_t err = wifi_manager_set_direct_ap(false);
            if (err == ESP_OK) {
                cli_write_str("OK: Disabled Direct AP mode; resuming STA Wi-Fi\n");
            } else {
                cli_printf("ERR: %s\n", esp_err_to_name(err));
            }
        } else if (strcmp(argv[2], "direct") == 0) {
            esp_err_t err = wifi_manager_set_direct_ap(true);
            if (err == ESP_OK) {
                cli_printf("OK: Direct AP mode enabled ('%s' @ http://192.168.4.1/)\n", WIFI_MGR_AP_SSID);
            } else {
                cli_printf("ERR: %s\n", esp_err_to_name(err));
            }
        } else {
            cli_write_str("ERR: Usage: wifi ap on|off|direct\n");
        }
    } else {
        cli_printf("ERR: Unknown wifi subcommand '%s' (type 'help' for usage)\n", sub);
    }
}

static void process_rx_bytes(cli_line_ctx_t *ctx, const uint8_t *rx_buf, int n)
{
    s_active_chan = ctx->chan;
    for (int i = 0; i < n; ++i) {
        uint8_t ch = rx_buf[i];

        if (ch == '\n' && ctx->prev_cr) {
            ctx->prev_cr = false;
            continue;
        }
        ctx->prev_cr = (ch == '\r');

        if (ch == '\r' || ch == '\n') {
            cli_write_str("\n");
            if (ctx->overflow) {
                cli_write_str("ERR: Command line too long\n");
                ctx->overflow = false;
                ctx->line_len = 0;
            } else if (ctx->line_len > 0) {
                ctx->line[ctx->line_len] = '\0';
                char *argv[CLI_MAX_ARGS];
                bool quote_err = false;
                int argc = tokenize_quoted_line(ctx->line, argv, CLI_MAX_ARGS, &quote_err);
                if (quote_err) {
                    cli_write_str("ERR: Unclosed quote in command\n");
                } else if (argc > 0) {
                    handle_command(argc, argv);
                }
                ctx->line_len = 0;
            }
            cli_write_str("espcua> ");
        } else if (ch == 0x08U || ch == 0x7FU) {
            if (!ctx->overflow && ctx->line_len > 0) {
                ctx->line_len--;
                cli_write_raw("\b \b", 3);
            }
        } else if (ch == 0x03U) {
            ctx->line_len = 0;
            ctx->overflow = false;
            cli_write_str("^C\nespcua> ");
        } else if ((ch >= 0x20U && ch < 0x7FU) || ch >= 0x80U) {
            if (!ctx->overflow) {
                if (ctx->line_len + 1U < sizeof(ctx->line)) {
                    ctx->line[ctx->line_len++] = (char)ch;
                    char echo = (char)ch;
                    cli_write_raw(&echo, 1);
                } else {
                    ctx->overflow = true;
                }
            }
        }
    }
}

static void usb_console_task_fn(void *arg)
{
    (void)arg;
    cli_line_ctx_t uart_ctx = {.chan = CLI_CHAN_UART};
    cli_line_ctx_t usj_ctx = {.chan = CLI_CHAN_USJ};
    uint8_t rx_buf[64];

    while (true) {
        bool did_rx = false;

        if (s_uart_ready) {
            int n = uart_read_bytes(CLI_UART_PORT, rx_buf, sizeof(rx_buf), pdMS_TO_TICKS(50));
            if (n > 0) {
                did_rx = true;
                process_rx_bytes(&uart_ctx, rx_buf, n);
            }
        }

        if (s_usj_ready && usb_serial_jtag_is_connected()) {
            int n = usb_serial_jtag_read_bytes(rx_buf, sizeof(rx_buf), 0);
            if (n > 0) {
                did_rx = true;
                process_rx_bytes(&usj_ctx, rx_buf, n);
            }
        }

        if (!did_rx && !s_uart_ready) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
}

esp_err_t usb_console_init(void)
{
    if (s_cli_started) {
        return ESP_OK;
    }

#if CONFIG_ESP_CONSOLE_UART
    if (!uart_is_driver_installed(CLI_UART_PORT)) {
        esp_err_t uerr = uart_driver_install(CLI_UART_PORT, CLI_RX_BUF_SIZE, 0, 0, NULL, 0);
        if (uerr == ESP_OK) {
#if CONFIG_VFS_SUPPORT_IO
            uart_vfs_dev_use_driver(CLI_UART_PORT);
#endif
            s_uart_ready = true;
        } else {
            ESP_LOGW(TAG, "uart_driver_install(UART%d) returned %s",
                     (int)CLI_UART_PORT, esp_err_to_name(uerr));
        }
    } else {
        s_uart_ready = true;
    }
#endif

    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg = {
            .tx_buffer_size = CLI_TX_BUF_SIZE,
            .rx_buffer_size = CLI_RX_BUF_SIZE,
        };
        esp_err_t err = usb_serial_jtag_driver_install(&cfg);
        if (err == ESP_OK) {
#if CONFIG_VFS_SUPPORT_IO && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED
            usb_serial_jtag_vfs_use_driver();
#endif
            s_usj_ready = true;
        } else {
            ESP_LOGW(TAG, "usb_serial_jtag_driver_install returned %s", esp_err_to_name(err));
        }
    } else {
        s_usj_ready = true;
    }

    if (!s_uart_ready && !s_usj_ready) {
        return ESP_FAIL;
    }

    if (xTaskCreate(usb_console_task_fn, "usb_cli", 4096, NULL, 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to spawn usb_cli task");
        return ESP_ERR_NO_MEM;
    }

    s_cli_started = true;
    ESP_LOGI(TAG, "USB-C Serial CLI ready (UART%d=%s, USJ=%s; type 'help')",
             (int)CLI_UART_PORT, s_uart_ready ? "on" : "off", s_usj_ready ? "on" : "off");
    return ESP_OK;
}
