/*
 * One-click OTA for the ESP32-C6 border router.
 *
 * HTTP server on CONFIG_BR_OTA_HTTP_PORT (separate from the Thread web UI on port 80):
 *   GET  /                    update page
 *   GET  /api/info            running firmware, repo/asset this variant updates from
 *   GET  /api/status          progress of a running update
 *   POST /api/update          body = raw .ota.bin  -> flash, reboot
 *   POST /api/update-latest   download the latest GitHub release asset -> flash, reboot
 *
 * With CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE a freshly installed image must reach the
 * network (got IPv4) to be marked valid; otherwise it restarts after
 * BR_OTA_VERIFY_TIMEOUT_S and the bootloader returns to the previous image.
 */
#include "br_ota.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "br_ota"

#define BR_OTA_BUF_SIZE 4096
#define BR_OTA_REBOOT_DELAY_US (2 * 1000 * 1000)
#define BR_OTA_VERIFY_TIMEOUT_S 300
#define BR_OTA_APP_DESC_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))

extern const char ota_html_start[] asm("_binary_ota_html_start");
extern const char ota_html_end[] asm("_binary_ota_html_end");

typedef enum {
    STATE_IDLE,
    STATE_UPLOADING,
    STATE_DOWNLOADING,
    STATE_REBOOTING,
    STATE_ERROR,
} br_ota_state_t;

static const char *const s_state_names[] = {"idle", "uploading", "downloading", "rebooting", "error"};

static struct {
    volatile br_ota_state_t state;
    volatile int done;
    volatile int total;
    char message[96];
} s_status;

static httpd_handle_t s_server;
static esp_timer_handle_t s_reboot_timer;
static esp_timer_handle_t s_verify_timer;
static bool s_started;

static void set_status(br_ota_state_t state, const char *fmt, ...)
{
    s_status.state = state;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_status.message, sizeof(s_status.message), fmt, ap);
    va_end(ap);
    ESP_LOG_LEVEL(state == STATE_ERROR ? ESP_LOG_ERROR : ESP_LOG_INFO, TAG, "%s", s_status.message);
}

static bool busy(void)
{
    return s_status.state == STATE_UPLOADING || s_status.state == STATE_DOWNLOADING ||
           s_status.state == STATE_REBOOTING;
}

static void reboot_cb(void *arg)
{
    esp_restart();
}

static void schedule_reboot(void)
{
    set_status(STATE_REBOOTING, "Update installed, rebooting");
    esp_timer_start_once(s_reboot_timer, BR_OTA_REBOOT_DELAY_US);
}

/* An uploaded/downloaded image must be an app image of this same project — this rejects
 * the merged .factory.bin (which starts with the bootloader) and foreign firmware. */
static esp_err_t check_app_desc(const esp_app_desc_t *desc)
{
    const esp_app_desc_t *running = esp_app_get_description();
    if (desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        return ESP_ERR_INVALID_VERSION;
    }
    if (strncmp(desc->project_name, running->project_name, sizeof(desc->project_name)) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static bool authorized(httpd_req_t *req)
{
    const char *password = CONFIG_BR_OTA_PASSWORD;
    if (password[0] == '\0') {
        return true;
    }
    char key[64] = "";
    if (httpd_req_get_hdr_value_str(req, "X-OTA-Key", key, sizeof(key)) != ESP_OK) {
        return false;
    }
    return strcmp(key, password) == 0;
}

static esp_err_t send_json(httpd_req_t *req, const char *status, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    ESP_RETURN_ON_FALSE(body, ESP_ERR_NO_MEM, TAG, "json");
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t send_result(httpd_req_t *req, const char *status, bool ok, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "message", message);
    return send_json(req, status, root);
}

static esp_err_t page_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, ota_html_start, ota_html_end - ota_html_start - 1);
}

static esp_err_t info_get(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "project", app->project_name);
    cJSON_AddStringToObject(root, "version", app->version);
    cJSON_AddStringToObject(root, "idf", app->idf_ver);
    cJSON_AddStringToObject(root, "built", app->date);
    cJSON_AddStringToObject(root, "partition", running ? running->label : "?");
    cJSON_AddStringToObject(root, "repo", CONFIG_BR_OTA_GITHUB_REPO);
    cJSON_AddStringToObject(root, "asset", CONFIG_BR_OTA_ASSET_NAME);
    cJSON_AddBoolToObject(root, "password", CONFIG_BR_OTA_PASSWORD[0] != '\0');
    return send_json(req, "200 OK", root);
}

