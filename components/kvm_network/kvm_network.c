#include "kvm_network.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/tcp.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "c790.h"
#include "mipi_csi_stream.h"
#include "usb_hid.h"
#include "atx_control.h"
#include "kvm_log.h"
#include "wifi_manager.h"

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

static const char *TAG = "KVM_NET";
static httpd_handle_t s_server = NULL;

#define PART_BOUNDARY "123456789000000000000987654321"
static const char *STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";

#define MAX_STREAM_WORKERS       2
#define STREAM_WORKER_STACK_SIZE 6144
#define STREAM_WORKER_PRIORITY   5

static QueueHandle_t s_stream_queue = NULL;
static SemaphoreHandle_t s_stream_worker_ready = NULL;
static TaskHandle_t s_stream_workers[MAX_STREAM_WORKERS] = {0};
static atomic_bool s_stream_preempt = false;
static atomic_bool s_stream_stopping = false;
static bool s_stream_workers_started = false;

// Helper: Read entire request body as null-terminated string
static char *read_request_body(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 16384) {
        return NULL;
    }

    size_t total_len = req->content_len;
    char *buf = malloc(total_len + 1);
    if (!buf) {
        ESP_LOGE(TAG, "Failed to allocate %zu bytes for request body", total_len + 1);
        return NULL;
    }

    size_t total_received = 0;
    int timeout_retries = 0;
    const int max_timeout_retries = 3;

    while (total_received < total_len) {
        int ret = httpd_req_recv(req, buf + total_received, total_len - total_received);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && ++timeout_retries <= max_timeout_retries) {
                // Transient socket timeout: yield briefly and retry
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            ESP_LOGE(TAG, "httpd_req_recv failed: %d (received %zu / %zu bytes)",
                     ret, total_received, total_len);
            free(buf);
            return NULL;
        }
        total_received += ret;
        timeout_retries = 0;
    }

    buf[total_received] = '\0';
    return buf;
}

// Helper: send JSON response (takes ownership of and deletes root)
static esp_err_t send_json_resp(httpd_req_t *req, cJSON *root, int status_code)
{
    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (status_code != 200) {
        httpd_resp_set_status(req, status_code == 400 ? "400 Bad Request" : "500 Internal Server Error");
    }
    esp_err_t res = httpd_resp_send(req, json_str, strlen(json_str));
    free(json_str);
    return res;
}

// -----------------------------------------------------------------------------
// Endpoint: GET / (Embedded Web KVM Console)
// -----------------------------------------------------------------------------
static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, (const char *)index_html_start, strlen((const char *)index_html_start));
}

static void release_stream_frame_safe(const uint8_t *jpeg_data)
{
    if (mipi_csi_stream_release_frame() != ESP_OK && jpeg_data != NULL) {
        vTaskDelay(1);
        (void)mipi_csi_stream_release_buffer(jpeg_data);
    }
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/capture[?quality=15..95]
// -----------------------------------------------------------------------------
static esp_err_t capture_handler(httpd_req_t *req)
{
    uint8_t req_quality = 0;
    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char q_val[16];
        if (httpd_query_key_value(query, "quality", q_val, sizeof(q_val)) == ESP_OK) {
            char *endp = NULL;
            long parsed_q = strtol(q_val, &endp, 10);
            if (q_val[0] == '\0' || !endp || *endp != '\0' || parsed_q < 1 || parsed_q > 100) {
                cJSON *err = cJSON_CreateObject();
                cJSON_AddStringToObject(err, "status", "error");
                cJSON_AddStringToObject(err, "error", "Invalid quality parameter (expected integer 1..100)");
                return send_json_resp(req, err, 400);
            }
            if (parsed_q < MIN_JPEG_QUALITY) {
                parsed_q = MIN_JPEG_QUALITY;
            } else if (parsed_q > MAX_JPEG_QUALITY) {
                parsed_q = MAX_JPEG_QUALITY;
            }
            req_quality = (uint8_t)parsed_q;
        }
    }

    const uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;
    uint16_t width = 0, height = 0;
    uint32_t ts = 0;
    uint8_t actual_quality = 0;

    esp_err_t ret = mipi_csi_stream_capture_snapshot(
        req_quality, &jpeg_data, &jpeg_size, &width, &height, &ts, &actual_quality);
    if (ret != ESP_OK || !jpeg_data || jpeg_size == 0) {
        if (ret == ESP_OK && jpeg_data != NULL) {
            (void)mipi_csi_stream_release_snapshot(jpeg_data);
        }
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    char hdr_w[16], hdr_h[16], hdr_ts[32], hdr_q[16];
    snprintf(hdr_w, sizeof(hdr_w), "%u", width);
    snprintf(hdr_h, sizeof(hdr_h), "%u", height);
    snprintf(hdr_ts, sizeof(hdr_ts), "%u", (unsigned int)ts);
    snprintf(hdr_q, sizeof(hdr_q), "%u", (unsigned int)actual_quality);

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "X-Video-Width", hdr_w);
    httpd_resp_set_hdr(req, "X-Video-Height", hdr_h);
    httpd_resp_set_hdr(req, "X-Frame-Timestamp", hdr_ts);
    httpd_resp_set_hdr(req, "X-JPEG-Quality", hdr_q);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");

    esp_err_t send_ret = httpd_resp_send(req, (const char *)jpeg_data, jpeg_size);
    (void)mipi_csi_stream_release_snapshot(jpeg_data);
    return send_ret;
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/stream & /stream (Non-Blocking Async Multipart MJPEG)
// -----------------------------------------------------------------------------
static bool stream_should_abort(void)
{
    if (atomic_load(&s_stream_stopping)) {
        return true;
    }
    bool expected = true;
    if (atomic_compare_exchange_strong(&s_stream_preempt, &expected, false)) {
        return true;
    }
    return false;
}

static bool stream_client_disconnected(httpd_req_t *req)
{
    int sockfd = httpd_req_to_sockfd(req);
    if (sockfd < 0) {
        return true;
    }
    char dummy = 0;
    int r = recv(sockfd, &dummy, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0) {
        return true;
    }
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        return true;
    }
    return false;
}

