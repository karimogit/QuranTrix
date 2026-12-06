#include "home_ota.h"
#include "home_runtime.h"
#include "home_radio.h"
#include "qurantrix_product.h"
#include "qurantrix_settings.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "home_ota";
#define OTA_CHECK_INTERVAL_S (24 * 60 * 60)
#define OTA_HTTP_TIMEOUT_MS 600000

typedef enum { OTA_IDLE = 0, OTA_CHECKING, OTA_UPDATING, OTA_FAILED } ota_phase_t;

static SemaphoreHandle_t ota_mu;
static ota_phase_t phase = OTA_IDLE;
static char cached_latest[32];
static char cached_url[512];
static bool cached_available;
static int64_t last_check_epoch;
static char last_error[96];
static bool ota_trigger_active;

static void ota_mu_create(void)
{
    if (ota_mu)
        return;
    SemaphoreHandle_t created = xSemaphoreCreateMutex();
    SemaphoreHandle_t expected = NULL;
    if (!__atomic_compare_exchange_n(&ota_mu, &expected, created, false, __ATOMIC_RELEASE,
                                     __ATOMIC_RELAXED)) {
        if (created)
            vSemaphoreDelete(created);
    }
}

static void ota_lock(void)
{
    ota_mu_create();
    if (ota_mu)
        xSemaphoreTake(ota_mu, portMAX_DELAY);
}

static void ota_unlock(void)
{
    if (ota_mu)
        xSemaphoreGive(ota_mu);
}

static void trim_version(char *s)
{
    if (!s)
        return;
    while (*s && isspace((unsigned char)*s))
        memmove(s, s + 1, strlen(s));
    if (*s == 'v' || *s == 'V')
        memmove(s, s + 1, strlen(s));
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
}

static bool parse_version(const char *text, int out[3])
{
    char copy[32];
    snprintf(copy, sizeof copy, "%.31s", text ? text : "");
    trim_version(copy);
    return sscanf(copy, "%d.%d.%d", &out[0], &out[1], &out[2]) == 3;
}

static int version_cmp(const char *a, const char *b)
{
    int va[3] = {0}, vb[3] = {0};
    if (!parse_version(a, va) || !parse_version(b, vb))
        return strcmp(a ? a : "", b ? b : "");
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i])
            return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

static const char *running_version(void)
{
    const esp_app_desc_t *d = esp_app_get_description();
    return d && d->version[0] ? d->version : QURANTRIX_VERSION;
}

static esp_err_t nvs_load_check_time(void)
{
    nvs_handle_t h;
    if (nvs_open_from_partition("home_nvs", "qurantrix", NVS_READONLY, &h) != ESP_OK)
        return ESP_FAIL;
    uint64_t v = 0;
    esp_err_t e = nvs_get_u64(h, "ota_last", &v);
    nvs_close(h);
    if (e == ESP_OK) {
        ota_lock();
        last_check_epoch = (int64_t)v;
        ota_unlock();
    }
    return e;
}

static void nvs_save_check_time(int64_t when)
{
    ota_lock();
    last_check_epoch = when;
    ota_unlock();
    nvs_handle_t h;
    if (nvs_open_from_partition("home_nvs", "qurantrix", NVS_READWRITE, &h) != ESP_OK)
        return;
    nvs_set_u64(h, "ota_last", (uint64_t)when);
    nvs_commit(h);
    nvs_close(h);
}

void home_ota_init(void)
{
    ota_mu_create();
    nvs_load_check_time();
}

#define OTA_BODY_MAX (256 * 1024)

typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    bool oom;
    bool overflow;
} http_body_acc_t;

static esp_err_t http_body_event(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->user_data || !evt->data || evt->data_len <= 0)
        return ESP_OK;
    http_body_acc_t *acc = (http_body_acc_t *)evt->user_data;
    if (acc->oom || acc->overflow)
        return ESP_OK;
    size_t need = acc->len + (size_t)evt->data_len + 1;
    if (need > OTA_BODY_MAX) {
        acc->overflow = true;
        return ESP_OK;
    }
    if (need > acc->cap) {
        size_t next = acc->cap ? acc->cap * 2 : 8192;
        while (next < need)
            next *= 2;
        if (next > OTA_BODY_MAX)
            next = OTA_BODY_MAX;
        char *grown = realloc(acc->buf, next);
        if (!grown) {
            acc->oom = true;
            return ESP_OK;
        }
        acc->buf = grown;
        acc->cap = next;
    }
    memcpy(acc->buf + acc->len, evt->data, (size_t)evt->data_len);
    acc->len += (size_t)evt->data_len;
    acc->buf[acc->len] = 0;
    return ESP_OK;
}

