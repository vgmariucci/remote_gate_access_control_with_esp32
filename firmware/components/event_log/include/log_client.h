/*
 * log_client - recording events and getting them to the backend
 * (ADR 0008).
 *
 * The thin half. log_record, log_ring and log_proto carry every
 * property worth testing and are pure; this is EEPROM, HTTPS, NVS and
 * a task, which is why it is small and does as little thinking as it
 * can.
 *
 * None of it is on the path to opening a gate. A backend that is down
 * costs retained events and nothing else, until the ring wraps - and
 * then it costs the oldest of them, visibly, because the gap rides on
 * the next upload that succeeds.
 */
#ifndef LOG_CLIENT_H
#define LOG_CLIENT_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "log_record.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* https://<host>/gate/<gate-id>/log - the backend's ingest route.
     * Empty or still holding a placeholder means the courier stays
     * off, loudly, rather than retrying something that cannot work. */
    const char *url;
    const char *gate_id;
    const char *delivery_key; /* 64 hex characters */

    /* Passed in rather than called directly, so this component goes on
     * knowing nothing about main or net_link - the same arrangement
     * sync_client uses. */
    bool (*online)(void);        /* the station has an address */
    uint32_t (*now_ms)(void);    /* same source as the main loop */
    int64_t (*now_epoch)(void);  /* unix seconds, whatever the clock says */
    bool (*clock_trusted)(void); /* whether to believe the above */
} log_client_config_t;

/* Reads the ring from EEPROM and the last acknowledgement from NVS.
 * Safe to call before the network exists. */
esp_err_t log_client_init(const log_client_config_t *cfg);

/* Spawns the uploader. Returns ESP_ERR_INVALID_STATE, having logged
 * why, when there is no usable URL or key: a gate that cannot upload
 * should say so at boot, not look healthy and quietly retain. */
esp_err_t log_client_start(void);

/* Records one event: appends it to the ring in RAM and writes it
 * through to EEPROM.
 *
 * Safe to call from any task. Takes a few milliseconds for the I2C
 * write, which is nothing beside an 800 ms lock pulse, and never waits
 * on the network.
 *
 * `code_id` is eight lowercase hex characters, or NULL when there is
 * nothing to attribute - a denial against an unknown hash has no id,
 * and never will have one. */
void log_client_record(log_event_t event, uint8_t result, const char *code_id);

/* Asks the uploader to go now rather than at its next tick. For the
 * dev console; does not wait for the result. */
void log_client_flush(void);

typedef struct {
    uint32_t newest_seq;
    uint32_t oldest_seq;
    uint32_t last_acked;
    uint32_t dropped; /* gone for good, as far as the backend knows */
    size_t held;      /* valid records on the chip */
    size_t unacked;
    uint32_t last_upload_ms;
    bool last_upload_ok;
    char last_error[48];
} log_client_status_t;

/* For the dev console. A gate whose uploads have been failing for a
 * week looks entirely healthy from the outside, which is the failure
 * this project keeps rediscovering. */
void log_client_status(log_client_status_t *out);

#ifdef __cplusplus
}
#endif

#endif /* LOG_CLIENT_H */
