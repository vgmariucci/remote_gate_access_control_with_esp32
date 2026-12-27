#include "log_proto.h"

#include <string.h>

/* A small bounded writer. No snprintf: the format strings would be the
 * only thing in this component that could misbehave at runtime, and
 * decimal is not hard. */
typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflowed;
} writer_t;

static void w_text(writer_t *w, const char *s)
{
    size_t n = strlen(s);
    if (w->overflowed || w->len + n + 1 > w->cap) {
        w->overflowed = true;
        return;
    }
    memcpy(&w->buf[w->len], s, n);
    w->len += n;
    w->buf[w->len] = '\0';
}

static void w_u32(writer_t *w, uint32_t v)
{
    char tmp[11];
    int i = (int)sizeof(tmp);
    tmp[--i] = '\0';
    if (v == 0) {
        tmp[--i] = '0';
    }
    while (v > 0) {
        tmp[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    w_text(w, &tmp[i]);
}

/* Exactly eight lowercase hex, or nothing: the same rule the backend
 * and ac_id_is_dev apply. */
static bool gate_id_ok(const char *id)
{
    if (id == NULL) {
        return false;
    }
    size_t n = strlen(id);
    return n > 0 && n < LOG_GATE_ID_MAX;
}

int log_build_batch(char *out, size_t cap, const char *gate_id, uint32_t dropped,
                    const log_rec_t *recs, size_t n, log_mac_fn mac, void *user)
{
    if (out == NULL || cap == 0 || !gate_id_ok(gate_id) || mac == NULL) {
        return -1;
    }
    if (n > 0 && recs == NULL) {
        return -1;
    }

    writer_t w = {.buf = out, .cap = cap, .len = 0, .overflowed = false};

    w_text(&w, "portao-log v1\ngate ");
    w_text(&w, gate_id);
    w_text(&w, "\ndropped ");
    w_u32(&w, dropped);
    w_text(&w, "\n");

    for (size_t i = 0; i < n; i++) {
        const log_rec_t *r = &recs[i];
        const char *name = log_event_name(r->event);
        if (name == NULL) {
            return -1; /* the backend refuses the batch over one of these */
        }

        w_text(&w, "event ");
        w_u32(&w, r->seq);
        w_text(&w, " ");
        w_u32(&w, r->ts);
        w_text(&w, " ");
        w_text(&w, name);
        w_text(&w, " ");

        /* A denial that does not say why is refused at the far end, so
         * it is refused here, where the log entry still exists. */
        if (r->event == LOG_EV_DENIED) {
            w_u32(&w, r->result);
        } else if (r->event == LOG_EV_BOOT) {
            w_u32(&w, r->result);
        } else {
            w_text(&w, "-");
        }

        w_text(&w, " ");
        if (r->flags & LOG_FLAG_HAS_CODE) {
            char id[9];
            log_id_format(r->code_id, id);
            w_text(&w, id);
        } else {
            w_text(&w, "-");
        }

        w_text(&w, " ");
        /* The version nibble is this chip's business, not the
         * backend's. */
        w_u32(&w, (uint32_t)(r->flags & LOG_FLAG_MASK));
        w_text(&w, "\n");
    }

    w_text(&w, "end\n");
    if (w.overflowed) {
        return -1;
    }

    char hex[LOG_MAC_HEX_LEN + 1];
    if (!mac(out, w.len, hex, user)) {
        return -1;
    }

    w_text(&w, "mac ");
    w_text(&w, hex);
    w_text(&w, "\n");
    if (w.overflowed) {
        return -1;
    }
    return (int)w.len;
}

/* ------------------------------------------------------------------ */

static bool line_is(const char *p, size_t len, const char *want)
{
    size_t n = strlen(want);
    return len == n && memcmp(p, want, n) == 0;
}

/* Decimal only: no sign, no spaces, no overflow. */
static bool parse_u32(const char *p, size_t len, uint32_t *out)
{
    if (len == 0 || len > 10) {
        return false;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return false;
        }
        v = v * 10 + (uint64_t)(p[i] - '0');
        if (v > 0xFFFFFFFFull) {
            return false;
        }
    }
    *out = (uint32_t)v;
    return true;
}

log_ack_result_t log_parse_ack(const char *body, const char *gate_id, log_mac_fn mac,
                               void *user, uint32_t *out_acked)
{
    if (body == NULL || !gate_id_ok(gate_id) || mac == NULL) {
        return LOG_ACK_FORMAT;
    }

    /* Bounded length by hand: strnlen is POSIX, and this file is C99
     * so that it builds the same on the host and on the target. */
    size_t total = 0;
    while (total <= LOG_ACK_MAX && body[total] != '\0') {
        total++;
    }
    if (total == 0 || total > LOG_ACK_MAX) {
        return LOG_ACK_FORMAT;
    }

    /* Find "\nmac " - the signed region is everything before it, up to
     * and including the newline that ends "end". */
    const char *m = NULL;
    for (const char *p = body; (p = strstr(p, "\nmac ")) != NULL; p++) {
        m = p; /* the last one: a MAC line cannot contain another */
    }
    if (m == NULL) {
        return LOG_ACK_FORMAT;
    }

    size_t signed_len = (size_t)(m - body) + 1; /* include the '\n' */
    if (signed_len < 5 || memcmp(&body[signed_len - 5], "\nend\n", 5) != 0) {
        /* Either there is no terminator or something follows it. Both
         * mean the body is not the one that was signed. */
        if (signed_len == 4 && memcmp(body, "end\n", 4) == 0) {
            return LOG_ACK_FORMAT;
        }
        return LOG_ACK_TRUNCATED;
    }

    const char *hex = m + 5;
    size_t hex_len = strlen(hex);
    while (hex_len > 0 && (hex[hex_len - 1] == '\n' || hex[hex_len - 1] == '\r')) {
        hex_len--;
    }
    if (hex_len != LOG_MAC_HEX_LEN) {
        return LOG_ACK_FORMAT;
    }

    char ours[LOG_MAC_HEX_LEN + 1];
    if (!mac(body, signed_len, ours, user)) {
        return LOG_ACK_MAC;
    }
    /* Length is fixed and known, so a constant-time compare costs one
     * loop and removes the question entirely. */
    unsigned diff = 0;
    for (size_t i = 0; i < LOG_MAC_HEX_LEN; i++) {
        diff |= (unsigned)(ours[i] ^ hex[i]);
    }
    if (diff != 0) {
        return LOG_ACK_MAC;
    }

    /* Authenticated. Only now are the fields worth reading. */
    bool seen_gate = false, seen_acked = false;
    uint32_t acked = 0;

    const char *p = body;
    const char *stop = body + signed_len;
    bool first = true;

    while (p < stop) {
        const char *nl = memchr(p, '\n', (size_t)(stop - p));
        if (nl == NULL) {
            return LOG_ACK_FORMAT;
        }
        size_t len = (size_t)(nl - p);

        if (first) {
            if (!line_is(p, len, "portao-ack v1")) {
                return LOG_ACK_VERSION;
            }
            first = false;
        } else if (len > 5 && memcmp(p, "gate ", 5) == 0) {
            size_t glen = len - 5;
            if (glen != strlen(gate_id) || memcmp(p + 5, gate_id, glen) != 0) {
                return LOG_ACK_GATE;
            }
            seen_gate = true;
        } else if (len > 6 && memcmp(p, "acked ", 6) == 0) {
            if (!parse_u32(p + 6, len - 6, &acked)) {
                return LOG_ACK_FORMAT;
            }
            seen_acked = true;
        } else if (line_is(p, len, "end")) {
            break;
        } else {
            return LOG_ACK_FORMAT;
        }

        p = nl + 1;
    }

    if (!seen_gate || !seen_acked) {
        return LOG_ACK_FORMAT;
    }
    if (out_acked != NULL) {
        *out_acked = acked;
    }
    return LOG_ACK_OK;
}

const char *log_ack_text(log_ack_result_t r)
{
    switch (r) {
    case LOG_ACK_OK:
        return "ok";
    case LOG_ACK_FORMAT:
        return "not the right shape";
    case LOG_ACK_VERSION:
        return "a version this build does not speak";
    case LOG_ACK_GATE:
        return "addressed to another gate";
    case LOG_ACK_MAC:
        return "signature does not verify";
    case LOG_ACK_TRUNCATED:
        return "no end marker: the body was cut short";
    default:
        return "unknown";
    }
}
