#include "log_client.h"

#include <stdio.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "log_proto.h"
#include "log_ring.h"
#include "mbedtls/md.h"
#include "nvs.h"
#include "persist_store.h"

static const char *TAG = "trail";

#define NVS_NS "gate_log"
#define NVS_KEY_ACKED "acked"

/* Below tg (3) and sync (4), above the main loop (1). Nothing here is
 * on the path to opening a gate, so it yields to everything that is. */
#define TASK_PRIO 2
#define TASK_STACK 8192

#define TICK_MS 60000

/* While offline, how often to look again. Reading the flag is free,
 * and it is what makes a gate back from a power cut send its backlog
 * seconds after the station comes up rather than a minute later. */
#define OFFLINE_RECHECK_MS 2000
#define HTTP_TIMEOUT_MS 15000

/* The ring, mirrored in RAM. 1408 bytes to avoid re-reading the chip
 * on every upload; the EEPROM is written through on each append and
 * is the authority after a reboot. */
static uint8_t s_image[LOG_REGION_LEN];

static log_client_config_t s_cfg;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static uint8_t s_key[32];
static bool s_key_ok;
static uint32_t s_acked;
static bool s_ready;

static log_client_status_t s_status;

/* ------------------------------------------------------------------ */

static bool hex_to_key(const char *hex)
{
    if (hex == NULL) {
        return false;
    }
    for (int i = 0; i < 32; i++) {
        uint8_t byte = 0;
        for (int n = 0; n < 2; n++) {
            char c = hex[i * 2 + n];
            uint8_t d;
            if (c >= '0' && c <= '9') {
                d = (uint8_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (uint8_t)(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                d = (uint8_t)(c - 'A' + 10);
            } else {
                return false;
            }
            byte = (uint8_t)((byte << 4) | d);
        }
        s_key[i] = byte;
    }
    return hex[64] == '\0';
}

/* The MAC log_proto asks for, kept here so the protocol stays pure and
 * host-testable. Same shape as sync_client's. */
static bool compute_mac(const char *region, size_t len, char out_hex[LOG_MAC_HEX_LEN + 1],
                        void *user)
{
    (void)user;
    if (!s_key_ok) {
        return false;
    }
    uint8_t digest[32];
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (md == NULL) {
        return false;
    }
    if (mbedtls_md_hmac(md, s_key, sizeof(s_key), (const unsigned char *)region, len,
                        digest) != 0) {
        return false;
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2] = hex[digest[i] >> 4];
        out_hex[i * 2 + 1] = hex[digest[i] & 0x0F];
    }
    out_hex[LOG_MAC_HEX_LEN] = '\0';
    return true;
}

static void save_acked(uint32_t seq)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "could not persist the acknowledgement; events may be re-sent");
        return;
    }
    nvs_set_u32(h, NVS_KEY_ACKED, seq);
    nvs_commit(h);
    nvs_close(h);
}

static uint32_t load_acked(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    uint32_t v = 0;
    if (nvs_get_u32(h, NVS_KEY_ACKED, &v) != ESP_OK) {
        v = 0;
    }
    nvs_close(h);
    return v;
}

/* ------------------------------------------------------------------ */

esp_err_t log_client_init(const log_client_config_t *cfg)
{
    if (cfg == NULL || cfg->gate_id == NULL || cfg->now_epoch == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_cfg = *cfg;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_key_ok = hex_to_key(cfg->delivery_key);
    s_acked = load_acked();

    /* Read the region in page-sized pieces: persist_raw_read takes the
     * same bound as a write, and one call per page keeps this honest
     * about the chip rather than about the driver. */
    memset(s_image, 0xFF, sizeof(s_image));
    for (size_t off = 0; off < LOG_REGION_LEN; off += 32) {
        esp_err_t err = persist_raw_read((uint16_t)(LOG_REGION_BASE + off), &s_image[off], 32);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "EEPROM read failed at 0x%03x: %s",
                     (unsigned)(LOG_REGION_BASE + off), esp_err_to_name(err));
            /* A region we could not read is a region we must not
             * append into: the scan would miss records and reuse their
             * sequence numbers. */
            return err;
        }
    }

    log_scan_t s;
    log_ring_scan(s_image, LOG_SLOTS, &s);
    s_ready = true;

    ESP_LOGI(TAG, "trail holds %u of %u event(s), newest %u, acknowledged %u",
             (unsigned)s.count, (unsigned)LOG_SLOTS, (unsigned)s.newest_seq,
             (unsigned)s_acked);

    uint32_t lost = log_ring_dropped(&s, s_acked);
    if (lost > 0) {
        ESP_LOGW(TAG, "%u event(s) were overwritten before they could be sent",
                 (unsigned)lost);
    }
    return ESP_OK;
}