static void handle_async_mjpeg_stream(httpd_req_t *async_req)
{
    int sockfd = httpd_req_to_sockfd(async_req);
    if (sockfd >= 0) {
        struct timeval tv = {
            .tv_sec = 2,
            .tv_usec = 0,
        };
        setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int nodelay = 1;
        setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }

    const uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;
    uint32_t frame_ts = 0;
    bool have_held_frame = false;

    // Wait up to ~450 ms (14 * 33 ms) for the first live HDMI frame
    for (int attempt = 0; attempt < 14; attempt++) {
        if (stream_should_abort() || stream_client_disconnected(async_req)) {
            break;
        }

        mipi_stream_stats_t stats = {0};
        mipi_csi_stream_get_stats(&stats);
        if (stats.frames_encoded > 0) {
            esp_err_t ret = mipi_csi_stream_get_latest_frame(&jpeg_data, &jpeg_size, NULL, NULL, &frame_ts);
            uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            if (ret == ESP_OK) {
                if (jpeg_data && jpeg_size > 0 && frame_ts > 0 && (uint32_t)(now_ms - frame_ts) <= 3000) {
                    have_held_frame = true;
                    break;
                }
                release_stream_frame_safe(jpeg_data);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(33));
    }

    if (!have_held_frame) {
        if (!stream_client_disconnected(async_req) && !atomic_load(&s_stream_stopping)) {
            httpd_resp_set_status(async_req, "503 Service Unavailable");
            httpd_resp_set_type(async_req, "text/plain");
            httpd_resp_set_hdr(async_req, "Access-Control-Allow-Origin", "*");
            httpd_resp_set_hdr(async_req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(async_req, "Connection", "close");
            httpd_resp_sendstr(async_req, "No HDMI video signal");
        }
        return;
    }

    httpd_resp_set_type(async_req, STREAM_CONTENT_TYPE);
    httpd_resp_set_hdr(async_req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(async_req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_set_hdr(async_req, "Connection", "close");

    char part_buf[160];
    bool has_sent_any = false;
    uint32_t last_sent_ts = 0;
    uint32_t last_send_ms = 0;
    uint32_t last_valid_frame_ms = (uint32_t)(esp_timer_get_time() / 1000);
    bool send_ok = true;

    while (1) {
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

        if (!have_held_frame) {
            if (stream_should_abort() || stream_client_disconnected(async_req)) {
                break;
            }

            mipi_stream_stats_t stats = {0};
            mipi_csi_stream_get_stats(&stats);
            if (stats.frames_encoded > 0) {
                esp_err_t ret = mipi_csi_stream_get_latest_frame(&jpeg_data, &jpeg_size, NULL, NULL, &frame_ts);
                now_ms = (uint32_t)(esp_timer_get_time() / 1000);
                if (ret == ESP_OK) {
                    if (jpeg_data && jpeg_size > 0 && frame_ts > 0 && (uint32_t)(now_ms - frame_ts) <= 3000) {
                        have_held_frame = true;
                    } else {
                        release_stream_frame_safe(jpeg_data);
                    }
                }
            }
        }

        if (have_held_frame) {
            bool is_new_frame = (!has_sent_any) || (frame_ts != last_sent_ts);
            if (is_new_frame) {
                last_valid_frame_ms = now_ms;
            }
            bool should_send = is_new_frame || ((uint32_t)(now_ms - last_send_ms) >= 500);

            if (should_send) {
                int hlen = snprintf(part_buf, sizeof(part_buf),
                                    "%s" "Content-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n",
                                    STREAM_BOUNDARY, jpeg_size);
                if (hlen <= 0 || (size_t)hlen >= sizeof(part_buf) ||
                    httpd_resp_send_chunk(async_req, part_buf, hlen) != ESP_OK) {
                    send_ok = false;
                }
                if (send_ok && httpd_resp_send_chunk(async_req, (const char *)jpeg_data, jpeg_size) != ESP_OK) {
                    send_ok = false;
                }
                has_sent_any = true;
                last_sent_ts = frame_ts;
                last_send_ms = (uint32_t)(esp_timer_get_time() / 1000);
            }

            release_stream_frame_safe(jpeg_data);
            have_held_frame = false;

            if (!send_ok) {
                break;
            }
        }

        now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if ((uint32_t)(now_ms - last_valid_frame_ms) > 3000) {
            break;
        }

        if (stream_should_abort() || stream_client_disconnected(async_req)) {
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(3));
    }

    if (has_sent_any && send_ok && !atomic_load(&s_stream_stopping) && !stream_client_disconnected(async_req)) {
        httpd_resp_send_chunk(async_req, NULL, 0);
    }
}

static void mjpeg_stream_worker(void *arg)
{
    (void)arg;
    while (1) {
        xSemaphoreGive(s_stream_worker_ready);

        httpd_req_t *async_req = NULL;
        if (xQueueReceive(s_stream_queue, &async_req, portMAX_DELAY) == pdTRUE && async_req != NULL) {
            handle_async_mjpeg_stream(async_req);
            if (httpd_req_async_handler_complete(async_req) != ESP_OK) {
                ESP_LOGW(TAG, "httpd_req_async_handler_complete failed");
            }
        }
    }
}

static esp_err_t start_stream_workers(void)
{
    if (s_stream_workers_started) {
        return ESP_OK;
    }

    s_stream_worker_ready = xSemaphoreCreateCounting(MAX_STREAM_WORKERS, 0);
    if (!s_stream_worker_ready) {
        ESP_LOGE(TAG, "Failed to create stream worker semaphore");
        return ESP_ERR_NO_MEM;
    }

    s_stream_queue = xQueueCreate(MAX_STREAM_WORKERS, sizeof(httpd_req_t *));
    if (!s_stream_queue) {
        ESP_LOGE(TAG, "Failed to create stream request queue");
        vSemaphoreDelete(s_stream_worker_ready);
        s_stream_worker_ready = NULL;
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < MAX_STREAM_WORKERS; i++) {
        char task_name[16];
        snprintf(task_name, sizeof(task_name), "mjpeg_w%d", i);
        BaseType_t ok = xTaskCreate(mjpeg_stream_worker,
                                    task_name,
                                    STREAM_WORKER_STACK_SIZE,
                                    NULL,
                                    STREAM_WORKER_PRIORITY,
                                    &s_stream_workers[i]);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create stream worker task %d", i);
            for (int j = 0; j < i; j++) {
                if (s_stream_workers[j]) {
                    vTaskDelete(s_stream_workers[j]);
                    s_stream_workers[j] = NULL;
                }
            }
            vQueueDelete(s_stream_queue);
            s_stream_queue = NULL;
            vSemaphoreDelete(s_stream_worker_ready);
            s_stream_worker_ready = NULL;
            return ESP_ERR_NO_MEM;
        }
    }

    s_stream_workers_started = true;
    return ESP_OK;
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    if (!s_stream_worker_ready || !s_stream_queue) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_sendstr(req, "Stream service unavailable");
        return ESP_OK;
    }

    BaseType_t got_worker = xSemaphoreTake(s_stream_worker_ready, 0);
    if (got_worker != pdTRUE) {
        // Preempt stale stream worker (e.g. rapid browser F5 / Reconnect) and wait up to 80 ms (4 * 20 ms)
        atomic_store(&s_stream_preempt, true);
        for (int i = 0; i < 4 && got_worker != pdTRUE; i++) {
            got_worker = xSemaphoreTake(s_stream_worker_ready, pdMS_TO_TICKS(20));
        }
        atomic_store(&s_stream_preempt, false);
    }

    if (got_worker != pdTRUE) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_sendstr(req, "Stream workers busy");
        return ESP_OK;
    }

    httpd_req_t *async_req = NULL;
    esp_err_t err = httpd_req_async_handler_begin(req, &async_req);
    if (err != ESP_OK || !async_req) {
        xSemaphoreGive(s_stream_worker_ready);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (xQueueSend(s_stream_queue, &async_req, 0) != pdTRUE) {
        httpd_req_async_handler_complete(async_req);
        xSemaphoreGive(s_stream_worker_ready);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/video/status
// -----------------------------------------------------------------------------
static esp_err_t video_status_handler(httpd_req_t *req)
{
    bool lite = false;
    char vq[64];
    if (httpd_req_get_url_query_str(req, vq, sizeof(vq)) == ESP_OK) {
        char lite_val[8];
        if (httpd_query_key_value(vq, "lite", lite_val, sizeof(lite_val)) == ESP_OK && lite_val[0] == '1') {
            lite = true;
        }
    }

    c790_cable_status_t cable = {0};
    c790_get_cable_status(&cable);

    mipi_stream_stats_t stats = {0};
    mipi_csi_stream_get_stats(&stats);

    uint16_t det_w = 0, det_h = 0;
    bool interlaced = false;
    c790_diag_t diag = {0};

    if (lite) {
        det_w = cable.video_sync_locked ? stats.active_width : 0;
        det_h = cable.video_sync_locked ? stats.active_height : 0;
    } else {
        c790_get_detected_resolution(&det_w, &det_h, &interlaced);
        c790_get_diagnostics(&diag);
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ddc5v_present", cable.ddc5v_present);
    cJSON_AddBoolToObject(root, "tmds_clock_locked", cable.tmds_clock_locked);
    cJSON_AddBoolToObject(root, "video_sync_locked", cable.video_sync_locked);
    cJSON_AddBoolToObject(root, "is_hdmi", cable.is_hdmi);
    cJSON_AddStringToObject(root, "edid_profile", c790_get_edid_profile());
    cJSON_AddNumberToObject(root, "jpeg_quality", mipi_csi_stream_get_quality());
    cJSON_AddBoolToObject(root, "hpd_asserted", lite ? true : ((diag.hpd_ctl & 0x01) != 0));
    cJSON_AddBoolToObject(root, "edid_readback_ok", lite ? true : diag.edid_readback_ok);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "width", det_w);
    cJSON_AddNumberToObject(res, "height", det_h);
    cJSON_AddBoolToObject(res, "interlaced", interlaced);
    cJSON_AddItemToObject(root, "detected_resolution", res);

    cJSON *st = cJSON_CreateObject();
    cJSON_AddNumberToObject(st, "frames_captured", stats.frames_captured);
    cJSON_AddNumberToObject(st, "frames_encoded", stats.frames_encoded);
    cJSON_AddNumberToObject(st, "frames_dropped", stats.frames_dropped);
    cJSON_AddNumberToObject(st, "current_fps", stats.current_fps);
    cJSON_AddNumberToObject(st, "last_frame_size", stats.last_frame_size);
    cJSON_AddNumberToObject(st, "avg_encode_time_ms", stats.avg_encode_time_ms);
    cJSON_AddItemToObject(root, "stream_stats", st);

    if (!lite) {
        cJSON *regs = cJSON_CreateObject();
        cJSON_AddNumberToObject(regs, "sys_status", diag.sys_status);
        cJSON_AddNumberToObject(regs, "hpd_ctl", diag.hpd_ctl);
        cJSON_AddNumberToObject(regs, "edid_mode", diag.edid_mode);
        cJSON_AddNumberToObject(regs, "vi_status1", diag.vi_status1);
        cJSON_AddNumberToObject(regs, "clk_status", diag.clk_status);
        cJSON_AddNumberToObject(regs, "phy_err", diag.phy_err);
        cJSON_AddNumberToObject(regs, "phy_ctl0", diag.phy_ctl0);
        cJSON_AddNumberToObject(regs, "phy_en", diag.phy_en);
        cJSON_AddNumberToObject(regs, "phy_rst", diag.phy_rst);
        cJSON_AddNumberToObject(regs, "ana_ctl", diag.ana_ctl);
        cJSON_AddNumberToObject(regs, "init_end", diag.init_end);
        cJSON_AddNumberToObject(regs, "confctl", diag.confctl);
        cJSON_AddNumberToObject(regs, "pllctl1", diag.pllctl1);
        cJSON_AddNumberToObject(regs, "csi_status", diag.csi_status);
        cJSON_AddNumberToObject(regs, "csi_err", (double)diag.csi_err);
        cJSON_AddNumberToObject(regs, "int_status", diag.int_status);
        cJSON_AddNumberToObject(regs, "hact", diag.hact);
        cJSON_AddNumberToObject(regs, "vact", diag.vact);
        cJSON_AddNumberToObject(regs, "hdcp_mode", diag.hdcp_mode);
        cJSON_AddNumberToObject(regs, "bcaps", diag.bcaps);
        cJSON_AddNumberToObject(regs, "bstatus1", diag.bstatus1);
        cJSON_AddBoolToObject(regs, "bksv_nonzero", diag.bksv_nonzero);
        cJSON_AddBoolToObject(regs, "aksv_nonzero", diag.aksv_nonzero);
        cJSON_AddNumberToObject(regs, "htotal", diag.htotal);
        cJSON_AddNumberToObject(regs, "vtotal", diag.vtotal);
        cJSON_AddNumberToObject(regs, "fv_cnt", diag.fv_cnt);
        cJSON_AddItemToObject(root, "bridge_regs", regs);
    }

    return send_json_resp(req, root, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/video/config
// -----------------------------------------------------------------------------
static esp_err_t video_config_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    esp_err_t op_err = ESP_OK;
    bool did_edid = false;

    cJSON *j_edid = cJSON_GetObjectItem(root, "edid_profile");
    if (cJSON_IsString(j_edid) && j_edid->valuestring) {
        op_err = c790_set_edid_profile(j_edid->valuestring);
        did_edid = true;
    }

    cJSON *j_hp = cJSON_GetObjectItem(root, "hotplug");
    if (op_err == ESP_OK && !did_edid && cJSON_IsTrue(j_hp)) {
        op_err = c790_hotplug_reset();
    }

    cJSON *j_usb = cJSON_GetObjectItem(root, "usb_reattach");
    if (op_err == ESP_OK && !did_edid && cJSON_IsTrue(j_usb)) {
        op_err = usb_hid_reattach();
    }

    cJSON *j_qual = cJSON_GetObjectItem(root, "jpeg_quality");
    if (op_err == ESP_OK && cJSON_IsNumber(j_qual)) {
        op_err = mipi_csi_stream_set_quality((uint8_t)j_qual->valueint);
    }

    cJSON_Delete(root);

    cJSON *resp = cJSON_CreateObject();
    if (op_err != ESP_OK) {
        cJSON_AddStringToObject(resp, "status", "error");
        cJSON_AddStringToObject(resp, "error", esp_err_to_name(op_err));
        cJSON_AddStringToObject(resp, "edid_profile", c790_get_edid_profile());
        cJSON_AddNumberToObject(resp, "jpeg_quality", mipi_csi_stream_get_quality());
        return send_json_resp(req, resp, 400);
    }

    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddStringToObject(resp, "edid_profile", c790_get_edid_profile());
    cJSON_AddNumberToObject(resp, "jpeg_quality", mipi_csi_stream_get_quality());
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Key Name to HID Keycode Translation Table
// -----------------------------------------------------------------------------
static bool parse_modifier_name(const char *name, uint8_t *modifiers)
{
    if (!name || !modifiers) return false;
    if (strcasecmp(name, "ctrl") == 0 || strcasecmp(name, "control") == 0 ||
        strcasecmp(name, "lctrl") == 0 || strcasecmp(name, "left_ctrl") == 0) {
        *modifiers |= KEYBOARD_MOD_LCTRL;
        return true;
    }
    if (strcasecmp(name, "rctrl") == 0 || strcasecmp(name, "right_ctrl") == 0) {
        *modifiers |= KEYBOARD_MOD_RCTRL;
        return true;
    }
    if (strcasecmp(name, "shift") == 0 || strcasecmp(name, "lshift") == 0 ||
        strcasecmp(name, "left_shift") == 0) {
        *modifiers |= KEYBOARD_MOD_LSHIFT;
        return true;
    }
    if (strcasecmp(name, "rshift") == 0 || strcasecmp(name, "right_shift") == 0) {
        *modifiers |= KEYBOARD_MOD_RSHIFT;
        return true;
    }
    if (strcasecmp(name, "alt") == 0 || strcasecmp(name, "lalt") == 0 ||
        strcasecmp(name, "left_alt") == 0 || strcasecmp(name, "option") == 0) {
        *modifiers |= KEYBOARD_MOD_LALT;
        return true;
    }
    if (strcasecmp(name, "ralt") == 0 || strcasecmp(name, "right_alt") == 0 ||
        strcasecmp(name, "altgr") == 0) {
        *modifiers |= KEYBOARD_MOD_RALT;
        return true;
    }
    if (strcasecmp(name, "gui") == 0 || strcasecmp(name, "win") == 0 ||
        strcasecmp(name, "cmd") == 0 || strcasecmp(name, "command") == 0 ||
        strcasecmp(name, "super") == 0 || strcasecmp(name, "windows") == 0 ||
        strcasecmp(name, "lgui") == 0 || strcasecmp(name, "left_gui") == 0) {
        *modifiers |= KEYBOARD_MOD_LGUI;
        return true;
    }
    if (strcasecmp(name, "rgui") == 0 || strcasecmp(name, "right_gui") == 0) {
        *modifiers |= KEYBOARD_MOD_RGUI;
        return true;
    }
    return false;
}

static uint8_t parse_key_name(const char *name, uint8_t *modifiers)
{
    if (!name) return 0;
    if (strcasecmp(name, "enter") == 0 || strcasecmp(name, "return") == 0) return 0x28;
    if (strcasecmp(name, "escape") == 0 || strcasecmp(name, "esc") == 0) return 0x29;
    if (strcasecmp(name, "backspace") == 0) return 0x2A;
    if (strcasecmp(name, "tab") == 0) return 0x2B;
    if (strcasecmp(name, "space") == 0) return 0x2C;
    if (strcasecmp(name, "delete") == 0 || strcasecmp(name, "del") == 0) return 0x4C;
    if (strcasecmp(name, "insert") == 0) return 0x49;
    if (strcasecmp(name, "home") == 0) return 0x4A;
    if (strcasecmp(name, "end") == 0) return 0x4D;
    if (strcasecmp(name, "pageup") == 0) return 0x4B;
    if (strcasecmp(name, "pagedown") == 0) return 0x4E;
    if (strcasecmp(name, "right") == 0) return 0x4F;
    if (strcasecmp(name, "left") == 0) return 0x50;
    if (strcasecmp(name, "down") == 0) return 0x51;
    if (strcasecmp(name, "up") == 0) return 0x52;
    if (strcasecmp(name, "capslock") == 0 || strcasecmp(name, "caps_lock") == 0 || strcasecmp(name, "caps") == 0) return 0x39;
    if (strcasecmp(name, "numlock") == 0 || strcasecmp(name, "num_lock") == 0 || strcasecmp(name, "num") == 0) return 0x53;
    if (strcasecmp(name, "scrolllock") == 0 || strcasecmp(name, "scroll_lock") == 0 || strcasecmp(name, "scrl") == 0) return 0x47;
    if (strcasecmp(name, "printscreen") == 0 || strcasecmp(name, "prtsc") == 0) return 0x46;
    if (strcasecmp(name, "pause") == 0) return 0x48;
    if (strcasecmp(name, "contextmenu") == 0 || strcasecmp(name, "menu") == 0 || strcasecmp(name, "apps") == 0) return 0x65;

    // Function keys F1 - F24
    for (int i = 1; i <= 24; i++) {
        char fname[8];
        snprintf(fname, sizeof(fname), "f%d", i);
        if (strcasecmp(name, fname) == 0) {
            return (i <= 12) ? (uint8_t)(0x3A + (i - 1)) : (uint8_t)(0x68 + (i - 13));
        }
    }

    // Modifiers
    if (parse_modifier_name(name, modifiers)) {
        return 0;
    }

    // Single ASCII character (a-z, A-Z, 0-9, punctuation)
    if (strlen(name) == 1) {
        char c = name[0];
        if (c >= 'a' && c <= 'z') return 0x04 + (c - 'a');
        if (c >= 'A' && c <= 'Z') {
            if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT;
            return 0x04 + (c - 'A');
        }
        if (c >= '1' && c <= '9') return 0x1E + (c - '1');
        if (c == '0') return 0x27;
        switch (c) {
            case ' ':  return 0x2C;
            case '\n': case '\r': return 0x28;
            case '\t': return 0x2B;
            case '\b': return 0x2A;
            case '-':  return 0x2D;
            case '=':  return 0x2E;
            case '[':  return 0x2F;
            case ']':  return 0x30;
            case '\\': return 0x31;
            case ';':  return 0x33;
            case '\'': return 0x34;
            case '`':  return 0x35;
            case ',':  return 0x36;
            case '.':  return 0x37;
            case '/':  return 0x38;
            case '!':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x1E;
            case '@':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x1F;
            case '#':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x20;
            case '$':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x21;
            case '%':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x22;
            case '^':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x23;
            case '&':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x24;
            case '*':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x25;
            case '(':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x26;
            case ')':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x27;
            case '_':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x2D;
            case '+':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x2E;
            case '{':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x2F;
            case '}':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x30;
            case '|':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x31;
            case ':':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x33;
            case '"':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x34;
            case '~':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x35;
            case '<':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x36;
            case '>':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x37;
            case '?':  if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT; return 0x38;
            default:   break;
        }
    }
    return 0;
}

static int8_t clamp_i8(int val)
{
    if (val < -127) return -127;
    if (val > 127) return 127;
    return (int8_t)val;
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/hid/keyboard
// -----------------------------------------------------------------------------
static esp_err_t keyboard_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    const char *action = (cJSON_IsString(j_action) && j_action->valuestring) ? j_action->valuestring : "press";

    uint8_t modifiers = 0;
    cJSON *j_mods = cJSON_GetObjectItem(root, "modifiers");
    if (cJSON_IsArray(j_mods)) {
        int m_count = cJSON_GetArraySize(j_mods);
        for (int i = 0; i < m_count; i++) {
            cJSON *m = cJSON_GetArrayItem(j_mods, i);
            if (cJSON_IsString(m) && m->valuestring) {
                (void)parse_modifier_name(m->valuestring, &modifiers);
            }
        }
    }

    if (strcmp(action, "press") == 0) {
        cJSON *j_key = cJSON_GetObjectItem(root, "key");
        const char *kname = (cJSON_IsString(j_key) && j_key->valuestring) ? j_key->valuestring : NULL;
        uint8_t kcode = parse_key_name(kname, &modifiers);
        if (cJSON_IsNumber(j_key) && j_key->valueint >= 0 && j_key->valueint <= 255) {
            kcode = (uint8_t)j_key->valueint;
        }
        bool is_lock_key = (kcode == 0x39 || kcode == 0x53 || kcode == 0x47);
        cJSON *j_hold = cJSON_GetObjectItem(root, "hold_ms");
        uint32_t hold_ms = is_lock_key ? 45 : 30;
        if (cJSON_IsNumber(j_hold)) {
            int h = j_hold->valueint;
            hold_ms = h <= 0 ? 0 : (h > 2000 ? 2000 : (uint32_t)h);
        }
        uint32_t prev_led_seq = usb_hid_get_led_seq();
        usb_hid_keyboard_press(kcode, modifiers, hold_ms);
        if (usb_hid_is_mounted() && is_lock_key) {
            usb_hid_wait_led_change(prev_led_seq, 250);
        }
    } else if (strcmp(action, "down") == 0) {
        cJSON *j_key = cJSON_GetObjectItem(root, "key");
        const char *kname = (cJSON_IsString(j_key) && j_key->valuestring) ? j_key->valuestring : NULL;
        uint8_t kcode = parse_key_name(kname, &modifiers);
        if (cJSON_IsNumber(j_key) && j_key->valueint >= 0 && j_key->valueint <= 255) {
            kcode = (uint8_t)j_key->valueint;
        }
        usb_hid_keyboard_down(kcode, modifiers);
    } else if (strcmp(action, "up") == 0) {
        usb_hid_keyboard_up();
    } else if (strcmp(action, "type") == 0) {
        cJSON *j_text = cJSON_GetObjectItem(root, "text");
        cJSON *j_del = cJSON_GetObjectItem(root, "delay_ms");
        uint32_t delay_ms = 10;
        if (cJSON_IsNumber(j_del)) {
            int d = j_del->valueint;
            delay_ms = d < 1 ? 1 : (d > 500 ? 500 : (uint32_t)d);
        }
        if (cJSON_IsString(j_text) && j_text->valuestring) {
            usb_hid_keyboard_type(j_text->valuestring, delay_ms);
        }
    } else if (strcmp(action, "hotkey") == 0) {
        cJSON *j_keys = cJSON_GetObjectItem(root, "keys");
        uint8_t kcodes[6] = {0};
        size_t count = 0;
        if (cJSON_IsArray(j_keys)) {
            int sz = cJSON_GetArraySize(j_keys);
            for (int i = 0; i < sz && count < 6; i++) {
                cJSON *item = cJSON_GetArrayItem(j_keys, i);
                if (cJSON_IsString(item) && item->valuestring) {
                    uint8_t kc = parse_key_name(item->valuestring, &modifiers);
                    if (kc > 0) kcodes[count++] = kc;
                } else if (cJSON_IsNumber(item) && item->valueint > 0 && item->valueint <= 255) {
                    kcodes[count++] = (uint8_t)item->valueint;
                }
            }
        }
        cJSON *j_hold = cJSON_GetObjectItem(root, "hold_ms");
        uint32_t hold_ms = 100;
        if (cJSON_IsNumber(j_hold)) {
            int h = j_hold->valueint;
            hold_ms = h <= 0 ? 0 : (h > 2000 ? 2000 : (uint32_t)h);
        }
        usb_hid_keyboard_hotkey(kcodes, count, modifiers, hold_ms);
    } else if (strcmp(action, "raw") == 0) {
        cJSON *j_raw_mods = cJSON_GetObjectItem(root, "modifiers");
        cJSON *j_raw_keys = cJSON_GetObjectItem(root, "keycodes");
        uint8_t raw_mod = cJSON_IsNumber(j_raw_mods) ? (uint8_t)j_raw_mods->valueint : 0;
        uint8_t raw_keys[6] = {0};
        if (cJSON_IsArray(j_raw_keys)) {
            int sz = cJSON_GetArraySize(j_raw_keys);
            for (int i = 0; i < sz && i < 6; i++) {
                cJSON *it = cJSON_GetArrayItem(j_raw_keys, i);
                if (cJSON_IsNumber(it)) {
                    raw_keys[i] = (uint8_t)it->valueint;
                }
            }
        }
        usb_hid_keyboard_raw(raw_mod, raw_keys);
    }
    cJSON_Delete(root);

    hid_led_status_t leds = {0};
    usb_hid_get_led_status(&leds);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddBoolToObject(resp, "usb_mounted", usb_hid_is_mounted());
    cJSON *j_leds = cJSON_CreateObject();
    cJSON_AddBoolToObject(j_leds, "num_lock", leds.num_lock);
    cJSON_AddBoolToObject(j_leds, "caps_lock", leds.caps_lock);
    cJSON_AddBoolToObject(j_leds, "scroll_lock", leds.scroll_lock);
    cJSON_AddItemToObject(resp, "leds", j_leds);

    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/hid/mouse
// -----------------------------------------------------------------------------
static esp_err_t mouse_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *j_mode = cJSON_GetObjectItem(root, "mode");
    const char *mode = (cJSON_IsString(j_mode) && j_mode->valuestring) ? j_mode->valuestring : "absolute";

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    const char *action = (cJSON_IsString(j_action) && j_action->valuestring) ? j_action->valuestring : "move";

    cJSON *j_btn = cJSON_GetObjectItem(root, "button");
    uint8_t btn_mask = MOUSE_BUTTON_LEFT;
    if (cJSON_IsString(j_btn) && j_btn->valuestring) {
        if (strcasecmp(j_btn->valuestring, "right") == 0) btn_mask = MOUSE_BUTTON_RIGHT;
        else if (strcasecmp(j_btn->valuestring, "middle") == 0) btn_mask = MOUSE_BUTTON_MIDDLE;
        else if (strcasecmp(j_btn->valuestring, "back") == 0) btn_mask = MOUSE_BUTTON_BACK;
        else if (strcasecmp(j_btn->valuestring, "forward") == 0) btn_mask = MOUSE_BUTTON_FORWARD;
    }

    int wheel = 0, pan = 0;
    cJSON *j_wheel = cJSON_GetObjectItem(root, "wheel");
    if (cJSON_IsNumber(j_wheel)) wheel = j_wheel->valueint;
    cJSON *j_pan = cJSON_GetObjectItem(root, "pan");
    if (cJSON_IsNumber(j_pan)) pan = j_pan->valueint;
    int8_t w_i8 = clamp_i8(wheel);
    int8_t p_i8 = clamp_i8(pan);

    if (strcmp(mode, "absolute") == 0) {
        cJSON *j_x = cJSON_GetObjectItem(root, "x");
        cJSON *j_y = cJSON_GetObjectItem(root, "y");
        cJSON *j_sw = cJSON_GetObjectItem(root, "screen_width");
        cJSON *j_sh = cJSON_GetObjectItem(root, "screen_height");

        int screen_w = (cJSON_IsNumber(j_sw) && j_sw->valueint > 0) ? j_sw->valueint : 1920;
        int screen_h = (cJSON_IsNumber(j_sh) && j_sh->valueint > 0) ? j_sh->valueint : 1080;
        int x = cJSON_IsNumber(j_x) ? j_x->valueint : 0;
        int y = cJSON_IsNumber(j_y) ? j_y->valueint : 0;

        // Clamp to screen boundaries before scaling to prevent integer overflow/wrap-around
        if (x < 0) x = 0;
        else if (x > screen_w) x = screen_w;
        if (y < 0) y = 0;
        else if (y > screen_h) y = screen_h;

        // Normalize (X, Y) to 0..32767
        uint16_t abs_x = (uint16_t)(((uint64_t)x * 32767) / screen_w);
        uint16_t abs_y = (uint16_t)(((uint64_t)y * 32767) / screen_h);
        if (abs_x > 32767) abs_x = 32767;
        if (abs_y > 32767) abs_y = 32767;

        if (strcmp(action, "click") == 0) {
            usb_hid_mouse_click(abs_x, abs_y, btn_mask, 1);
        } else if (strcmp(action, "double_click") == 0) {
            usb_hid_mouse_click(abs_x, abs_y, btn_mask, 2);
        } else if (strcmp(action, "drag") == 0) {
            cJSON *j_x2 = cJSON_GetObjectItem(root, "x2");
            cJSON *j_y2 = cJSON_GetObjectItem(root, "y2");
            int x2 = cJSON_IsNumber(j_x2) ? j_x2->valueint : x;
            int y2 = cJSON_IsNumber(j_y2) ? j_y2->valueint : y;
            if (x2 < 0) x2 = 0;
            else if (x2 > screen_w) x2 = screen_w;
            if (y2 < 0) y2 = 0;
            else if (y2 > screen_h) y2 = screen_h;

            uint16_t abs_x2 = (uint16_t)(((uint64_t)x2 * 32767) / screen_w);
            uint16_t abs_y2 = (uint16_t)(((uint64_t)y2 * 32767) / screen_h);
            if (abs_x2 > 32767) abs_x2 = 32767;
            if (abs_y2 > 32767) abs_y2 = 32767;

            cJSON *j_steps = cJSON_GetObjectItem(root, "steps");
            int s_val = (cJSON_IsNumber(j_steps) && j_steps->valueint > 0) ? j_steps->valueint : 10;
            if (s_val > 100) s_val = 100;
            uint8_t steps = (uint8_t)s_val;

            cJSON *j_del = cJSON_GetObjectItem(root, "delay_ms");
            int d_val = (cJSON_IsNumber(j_del) && j_del->valueint > 0) ? j_del->valueint : 15;
            if (d_val > 200) d_val = 200;
            if (steps > 0 && (uint32_t)steps * (uint32_t)d_val > 2000U) {
                d_val = (int)(2000U / steps);
                if (d_val < 1) d_val = 1;
            }
            uint32_t del_ms = (uint32_t)d_val;

            usb_hid_mouse_drag(abs_x, abs_y, abs_x2, abs_y2, btn_mask, steps, del_ms);
        } else if (strcmp(action, "move") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, 0, w_i8, p_i8);
        } else if (strcmp(action, "down") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, btn_mask, w_i8, p_i8);
        } else if (strcmp(action, "up") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, 0, w_i8, p_i8);
        } else if (strcmp(action, "scroll") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, 0, w_i8, p_i8);
        }
    } else {
        // Relative mouse
        cJSON *j_dx = cJSON_GetObjectItem(root, "dx");
        cJSON *j_dy = cJSON_GetObjectItem(root, "dy");
        int dx = cJSON_IsNumber(j_dx) ? j_dx->valueint : 0;
        int dy = cJSON_IsNumber(j_dy) ? j_dy->valueint : 0;
        uint8_t b = (strcmp(action, "click") == 0 || strcmp(action, "down") == 0) ? btn_mask : 0;
        usb_hid_mouse_relative(clamp_i8(dx), clamp_i8(dy), b, w_i8, p_i8);
        if (strcmp(action, "click") == 0) {
            if (usb_hid_is_mounted()) {
                vTaskDelay(pdMS_TO_TICKS(30));
            }
            usb_hid_mouse_relative(0, 0, 0, 0, 0);
        }
    }
    cJSON_Delete(root);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddBoolToObject(resp, "usb_mounted", usb_hid_is_mounted());
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/atx/power
// -----------------------------------------------------------------------------
static esp_err_t power_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    const char *action = (cJSON_IsString(j_action) && j_action->valuestring) ? j_action->valuestring : "click";

    if (strcmp(action, "click") == 0) {
        atx_power_click();
    } else if (strcmp(action, "hold") == 0) {
        atx_power_hold();
    } else if (strcmp(action, "on") == 0) {
        atx_power_on();
    } else if (strcmp(action, "off") == 0) {
        atx_power_off();
    } else if (strcmp(action, "cycle") == 0) {
        atx_power_cycle();
    }
    cJSON_Delete(root);

    atx_status_t stat = {0};
    atx_get_status(&stat);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddBoolToObject(resp, "connected", stat.connected);
    cJSON_AddStringToObject(resp, "power_state", stat.power_state_str ? stat.power_state_str : "unknown");
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/atx/reset
// -----------------------------------------------------------------------------
static esp_err_t reset_handler(httpd_req_t *req)
{
    uint32_t dur_ms = 500;
    if (req->content_len > 0) {
        char *body = read_request_body(req);
        if (!body) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request body");
            return ESP_FAIL;
        }
        cJSON *root = cJSON_Parse(body);
        free(body);
        if (!root) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
            return ESP_FAIL;
        }
        cJSON *j_dur = cJSON_GetObjectItem(root, "duration_ms");
        if (cJSON_IsNumber(j_dur)) {
            int d = j_dur->valueint;
            dur_ms = d < 10 ? 10 : (d > 10000 ? 10000 : (uint32_t)d);
        }
        cJSON_Delete(root);
    }

    atx_reset_pulse(dur_ms);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/atx/status
// -----------------------------------------------------------------------------
static esp_err_t atx_status_handler(httpd_req_t *req)
{
    atx_status_t stat = {0};
    atx_get_status(&stat);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "connected", stat.connected);
    cJSON_AddStringToObject(resp, "power_state", stat.power_state_str ? stat.power_state_str : "unknown");
    cJSON_AddBoolToObject(resp, "pwr_led", stat.pwr_led);
    cJSON_AddBoolToObject(resp, "hdd_led", stat.hdd_led);
    cJSON_AddNumberToObject(resp, "uptime_seconds", stat.uptime_seconds);

    return send_json_resp(req, resp, 200);
}

static esp_err_t send_json_err(httpd_req_t *req, int status_code, const char *err_msg)
{
    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_AddStringToObject(resp, "status", "error");
    cJSON_AddStringToObject(resp, "error", err_msg ? err_msg : "Invalid request");
    return send_json_resp(req, resp, status_code);
}

static const char *wifi_mode_fallback_str(wifi_mgr_mode_t mode)
{
    switch (mode) {
        case WIFI_MGR_MODE_AP_PROVISIONING: return "ap_provisioning";
        case WIFI_MGR_MODE_AP_DIRECT:       return "ap_direct";
        case WIFI_MGR_MODE_TESTING:         return "testing";
        default:                            return "sta";
    }
}

static void populate_wifi_status_json(cJSON *resp, const wifi_mgr_status_t *ws)
{
    if (!resp || !ws) {
        return;
    }
    const char *mode_str = (ws->mode_str && ws->mode_str[0]) ? ws->mode_str : wifi_mode_fallback_str(ws->mode);
    cJSON_AddStringToObject(resp, "mode", mode_str);
    cJSON_AddBoolToObject(resp, "sta_connected", ws->sta_connected);
    cJSON_AddStringToObject(resp, "sta_ssid", ws->sta_ssid);
    cJSON_AddStringToObject(resp, "sta_ip", ws->sta_ip);
    cJSON_AddNumberToObject(resp, "sta_rssi", ws->sta_rssi);
    cJSON_AddBoolToObject(resp, "ap_active", ws->ap_active);
    cJSON_AddBoolToObject(resp, "direct_ap_mode", ws->direct_ap_mode);
    cJSON_AddStringToObject(resp, "ap_ssid", ws->ap_ssid[0] ? ws->ap_ssid : WIFI_MGR_AP_SSID);
    cJSON_AddStringToObject(resp, "ap_ip", ws->ap_ip[0] ? ws->ap_ip : "192.168.4.1");
    cJSON_AddNumberToObject(resp, "ap_clients", ws->ap_clients);
    cJSON_AddStringToObject(resp, "mdns_host", ws->mdns_host[0] ? ws->mdns_host : (WIFI_MGR_MDNS_HOSTNAME ".local"));
    cJSON_AddStringToObject(resp, "test_state", ws->test_state[0] ? ws->test_state : "idle");
    cJSON_AddStringToObject(resp, "test_ssid", ws->test_ssid);
    cJSON_AddStringToObject(resp, "last_error", ws->last_error);

    cJSON *j_profiles = cJSON_CreateArray();
    if (j_profiles) {
        size_t n = ws->profile_count;
        if (n > WIFI_MGR_MAX_PROFILES) {
            n = WIFI_MGR_MAX_PROFILES;
        }
        for (size_t i = 0; i < n; i++) {
            cJSON *item = cJSON_CreateObject();
            if (item) {
                cJSON_AddStringToObject(item, "ssid", ws->profiles[i].ssid);
                cJSON_AddBoolToObject(item, "has_password", ws->profiles[i].has_password);
                cJSON_AddBoolToObject(item, "is_current", ws->profiles[i].is_current);
                cJSON_AddBoolToObject(item, "is_last_used", ws->profiles[i].is_last_used);
                cJSON_AddItemToArray(j_profiles, item);
            }
        }
        cJSON_AddItemToObject(resp, "profiles", j_profiles);
    }
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/system/status
// -----------------------------------------------------------------------------
static esp_err_t system_status_handler(httpd_req_t *req)
{
    hid_led_status_t leds = {0};
    usb_hid_get_led_status(&leds);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddStringToObject(resp, "device", "ESP32-P4-Nano-IPKVM");
    cJSON_AddNumberToObject(resp, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(resp, "free_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(resp, "free_internal_heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(resp, "uptime_sec", (uint32_t)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(resp, "usb_port", usb_hid_get_port());
    cJSON_AddBoolToObject(resp, "usb_mounted", usb_hid_is_mounted());
    cJSON *j_leds = cJSON_CreateObject();
    cJSON_AddBoolToObject(j_leds, "num_lock", leds.num_lock);
    cJSON_AddBoolToObject(j_leds, "caps_lock", leds.caps_lock);
    cJSON_AddBoolToObject(j_leds, "scroll_lock", leds.scroll_lock);
    cJSON_AddItemToObject(resp, "leds", j_leds);

    wifi_mgr_status_t ws = {0};
    if (wifi_manager_get_status(&ws) == ESP_OK) {
        cJSON *j_wifi = cJSON_CreateObject();
        if (j_wifi) {
            const char *mode_str = (ws.mode_str && ws.mode_str[0]) ? ws.mode_str : wifi_mode_fallback_str(ws.mode);
            cJSON_AddStringToObject(j_wifi, "mode", mode_str);
            cJSON_AddBoolToObject(j_wifi, "sta_connected", ws.sta_connected);
            cJSON_AddStringToObject(j_wifi, "sta_ssid", ws.sta_ssid);
            cJSON_AddStringToObject(j_wifi, "sta_ip", ws.sta_ip);
            cJSON_AddBoolToObject(j_wifi, "ap_active", ws.ap_active);
            cJSON_AddBoolToObject(j_wifi, "direct_ap_mode", ws.direct_ap_mode);
            cJSON_AddStringToObject(j_wifi, "mdns_host", ws.mdns_host[0] ? ws.mdns_host : (WIFI_MGR_MDNS_HOSTNAME ".local"));
            cJSON_AddItemToObject(resp, "wifi", j_wifi);
        }
    }

    return send_json_resp(req, resp, 200);
}

static esp_timer_handle_t s_restart_timer = NULL;

static void delayed_restart_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static void schedule_delayed_restart(uint64_t delay_us)
{
    if (!s_restart_timer) {
        const esp_timer_create_args_t args = {
            .callback = &delayed_restart_timer_cb,
            .name = "kvm_restart",
        };
        if (esp_timer_create(&args, &s_restart_timer) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS((delay_us + 999ULL) / 1000ULL));
            esp_restart();
            return;
        }
    }
    (void)esp_timer_stop(s_restart_timer);
    if (esp_timer_start_once(s_restart_timer, delay_us) != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS((delay_us + 999ULL) / 1000ULL));
        esp_restart();
    }
}

static esp_err_t usb_port_post_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        return send_json_err(req, 400, "Missing request body");
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) {
            cJSON_Delete(root);
        }
        return send_json_err(req, 400, "Invalid JSON");
    }

    const cJSON *j_port = cJSON_GetObjectItemCaseSensitive(root, "port");
    if (!cJSON_IsNumber(j_port) ||
        (j_port->valuedouble != (double)USB_HID_PORT_USB_A &&
         j_port->valuedouble != (double)USB_HID_PORT_SIDE_HEADER)) {
        cJSON_Delete(root);
        return send_json_err(req, 400, "USB port must be 1 or 2");
    }
    const usb_hid_port_t port = (usb_hid_port_t)j_port->valueint;
    cJSON_Delete(root);

    const bool restarting = (port != usb_hid_get_port());
    const esp_err_t ret = usb_hid_save_port(port);
    if (ret != ESP_OK) {
        return send_json_err(req, 500, esp_err_to_name(ret));
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddNumberToObject(resp, "usb_port", port);
    cJSON_AddBoolToObject(resp, "restarting", restarting);
    const esp_err_t reply = send_json_resp(req, resp, 200);
    if (restarting) {
        ESP_LOGI(TAG, "USB HID port updated to Port %u; restarting asynchronously...", (unsigned)port);
        schedule_delayed_restart(400000ULL);
    }
    return reply;
}

// -----------------------------------------------------------------------------
// Endpoints: /api/v1/network/wifi & /api/v1/network/wifi/scan & Captive Portal
// -----------------------------------------------------------------------------
static esp_err_t wifi_status_handler(httpd_req_t *req)
{
    wifi_mgr_status_t ws = {0};
    esp_err_t err = wifi_manager_get_status(&ws);
    if (err != ESP_OK) {
        return send_json_err(req, 500, esp_err_to_name(err));
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_AddStringToObject(resp, "status", "ok");
    populate_wifi_status_json(resp, &ws);
    return send_json_resp(req, resp, 200);
}

static esp_err_t wifi_scan_handler(httpd_req_t *req)
{
    wifi_mgr_scan_ap_t *aps = (wifi_mgr_scan_ap_t *)calloc(WIFI_MGR_MAX_SCAN_APS, sizeof(wifi_mgr_scan_ap_t));
    if (!aps) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    size_t count = 0;
    esp_err_t err = wifi_manager_scan(aps, WIFI_MGR_MAX_SCAN_APS, &count);
    if (err != ESP_OK) {
        free(aps);
        return send_json_err(req, 500, esp_err_to_name(err));
    }

    if (count > WIFI_MGR_MAX_SCAN_APS) {
        count = WIFI_MGR_MAX_SCAN_APS;
    }

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        free(aps);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON *j_nets = cJSON_CreateArray();
    if (j_nets) {
        for (size_t i = 0; i < count; i++) {
            cJSON *item = cJSON_CreateObject();
            if (item) {
                cJSON_AddStringToObject(item, "ssid", aps[i].ssid);
                cJSON_AddNumberToObject(item, "rssi", aps[i].rssi);
                cJSON_AddNumberToObject(item, "channel", aps[i].channel);
                cJSON_AddBoolToObject(item, "open", aps[i].open);
                cJSON_AddNumberToObject(item, "authmode", aps[i].authmode);
                cJSON_AddItemToArray(j_nets, item);
            }
        }
        cJSON_AddItemToObject(resp, "networks", j_nets);
    }

    free(aps);
    return send_json_resp(req, resp, 200);
}

static esp_err_t wifi_config_post_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        return send_json_err(req, 400, "Missing request body");
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return send_json_err(req, 400, "Invalid JSON");
    }

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(j_action) || !j_action->valuestring || j_action->valuestring[0] == '\0') {
        cJSON_Delete(root);
        return send_json_err(req, 400, "Missing or invalid action");
    }

    const char *act = j_action->valuestring;
    esp_err_t op_err = ESP_OK;

    if (strcmp(act, "connect") == 0) {
        cJSON *j_ssid = cJSON_GetObjectItem(root, "ssid");
        if (!cJSON_IsString(j_ssid) || !j_ssid->valuestring) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Missing ssid");
        }
        size_t slen = strlen(j_ssid->valuestring);
        if (slen < 1 || slen > 32) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Invalid ssid length (1..32 bytes)");
        }

        cJSON *j_pass = cJSON_GetObjectItem(root, "password");
        const char *pass_ptr = NULL;
        if (j_pass != NULL && !cJSON_IsNull(j_pass)) {
            if (!cJSON_IsString(j_pass) || !j_pass->valuestring || strlen(j_pass->valuestring) > 64) {
                cJSON_Delete(root);
                return send_json_err(req, 400, "Invalid password");
            }
            pass_ptr = j_pass->valuestring;
        }

        cJSON *j_save = cJSON_GetObjectItem(root, "save");
        bool save_prof = true;
        if (j_save != NULL) {
            if (!cJSON_IsBool(j_save)) {
                cJSON_Delete(root);
                return send_json_err(req, 400, "Invalid save boolean");
            }
            save_prof = cJSON_IsTrue(j_save);
        }

        op_err = wifi_manager_connect_async(j_ssid->valuestring, pass_ptr, save_prof);
    } else if (strcmp(act, "add") == 0) {
        cJSON *j_ssid = cJSON_GetObjectItem(root, "ssid");
        if (!cJSON_IsString(j_ssid) || !j_ssid->valuestring) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Missing ssid");
        }
        size_t slen = strlen(j_ssid->valuestring);
        if (slen < 1 || slen > 32) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Invalid ssid length (1..32 bytes)");
        }

        cJSON *j_pass = cJSON_GetObjectItem(root, "password");
        const char *pass_ptr = "";
        if (j_pass != NULL && !cJSON_IsNull(j_pass)) {
            if (!cJSON_IsString(j_pass) || !j_pass->valuestring || strlen(j_pass->valuestring) > 64) {
                cJSON_Delete(root);
                return send_json_err(req, 400, "Invalid password");
            }
            pass_ptr = j_pass->valuestring;
        }

        op_err = wifi_manager_save_profile(j_ssid->valuestring, pass_ptr);
    } else if (strcmp(act, "delete") == 0) {
        cJSON *j_ssid = cJSON_GetObjectItem(root, "ssid");
        if (!cJSON_IsString(j_ssid) || !j_ssid->valuestring) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Missing ssid");
        }
        size_t slen = strlen(j_ssid->valuestring);
        if (slen < 1 || slen > 32) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Invalid ssid length (1..32 bytes)");
        }
        op_err = wifi_manager_delete_profile(j_ssid->valuestring);
    } else if (strcmp(act, "clear") == 0) {
        op_err = wifi_manager_clear_profiles();
    } else if (strcmp(act, "direct_ap") == 0) {
        cJSON *j_en = cJSON_GetObjectItem(root, "enable");
        if (!cJSON_IsBool(j_en)) {
            cJSON_Delete(root);
            return send_json_err(req, 400, "Missing boolean enable field");
        }
        op_err = wifi_manager_set_direct_ap(cJSON_IsTrue(j_en));
    } else if (strcmp(act, "ap_portal") == 0) {
        op_err = wifi_manager_start_ap_portal();
    } else {
        cJSON_Delete(root);
        return send_json_err(req, 400, "Unknown action");
    }

    cJSON_Delete(root);

    wifi_mgr_status_t ws = {0};
    (void)wifi_manager_get_status(&ws);

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (op_err != ESP_OK) {
        cJSON_AddStringToObject(resp, "status", "error");
        cJSON_AddStringToObject(resp, "error", ws.last_error[0] ? ws.last_error : esp_err_to_name(op_err));
        populate_wifi_status_json(resp, &ws);
        return send_json_resp(req, resp, 400);
    }

    cJSON_AddStringToObject(resp, "status", "ok");
    populate_wifi_status_json(resp, &ws);
    return send_json_resp(req, resp, 200);
}

