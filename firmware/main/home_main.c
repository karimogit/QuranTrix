#include "home_runtime.h"
#include "home_desk.h"
#include "home_radio.h"
#include "qurantrix_product.h"
#include "qurantrix_settings.h"
#include "home_article.h"
#include "home_config.h"
#include "home_places.h"
#include "home_discovery.h"
#include "home_panel.h"
#include "home_power.h"
#include "home_store.h"
#include "home_wake.h"
#include "home_ota.h"
#include "home_salah.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "bootloader_random.h"
#include "psa/crypto.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

home_runtime_t home_runtime;
static SemaphoreHandle_t render_lock;
static const char *TAG = "home3";
void home_lock(void)
{
    xSemaphoreTake(home_runtime.lock, portMAX_DELAY);
}
void home_unlock(void)
{
    xSemaphoreGive(home_runtime.lock);
}
bool home_hash(const void *p, size_t n, uint8_t out[32])
{
    size_t actual = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, p, n, out, 32, &actual) == PSA_SUCCESS && actual == 32;
}
void home_render_locked(const home_config_t *c, const home_data_t *d, int screen, int64_t now,
                        uint8_t *frame)
{
    xSemaphoreTake(render_lock, portMAX_DELAY);
    home_render(c, d, screen, now, frame);
    xSemaphoreGive(render_lock);
}
bool home_localtime(const home_config_t *c, time_t now, struct tm *out)
{
    return home_tz_localtime(c->timezone, (int64_t)now, out);
}
/* One picture of what the device knows about itself, for the "device" card. Caller holds the lock;
 * the estimate comes from the device's own week, so it appears only once there is a real slope. */
void home_stats_snapshot(home_stats_t *out, int64_t now)
{
    const home_counters_t *n = &home_runtime.counters;
    memset(out, 0, sizeof(*out));
    out->first_start = n->first_start;
    out->pictures = n->pictures;
    out->fetches = n->fetches;
    out->awake_hours = n->awake_minutes / 60;
    out->render_ms = home_runtime.render_ms;
    out->refresh_ms = home_runtime.refresh_ms;
    memcpy(out->battery_day, n->battery_day, sizeof(out->battery_day));
    out->percent = home_runtime.battery.percent_estimate;
    out->charging = home_runtime.battery.charging;
    out->full = home_runtime.battery.full;
    out->estimate_hours = -1;
    /* Numbers about the device itself - the second face of the card. Wake-ups per hour show
     * directly whether the loop really sleeps; "may sleep" is the share of time with no PM lock. */
    int64_t up = esp_timer_get_time() / 1000000;
    out->uptime_s = (uint32_t)(up > 0 ? up : 0);
    out->wakes_per_hour = up >= 60 ? (uint32_t)((int64_t)home_loop_wakes() * 3600 / up) : 0;
    home_power_state_t pw;
    home_power_snapshot(&pw);
    int64_t total = pw.held_s + pw.free_s;
    out->sleep_percent = total >= 60 ? (int)(pw.free_s * 100 / total) : -1;
    snprintf(out->address, sizeof(out->address), "%s",
             home_runtime.hostname[0] ? home_runtime.hostname : home_runtime.address);
    /* Slope from the oldest day we still have to today: percent per day, then hours left. */
    int last = -1;
    for (int k = HOME_BATTERY_DAYS - 1; k > 0; --k)
        if (n->battery_day[k] >= 0) {
            last = k;
            break;
        }
    if (out->percent >= 0 && !out->charging && last > 0 && n->battery_day[last] > out->percent) {
        int drop = n->battery_day[last] - out->percent;
        int hours = out->percent * 24 * last / drop;
        out->estimate_hours = hours > 24 * 60 ? 24 * 60 : hours;
    }
    (void)now;
}
void home_begin_pairing(void)
{
    home_lock();
    if (home_runtime.maintenance) {
        home_unlock();
        return;
    }
    int64_t now = esp_timer_get_time();
    snprintf(home_runtime.pair_code, sizeof(home_runtime.pair_code), "%06lu",
             (unsigned long)(esp_random() % 1000000));
    home_runtime.pair_until = now + INT64_C(300000000);
    home_runtime.setup_until = now + HOME_SETUP_IDLE_US;
    home_runtime.setup = true;
    home_runtime.dirty = true;
    home_runtime.request_id++;
    home_unlock();
    ESP_LOGI(TAG, "Pairing code opened for five minutes");
}
static void output(gpio_num_t pin, int value)
{
    ESP_ERROR_CHECK(gpio_hold_dis(pin));
    ESP_ERROR_CHECK(gpio_set_level(pin, value));
    gpio_config_t c = {.pin_bit_mask = 1ULL << pin, .mode = GPIO_MODE_OUTPUT};
    ESP_ERROR_CHECK(gpio_config(&c));
    ESP_ERROR_CHECK(gpio_set_level(pin, value));
    ESP_ERROR_CHECK(gpio_hold_en(pin));
}
static int keys(void)
{
    return (!gpio_get_level(GPIO_NUM_39) ? 1 : 0) | (!gpio_get_level(GPIO_NUM_18) ? 2 : 0) |
           (!gpio_get_level(GPIO_NUM_0) ? 4 : 0);
}
/* "In turn" compositions: appearances per screen and when the current one started.
 * Only the main task (loop and action) touches these. */
static uint32_t cycle_showing[HOME_SCREEN_COUNT];
static int64_t cycle_at[HOME_SCREEN_COUNT];
/* A screen whose card does not depend on the composition (no data yet). */
__attribute__((unused)) static bool screen_has_data(int s)
{
    const home_config_t *c = &home_runtime.config;
    const home_data_t *d = &home_runtime.data;
    switch (s) {
    case HOME_WEATHER:
        return c->location_ready && d->weather.meta.valid;
    case HOME_FEED:
        return d->feed.meta.valid;
    case HOME_NOTE:
        return c->note[0] != 0;
    case HOME_SKY:
        return c->location_ready; /* computed on the device, nothing to download */
    case HOME_AIR:
        return c->location_ready && d->air.meta.valid;
    case HOME_AGENDA:
        return d->calendar.meta.valid;
    default:
        return false;
    }
}
#define KEY_DOUBLE_US INT64_C(450000)
static int pending_single_key;
static int64_t pending_single_at;
static int round_tap_count;
static int64_t round_tap_at;
static void action(int key);

