#include "log_record.h"

#include <string.h>

#define CRC_AT 15

static const char *const EVENT_NAMES[LOG_EV__COUNT] = {
    [LOG_EV_BOOT] = "boot",
    [LOG_EV_GRANTED] = "granted",
    [LOG_EV_DENIED] = "denied",
    [LOG_EV_LOCKOUT] = "lockout",
    [LOG_EV_SESSION_OPEN] = "session_open",
    [LOG_EV_SESSION_CLOSE] = "session_close",
};

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* CRC-8, polynomial 0x07, initialised to 0xFF.
 *
 * Its job is to tell a written slot from a blank or half-written one.
 * Integrity in transit is the MAC's job, and spending more of a
 * sixteen-byte record on duplicating that would buy nothing. */
static uint8_t crc8(const uint8_t *d, size_t n)
{
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= d[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

void log_rec_encode(uint8_t out[LOG_REC_SIZE], const log_rec_t *r)
{
    memset(out, 0, LOG_REC_SIZE);
    put32(&out[0], r->seq);
    put32(&out[4], r->ts);
    out[8] = r->event;
    out[9] = r->result;
    put32(&out[10], r->code_id);
    out[14] = (uint8_t)((r->flags & LOG_FLAG_MASK) | (LOG_VERSION << 4));
    out[CRC_AT] = crc8(out, CRC_AT);
}

bool log_rec_decode(const uint8_t in[LOG_REC_SIZE], log_rec_t *r)
{
    if ((in[14] >> 4) != LOG_VERSION) {
        return false;
    }
    if (crc8(in, CRC_AT) != in[CRC_AT]) {
        return false;
    }
    if (in[8] >= LOG_EV__COUNT) {
        /* A record this build cannot name must not be forwarded: the
         * backend refuses an unknown event type and would reject the
         * whole batch with it. */
        return false;
    }
    if (r != NULL) {
        r->seq = get32(&in[0]);
        r->ts = get32(&in[4]);
        r->event = in[8];
        r->result = in[9];
        r->code_id = get32(&in[10]);
        r->flags = (uint8_t)(in[14] & LOG_FLAG_MASK);
    }
    return true;
}

bool log_id_parse(const char *hex8, uint32_t *out)
{
    if (hex8 == NULL) {
        return false;
    }
    uint32_t v = 0;
    size_t i = 0;
    for (; i < 8; i++) {
        char c = hex8[i];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else {
            return false;
        }
        v = (v << 4) | d;
    }
    if (hex8[i] != '\0') {
        return false; /* longer than eight: not a backend id */
    }
    if (out != NULL) {
        *out = v;
    }
    return true;
}

void log_id_format(uint32_t id, char out[9])
{
    static const char HEX[] = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) {
        out[i] = HEX[id & 0xF];
        id >>= 4;
    }
    out[8] = '\0';
}

const char *log_event_name(uint8_t event)
{
    if (event >= LOG_EV__COUNT) {
        return NULL;
    }
    return EVENT_NAMES[event];
}