static esp_err_t http_read_body(const char *url, const char *accept, char **out, size_t *out_len)
{
    *out = NULL;
    *out_len = 0;
    http_body_acc_t acc = {0};
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 45000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = QURANTRIX_HTTP_UA,
        .max_redirection_count = 5,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .event_handler = http_body_event,
        .user_data = &acc,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
        return ESP_ERR_NO_MEM;
    if (accept)
        esp_http_client_set_header(client, "Accept", accept);
    esp_err_t e = esp_http_client_perform(client);
    int status = e == ESP_OK ? esp_http_client_get_status_code(client) : -1;
    esp_http_client_cleanup(client);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "Release check HTTP error: %s", esp_err_to_name(e));
        free(acc.buf);
        return e;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "Release check HTTP status %d", status);
        free(acc.buf);
        return ESP_FAIL;
    }
    if (acc.oom) {
        free(acc.buf);
        return ESP_ERR_NO_MEM;
    }
    if (acc.overflow || !acc.buf) {
        free(acc.buf);
        return ESP_FAIL;
    }
    *out = acc.buf;
    *out_len = acc.len;
    return ESP_OK;
}

static bool pick_asset(cJSON *release, char *url, size_t url_len, char *ver, size_t ver_len)
{
    if (!cJSON_IsObject(release))
        return false;
    cJSON *tag = cJSON_GetObjectItem(release, "tag_name");
    if (!cJSON_IsString(tag) || !tag->valuestring)
        return false;
    snprintf(ver, ver_len, "%.31s", tag->valuestring);
    cJSON *assets = cJSON_GetObjectItem(release, "assets");
    if (!cJSON_IsArray(assets))
        return false;
    cJSON *item;
    cJSON_ArrayForEach(item, assets)
    {
        cJSON *name = cJSON_GetObjectItem(item, "name");
        cJSON *dl = cJSON_GetObjectItem(item, "browser_download_url");
        if (!cJSON_IsString(name) || !cJSON_IsString(dl))
            continue;
        if (strcmp(name->valuestring, QURANTRIX_OTA_ASSET))
            continue;
        snprintf(url, url_len, "%.511s", dl->valuestring);
        return url[0] != 0;
    }
    return false;
}

static esp_err_t ota_check_release(bool *update_available, char *latest, size_t latest_len,
                                   char *url, size_t url_len)
{
    ota_lock();
    phase = OTA_CHECKING;
    int64_t prev_check = last_check_epoch;
    ota_unlock();
    char *body = NULL;
    size_t body_len = 0;
    esp_err_t e = http_read_body(QURANTRIX_OTA_RELEASES_URL,
                                 "application/vnd.github+json", &body, &body_len);
    if (e != ESP_OK || !body) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "release_check_failed");
        phase = OTA_FAILED;
        ota_unlock();
        return e == ESP_OK ? ESP_FAIL : e;
    }
    cJSON *j = cJSON_ParseWithLength(body, body_len);
    memset(body, 0, body_len);
    free(body);
    if (!j) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "release_parse_failed");
        phase = OTA_FAILED;
        ota_unlock();
        return ESP_FAIL;
    }
    char found_ver[32] = "";
    char found_url[512] = "";
    bool ok = pick_asset(j, found_url, sizeof found_url, found_ver, sizeof found_ver);
    cJSON_Delete(j);
    time_t now = time(NULL);
    nvs_save_check_time(now >= 1704067200 ? (int64_t)now : prev_check);
    if (!ok) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "no_release_asset");
        cached_available = false;
        cached_latest[0] = 0;
        cached_url[0] = 0;
        phase = OTA_IDLE;
        ota_unlock();
        if (update_available)
            *update_available = false;
        return ESP_ERR_NOT_FOUND;
    }
    const char *run = running_version();
    bool newer = version_cmp(found_ver, run) > 0;
    ota_lock();
    snprintf(cached_latest, sizeof cached_latest, "%.31s", found_ver);
    snprintf(cached_url, sizeof cached_url, "%.511s", found_url);
    cached_available = newer;
    snprintf(last_error, sizeof last_error, newer ? "update_ready" : "up_to_date");
    phase = OTA_IDLE;
    ota_unlock();
    if (latest)
        snprintf(latest, latest_len, "%.31s", found_ver);
    if (url)
        snprintf(url, url_len, "%.511s", found_url);
    if (update_available)
        *update_available = newer;
    ESP_LOGI(TAG, "Release %s (running %s) %s", found_ver, run, newer ? "is newer" : "not newer");
    return ESP_OK;
}