/* Group quick taps to distinguish pairing and firmware update gestures from a radio toggle. */
static void desk_screen_only(void)
{
    home_lock();
    if (!home_runtime.maintenance) {
        home_runtime.dirty = true;
        home_runtime.force_show = true;
        home_runtime.request_id++;
    }
    home_unlock();
    ESP_LOGI(TAG, "Round button multi-tap: screen refresh");
}

static void round_tap_commit(int count)
{
    if (count <= 0)
        return;
    if (count == 1)
        action(4);
    else if (count == 2)
        home_begin_pairing();
    else if (count == 3) {
        esp_err_t e = home_ota_update_now();
        if (e != ESP_OK)
            ESP_LOGW(TAG, "Round button update request was not started: %s", esp_err_to_name(e));
        else {
            home_radio_click();
            ESP_LOGI(TAG, "Round button triple-tap: checking for firmware update");
        }
    } else
        desk_screen_only();
}
/* Held presses. OK/BOOT after two seconds opens or closes setup. Up after two
 * seconds holds the picture, Down after five switches the display language, so the two jobs people
 * reach for most no longer need the panel. A press held for two to five seconds and
 * then let go asks the sources for fresh data; see the release path in the loop. */
static void long_action(int key)
{
    if (key == 4) {
        pending_single_key = 0;
        round_tap_count = 0;
        /* Short presses leave the setup card alone; only a hold or Save changes closes it. */
        int64_t at = esp_timer_get_time();
        home_lock();
        bool open = home_runtime.setup;
        if (open) {
            /* Closing the window has to force a picture. A plain dirty flag is dropped
             * while the radio is on, and the paper would keep showing setup. */
            home_runtime.pair_until = at;
            home_runtime.setup_until = 0;
            home_runtime.setup = false;
            home_runtime.dirty = true;
            home_runtime.force_show = true;
            home_runtime.request_id++;
        }
        home_unlock();
        if (open) {
            ESP_LOGI(TAG, "Physical hold key=4: setup closed");
            return;
        }
        home_begin_pairing();
        ESP_LOGI(TAG, "Physical hold key=4: setup opened");
        return;
    }
    home_lock();
    if (home_runtime.maintenance) {
        home_unlock();
        return;
    }
    if (key == 1 || key == 2) {
        home_unlock();
        home_radio_station_step(key == 1 ? 1 : -1);
        if (home_radio_on()) {
            home_lock();
            home_runtime.dirty = true;
            home_runtime.force_show = true;
            home_runtime.request_id++;
            home_unlock();
        }
        ESP_LOGI(TAG, "Physical hold key=%d: next station", key);
        return;
    }
    home_unlock();
}
/* Let go of a side button after two seconds: ask every source for fresh data. */
static void refresh_action(void)
{
    home_lock();
    if (!home_runtime.maintenance) {
        unsigned wanted = home_sources_wanted(&home_runtime.config);
        home_runtime.refresh_requested |= wanted;
        /* The fresh data belongs on the screen the reader is looking at, and the reader has
         * to see that the press did something even when the provider answers "not modified"
         * and every pixel stays where it was. */
        home_runtime.manual_until =
            esp_timer_get_time() + (int64_t)home_runtime.config.pause_min * 60000000;
        home_runtime.force_show = true;
        if (!wanted) { /* nothing to download (Note or Sky only, no place yet): answer now */
            home_runtime.dirty = true;
            home_runtime.request_id++;
        }
    }
    home_unlock();
    ESP_LOGI(TAG, "Physical hold-and-release: refresh requested");
}
/* Which face of the "device" card is on screen, and whether the card has already been drawn. The
 * button needs both, and so does the loop: a press asks for another picture, and the loop must
 * know that the card is never redrawn on its own initiative. */
static int info_face __attribute__((unused));
static bool loop_drew_info;

static void action(int key)
{
    int64_t now = esp_timer_get_time();
    home_lock();
    if (home_runtime.maintenance) {
        home_unlock();
        return;
    }
    bool pause = true; /* a press normally holds automatic changes for pause_min */
    if (key == 1 || key == 2) {
        home_unlock();
        home_radio_volume_step(key == 1 ? 8 : -8);
        ESP_LOGI(TAG, "Physical short release key=%d: volume", key);
        return;
    }
    if (key != 4) {
        home_unlock();
        return;
    }
    if (home_desk_button_blocked()) {
        home_unlock();
        ESP_LOGI(TAG, "Round button left alone: phone is on the tag");
        return;
    }
    /* The round button starts the radio and keeps it up so the stream can connect.
     * Hold it to open setup, which is where the place is saved. */
    home_runtime.awake_until = now + HOME_AWAKE_US;
    home_unlock();
    home_desk_radio_toggle();
    home_lock();
    home_runtime.dirty = true;
    home_runtime.request_id++;
    home_runtime.force_show = true;
    home_runtime.pending_manual = true;
    home_runtime.manual_id++;
    /* A short press never leaves setup; saving or holding the round button does. */
    home_runtime.dirty = true;
    home_runtime.request_id++;
    if (pause)
        home_runtime.manual_until = now + (int64_t)home_runtime.config.pause_min * 60000000;
    home_unlock();
    ESP_LOGI(TAG, "Physical short release key=%d", key);
}
/* One key at a time, timed with absolute clocks. The loop samples every 20 ms and the panel
 * calls the same tick every 50 ms while a picture is on its way, because a refresh takes some
 * 25 seconds and until 0.5.1 every press made during one was thrown away. A gap between two
 * samples therefore never shortens a hold, and a hold whose threshold falls inside such a gap
 * is still recognised when the key comes back up.
 * A dropout shorter than the release window counts as noise, not as letting go: the Down key
 * shares its line with the power key of the board (`VBAT_PWR_GPIO` = GPIO18 in the vendor
 * header), so its level is less clean than the other two. */
#define KEY_SETTLE_US INT64_C(50000)
#define KEY_RELEASE_US INT64_C(150000)
#define KEY_SHORT_US INT64_C(1500000)
#define KEY_REBOOT_US INT64_C(3500000) /* both volume keys: longer than a station hold */
static struct {
    bool active;
    int64_t since;
    bool fired;
} vol_combo;
static struct {
    int raw, candidate;
    int64_t changed, pressed;
    bool armed, long_fired;
} key_state;
static int64_t key_hold_us(int key)
{
    (void)key;
    return INT64_C(2000000); /* two seconds: next or previous stream */
}
/* What the device made of the press, for the log and for /api/status: a reader can check
 * whether a gesture registered without a cable. */