static esp_err_t status_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", s_state_names[s_status.state]);
    cJSON_AddNumberToObject(root, "done", s_status.done);
    cJSON_AddNumberToObject(root, "total", s_status.total);
    cJSON_AddStringToObject(root, "message", s_status.message);
    return send_json(req, "200 OK", root);
}

/* Fill buf with up to len bytes from the request body. Returns bytes read or <0 on error. */
static int recv_full(httpd_req_t *req, char *buf, int len)
{
    int got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return -1;
        }
        got += r;
    }
    return got;
}

static esp_err_t update_post(httpd_req_t *req)
{
    if (!authorized(req)) {
        return send_result(req, "401 Unauthorized", false, "Wrong or missing update password");
    }
    if (busy()) {
        return send_result(req, "409 Conflict", false, "Another update is in progress");
    }
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    int remaining = req->content_len;
    if (!target) {
        return send_result(req, "500 Internal Server Error", false, "No OTA partition available");
    }
    if (remaining <= (int)(BR_OTA_APP_DESC_OFFSET + sizeof(esp_app_desc_t)) || remaining > (int)target->size) {
        return send_result(req, "400 Bad Request", false, "Image size does not fit the OTA partition");
    }

    char *buf = malloc(BR_OTA_BUF_SIZE);
    if (!buf) {
        return send_result(req, "500 Internal Server Error", false, "Out of memory");
    }
    s_status.done = 0;
    s_status.total = remaining;
    set_status(STATE_UPLOADING, "Receiving %d bytes into %s", remaining, target->label);

    esp_ota_handle_t handle = 0;
    const char *error = NULL;
    bool first = true;
    while (remaining > 0) {
        int chunk = remaining < BR_OTA_BUF_SIZE ? remaining : BR_OTA_BUF_SIZE;
        if (recv_full(req, buf, chunk) != chunk) {
            error = "Upload interrupted";
            break;
        }
        if (first) {
            first = false;
            if ((uint8_t)buf[0] != ESP_IMAGE_HEADER_MAGIC ||
                check_app_desc((const esp_app_desc_t *)(buf + BR_OTA_APP_DESC_OFFSET)) != ESP_OK) {
                error = "Not an app image of this firmware (use the .ota.bin, not the .factory.bin)";
                break;
            }
            if (esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK) {
                error = "esp_ota_begin failed";
                break;
            }
        }
        if (esp_ota_write(handle, buf, chunk) != ESP_OK) {
            error = "Flash write failed";
            break;
        }
        remaining -= chunk;
        s_status.done += chunk;
    }
    free(buf);

    if (!error) {
        esp_err_t err = esp_ota_end(handle);
        handle = 0;
        if (err != ESP_OK) {
            error = err == ESP_ERR_OTA_VALIDATE_FAILED ? "Image validation failed" : "esp_ota_end failed";
        } else if (esp_ota_set_boot_partition(target) != ESP_OK) {
            error = "Could not select the new boot partition";
        }
    }
    if (handle) {
        esp_ota_abort(handle);
    }
    if (error) {
        set_status(STATE_ERROR, "%s", error);
        return send_result(req, "400 Bad Request", false, error);
    }
    schedule_reboot();
    return send_result(req, "200 OK", true, "Update installed, rebooting");
}