esp_err_t home_ota_check(bool *update_available, char *latest, size_t latest_len, char *url,
                         size_t url_len)
{
    ota_lock();
    if (phase == OTA_CHECKING || phase == OTA_UPDATING || ota_trigger_active) {
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    phase = OTA_CHECKING;
    ota_unlock();
    return ota_check_release(update_available, latest, latest_len, url, url_len);
}

static bool quiesce_for_ota(void)
{
    home_radio_stop_all();
    home_lock();
    home_runtime.maintenance = true;
    home_runtime.request_id++;
    home_unlock();
    int64_t deadline = esp_timer_get_time() + INT64_C(55000000);
    bool ready = false;
    do {
        home_lock();
        ready = home_runtime.phase == 0 && !home_runtime.source_active && !home_runtime.api_active &&
                !home_radio_busy();
        home_unlock();
        if (!ready)
            vTaskDelay(pdMS_TO_TICKS(100));
    } while (!ready && esp_timer_get_time() < deadline);
    return ready;
}

static void resume_after_ota(void)
{
    home_lock();
    home_runtime.ota_screen = false;
    home_runtime.maintenance = false;
    home_runtime.dirty = true;
    home_runtime.force_show = true;
    home_runtime.request_id++;
    home_unlock();
    home_loop_poke();
}

static esp_err_t perform_ota(const char *url)
{
    esp_http_client_config_t http = {
        .url = url,
        .timeout_ms = OTA_HTTP_TIMEOUT_MS,
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = QURANTRIX_HTTP_UA,
        .max_redirection_count = 5,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
    };
    esp_https_ota_config_t ota = {.http_config = &http};
    return esp_https_ota(&ota);
}

static void ota_worker(void *arg)
{
    bool auto_started = arg != NULL;
    (void)auto_started;
    char url[512];
    ota_lock();
    phase = OTA_UPDATING;
    ota_trigger_active = false;
    snprintf(url, sizeof url, "%s", cached_url);
    ota_unlock();
    if (!url[0]) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "missing_url");
        phase = OTA_FAILED;
        ota_unlock();
        resume_after_ota();
        vTaskDelete(NULL);
        return;
    }
    /* Show an "Updating firmware" card on the paper before maintenance pauses rendering. */
    home_lock();
    home_runtime.ota_screen = true;
    home_runtime.dirty = true;
    home_runtime.force_show = true;
    home_runtime.request_id++;
    home_unlock();
    home_loop_poke();
    for (int i = 0; i < 20; ++i) {
        home_lock();
        bool started = home_runtime.phase != 0;
        home_unlock();
        if (started)
            break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (!quiesce_for_ota()) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "device_busy");
        phase = OTA_FAILED;
        ota_unlock();
        resume_after_ota();
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "OTA from %s", url);
    esp_err_t e = perform_ota(url);
    if (e == ESP_OK) {
        ota_lock();
        snprintf(last_error, sizeof last_error, "rebooting");
        ota_unlock();
        ESP_LOGI(TAG, "OTA complete, rebooting");
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(e));
    ota_lock();
    snprintf(last_error, sizeof last_error, "ota_failed");
    phase = OTA_FAILED;
    ota_unlock();
    resume_after_ota();
    vTaskDelete(NULL);
}

