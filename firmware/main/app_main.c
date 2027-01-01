/*
 * app_main - wiring only.
 *
 * Every decision lives in a tested component: access_core decides,
 * ui decides what to show, gate_ctrl turns keypresses into verdicts,
 * lock_logic protects the coil, oled_screens draws. This file reads
 * the clocks, moves events between them, and touches the hardware.
 */
#include "admin_credentials.h"
#include "dev_console.h"
#include "driver/i2c_master.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gate_app.h"
#include "gate_ctrl.h"
#include "gate_guard.h"
#include "keypad.h"
#include "lock_driver.h"
#include "log_client.h"
#include "mbedtls/sha256.h"
#include "net_link.h"
#include "oled_screens.h"
#include "persist_store.h"
#include "rtc_ds3231.h"
#include "sdkconfig.h"
#include "ssd1306.h"
#include "status_led_rgb.h"
#include "sync_client.h"
#include "tg_client.h"
#include "ui.h"
#include "wifi_prov.h"

/* This project is ESP32-S3 only: the dev console, the pin plan and the
 * USB-Serial/JTAG workflow all depend on it. A fresh sdkconfig can
 * silently pick another chip, so fail loudly instead. */
#if !CONFIG_IDF_TARGET_ESP32S3
#error                                                                                        \
    "Wrong target. This firmware is ESP32-S3 only. Run: unset IDF_TARGET; rm -f sdkconfig && idf.py set-target esp32s3"
#endif

#include <string.h>
#include <sys/time.h>
#include <time.h>

#if !__has_include("admin_credentials.h")
#error "Copy main/admin_credentials.h.example to main/admin_credentials.h and edit it."
#endif

#define PIN_I2C_SDA GPIO_NUM_8
#define PIN_I2C_SCL GPIO_NUM_9
#define LOOP_PERIOD_MS 20
#define PIN_STATUS_LED GPIO_NUM_48
#define PIN_PROV_BUTTON GPIO_NUM_21

static const char *TAG = "app";
static ac_ctx_t s_access;
static ui_ctx_t s_ui;
static gate_ctrl_t s_gate;
static SemaphoreHandle_t s_mutex;
static uint32_t s_boot_count;

/* The lockout deadline the trail last saw. Seeded from EEPROM at boot,
 * so a lockout restored across a power cut is not recorded again as if
 * it had just started. */
static int64_t s_lockout_seen;
static volatile uint32_t s_border_until_ms;
static i2c_master_bus_handle_t s_bus;
static sync_ctx_t s_sync;

/* The device salt, from admin_credentials.h today and from the
 * credential dongle later. Every build has it: a production build
 * that hashed without a salt would accept nothing and look fine. */
static uint8_t s_salt[32];
static size_t s_salt_len;

sync_ctx_t *gate_app_sync(void)
{
    return &s_sync;
}

/* ------------------------------------------------------------------ */

/* SNTP reached a time server: the network is only a source, the RTC
 * stays the authority (ADR 0002). */
static void on_network_time(int64_t epoch)
{
    if (rtc_ds3231_set_time(epoch) == ESP_OK) {
        ESP_LOGI(TAG, "RTC set from the network");
    }
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static ui_now_t now_pair(void)
{
    ui_now_t n = {.ms = now_ms(), .epoch = (int64_t)time(NULL)};
    return n;
}

static int64_t app_now_epoch(void)
{
    return now_pair().epoch;
}

static bool app_clock_trusted(void)
{
    return s_access.clock_trusted;
}

static void hash_code(const char *code, uint8_t out[AC_HASH_LEN], void *user)
{
    (void)user;
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, (const unsigned char *)code, strlen(code));
    mbedtls_sha256_update(&c, s_salt, s_salt_len);
    mbedtls_sha256_finish(&c, out);
    mbedtls_sha256_free(&c);
}

static void persist_attempts(void)
{
    pr_state_t p = {
        .attempts = s_access.failed_attempts,
        .lockout_until = (uint32_t)s_access.lockout_until,
        .boot_count = s_boot_count,
    };
    if (persist_save(&p) != ESP_OK) {
        /* Not fatal: the lock still works. But a power cut now would
         * reset the counter, so it is worth knowing about. */
        ESP_LOGW(TAG, "could not persist attempt counter to EEPROM");
    }
}