void log_client_record(log_event_t event, uint8_t result, const char *code_id)
{
    if (!s_ready) {
        return;
    }

    log_rec_t r = {
        .event = (uint8_t)event,
        .result = result,
        .code_id = 0,
        .flags = 0,
    };

    int64_t now = s_cfg.now_epoch();
    r.ts = (now > 0) ? (uint32_t)now : 0;
    if (s_cfg.clock_trusted != NULL && s_cfg.clock_trusted()) {
        r.flags |= LOG_FLAG_CLOCK_TRUSTED;
    }
    if (code_id != NULL && log_id_parse(code_id, &r.code_id)) {
        r.flags |= LOG_FLAG_HAS_CODE;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGW(TAG, "could not record a %s event: the trail was busy",
                 log_event_name((uint8_t)event));
        return;
    }

    log_scan_t s;
    log_ring_scan(s_image, LOG_SLOTS, &s);
    int slot = log_ring_next_slot(&s, LOG_SLOTS);
    r.seq = log_ring_next_seq(&s, s_acked);

    uint8_t img[LOG_REC_SIZE];
    log_rec_encode(img, &r);

    /* EEPROM first, RAM second. A power cut between the two costs a
     * record the mirror does not know about until the next boot, which
     * the scan then finds. The other order would lose it for good. */
    esp_err_t err = persist_raw_write(
        (uint16_t)(LOG_REGION_BASE + (size_t)slot * LOG_REC_SIZE), img, LOG_REC_SIZE);
    if (err == ESP_OK) {
        memcpy(&s_image[(size_t)slot * LOG_REC_SIZE], img, LOG_REC_SIZE);
    } else {
        ESP_LOGW(TAG, "could not write event %u: %s", (unsigned)r.seq, esp_err_to_name(err));
    }

    xSemaphoreGive(s_lock);

    if (err == ESP_OK && s_task != NULL) {
        xTaskNotifyGive(s_task); /* a door event is worth sending now */
    }
}

/* ------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} resp_t;

static esp_err_t on_http_event(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA) {
        return ESP_OK;
    }
    resp_t *r = (resp_t *)evt->user_data;
    if (r == NULL) {
        return ESP_OK;
    }
    size_t room = (r->cap - 1 > r->len) ? (r->cap - 1 - r->len) : 0;
    size_t take = ((size_t)evt->data_len < room) ? (size_t)evt->data_len : room;
    if (take > 0) {
        memcpy(&r->buf[r->len], evt->data, take);
        r->len += take;
        r->buf[r->len] = '\0';
    }
    return ESP_OK;
}

static void note_error(const char *what)
{
    s_status.last_upload_ok = false;
    strncpy(s_status.last_error, what, sizeof(s_status.last_error) - 1);
    s_status.last_error[sizeof(s_status.last_error) - 1] = '\0';
}

/* One attempt. Returns true when the backend acknowledged something. */
static bool upload_once(void)
{
    static char body[LOG_BATCH_MAX];
    static char reply[LOG_ACK_MAX];
    log_rec_t recs[LOG_BATCH_RECORDS];

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(2000)) != pdTRUE) {
        return false;
    }
    log_scan_t scan;
    log_ring_scan(s_image, LOG_SLOTS, &scan);
    size_t n = log_ring_collect(s_image, LOG_SLOTS, s_acked, recs, LOG_BATCH_RECORDS);
    uint32_t dropped = log_ring_dropped(&scan, s_acked);
    xSemaphoreGive(s_lock);

    if (n == 0 && dropped == 0) {
        return false; /* nothing to say */
    }

    int len = log_build_batch(body, sizeof(body), s_cfg.gate_id, dropped, recs, n, compute_mac,
                              NULL);
    if (len < 0) {
        ESP_LOGE(TAG, "could not build a batch of %u event(s)", (unsigned)n);
        note_error("batch would not build");
        return false;
    }

    resp_t r = {.buf = reply, .cap = sizeof(reply), .len = 0};
    reply[0] = '\0';

    esp_http_client_config_t http = {
        .url = s_cfg.url,
        .method = HTTP_METHOD_POST,
        .event_handler = on_http_event,
        .user_data = &r,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http);
    if (client == NULL) {
        note_error("no http client");
        return false;
    }

    esp_http_client_set_header(client, "Content-Type", "text/plain");
    esp_http_client_set_post_field(client, body, len);

    bool acked_something = false;
    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "upload failed: %s", esp_err_to_name(err));
        note_error(esp_err_to_name(err));
    } else if (status != 200) {
        ESP_LOGW(TAG, "upload refused: HTTP %d", status);
        /* 403 is a signature the backend would not accept, which no
         * amount of retrying fixes. Said plainly once per attempt
         * rather than hidden in a status code. */
        if (status == 403) {
            ESP_LOGE(TAG, "the backend rejected our signature; check the delivery key");
        }
        char what[24];
        snprintf(what, sizeof(what), "HTTP %d", status);
        note_error(what);
    } else {
        uint32_t acked = 0;
        log_ack_result_t ar = log_parse_ack(reply, s_cfg.gate_id, compute_mac, NULL, &acked);
        if (ar != LOG_ACK_OK) {
            /* An acknowledgement we cannot authenticate is not an
             * acknowledgement. Forgetting events on its say-so is
             * exactly what signing it prevents. */
            ESP_LOGW(TAG, "acknowledgement refused: %s", log_ack_text(ar));
            note_error(log_ack_text(ar));
        } else if (acked > s_acked) {
            s_acked = acked;
            save_acked(s_acked);
            s_status.last_upload_ok = true;
            s_status.last_error[0] = '\0';
            acked_something = true;
            ESP_LOGI(TAG, "%u event(s) sent, acknowledged to %u", (unsigned)n,
                     (unsigned)acked);
        } else {
            s_status.last_upload_ok = true;
            s_status.last_error[0] = '\0';
            ESP_LOGI(TAG, "nothing new acknowledged (at %u)", (unsigned)acked);
        }
    }

    s_status.last_upload_ms = s_cfg.now_ms ? s_cfg.now_ms() : 0;
    esp_http_client_cleanup(client);
    return acked_something;
}