static void key_seen(int key, int64_t held, const char *what)
{
    home_lock();
    home_runtime.key_last = key;
    home_runtime.key_last_ms = (int)(held / 1000);
    home_runtime.key_last_what = what;
    home_unlock();
    ESP_LOGI(TAG, "KEY key=%d held_ms=%d action=%s", key, (int)(held / 1000), what);
}
static const gpio_num_t key_pins[3] = {GPIO_NUM_39, GPIO_NUM_18, GPIO_NUM_0};
static bool key_intr_off;
static void key_intr_rearm(void)
{
    if (!key_intr_off)
        return;
    key_intr_off = false;
    for (size_t i = 0; i < sizeof key_pins / sizeof key_pins[0]; ++i)
        gpio_intr_enable(key_pins[i]);
}
static void buttons_tick(void)
{
    int desk = home_desk_poll();
    if (desk == 1)
        home_radio_click();
    if (desk) {
        home_lock();
        if (!home_runtime.setup) {
            home_runtime.dirty = true;
            home_runtime.request_id++;
            home_runtime.force_show = true;
        }
        home_unlock();
    }
    int64_t mono = esp_timer_get_time();
    if (pending_single_key == 4 && mono - pending_single_at >= KEY_DOUBLE_US &&
        !home_desk_button_blocked()) {
        int n = round_tap_count;
        pending_single_key = 0;
        round_tap_count = 0;
        round_tap_commit(n);
    }
    int raw = keys();
    if (!raw)
        key_intr_rearm(); /* the line is back high: the level interrupt may watch again */
    if (raw != key_state.raw) {
        key_state.raw = raw;
        key_state.changed = mono;
    }
    int64_t settle = key_state.candidate && !raw ? KEY_RELEASE_US : KEY_SETTLE_US;
    if (mono - key_state.changed < settle)
        return;
    if (!key_state.armed) { /* wait for a clean release before timing anything new */
        if (!raw) {
            key_state.armed = true;
            key_state.candidate = 0;
            key_state.long_fired = false;
            vol_combo.active = false;
        }
        return;
    }
    if (raw == 3) { /* volume up and down together */
        if (!vol_combo.active) {
            vol_combo.since = mono;
            vol_combo.active = true;
            vol_combo.fired = false;
        }
        home_lock();
        bool block = home_runtime.maintenance;
        home_unlock();
        if (!vol_combo.fired && mono - vol_combo.since >= KEY_REBOOT_US && !block) {
            vol_combo.fired = true;
            key_state.long_fired = true;
            key_seen(3, mono - vol_combo.since, "reboot");
            ESP_LOGW(TAG, "Both volume keys held: restarting");
            vTaskDelay(pdMS_TO_TICKS(80));
            esp_restart();
        }
        key_state.armed = false;
        key_state.candidate = 0;
        return;
    }
    vol_combo.active = false;
    if (raw && (raw & (raw - 1))) { /* two keys at once is not a gesture */
        key_state.armed = false;
        key_state.candidate = 0;
        return;
    }
    if (raw && !key_state.candidate) {
        key_state.candidate = raw;
        key_state.pressed = key_state.changed;
        return;
    }
    if (raw && raw != key_state.candidate) {
        key_state.armed = false;
        key_state.candidate = 0;
        return;
    }
    if (raw) { /* still down */
        if (key_state.candidate == 4 && home_desk_button_blocked()) {
            key_seen(4, mono - key_state.pressed, "phone");
            key_state.long_fired = true;
            key_state.armed = false;
            key_state.candidate = 0;
            return;
        }
        if (!key_state.long_fired && mono - key_state.pressed >= key_hold_us(key_state.candidate)) {
            key_seen(key_state.candidate, mono - key_state.pressed, "hold");
            long_action(key_state.candidate);
            key_state.long_fired = true;
            key_state.armed = false;
            key_state.candidate = 0;
        }
        return;
    }
    if (!key_state.candidate)
        return;
    int key = key_state.candidate;
    int64_t held = key_state.changed - key_state.pressed; /* to the moment the line came up */
    key_state.candidate = 0;
    if (key_state.long_fired)
        return;
    if (key == 4 && home_desk_button_blocked()) {
        key_seen(key, held, "phone");
        return;
    }
    if (held >= key_hold_us(key)) {
        key_seen(key, held, "hold"); /* the threshold fell between two samples */
        long_action(key);
    } else if (held <= KEY_SHORT_US) {
        if (key == 4 && !home_desk_button_blocked()) {
            if (mono - round_tap_at > KEY_DOUBLE_US)
                round_tap_count = 0;
            round_tap_count++;
            round_tap_at = mono;
            pending_single_at = mono;
            pending_single_key = 4;
            key_seen(key, held, round_tap_count == 1 ? "press" : "multi");
        } else {
            key_seen(key, held, "press");
            action(key);
        }
    } else if (key == 2 && held >= INT64_C(2000000)) {
        key_seen(key, held, "refresh");
        refresh_action();
    } else
        key_seen(key, held, "none"); /* between the windows: nothing to do, but it is on record */
}
/* One turn of the main loop. Split out of app_main so the host simulation can drive it with a
 * fake clock, fake keys and a panel that costs its twenty-five seconds, and assert on the
 * sequence of pictures rather than on one of them. Nothing here changed with the split: the
 * variables that used to live in app_main's frame live in this file instead, and the three
 * `continue` statements that ended an iteration are `return` now. */
static home_config_t *loop_c;
static home_data_t *loop_d;
static uint8_t *loop_work;
static int64_t loop_last_status, loop_last_minute;
static bool prayer_paint;
static bool prayer_minute_seen;
static int loop_prayer_current = -2;
static int loop_prayer_day;
static uint8_t loop_prayer_mask;
static int64_t loop_last_prayer_layout_min = -1;
static bool loop_drew_setup; /* the picture on the display is the setup card */
static bool loop_have_hash;
static uint8_t loop_last_hash[32];
/* Accumulators for the current hour of the power log. Deliberately NOT in home_counters_t:
 * changing the size of that struct would invalidate its NVS record and wipe the counters the
 * device has been collecting. An unfinished hour is lost on restart - a fair price. */
