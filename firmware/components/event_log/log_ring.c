#include "log_ring.h"

#include <string.h>

bool log_ring_scan(const uint8_t *image, size_t slots, log_scan_t *out)
{
    log_scan_t s = {.slot = -1, .newest_seq = 0, .oldest_seq = 0, .count = 0};

    for (size_t i = 0; i < slots; i++) {
        log_rec_t r;
        if (!log_rec_decode(&image[i * LOG_REC_SIZE], &r)) {
            continue;
        }
        s.count++;
        if (s.slot < 0 || r.seq > s.newest_seq) {
            s.slot = (int)i;
            s.newest_seq = r.seq;
        }
        if (s.oldest_seq == 0 || r.seq < s.oldest_seq) {
            s.oldest_seq = r.seq;
        }
    }

    if (out != NULL) {
        *out = s;
    }
    return s.slot >= 0;
}

uint32_t log_ring_next_seq(const log_scan_t *s, uint32_t last_acked)
{
    uint32_t high = s->newest_seq;
    if (last_acked > high) {
        high = last_acked;
    }
    return high + 1;
}

int log_ring_next_slot(const log_scan_t *s, size_t slots)
{
    if (slots == 0) {
        return -1;
    }
    if (s->slot < 0) {
        return 0;
    }
    return (int)((size_t)(s->slot + 1) % slots);
}

uint32_t log_ring_dropped(const log_scan_t *s, uint32_t last_acked)
{
    if (s->oldest_seq == 0) {
        return 0; /* nothing on the chip: nothing was overwritten */
    }
    if (s->oldest_seq <= last_acked + 1) {
        return 0; /* the chain is unbroken */
    }
    return s->oldest_seq - last_acked - 1;
}

size_t log_ring_collect(const uint8_t *image, size_t slots, uint32_t last_acked,
                        log_rec_t *out, size_t max)
{
    if (out == NULL || max == 0) {
        return 0;
    }

    size_t n = 0;
    for (size_t i = 0; i < slots; i++) {
        log_rec_t r;
        if (!log_rec_decode(&image[i * LOG_REC_SIZE], &r)) {
            continue;
        }
        if (r.seq <= last_acked) {
            continue;
        }

        /* Insertion sort by seq. The ring wraps, so slot order is not
         * sequence order, and `max` is small enough that anything
         * cleverer would cost more to read than it saves. */
        size_t at = n;
        while (at > 0 && out[at - 1].seq > r.seq) {
            at--;
        }

        if (n < max) {
            memmove(&out[at + 1], &out[at], (n - at) * sizeof(*out));
            out[at] = r;
            n++;
        } else if (at < max) {
            /* Full, and this record belongs before the newest one we
             * are holding: drop that one. Sending the oldest first is
             * what makes the backend's acknowledgement mean what it
             * says. */
            memmove(&out[at + 1], &out[at], (max - at - 1) * sizeof(*out));
            out[at] = r;
        }
    }
    return n;
}