static void log_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "courier started; events reach the backend without the main loop");

    for (;;) {
        /* Woken by a door event, or by the tick when nothing happens.
         * The boot record is written before this task exists, so its
         * wake-up is lost; the short offline recheck is what sends it. */
        bool online = s_cfg.online == NULL || s_cfg.online();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(online ? TICK_MS : OFFLINE_RECHECK_MS));

        if (s_cfg.online != NULL && !s_cfg.online()) {
            continue;
        }

        /* Drain in batches rather than one per tick: a gate that has
         * been offline for a day should catch up in a minute, not in
         * an hour and a half. */
        for (int i = 0; i < 8; i++) {
            if (!upload_once()) {
                break;
            }
        }

        static bool reported;
        if (!reported) {
            reported = true;
            ESP_LOGI(TAG, "log task stack: %u byte(s) unused of %d",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL), TASK_STACK);
        }
    }
}

esp_err_t log_client_start(void)
{
    if (!s_ready) {
        ESP_LOGW(TAG, "courier off: the trail was not readable at boot");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_key_ok) {
        ESP_LOGW(TAG, "courier off: no usable delivery key");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cfg.url == NULL || s_cfg.url[0] == '\0' || strstr(s_cfg.url, "CHANGE_ME")) {
        ESP_LOGW(TAG, "courier off: no upload URL, so events stay on the chip");
        return ESP_ERR_INVALID_STATE;
    }

    if (xTaskCreate(log_task, "gate_log", TASK_STACK, NULL, TASK_PRIO, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "could not start the courier");
        return ESP_ERR_NO_MEM;
    }
    /* Whatever was recorded before the task existed - the boot record
     * at least - gets a first pass now rather than at the first tick. */
    xTaskNotifyGive(s_task);
    return ESP_OK;
}

void log_client_flush(void)
{
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void log_client_status(log_client_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));

    /* No lock means init never got that far, and taking a NULL mutex
     * asserts: the one console command for a broken trail would then
     * reboot the gate it was meant to diagnose. */
    if (s_lock == NULL) {
        strncpy(out->last_error, "trail not initialised", sizeof(out->last_error) - 1);
        return;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return;
    }
    log_scan_t s;
    log_ring_scan(s_image, LOG_SLOTS, &s);

    log_rec_t tmp[LOG_BATCH_RECORDS];
    size_t pending = log_ring_collect(s_image, LOG_SLOTS, s_acked, tmp, LOG_BATCH_RECORDS);

    out->newest_seq = s.newest_seq;
    out->oldest_seq = s.oldest_seq;
    out->last_acked = s_acked;
    out->dropped = log_ring_dropped(&s, s_acked);
    out->held = s.count;
    /* Capped at a batch: the exact backlog beyond that is not worth a
     * second pass over the ring to report. */
    out->unacked = pending;
    out->last_upload_ms = s_status.last_upload_ms;
    out->last_upload_ok = s_status.last_upload_ok;
    memcpy(out->last_error, s_status.last_error, sizeof(out->last_error));

    xSemaphoreGive(s_lock);
}