static int64_t hour_stamp, hour_held, hour_panel_ms;
static uint32_t hour_pictures, hour_fetches;
static int64_t hour_radio;
static int hour_millivolts;

/* Both locks live in this file, so both are created here: app_main on the device and the host
 * simulation, which does not run app_main, reach the loop through the same door. */
/* A press wakes the loop instead of the loop asking for one. Until 0.5.2 the loop sampled the
 * keys every 20 ms around the clock - fifty wake-ups a second for a device that draws three
 * pictures an hour - which also meant the chip could never be idle long enough to sleep.
 * Now an edge on any of the three buttons gives this semaphore, the loop waits on it, and it
 * only falls back to fast sampling while a gesture is actually in progress. */
static SemaphoreHandle_t key_event;
static void key_isr(void *arg)
{
    /* A LEVEL interrupt, not an edge: in sleep the GPIO has no clock, so an edge never happens
     * and the button would not wake the chip (driver/gpio.h: for wake-up only LOW_LEVEL or
     * HIGH_LEVEL may be used). A level on its own would keep re-firing for as long as the key
     * is held, so the first thing is to disable it for this pin; buttons_tick() enables it
     * again once every key is released.
     * gpio_intr_disable() is a plain register write through the HAL, with no critical section
     * (checked in the IDF v6.0 source), so it may be called from an interrupt. */
    gpio_intr_disable((gpio_num_t)(intptr_t)arg);
    key_intr_off = true;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(key_event, &woken);
    if (woken)
        portYIELD_FROM_ISR();
}

void home_locks_init(void)
{
    if (!home_runtime.lock)
        home_runtime.lock = xSemaphoreCreateMutex();
    if (!render_lock)
        render_lock = xSemaphoreCreateMutex();
    if (!key_event)
        key_event = xSemaphoreCreateBinary();
    if (!key_event) {
        ESP_LOGE(TAG, "Key event semaphore allocation failed");
        abort();
    }
    /* Explicit checks, not assert(): these must also run with assertions disabled. */
    if (!home_runtime.lock || !render_lock) {
        ESP_LOGE(TAG, "Lock allocation failed");
        abort();
    }
}

void home_loop_begin(home_config_t *c, home_data_t *d, uint8_t *work)
{
    loop_c = c;
    loop_d = d;
    loop_work = work;
    loop_last_status = 0;
    loop_last_minute = -1;
    loop_drew_setup = false;
    loop_drew_info = false;
    loop_have_hash = false;
    /* Keep watching the keys during the long refresh: the panel driver calls this every
     * 50 ms while it waits for BUSY, so a press made while the paper is drawing is not
     * lost and a hold started then is still measured from the right moment. */
    home_panel_set_idle_hook(buttons_tick);
    /* Edges on the three buttons, so a press is never waited for. */
    static bool isr_ready;
    if (!isr_ready) {
        esp_err_t e = gpio_install_isr_service(0);
        if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) {
            for (size_t i = 0; i < sizeof key_pins / sizeof key_pins[0]; ++i)
                gpio_isr_handler_add(key_pins[i], key_isr, (void *)(intptr_t)key_pins[i]);
            isr_ready = true;
        } else
            ESP_LOGW(TAG, "Key interrupts unavailable: %s", esp_err_to_name(e));
    }
    /* home_power_init() sets the interrupt type and the wake-up; here we only attach the handler.
     * Order matters: gpio_wakeup_enable() ITSELF sets the type to a level, so setting an edge
     * here would silently cancel the wake from sleep. */
    memset(loop_last_hash, 0, sizeof loop_last_hash);
    key_state.raw = keys();
    key_state.changed = esp_timer_get_time();
}

/* How long the loop may sleep before it has to look again. While a gesture is in progress the
 * timing of the press is what matters, so we keep the old 20 ms; the rest of the time nothing
 * on this device needs to be noticed sooner than half a second, and the panel takes 25 s to
 * show anything anyway. An interrupt cuts the wait short whenever a button moves. */
#define HOME_GESTURE_POLL_MS 20
#define HOME_IDLE_POLL_MS 500
int home_loop_wait_ms(void)
{
    bool gesture = key_state.raw != 0 || key_state.candidate != 0 || !key_state.armed;
    return gesture ? HOME_GESTURE_POLL_MS : HOME_IDLE_POLL_MS;
}
static uint32_t loop_wakes;
uint32_t home_loop_wakes(void) { return loop_wakes; }
void home_loop_wait(void)
{
    xSemaphoreTake(key_event, pdMS_TO_TICKS(home_loop_wait_ms()));
    loop_wakes++;
}
void home_loop_poke(void)
{
    if (key_event)
        xSemaphoreGive(key_event);
}

static void prayer_layout_refresh(const home_config_t *c, const struct tm *local, time_t now,
                                  int mask)
{
    home_salah_day_t salah;
    qurantrix_settings_t js;
    int32_t off = 0;

    qurantrix_settings_get(&js);
    if (!home_tz_offset_at(c->timezone, now, &off, NULL))
        return;
    if (!home_salah_compute(c->latitude, c->longitude, off, local,
                            js.wind_unit > 4 ? 0 : js.wind_unit,
                            js.forecast_style > 1 ? 0 : js.forecast_style, true, &salah))
        return;
    int day = (local->tm_year + 1900) * 1000 + local->tm_yday;
    int tap_mask = mask & 0x1f;
    bool changed = loop_prayer_current == -2 || salah.current != loop_prayer_current ||
                     day != loop_prayer_day || tap_mask != loop_prayer_mask;
    loop_prayer_current = salah.current;
    loop_prayer_day = day;
    loop_prayer_mask = (uint8_t)tap_mask;
    if (!changed)
        return;
    prayer_paint = true;
    home_lock();
    home_runtime.dirty = true;
    home_runtime.force_show = true;
    home_runtime.request_id++;
    home_unlock();
}