static void handle(const gate_out_t *o)
{
    if (o->submitted) {
        /* Result code and slot id only. The typed code never reaches
         * this layer, so it cannot end up in a log. */
        ESP_LOGI(TAG, "attempt: result=%d id=%s", (int)o->result,
                 o->result == AC_GRANTED ? o->matched_id : "-");

        /* The trail gets the same two facts the log line does and no
         * more: a result and a backend id. A denial against an unknown
         * hash has nothing to attribute, and never will have. */
        log_client_record(o->result == AC_GRANTED ? LOG_EV_GRANTED : LOG_EV_DENIED,
                          (uint8_t)o->result, o->result == AC_GRANTED ? o->matched_id : NULL);

        /* The attempt that arms the lockout is itself an ordinary
         * denial, so the lockout gets a record of its own: "the keypad
         * closed itself at 01:46" is the line someone reading the trail
         * is actually looking for. Keyed on the deadline changing, so a
         * denial during a lockout does not record it a second time. */
        if (s_access.lockout_until != 0 && s_access.lockout_until != s_lockout_seen) {
            log_client_record(LOG_EV_LOCKOUT, 0, NULL);
        }
        s_lockout_seen = s_access.lockout_until;
    }
    if (o->open_lock && !lock_driver_open()) {
        ESP_LOGW(TAG, "grant ignored: lock pulse or cooldown in flight");
    }
    if (o->persist_attempts) {
        persist_attempts();
    }
}

/* ------------------------------------------------------ gate_app.h */

void gate_app_lock(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}
static uint32_t app_now_ms(void)
{
    return now_pair().ms;
}
void gate_app_unlock(void)
{
    xSemaphoreGive(s_mutex);
}
ac_ctx_t *gate_app_access(void)
{
    return &s_access;
}

void gate_app_set_clock_trusted(bool trusted)
{
    s_access.clock_trusted = trusted;
    ui_set_clock_trusted(&s_ui, trusted);
}

void gate_app_hash(const char *code, uint8_t out[AC_HASH_LEN])
{
    hash_code(code, out, NULL);
}

void gate_app_show_border(uint32_t duration_ms)
{
    s_border_until_ms = now_ms() + duration_ms;
}

i2c_master_bus_handle_t gate_app_bus(void)
{
    return s_bus;
}

/* ------------------------------------------------------------ boot */

static bool boot_clock(i2c_master_bus_handle_t bus)
{
    if (rtc_ds3231_init(bus) != ESP_OK) {
        ESP_LOGE(TAG, "RTC init failed: running without trusted time");
        return false;
    }
    int64_t epoch;
    if (rtc_ds3231_get_time(&epoch) != ESP_OK) {
        return false;
    }
    struct timeval tv = {.tv_sec = (time_t)epoch, .tv_usec = 0};
    settimeofday(&tv, NULL);
    return true;
}

static void boot_persist(i2c_master_bus_handle_t bus)
{
    if (persist_init(bus, PERSIST_AT24C32_ADDR) != ESP_OK) {
        /* Fail open on the counter, not on the lock: codes still need a
         * trusted clock and a matching hash. What is lost is protection
         * against brute force across a power cut, so say so loudly. */
        ESP_LOGE(TAG, "EEPROM unavailable: attempt counter will not survive a reboot");
        s_boot_count = 1;
        return;
    }
    pr_state_t p;
    if (persist_load(&p)) {
        ac_restore_attempts(&s_access, p.attempts, (int64_t)p.lockout_until);
        s_lockout_seen = s_access.lockout_until;
        s_boot_count = p.boot_count + 1;
        ESP_LOGI(TAG, "restored %u failed attempts, boot #%u", (unsigned)p.attempts,
                 (unsigned)s_boot_count);
    } else {
        s_boot_count = 1;
    }
    persist_codes_load(&s_access);
    persist_attempts(); /* records the boot count */
}

static const char *reset_reason_text(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
        return "power-on";
    case ESP_RST_SW:
        return "software restart";
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
        return "interrupt watchdog";
    case ESP_RST_TASK_WDT:
        return "task watchdog";
    case ESP_RST_WDT:
        return "another watchdog";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_DEEPSLEEP:
        return "deep sleep";
    case ESP_RST_EXT:
        return "external reset";
    case ESP_RST_USB:
        return "USB peripheral";
    case ESP_RST_JTAG:
        return "JTAG";
    case ESP_RST_SDIO:
        return "SDIO";
    case ESP_RST_EFUSE:
        return "efuse error";
    case ESP_RST_PWR_GLITCH:
        return "power glitch";
    case ESP_RST_CPU_LOCKUP:
        return "CPU lockup";
    default:
        return "unknown";
    }
}

/* A production image starts with every tag at WARN, so this list is the
 * whole of what a door will say. tools/check_log_tags.sh fails CI if a
 * component's tag is missing from it, because a subsystem that goes
 * quiet on a door goes quiet in a way nobody notices. */
