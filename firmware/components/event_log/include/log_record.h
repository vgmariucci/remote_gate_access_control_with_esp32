/*
 * log_record - one interaction event, as sixteen bytes of EEPROM
 * (ADR 0008).
 *
 * Pure C99. Operates on byte images, so every property below is tested
 * on the host with no chip attached - the same arrangement that makes
 * persist_ring testable.
 *
 * The device records what happened at the door and never who was there:
 * a code id, a result and a time. Identity lives in the backend, which
 * is what keeps a box bolted to a wall outside free of guest data.
 *
 * Byte layout, little-endian, written out explicitly so the on-chip
 * format does not depend on compiler struct packing:
 *
 *   0..3   seq        monotonic per gate, never reused
 *   4..7   timestamp  unix seconds, UTC
 *   8      event      log_event_t
 *   9      result     ac_result_t for a denial, esp_reset_reason_t for
 *                     a boot, unused otherwise
 *   10..13 code_id    the eight hex characters packed as 32 bits
 *   14     flags      low nibble: flags; high nibble: format version
 *   15     crc8       over bytes 0..14
 *
 * Sixteen bytes buys two records per 32-byte AT24C32 page, so a write
 * never straddles a page boundary, and 88 of them in the spare region.
 *
 * There is no magic number; the version nibble does that work. A blank
 * chip reads 0xFF everywhere, which is version 15, which is refused.
 */
#ifndef LOG_RECORD_H
#define LOG_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOG_REC_SIZE 16
#define LOG_SLOTS 88
#define LOG_REGION_BASE 0xA80u                    /* persist_store: the spare region */
#define LOG_REGION_LEN (LOG_SLOTS * LOG_REC_SIZE) /* 1408: 0xA80-0xFFF */
#define LOG_VERSION 1

typedef enum {
    LOG_EV_BOOT = 0,     /* result carries the reset reason */
    LOG_EV_GRANTED,      /* code_id says which one */
    LOG_EV_DENIED,       /* result says why */
    LOG_EV_LOCKOUT,      /* the keypad closed itself */
    LOG_EV_SESSION_OPEN, /* console or provisioning portal */
    LOG_EV_SESSION_CLOSE,
    LOG_EV__COUNT
} log_event_t;

/* Low nibble of `flags`. The high nibble is the format version. */
#define LOG_FLAG_CLOCK_TRUSTED 0x01u
#define LOG_FLAG_HAS_CODE 0x02u
#define LOG_FLAG_MASK 0x0Fu

typedef struct {
    uint32_t seq;
    uint32_t ts; /* what the clock said; believe it only with the flag */
    uint8_t event;
    uint8_t result;
    /* The eight hex characters as a number. Zero is a perfectly good
     * id ("00000000"), so presence is carried by a flag rather than by
     * a sentinel value. */
    uint32_t code_id;
    uint8_t flags; /* low nibble only; the version is added on encode */
} log_rec_t;

/* Fills a slot image. */
void log_rec_encode(uint8_t out[LOG_REC_SIZE], const log_rec_t *r);

/* False on an unknown version or a CRC mismatch - which is what a
 * blank slot and a torn write respectively look like. */
bool log_rec_decode(const uint8_t in[LOG_REC_SIZE], log_rec_t *r);

/* "a1b2c3d4" <-> 0xa1b2c3d4. Returns false if the text is not exactly
 * eight lowercase hex characters, which is the only shape a backend id
 * takes (ac_id_is_dev). */
bool log_id_parse(const char *hex8, uint32_t *out);
void log_id_format(uint32_t id, char out[9]);

/* The wire names, matching the backend's accepted set exactly. NULL for
 * an event this build does not know. */
const char *log_event_name(uint8_t event);

#ifdef __cplusplus
}
#endif

#endif /* LOG_RECORD_H */