static void download_task(void *arg)
{
    char url[256];
    snprintf(url, sizeof(url), "https://github.com/%s/releases/latest/download/%s", CONFIG_BR_OTA_GITHUB_REPO,
             CONFIG_BR_OTA_ASSET_NAME);
    set_status(STATE_DOWNLOADING, "Connecting to github.com");

    esp_http_client_config_t http = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .keep_alive_enable = true,
        /* GitHub redirects to a signed asset URL of ~1 kB; size the buffers accordingly. */
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .max_redirection_count = 5,
    };
    esp_https_ota_config_t ota = {.http_config = &http};
    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota, &handle);
    if (err != ESP_OK) {
        set_status(STATE_ERROR, "Download failed: %s", esp_err_to_name(err));
        goto out;
    }

    esp_app_desc_t desc;
    if (esp_https_ota_get_img_desc(handle, &desc) != ESP_OK || check_app_desc(&desc) != ESP_OK) {
        esp_https_ota_abort(handle);
        set_status(STATE_ERROR, "Release asset is not an image of this firmware");
        goto out;
    }
    s_status.total = esp_https_ota_get_image_size(handle);
    set_status(STATE_DOWNLOADING, "Downloading %s", desc.version);

    while ((err = esp_https_ota_perform(handle)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        s_status.done = esp_https_ota_get_image_len_read(handle);
    }
    if (err != ESP_OK || !esp_https_ota_is_complete_data_received(handle)) {
        esp_https_ota_abort(handle);
        set_status(STATE_ERROR, "Download interrupted: %s", esp_err_to_name(err));
        goto out;
    }
    s_status.done = s_status.total;
    err = esp_https_ota_finish(handle);
    if (err != ESP_OK) {
        set_status(STATE_ERROR, "Installing failed: %s", esp_err_to_name(err));
        goto out;
    }
    schedule_reboot();
out:
    vTaskDelete(NULL);
}

static esp_err_t update_latest_post(httpd_req_t *req)
{
    if (!authorized(req)) {
        return send_result(req, "401 Unauthorized", false, "Wrong or missing update password");
    }
    if (busy()) {
        return send_result(req, "409 Conflict", false, "Another update is in progress");
    }
    s_status.done = 0;
    s_status.total = 0;
    set_status(STATE_DOWNLOADING, "Starting download");
    if (xTaskCreate(download_task, "br_ota_dl", 8192, NULL, 5, NULL) != pdPASS) {
        set_status(STATE_ERROR, "Could not start download task");
        return send_result(req, "500 Internal Server Error", false, "Could not start download task");
    }
    return send_result(req, "202 Accepted", true, "Download started");
}

static void verify_timeout_cb(void *arg)
{
    ESP_LOGE(TAG, "New firmware did not reach the network within %d s, restarting to roll back",
             BR_OTA_VERIFY_TIMEOUT_S);
    esp_restart();
}

static void start_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = CONFIG_BR_OTA_HTTP_PORT;
    config.ctrl_port = 32769; /* the Thread web UI's httpd already uses the default 32768 */
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 20;
    config.max_open_sockets = 3; /* lwIP has few sockets; the Thread web UI runs its own httpd */
    config.max_uri_handlers = 8;
    if (httpd_start(&s_server, &config) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start OTA server on port %d", config.server_port);
        return;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_get},
        {.uri = "/api/info", .method = HTTP_GET, .handler = info_get},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get},
        {.uri = "/api/update", .method = HTTP_POST, .handler = update_post},
        {.uri = "/api/update-latest", .method = HTTP_POST, .handler = update_latest_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }
}

static void got_ip_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    const ip_event_got_ip_t *event = data;

    /* Reaching the network is our health check for a freshly installed image. */
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        esp_timer_stop(s_verify_timer);
        ESP_LOGI(TAG, "New firmware confirmed, rollback cancelled");
    }

    if (!s_started) {
        s_started = true;
        start_server();
        ESP_LOGI(TAG, "OTA page: http://" IPSTR ":%d/", IP2STR(&event->ip_info.ip), CONFIG_BR_OTA_HTTP_PORT);
    }
}

esp_err_t br_ota_start(void)
{
    const esp_timer_create_args_t reboot_args = {.callback = reboot_cb, .name = "br_ota_reboot"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&reboot_args, &s_reboot_timer), TAG, "timer");

    const esp_timer_create_args_t verify_args = {.callback = verify_timeout_cb, .name = "br_ota_verify"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&verify_args, &s_verify_timer), TAG, "timer");
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "Running a new image, waiting up to %d s for the network to confirm it",
                 BR_OTA_VERIFY_TIMEOUT_S);
        esp_timer_start_once(s_verify_timer, (uint64_t)BR_OTA_VERIFY_TIMEOUT_S * 1000 * 1000);
    }

    set_status(STATE_IDLE, "Ready");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, got_ip_handler, NULL), TAG,
                        "event");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, got_ip_handler, NULL), TAG,
                        "event");
    return ESP_OK;
}