static void apply_log_policy(void)
{
    static const char *const OURS[] = {
        /* log-allowlist:begin */
        "app",  "guard",   "lock",     "keypad",    "rtc",      "persist",
        "oled", "led",     "net",      "sync",      "tg",       "trail",
        "prov", "prov.ap", "prov.dns", "prov.http", "prov.nvs",
        /* log-allowlist:end */
    };
    for (size_t i = 0; i < sizeof(OURS) / sizeof(OURS[0]); i++) {
        esp_log_level_set(OURS[i], ESP_LOG_INFO);
    }

    /* Both builds, and this one is not about noise. The bot token is
     * inside the request URL - api.telegram.org/bot<TOKEN>/getUpdates -
     * and an HTTP client turned up to DEBUG prints the URL it is
     * fetching. tg_client never logs it; the layer underneath would. */
    esp_log_level_set("esp_http_client", ESP_LOG_WARN);

    /* Both builds. One line per long poll, every 53 seconds, forever:
     * about 1,600 a day saying a certificate chain verified exactly as
     * it did the time before. It would bury whatever went wrong. */
    esp_log_level_set("esp-x509-crt-bundle", ESP_LOG_WARN);
}

void app_main(void)
{
    apply_log_policy();

    const esp_app_desc_t *desc = esp_app_get_description();
    ESP_LOGI(TAG, "portao-firmware %s, reset: %s, heap=%lu", desc->version,
             reset_reason_text(), (unsigned long)esp_get_free_heap_size());

    s_mutex = xSemaphoreCreateMutex();

    _Static_assert(sizeof(GATE_DEVICE_SALT) - 1 <= sizeof(s_salt),
                   "GATE_DEVICE_SALT does not fit s_salt");
    s_salt_len = sizeof(GATE_DEVICE_SALT) - 1;
    memcpy(s_salt, GATE_DEVICE_SALT, s_salt_len);

    /* Every build: a door with the example password is not a door. */
    gate_guard_check();

#if CONFIG_GATE_DEV_CONSOLE
    ESP_LOGW(TAG, "**************************************************************");
    ESP_LOGW(TAG, "* DEVELOPMENT BUILD: the dev console is enabled, which can   *");
    ESP_LOGW(TAG, "* mint codes and prints them in plaintext.                   *");
    ESP_LOGW(TAG, "**************************************************************");
#endif

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &s_bus));
    i2c_master_bus_handle_t bus = s_bus;

    ac_init(&s_access, CONFIG_GATE_MAX_FAILED_ATTEMPTS, CONFIG_GATE_LOCKOUT_SECONDS);
    bool clock_ok = boot_clock(bus);
    boot_persist(bus);

    ui_init(&s_ui);
    gate_app_set_clock_trusted(clock_ok);
    gate_init(&s_gate, &s_access, &s_ui, hash_code, NULL);
    ESP_LOGI(TAG, "clock %s", clock_ok ? "trusted" : "UNTRUSTED: all codes refused");

    /* Clear the panel's RAM before turning it off, so the first time
     * it lights it shows our frame rather than power-on noise. */
    ssd1306_config_t oled_cfg = SSD1306_DEFAULT_CONFIG();
    bool oled_ok = (ssd1306_init(bus, &oled_cfg) == ESP_OK);
    static oled_fb_t fb; /* 1 KB: .bss, not the main task stack */
    if (oled_ok) {
        oled_fb_clear(&fb);
        ssd1306_flush(&fb);
        ssd1306_power(false);
    } else {
        ESP_LOGE(TAG, "OLED not responding: the gate works, but blind");
    }

    lock_driver_config_t lock_cfg = LOCK_DRIVER_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(lock_driver_init(&lock_cfg));

    keypad_config_t kp_cfg = KEYPAD_DEFAULT_CONFIG();
    QueueHandle_t keys;
    ESP_ERROR_CHECK(keypad_start(&kp_cfg, &keys));

    /* The radio stays off until someone holds the button (ADR 0006). */
    const wifi_prov_config_t prov_cfg = {
        .button_gpio = PIN_PROV_BUTTON,
        .ap_password = PROV_AP_PASSWORD,
        .admin_user = ADMIN_USERNAME,
        .admin_password = ADMIN_PASSWORD,
    };
    ESP_ERROR_CHECK(wifi_prov_init(&prov_cfg));
    ESP_ERROR_CHECK(net_link_init(on_network_time));
    net_link_sta_start(); /* ESP_ERR_NOT_FOUND is normal: not provisioned yet */

    const sync_client_config_t sync_cfg = {
        .url = SYNC_URL,
        .gate_id = SYNC_GATE_ID,
        .delivery_key = SYNC_DELIVERY_KEY,
        .lock = gate_app_lock,
        .unlock = gate_app_unlock,
        .online = net_link_sta_connected,
        .now_ms = app_now_ms,
    };

    sync_client_init(&sync_cfg, &s_sync);

    sync_client_start(&s_sync, &s_access);

    const tg_client_config_t tg_cfg = {
        .bot_token = TG_BOT_TOKEN,
        .delivery_key = SYNC_DELIVERY_KEY, /* one key, two transports */
        .lock = gate_app_lock,
        .unlock = gate_app_unlock,
        .online = net_link_sta_connected,
        .now_ms = now_ms,
    };
    if (tg_client_init(&tg_cfg) == ESP_OK) {
        tg_client_start(&s_access);
    }

    const log_client_config_t log_cfg = {
        .url = GATE_LOG_URL,
        .gate_id = SYNC_GATE_ID,
        .delivery_key = SYNC_DELIVERY_KEY,
        .online = net_link_sta_connected,
        .now_ms = now_ms,
        .now_epoch = app_now_epoch,
        .clock_trusted = app_clock_trusted,
    };
    if (log_client_init(&log_cfg) == ESP_OK) {
        /* The first record of every boot. The reset reason is the one
         * fact a gate on a wall cannot tell you any other way, and it
         * matters more now that ESP_TASK_WDT_PANIC means a hang
         * actually reboots. */
        log_client_record(LOG_EV_BOOT, (uint8_t)esp_reset_reason(), NULL);
        log_client_start();
    }

    dev_console_start();

    status_led_init(PIN_STATUS_LED); /* not fatal if it fails */

    /* A hung loop must reboot rather than sit with the coil in an
     * unknown state (ADR 0003). */
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    bool panel_on = false;
    TickType_t last_wake = xTaskGetTickCount();
    /* pdMS_TO_TICKS rounds down; a zero delay asserts in FreeRTOS. */
    TickType_t period = pdMS_TO_TICKS(LOOP_PERIOD_MS);
    if (period == 0) {
        period = 1;
    }

    for (;;) {

        esp_task_wdt_reset();

        gate_app_lock();
        ui_now_t now = now_pair();

        kp_event_t ev;
        while (xQueueReceive(keys, &ev, 0) == pdTRUE) {
            gate_out_t o = (ev.type == KP_EV_LONG_PRESS) ? gate_on_long_press(&s_gate, now)
                                                         : gate_on_key(&s_gate, ev.key, now);
            handle(&o);
        }
        gate_out_t t = gate_tick(&s_gate, now);
        handle(&t);

        lock_driver_tick();

        switch (wifi_prov_tick(now.ms)) {
        case WIFI_PROV_EVT_CLOSED: {
            /* Trigger one of three: the session ended, so every code it
             * created goes with it (ADR 0006). */
            int n = ac_revoke_transient(&s_access);
            if (n > 0) {
                ESP_LOGI(TAG, "portal closed: %d dev code(s) revoked", n);
            }
            /* Every open gets a close, whether or not it left codes
             * behind; otherwise the trail shows a portal that never
             * shut. */
            log_client_record(LOG_EV_SESSION_CLOSE, 0, NULL);
            break;
        }
        case WIFI_PROV_EVT_OPENED:
            /* The one way in that is not a code, so exactly the thing
             * an audit trail should carry. */
            log_client_record(LOG_EV_SESSION_OPEN, 0, NULL);
            break;
        case WIFI_PROV_EVT_NONE:
        default:
            break;
        }

        net_link_tick(now.ms);

        const led_inputs_t led = {
            .online = net_link_sta_connected(),
            .sync_stale = sync_is_stale(&s_sync, now.ms),
            .portal_open = wifi_prov_is_open(),
            .clock_trusted = s_access.clock_trusted,
        };
        status_led_tick(&led, now.ms);

        ui_render_t r = ui_render(&s_ui, &s_access, now);
        gate_app_unlock();

        if (oled_ok) {
            bool want_on = r.panel_on;
            if ((int32_t)(s_border_until_ms - now.ms) > 0) {
                oled_fb_clear(&fb);
                oled_fb_border(&fb);
                want_on = true;
            } else {
                oled_compose(&fb, &r);
            }

            if (want_on) {
                /* Frame first, then power: never light the panel with a
                 * stale frame from the last interaction. */
                if (ssd1306_flush(&fb) != ESP_OK) {
                    ssd1306_invalidate();
                }
                if (!panel_on && ssd1306_power(true) == ESP_OK) {
                    panel_on = true;
                }
            } else if (panel_on && ssd1306_power(false) == ESP_OK) {
                panel_on = false;
            }
        }

        vTaskDelayUntil(&last_wake, period);
    }
}