static esp_err_t captive_portal_handler(httpd_req_t *req)
{
    if (wifi_manager_is_ap_active()) {
        wifi_mgr_status_t ws = {0};
        if (wifi_manager_get_status(&ws) == ESP_OK && ws.mode != WIFI_MGR_MODE_AP_DIRECT) {
            httpd_resp_set_status(req, "302 Found");
            httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/?setup=1");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            return httpd_resp_send(req, NULL, 0);
        }
    }
    httpd_resp_set_status(req, "204 No Content");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/logs?since=<uint32>
// -----------------------------------------------------------------------------
#define LOGS_FETCH_MAX 64

static esp_err_t logs_handler(httpd_req_t *req)
{
    uint32_t since_seq = 0;
    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char since_str[24];
        if (httpd_query_key_value(query, "since", since_str, sizeof(since_str)) == ESP_OK) {
            if (since_str[0] >= '0' && since_str[0] <= '9') {
                char *endptr = NULL;
                unsigned long val = strtoul(since_str, &endptr, 10);
                if (endptr != since_str) {
                    since_seq = (uint32_t)val;
                }
            }
        }
    }

    kvm_log_entry_t *entries = (kvm_log_entry_t *)heap_caps_malloc(
        LOGS_FETCH_MAX * sizeof(kvm_log_entry_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!entries) {
        entries = (kvm_log_entry_t *)malloc(LOGS_FETCH_MAX * sizeof(kvm_log_entry_t));
    }
    if (!entries) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    uint32_t next_seq = since_seq;
    uint32_t dropped = 0;
    size_t count = kvm_log_get_since(since_seq, entries, LOGS_FETCH_MAX, &next_seq, &dropped);

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        free(entries);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddNumberToObject(resp, "next_seq", (double)next_seq);
    cJSON_AddNumberToObject(resp, "dropped", (double)dropped);

    cJSON *j_logs = cJSON_CreateArray();
    if (j_logs) {
        for (size_t i = 0; i < count; i++) {
            cJSON *item = cJSON_CreateObject();
            if (item) {
                cJSON_AddNumberToObject(item, "seq", (double)entries[i].seq);
                cJSON_AddNumberToObject(item, "ts_ms", (double)entries[i].ts_ms);
                cJSON_AddStringToObject(item, "line", entries[i].line);
                cJSON_AddItemToArray(j_logs, item);
            }
        }
        cJSON_AddItemToObject(resp, "logs", j_logs);
    }

    free(entries);
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: WS /ws/hid (Low-Latency Binary Mouse & Keyboard Channel)
// -----------------------------------------------------------------------------
#define MAX_WS_HID_CLIENTS 16

typedef struct {
    int fd;
    bool kbd_held;
    bool abs_btn_held;
    bool rel_btn_held;
    uint16_t last_abs_x;
    uint16_t last_abs_y;
} ws_hid_slot_t;

static portMUX_TYPE s_ws_hid_mux = portMUX_INITIALIZER_UNLOCKED;
static ws_hid_slot_t s_ws_hid_slots[MAX_WS_HID_CLIENTS] = {
    { .fd = -1 }, { .fd = -1 }, { .fd = -1 }, { .fd = -1 },
    { .fd = -1 }, { .fd = -1 }, { .fd = -1 }, { .fd = -1 },
    { .fd = -1 }, { .fd = -1 }, { .fd = -1 }, { .fd = -1 },
    { .fd = -1 }, { .fd = -1 }, { .fd = -1 }, { .fd = -1 }
};

static void ws_hid_reset_table(void)
{
    portENTER_CRITICAL(&s_ws_hid_mux);
    for (int i = 0; i < MAX_WS_HID_CLIENTS; i++) {
        s_ws_hid_slots[i] = (ws_hid_slot_t){ .fd = -1 };
    }
    portEXIT_CRITICAL(&s_ws_hid_mux);
}

static ws_hid_slot_t *ws_hid_find_or_alloc_locked(int sockfd)
{
    if (sockfd < 0) {
        return NULL;
    }
    ws_hid_slot_t *free_slot = NULL;
    for (int i = 0; i < MAX_WS_HID_CLIENTS; i++) {
        if (s_ws_hid_slots[i].fd == sockfd) {
            return &s_ws_hid_slots[i];
        }
        if (!free_slot && s_ws_hid_slots[i].fd < 0) {
            free_slot = &s_ws_hid_slots[i];
        }
    }
    if (free_slot) {
        *free_slot = (ws_hid_slot_t){ .fd = sockfd };
    }
    return free_slot;
}

static void ws_hid_register_fd(int sockfd)
{
    if (sockfd < 0) {
        return;
    }
    portENTER_CRITICAL(&s_ws_hid_mux);
    (void)ws_hid_find_or_alloc_locked(sockfd);
    portEXIT_CRITICAL(&s_ws_hid_mux);
}

static void ws_hid_on_disconnect(int sockfd)
{
    if (sockfd < 0) {
        return;
    }

    bool had_kbd = false;
    bool had_abs = false;
    bool had_rel = false;
    bool other_kbd = false;
    bool other_abs = false;
    bool other_rel = false;
    uint16_t last_x = 0;
    uint16_t last_y = 0;

    portENTER_CRITICAL(&s_ws_hid_mux);
    for (int i = 0; i < MAX_WS_HID_CLIENTS; i++) {
        if (s_ws_hid_slots[i].fd == sockfd) {
            had_kbd |= s_ws_hid_slots[i].kbd_held;
            if (s_ws_hid_slots[i].abs_btn_held) {
                had_abs = true;
                last_x = s_ws_hid_slots[i].last_abs_x;
                last_y = s_ws_hid_slots[i].last_abs_y;
            }
            had_rel |= s_ws_hid_slots[i].rel_btn_held;
            s_ws_hid_slots[i] = (ws_hid_slot_t){ .fd = -1 };
        } else if (s_ws_hid_slots[i].fd >= 0) {
            other_kbd |= s_ws_hid_slots[i].kbd_held;
            other_abs |= s_ws_hid_slots[i].abs_btn_held;
            other_rel |= s_ws_hid_slots[i].rel_btn_held;
        }
    }
    portEXIT_CRITICAL(&s_ws_hid_mux);

    if (had_kbd && !other_kbd) {
        usb_hid_keyboard_up();
    }
    if (had_abs && !other_abs) {
        usb_hid_mouse_absolute(last_x, last_y, 0, 0, 0);
    }
    if (had_rel && !other_rel) {
        usb_hid_mouse_relative(0, 0, 0, 0, 0);
    }
}

static esp_err_t ws_hid_handler(httpd_req_t *req)
{
    int sockfd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) {
        ws_hid_register_fd(sockfd);
        return ESP_OK;
    }

    uint8_t buf[128] = {0};
    httpd_ws_frame_t pkt = {
        .type = HTTPD_WS_TYPE_BINARY,
        .payload = buf,
    };

    esp_err_t ret = httpd_ws_recv_frame(req, &pkt, sizeof(buf));
    if (ret != ESP_OK) {
        ws_hid_on_disconnect(sockfd);
        return ret;
    }

    if (pkt.type == HTTPD_WS_TYPE_PING) {
        pkt.type = HTTPD_WS_TYPE_PONG;
        return httpd_ws_send_frame(req, &pkt);
    }
    if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        ws_hid_on_disconnect(sockfd);
        pkt.len = 0;
        pkt.payload = NULL;
        return httpd_ws_send_frame(req, &pkt);
    }
    if (pkt.type == HTTPD_WS_TYPE_BINARY && pkt.len > 0) {
        if (buf[0] == 0x01 && pkt.len >= 8) {
            uint16_t abs_x = (uint16_t)(buf[2] | ((uint16_t)buf[3] << 8));
            uint16_t abs_y = (uint16_t)(buf[4] | ((uint16_t)buf[5] << 8));
            if (abs_x > 32767) abs_x = 32767;
            if (abs_y > 32767) abs_y = 32767;
            uint8_t buttons = buf[1] & 0x1F;
            portENTER_CRITICAL(&s_ws_hid_mux);
            ws_hid_slot_t *slot = ws_hid_find_or_alloc_locked(sockfd);
            if (slot) {
                slot->last_abs_x = abs_x;
                slot->last_abs_y = abs_y;
                slot->abs_btn_held = (buttons != 0);
            }
            portEXIT_CRITICAL(&s_ws_hid_mux);
            usb_hid_mouse_absolute(abs_x, abs_y, buttons, (int8_t)buf[6], (int8_t)buf[7]);
        } else if (buf[0] == 0x02 && pkt.len >= 6) {
            uint8_t buttons = buf[1] & 0x1F;
            portENTER_CRITICAL(&s_ws_hid_mux);
            ws_hid_slot_t *slot = ws_hid_find_or_alloc_locked(sockfd);
            if (slot) {
                slot->rel_btn_held = (buttons != 0);
            }
            portEXIT_CRITICAL(&s_ws_hid_mux);
            usb_hid_mouse_relative((int8_t)buf[2], (int8_t)buf[3], buttons, (int8_t)buf[4], (int8_t)buf[5]);
        } else if (buf[0] == 0x03 && pkt.len >= 9) {
            bool any_held = (buf[1] != 0);
            for (int i = 2; i < 8 && !any_held; i++) {
                if (buf[i] != 0) {
                    any_held = true;
                }
            }
            portENTER_CRITICAL(&s_ws_hid_mux);
            ws_hid_slot_t *slot = ws_hid_find_or_alloc_locked(sockfd);
            if (slot) {
                slot->kbd_held = any_held;
            }
            portEXIT_CRITICAL(&s_ws_hid_mux);
            usb_hid_keyboard_raw(buf[1], &buf[2]);
        }
    }
    return ESP_OK;
}