void home_loop_step(void)
{
    home_power_tick();
    home_config_t *c = loop_c;
    home_data_t *d = loop_d;
    uint8_t *work = loop_work;
    int64_t mono = esp_timer_get_time();
    time_t now = time(NULL);
    buttons_tick();
    home_lock();
    *c = home_runtime.config;
    *d = home_runtime.data;
    bool dirty = home_runtime.dirty, setup = home_runtime.setup;
    bool ota_screen = home_runtime.ota_screen;
    bool force = home_runtime.force_show;
    bool leaving_setup = loop_drew_setup && !setup; /* the first real picture after the card */
    int screen = home_runtime.pending_screen;
    uint64_t request_id = home_runtime.request_id, manual_id = home_runtime.manual_id;
    bool manual_request = home_runtime.pending_manual;
    int current = home_runtime.displayed_screen;
    int phase = home_runtime.phase;
    int64_t manual = home_runtime.manual_until, last_switch = home_runtime.last_switch;
    bool clock_synced = home_runtime.time_valid; /* SNTP has set the clock (sources task) */
    /* Setup stays visible after the pairing code expires, but closes after 30 min of inactivity
     * so the AP and wake locks cannot drain the battery indefinitely. */
    if (home_runtime.setup && home_runtime.setup_until > 0 && mono >= home_runtime.setup_until) {
        home_runtime.setup = false;
        home_runtime.pair_until = 0;
        home_runtime.setup_until = 0;
        home_runtime.dirty = true;
        home_runtime.force_show = true;
        home_runtime.request_id++;
        setup = false;
        dirty = true;
        force = true;
        leaving_setup = loop_drew_setup;
        request_id = home_runtime.request_id;
        ESP_LOGI(TAG, "Setup closed after inactivity timeout");
    } else if (home_runtime.setup && home_runtime.pair_until > 0 && mono >= home_runtime.pair_until) {
        home_runtime.pair_until = 0;
        home_runtime.dirty = true;
        home_runtime.force_show = true;
        home_runtime.request_id++;
        dirty = true;
        force = true;
        request_id = home_runtime.request_id;
        ESP_LOGI(TAG, "Pairing code expired; setup remains open");
    }
    /* The "device" card holds the display for its window, then the screen comes back. */
    bool info_open = home_runtime.info_until > mono;
    if (!info_open && home_runtime.info_until) {
        home_runtime.info_until = 0;
        home_runtime.dirty = true;
        home_runtime.request_id++;
        dirty = true;
    }
    home_unlock();
    struct tm local;
    bool valid = clock_synced && now >= 1704067200 && home_localtime(c, now, &local);
    bool quiet = valid && home_is_quiet(c, &local);
    if (!setup && screen < 0)
        screen = current >= 0 ? current : 0;
    if (!setup && !manual_request && mono >= manual && !quiet) {
        int desired = home_auto_screen(c, d, valid ? &local : NULL, screen,
                                       (mono - last_switch) / 1000000);
        if (desired != screen) {
            screen = desired;
            dirty = true;
        }
    }
    if (valid && now / 60 != loop_last_minute) {
        /* The first minute the clock is known is not a prayer. A boot during that minute
         * must not play a call that already started. */
        static int adhan_day = -1;
        static uint8_t adhan_mask;
        bool minute_edge = prayer_minute_seen;
        prayer_minute_seen = true;
        loop_last_minute = now / 60;
        if (c->location_ready) {
            int today = (local.tm_year + 1900) * 1000 + local.tm_yday;
            int now_m = local.tm_hour * 60 + local.tm_min;
            home_salah_day_t salah_now;
            qurantrix_settings_t js;
            int32_t off = 0;
            qurantrix_settings_get(&js);
            home_tz_offset_at(c->timezone, now, &off, NULL);
            if (home_salah_compute(c->latitude, c->longitude, off, &local,
                                   js.wind_unit > 4 ? 0 : js.wind_unit,
                                   js.forecast_style > 1 ? 0 : js.forecast_style, true,
                                   &salah_now)) {
                if (adhan_day != today) {
                    adhan_day = today;
                    adhan_mask = 0;
                }
                int prev_m = -1;
                for (int i = 0; i < SALAH_COUNT; i++) {
                    int pm = salah_now.minute[i];
                    if (pm < 0)
                        continue;
                    if (prev_m >= 0 && pm < prev_m)
                        break;
                    prev_m = pm;
                    if (!minute_edge) {
                        if (now_m >= pm)
                            adhan_mask |= (uint8_t)(1u << i);
                        continue;
                    }
                    if (adhan_mask & (1u << i))
                        continue;
                    /* Catch exact prayer minute plus a 2-minute window in case SNTP steps
                     * the clock across the boundary after light-sleep RTC drift. */
                    if (now_m < pm || now_m > pm + 2)
                        continue;
                    adhan_mask |= (uint8_t)(1u << i);
                    prayer_paint = true;
                    home_lock();
                    home_runtime.dirty = true;
                    home_runtime.force_show = true;
                    home_unlock();
                    ESP_LOGI(TAG, "Prayer time %d", i);
                    if (js.adhan)
                        home_radio_adhan();
                    break;
                }
            }
        }
        home_lock();
        /* Counters for the "device" card: minutes awake, the first start we know of, and one
         * battery reading a day. Written to NVS every 30 minutes, so the flash sees little. */
        home_counters_t *n = &home_runtime.counters;
        n->awake_minutes++;
        if (!n->first_start)
            n->first_start = now;
        int64_t midnight = now - (now % 86400);
        if (n->day_stamp != midnight) {
            int64_t gap = n->day_stamp ? (midnight - n->day_stamp) / 86400 : HOME_BATTERY_DAYS;
            /* A clock set back past midnight made this negative, and the shift below read past
             * the end of the week (0.6.2): no shift then, and never more than a week. */
            int days = gap < 0 ? 0 : gap > HOME_BATTERY_DAYS ? HOME_BATTERY_DAYS : (int)gap;
            for (int k = HOME_BATTERY_DAYS - 1; k >= 0; --k)
                n->battery_day[k] = k >= days ? n->battery_day[k - days] : -1;
            n->day_stamp = midnight;
        }
        if (home_runtime.battery.percent_estimate >= 0)
            n->battery_day[0] = (int8_t)home_runtime.battery.percent_estimate;
        bool save = n->awake_minutes % 30 == 0;
        home_counters_t copy = *n;
        /* One line an hour about power: voltage, what kept the chip awake, how much work it
         * did. A week of it fits in two kilobytes, and it is the only way a device standing on
         * somebody else's fridge can say how long its charge lasted. */
        home_power_state_t pw;
        home_power_snapshot(&pw);
        if (home_runtime.battery.valid)
            hour_millivolts = home_runtime.battery.millivolts;
        int64_t hour = now - (now % 3600);
        bool log_hour = hour_stamp && hour_stamp != hour;
        static home_power_log_t log_copy; /* 2.7 KB - not on the main task's stack */
        if (log_hour) {
            home_power_hour_t e = {0};
            e.at = (int32_t)hour_stamp;
            e.millivolts = (int16_t)hour_millivolts;
            if (home_runtime.battery.charge_valid && home_runtime.battery.charging)
                e.flags |= HOME_POWER_CHARGING;
            if (pw.locks_held)
                e.flags |= HOME_POWER_LOCKED;
            uint32_t pics = n->pictures - hour_pictures;
            e.pictures = (uint8_t)(pics > 255 ? 255 : pics);
            uint32_t got = n->fetches - hour_fetches;
            e.fetches = (uint16_t)(got > 65535 ? 65535 : got);
            int64_t held = pw.held_s - hour_held;
            e.held_s = (uint16_t)(held < 0 ? 0 : held > 65535 ? 65535 : held);
            int64_t panel = hour_panel_ms / 1000;
            e.panel_s = (uint16_t)(panel < 0 ? 0 : panel > 65535 ? 65535 : panel);
            int64_t radio = home_network_radio_seconds() - hour_radio;
            e.radio_s = (uint16_t)(radio < 0 ? 0 : radio > 65535 ? 65535 : radio);
            hour_panel_ms = 0;
            home_power_log_t *l = &home_runtime.power_log;
            l->hour[l->head] = e;
            l->head = (uint16_t)((l->head + 1) % HOME_POWER_HOURS);
            if (l->written < HOME_POWER_HOURS)
                l->written++;
            log_copy = *l;
            hour_millivolts = 0;
        }
        if (log_hour || !hour_stamp) {
            hour_pictures = n->pictures;
            hour_fetches = n->fetches;
            hour_held = pw.held_s;
            hour_radio = home_network_radio_seconds();
        }
        hour_stamp = hour;
        home_unlock();
        /* Saving the counters and the log is not critical - the device carries on without them -
         * but a silent failure is exactly the kind of bug that once survived three releases here.
         * One line in the log is enough to make it visible. */
        esp_err_t stored;
        if (save && (stored = home_store_stats(&copy)) != ESP_OK)
            ESP_LOGW(TAG, "Counters not saved: %s", esp_err_to_name(stored));
        if (log_hour && (stored = home_store_power(&log_copy)) != ESP_OK)
            ESP_LOGW(TAG, "Power log not saved: %s", esp_err_to_name(stored));
        home_lock();
        home_source_meta_t *meta[] = {&home_runtime.data.weather.meta,
                                      &home_runtime.data.feed.meta,
                                      &home_runtime.data.air.meta};
        for (int i = 0; i < 3; i++)
            if (meta[i]->valid && meta[i]->expires_at < now && meta[i]->state == HOME_READY) {
                meta[i]->state = HOME_STALE;
                home_runtime.dirty = true;
                home_runtime.request_id++;
                dirty = true;
            }
        *d = home_runtime.data;
        home_unlock();
        /* Full refresh is painful on e-paper. The desk asks for one every four hours. */
        if (!home_desk_radio() && valid && !home_desk_night_quiet(&local) &&
            home_desk_periodic_due(mono))
            dirty = true;
    }
    /* "In turn": the next composition whenever the screen appears, and every
     * cycle_min while it stays on the display. The timer waits for valid time,
     * the manual pause and quiet hours. Choosing In turn for the screen on the
     * display starts the timer without redrawing (Save does not publish). */
    bool cycle =
        !setup && screen >= 0 && screen < HOME_SCREEN_COUNT && c->style[screen] == HOME_CYCLE;
    if (cycle && screen == current && !cycle_at[screen]) {
        cycle_at[screen] = mono;
        cycle_showing[screen] = 1;
    }
    bool cycle_due = cycle && (screen != current ||
                               (valid && mono >= manual &&
                                mono - cycle_at[screen] >= (int64_t)c->cycle_min * 60000000));
    if (cycle_due && screen == current && !quiet)
        dirty = true;
    /* While the card is up it stays up. It carries counters that change with every picture,
     * so anything that sets dirty underneath it - the automatic change of screens, a source
     * coming back - would redraw the card, differently every time, for the whole two minutes
     * of its window (16.09, Tomek: "why does it refresh all the time"). The flag waits and
     * the screen is drawn once, when the card goes away. */
    /* A weather tick must not flash the paper in the middle of a song. NFC, the radio, and the
     * round button set force_show, and those still redraw (including during quiet hours).
     * A prayer minute does too, so Fajr still updates the paper. */
    if (prayer_paint) {
        dirty = true;
        force = true;
    }
    if (!setup && c->location_ready && now >= 1704067200) {
        struct tm prayer_local;
        if (home_localtime(c, now, &prayer_local)) {
            int64_t layout_min = now / 60;
            if (loop_prayer_current == -2 || layout_min != loop_last_prayer_layout_min) {
                loop_last_prayer_layout_min = layout_min;
                prayer_layout_refresh(c, &prayer_local, now, home_desk_prayers());
            }
        }
    }
    bool adhan_hold =
        home_radio_adhan_active() && loop_have_hash && !setup && !info_open && !ota_screen;
    bool hold_paper = adhan_hold ||
        (home_desk_radio() && !force && loop_have_hash && !setup && !info_open && !ota_screen);
    if (!setup && !info_open && !ota_screen && dirty && !force && loop_have_hash && valid) {
        if (home_desk_night_quiet(&local) || !home_desk_periodic_due(mono)) {
            dirty = false;
            home_lock();
            home_runtime.dirty = false;
            home_unlock();
        }
    }
    if (phase != 3 && dirty && !hold_paper && !(info_open && loop_drew_info) &&
        (!quiet || setup || leaving_setup || ota_screen || manual_request || force ||
         mono < manual || !home_runtime.frame_valid)) {
        char ssid[33], pass[17], code[8], address[48];
        home_lock();
        if (home_runtime.request_id != request_id ||
            home_runtime.config.revision != c->revision || home_runtime.maintenance) {
            home_unlock();
            return;
        }
        prayer_paint = false;
        home_runtime.dirty = false;
        home_runtime.phase = 1;
        home_runtime.pending_screen = screen;
        snprintf(ssid, sizeof(ssid), "%s", home_runtime.ssid);
        snprintf(pass, sizeof(pass), "%s", home_runtime.secrets.ap_password);
        snprintf(code, sizeof(code), "%s",
                 home_runtime.pair_until > mono ? home_runtime.pair_code : "EXPIRED");
        /* Setup first joins our AP, regardless of the station connection. */
        snprintf(address, sizeof(address), "http://192.168.4.1");
        home_unlock();
        int64_t render_start = esp_timer_get_time();
        if (cycle_due) {
            cycle_showing[screen]++;
            cycle_at[screen] = mono;
        }
        if (cycle)
            c->style[screen] = (uint8_t)home_style_for(c, screen, cycle_showing[screen]);
        if (ota_screen)
            home_render_status("Updating firmware",
                               "Downloading update over Wi-Fi. Keep power on.",
                               home_language(c->locale), work);
        else if (setup)
            home_render_setup(ssid, pass, code, address, home_language(c->locale), work);
        else {
            int batt = -1;
            bool charging = false;
            home_lock();
            batt = home_runtime.battery.percent_estimate;
            charging = home_runtime.battery.charging;
            if (home_desk_radio()) {
                int64_t until = esp_timer_get_time() + INT64_C(120000000);
                if (home_runtime.awake_until < until)
                    home_runtime.awake_until = until;
            }
            home_unlock();
            int rssi = 1;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
                rssi = ap.rssi;
            else {
                home_lock();
                if (home_runtime.secrets.ssid[0])
                    rssi = 0; /* saved, radio asleep between updates */
                home_unlock();
            }
            home_render_dashboard(c, d, now >= 1704067200 ? (int64_t)now : 0, batt, charging, rssi,
                                  home_desk_prayers(), home_desk_radio(), work);
        }
        home_lock();
        home_runtime.render_ms = (esp_timer_get_time() - render_start) / 1000;
        home_unlock();
        memset(pass, 0, sizeof(pass));
        memset(code, 0, sizeof(code));
        uint8_t hash[32];
        if (!home_hash(work, HOME_FRAME_BYTES, hash)) {
            ESP_LOGE(TAG, "Frame hash failure");
            home_lock();
            home_runtime.phase = 3;
            home_unlock();
            return;
        }
        if (loop_have_hash && !memcmp(hash, loop_last_hash, 32) && !force) {
            home_lock();
            home_runtime.phase = 0;
            if (home_runtime.request_id == request_id)
                home_runtime.pending_screen = -1;
            if (home_runtime.manual_id == manual_id)
                home_runtime.pending_manual = false;
            if (home_runtime.displayed_screen != (setup ? -1 : screen))
                home_runtime.last_switch = esp_timer_get_time();
            home_runtime.displayed_screen = setup ? -1 : screen;
            home_unlock();
            return;
        }
        home_lock();
        home_runtime.phase = 2;
        home_unlock();
        int64_t start = esp_timer_get_time();
        esp_err_t e = home_panel_show(work, HOME_FRAME_BYTES);
        home_lock();
        /* A clock sync during this refresh bumps request_id. Clearing force_show here
         * used to drop that redraw, and the four-hour limit then kept the boot picture
         * (prayers drawn at 00:38, so none of them were red). */
        if (home_runtime.request_id == request_id)
            home_runtime.force_show = false;
        else {
            home_runtime.dirty = true;
            home_runtime.force_show = true;
        }
        home_runtime.refresh_ms = (esp_timer_get_time() - start) / 1000;
        if (e == ESP_OK) {
            memcpy(home_runtime.frame, work, HOME_FRAME_BYTES);
            memcpy(loop_last_hash, hash, 32);
            loop_have_hash = true;
            home_runtime.frame_valid = true;
            if (!setup && !info_open && !ota_screen)
                home_desk_painted(mono);
            if (home_runtime.displayed_screen != (setup ? -1 : screen))
                home_runtime.last_switch = esp_timer_get_time();
            home_runtime.displayed_screen = setup ? -1 : screen;
            home_runtime.generation++;
            home_runtime.counters.pictures++;
            /* Seconds of paper work, for the hourly log. This line was once lost, and `panel_s`
             * came out as zero every hour without any other symptom, so keep it next to the
             * refresh it measures. */
            hour_panel_ms += home_runtime.refresh_ms;
            loop_drew_setup = setup;
            loop_drew_info = info_open;
            home_runtime.phase = 0;
            if (home_runtime.request_id == request_id)
                home_runtime.pending_screen = -1;
            if (home_runtime.manual_id == manual_id)
                home_runtime.pending_manual = false;
        } else
            home_runtime.phase = 3;
        ESP_LOGI(TAG,
                 "DISPLAY state=%s generation=%lu screen=%s refresh_ms=%lu render_ms=%lu "
                 "heap=%lu psram=%lu stack_min=%lu",
                 e == ESP_OK ? "ready" : "error", (unsigned long)home_runtime.generation,
                 setup ? "setup" : home_screen_name(screen),
                 (unsigned long)home_runtime.refresh_ms, (unsigned long)home_runtime.render_ms,
                 (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned long)uxTaskGetStackHighWaterMark(NULL));
        home_unlock();
    }
    if (mono - loop_last_status >= 30000000) {
        loop_last_status = mono;
        home_lock();
        ESP_LOGI(TAG, "STATUS generation=%lu screen=%s online=%d phase=%d uptime_s=%lld",
                 (unsigned long)home_runtime.generation,
                 home_runtime.displayed_screen < 0
                     ? "setup"
                     : home_screen_name(home_runtime.displayed_screen),
                 home_runtime.online, home_runtime.phase, (long long)(mono / 1000000));
        home_unlock();
    }
}