esp_err_t home_ota_start(bool auto_started)
{
    ota_lock();
    if (phase == OTA_CHECKING || phase == OTA_UPDATING || ota_trigger_active ||
        !cached_available || !cached_url[0]) {
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    phase = OTA_UPDATING;
    ota_unlock();
    if (xTaskCreate(ota_worker, "home_ota", 12288, (void *)(uintptr_t)auto_started, 5, NULL) !=
        pdPASS) {
        ota_lock();
        phase = OTA_IDLE;
        ota_unlock();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static void ota_button_worker(void *unused)
{
    (void)unused;
    /* In Breath mode Wi-Fi may be asleep; home_ota_busy() asks control_task to wake it. */
    for (int i = 0; i < 200; ++i) {
        home_lock();
        bool online = home_runtime.online;
        home_unlock();
        if (online)
            break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    bool available = false;
    esp_err_t e = ota_check_release(&available, NULL, 0, NULL, 0);
    if (e == ESP_OK && available) {
        ota_lock();
        phase = OTA_UPDATING;
        ota_unlock();
        if (xTaskCreate(ota_worker, "home_ota", 12288, NULL, 5, NULL) != pdPASS) {
            ota_lock();
            ota_trigger_active = false;
            snprintf(last_error, sizeof last_error, "task_create_failed");
            phase = OTA_FAILED;
            ota_unlock();
        }
        vTaskDelete(NULL);
        return;
    }
    ota_lock();
    ota_trigger_active = false;
    ota_unlock();
    vTaskDelete(NULL);
}

esp_err_t home_ota_update_now(void)
{
    ota_lock();
    if ((phase != OTA_IDLE && phase != OTA_FAILED) || ota_trigger_active) {
        ota_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    ota_trigger_active = true;
    phase = OTA_CHECKING;
    ota_unlock();
    if (xTaskCreate(ota_button_worker, "ota_button", 8192, NULL, 5, NULL) != pdPASS) {
        ota_lock();
        ota_trigger_active = false;
        phase = OTA_IDLE;
        ota_unlock();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool home_ota_busy(void)
{
    ota_lock();
    bool busy = phase == OTA_CHECKING || phase == OTA_UPDATING || ota_trigger_active;
    ota_unlock();
    return busy;
}

void home_ota_auto_tick(void)
{
    static int64_t last_auto_attempt_us;
    ota_lock();
    bool busy = phase == OTA_CHECKING || phase == OTA_UPDATING || ota_trigger_active;
    int64_t checked_at = last_check_epoch;
    ota_unlock();
    if (busy)
        return;
    qurantrix_settings_t s;
    qurantrix_settings_get(&s);
    if (!s.auto_update)
        return;
    home_lock();
    bool online = home_runtime.online;
    bool setup = home_runtime.setup;
    bool maint = home_runtime.maintenance;
    home_unlock();
    if (!online || setup || maint)
        return;
    time_t now = time(NULL);
    if (now < 1704067200)
        return;
    if (checked_at > 0 && now - checked_at < OTA_CHECK_INTERVAL_S)
        return;
    int64_t mono = esp_timer_get_time();
    if (last_auto_attempt_us > 0 && mono - last_auto_attempt_us < INT64_C(3600000000))
        return;
    last_auto_attempt_us = mono;
    bool avail = false;
    if (home_ota_check(&avail, NULL, 0, NULL, 0) != ESP_OK)
        return;
    if (avail)
        home_ota_start(true);
}

cJSON *home_ota_status_json(void)
{
    cJSON *j = cJSON_CreateObject();
    if (!j)
        return NULL;
    const char *run = running_version();
    ota_phase_t ph;
    bool avail;
    char latest_copy[32];
    char url_copy[512];
    char err_copy[96];
    int64_t checked_at;
    ota_lock();
    ph = phase;
    avail = cached_available;
    snprintf(latest_copy, sizeof latest_copy, "%s", cached_latest);
    snprintf(url_copy, sizeof url_copy, "%s", cached_url);
    snprintf(err_copy, sizeof err_copy, "%s", last_error);
    checked_at = last_check_epoch;
    ota_unlock();
    cJSON_AddStringToObject(j, "running", run);
    cJSON_AddBoolToObject(j, "available", avail);
    if (latest_copy[0])
        cJSON_AddStringToObject(j, "latest", latest_copy);
    if (url_copy[0])
        cJSON_AddStringToObject(j, "asset_url", url_copy);
    const char *state = ph == OTA_CHECKING    ? "checking"
                        : ph == OTA_UPDATING ? "updating"
                        : ph == OTA_FAILED    ? "failed"
                                              : "idle";
    cJSON_AddStringToObject(j, "state", state);
    if (err_copy[0])
        cJSON_AddStringToObject(j, "message", err_copy);
    qurantrix_settings_t s;
    qurantrix_settings_get(&s);
    cJSON_AddBoolToObject(j, "auto_update", s.auto_update != 0);
    if (checked_at > 0)
        cJSON_AddNumberToObject(j, "last_check", (double)checked_at);
    return j;
}