static esp_err_t kvm_httpd_open_fn(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    if (sockfd >= 0) {
        int nodelay = 1;
        (void)setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }
    return ESP_OK;
}

static void kvm_httpd_close_fn(httpd_handle_t hd, int sockfd)
{
    (void)hd;
    ws_hid_on_disconnect(sockfd);
    if (sockfd >= 0) {
        close(sockfd);
    }
}

// -----------------------------------------------------------------------------
// HTTP Server Management
// -----------------------------------------------------------------------------
esp_err_t kvm_server_start(uint16_t port)
{
    if (s_server) {
        ESP_LOGI(TAG, "HTTP server already running");
        return ESP_OK;
    }

    ws_hid_reset_table();
    atomic_store(&s_stream_stopping, false);
    atomic_store(&s_stream_preempt, false);
    esp_err_t worker_ret = start_stream_workers();
    if (worker_ret != ESP_OK) {
        return worker_ret;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.ctrl_port = port + 1;
    config.max_uri_handlers = 32;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.max_open_sockets = 12; // CONFIG_LWIP_MAX_SOCKETS=16 minus internal httpd sockets
    config.backlog_conn = 16;
    config.open_fn = kvm_httpd_open_fn;
    config.close_fn = kvm_httpd_close_fn;

    ESP_LOGI(TAG, "Starting ESP-HTTPD server on port %d...", port);
    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const httpd_uri_t uri_root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_handler
    };
    httpd_register_uri_handler(s_server, &uri_root);

    const httpd_uri_t uri_capture = {
        .uri = "/api/v1/capture",
        .method = HTTP_GET,
        .handler = capture_handler
    };
    httpd_register_uri_handler(s_server, &uri_capture);

    const httpd_uri_t uri_stream1 = {
        .uri = "/api/v1/stream",
        .method = HTTP_GET,
        .handler = stream_handler
    };
    httpd_register_uri_handler(s_server, &uri_stream1);

    const httpd_uri_t uri_stream2 = {
        .uri = "/stream",
        .method = HTTP_GET,
        .handler = stream_handler
    };
    httpd_register_uri_handler(s_server, &uri_stream2);

    const httpd_uri_t uri_vstatus = {
        .uri = "/api/v1/video/status",
        .method = HTTP_GET,
        .handler = video_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_vstatus);

    const httpd_uri_t uri_vconfig = {
        .uri = "/api/v1/video/config",
        .method = HTTP_POST,
        .handler = video_config_handler
    };
    httpd_register_uri_handler(s_server, &uri_vconfig);

    const httpd_uri_t uri_kbd = {
        .uri = "/api/v1/hid/keyboard",
        .method = HTTP_POST,
        .handler = keyboard_handler
    };
    httpd_register_uri_handler(s_server, &uri_kbd);

    const httpd_uri_t uri_mouse = {
        .uri = "/api/v1/hid/mouse",
        .method = HTTP_POST,
        .handler = mouse_handler
    };
    httpd_register_uri_handler(s_server, &uri_mouse);

    const httpd_uri_t uri_power = {
        .uri = "/api/v1/atx/power",
        .method = HTTP_POST,
        .handler = power_handler
    };
    httpd_register_uri_handler(s_server, &uri_power);

    const httpd_uri_t uri_reset = {
        .uri = "/api/v1/atx/reset",
        .method = HTTP_POST,
        .handler = reset_handler
    };
    httpd_register_uri_handler(s_server, &uri_reset);

    const httpd_uri_t uri_atx_status = {
        .uri = "/api/v1/atx/status",
        .method = HTTP_GET,
        .handler = atx_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_atx_status);

    const httpd_uri_t uri_sys_status = {
        .uri = "/api/v1/system/status",
        .method = HTTP_GET,
        .handler = system_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_sys_status);

    const httpd_uri_t uri_usb_port = {
        .uri = "/api/v1/hid/port",
        .method = HTTP_POST,
        .handler = usb_port_post_handler
    };
    httpd_register_uri_handler(s_server, &uri_usb_port);

    const httpd_uri_t uri_logs = {
        .uri = "/api/v1/logs",
        .method = HTTP_GET,
        .handler = logs_handler
    };
    httpd_register_uri_handler(s_server, &uri_logs);

    const httpd_uri_t uri_ws_hid = {
        .uri = "/ws/hid",
        .method = HTTP_GET,
        .handler = ws_hid_handler,
        .is_websocket = true,
        .handle_ws_control_frames = true
    };
    httpd_register_uri_handler(s_server, &uri_ws_hid);

    const httpd_uri_t uri_wifi_get = {
        .uri = "/api/v1/network/wifi",
        .method = HTTP_GET,
        .handler = wifi_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_wifi_get);

    const httpd_uri_t uri_wifi_scan = {
        .uri = "/api/v1/network/wifi/scan",
        .method = HTTP_GET,
        .handler = wifi_scan_handler
    };
    httpd_register_uri_handler(s_server, &uri_wifi_scan);

    const httpd_uri_t uri_wifi_post = {
        .uri = "/api/v1/network/wifi",
        .method = HTTP_POST,
        .handler = wifi_config_post_handler
    };
    httpd_register_uri_handler(s_server, &uri_wifi_post);

    static const char *const s_captive_uris[] = {
        "/generate_204",
        "/gen_204",
        "/hotspot-detect.html",
        "/library/test/success.html",
        "/connecttest.txt",
        "/ncsi.txt",
        "/redirect",
        "/canonical.html",
    };
    for (size_t i = 0; i < sizeof(s_captive_uris) / sizeof(s_captive_uris[0]); i++) {
        httpd_uri_t uri_cp = {
            .uri = s_captive_uris[i],
            .method = HTTP_GET,
            .handler = captive_portal_handler
        };
        httpd_register_uri_handler(s_server, &uri_cp);
    }

    ESP_LOGI(TAG, "All REST, WebSocket, Wi-Fi, Captive Portal, and MJPEG endpoints registered successfully");
    return ESP_OK;
}

esp_err_t kvm_server_stop(void)
{
    if (s_server) {
        atomic_store(&s_stream_stopping, true);
        atomic_store(&s_stream_preempt, true);
        if (s_stream_worker_ready) {
            // Wait up to 2200 ms (> 2s SO_SNDTIMEO) for active stream workers to exit cleanly
            for (int i = 0; i < 220; i++) {
                if (uxSemaphoreGetCount(s_stream_worker_ready) == MAX_STREAM_WORKERS) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        httpd_stop(s_server);
        s_server = NULL;
    }
    return ESP_OK;
}

esp_err_t kvm_network_init(void)
{
    ESP_LOGI(TAG, "Initializing network netif (Multi-WiFi NVS + SoftAP + mDNS)...");
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_loop_create_default());

    esp_err_t wifi_ret = wifi_manager_init();
    if (wifi_ret != ESP_OK) {
        ESP_LOGW(TAG, "wifi_manager_init returned %s (continuing with HTTP server startup)",
                 esp_err_to_name(wifi_ret));
    }

    // Start HTTP server on configured port
    return kvm_server_start(CONFIG_KVM_HTTP_PORT);
}