void app_main(void)
{
    /* The front LED is active low. A previous firmware can leave GPIO3 held
     * low across a software reset, so release it and drive it off explicitly. */
    ESP_ERROR_CHECK(gpio_hold_dis(GPIO_NUM_3));
    output(GPIO_NUM_3, 1);
    output(GPIO_NUM_17, 1);
    output(GPIO_NUM_21, 0);
    output(GPIO_NUM_42, 0);
    output(GPIO_NUM_46, 0);
    gpio_config_t buttons = {.pin_bit_mask = (1ULL << 39) | (1ULL << 18) | 1ULL,
                             .mode = GPIO_MODE_INPUT,
                             .pull_up_en = GPIO_PULLUP_ENABLE,
                             /* home_power_init() sets the interrupt type to low level, since
                              * only a level wakes from light sleep. Nothing here on purpose. */
                             .intr_type = GPIO_INTR_DISABLE};
    ESP_ERROR_CHECK(gpio_config(&buttons));
    home_locks_init();
    home_runtime.frame = heap_caps_malloc(HOME_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *work = heap_caps_malloc(HOME_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    home_config_t *c = malloc(sizeof(*c));
    home_data_t *d = malloc(sizeof(*d));
    if (!home_runtime.frame || !work || !c || !d) {
        ESP_LOGE(TAG, "Frame buffer allocation failed");
        abort();
    }
    ESP_ERROR_CHECK(
        home_store_init(&home_runtime.config, &home_runtime.data, &home_runtime.secrets));
    ESP_LOGI(TAG, "Saved Wi-Fi: %s",
             home_runtime.secrets.ssid[0] ? home_runtime.secrets.ssid : "(none)");
    /* Counters for the "device" card. A missing or foreign record simply starts them at zero. */
    memset(&home_runtime.counters, 0, sizeof(home_runtime.counters));
    for (int k = 0; k < HOME_BATTERY_DAYS; ++k)
        home_runtime.counters.battery_day[k] = -1;
    if (home_store_stats_load(&home_runtime.counters) != ESP_OK)
        ESP_LOGI(TAG, "Counters start from zero");
    /* The power log from the previous run. Without this read the hourly write would have no reader and a week of history would vanish at every restart. */
    if (home_store_power_load(&home_runtime.power_log) != ESP_OK)
        ESP_LOGI(TAG, "Power log starts empty");
    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "Crypto initialization failed");
        abort();
    }
    if (!home_runtime.secrets.ap_password[0]) {
        bootloader_random_enable();
        const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        for (int i = 0; i < 12; i++)
            home_runtime.secrets.ap_password[i] = alphabet[esp_random() % 32];
        snprintf(home_runtime.secrets.ap_ssid, sizeof(home_runtime.secrets.ap_ssid), "Quran-%04lX",
                 (unsigned long)(esp_random() & 65535));
        bootloader_random_disable();
        ESP_ERROR_CHECK(home_store_secrets(&home_runtime.secrets));
    }
    /* An older per-unit name is replaced. The password stays. */
    if (strncmp(home_runtime.secrets.ap_ssid, "Quran-", 6) != 0) {
        bootloader_random_enable();
        snprintf(home_runtime.secrets.ap_ssid, sizeof(home_runtime.secrets.ap_ssid), "Quran-%04lX",
                 (unsigned long)(esp_random() & 65535));
        bootloader_random_disable();
        ESP_ERROR_CHECK(home_store_secrets(&home_runtime.secrets));
    }
    /* Public AP branding is separate from the persisted per-unit mDNS identity. */
    strcpy(home_runtime.ssid, QURANTRIX_AP_SSID);
    strcpy(home_runtime.address, "192.168.4.1");
    home_runtime.displayed_screen = -1;
    home_runtime.pending_screen = home_runtime.config.fixed_screen;
    home_runtime.dirty = true;
    home_runtime.request_id++;
    ESP_ERROR_CHECK(home_panel_init());
    qurantrix_settings_init();
    home_ota_init();
    home_radio_init();
    home_desk_init();
#ifdef HOME_TESTCARD
    /* Measurement build (-DHOME_TESTCARD=1): show the test cards and stop
     * here, before any network. Any key advances to the next card. */
    for (int card = 0;; card = (card + 1) % HOME_TESTCARDS) {
        home_render_testcard(card, work);
        ESP_LOGI(TAG, "TESTCARD %d of %d", card + 1, HOME_TESTCARDS);
        esp_err_t shown = home_panel_show(work, HOME_FRAME_BYTES);
        if (shown != ESP_OK) {
            ESP_LOGE(TAG, "TESTCARD panel refresh failed: %s", esp_err_to_name(shown));
            for (;;)
                vTaskDelay(portMAX_DELAY);
        }
        while (keys())
            vTaskDelay(pdMS_TO_TICKS(50));
        do {
            vTaskDelay(pdMS_TO_TICKS(50));
        } while (!keys());
        vTaskDelay(pdMS_TO_TICKS(50));
        while (keys())
            vTaskDelay(pdMS_TO_TICKS(50));
    }
#endif
    /* Power management before the radio and the server come up, so their drivers take their
     * own locks against a configuration that is already in place. */
    if (home_power_init() != ESP_OK)
        ESP_LOGW(TAG, "Running without power management");
    home_desk_listen();
    ESP_ERROR_CHECK(home_network_start());
    esp_err_t discovery = home_discovery_start(home_runtime.secrets.ap_ssid);
    if (discovery == ESP_OK) {
        char base[33];
        snprintf(base, sizeof(base), "%s", home_runtime.secrets.ap_ssid);
        for (size_t i = 0; base[i]; ++i)
            base[i] = (char)tolower((unsigned char)base[i]);
        snprintf(home_runtime.hostname, sizeof(home_runtime.hostname), "%s.local", base);
    } else {
        ESP_LOGW(TAG, "mDNS unavailable; numeric IP remains available");
    }
    ESP_ERROR_CHECK(home_server_start());
    ESP_ERROR_CHECK(home_usb_start());
    bool paired = false;
    for (int i = 0; i < 4; i++)
        paired |= home_runtime.secrets.token_used[i] != 0;
    if (!home_runtime.secrets.ssid[0] || !paired)
        home_begin_pairing();
    else
        home_runtime.manual_until = esp_timer_get_time();
    if (xTaskCreate(home_sources_task, "home_sources", 24576, NULL, 4, NULL) != pdPASS ||
        xTaskCreate(home_battery_task, "home_battery", 3072, NULL, 1, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Task creation failed");
        abort();
    }
    ESP_LOGI(TAG, "BOOT %s %s (idf app %s)", QURANTRIX_PRODUCT_NAME, QURANTRIX_VERSION,
             esp_app_get_description()->version);
    home_loop_begin(c, d, work);
    while (true) {
        home_loop_wait();
        home_loop_step();
    }
}
