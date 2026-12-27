/*
 * log_ring - 88 events in the AT24C32's spare region (ADR 0008).
 *
 * Pure C99, over byte images. The ring is scanned at boot rather than
 * tracked by a cursor in NVS, the same choice persist_ring makes and
 * for the same reason: a torn write then leaves a slot that fails its
 * CRC, instead of a cursor that disagrees with the data behind it.
 *
 * Only `last_acked` lives in NVS. It is the one fact that cannot be
 * recovered by looking at the ring, because an acknowledged record is
 * indistinguishable from an unacknowledged one on the chip.
 *
 * Records are written oldest-to-newest around the ring and their
 * sequence numbers only increase, so "which is newest" is a question
 * about sequence numbers rather than about position. That survives a
 * wrap, a torn write and a half-erased chip without special cases.
 */
#ifndef LOG_RING_H
#define LOG_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "log_record.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int slot;            /* index of the newest valid record, -1 when none */
    uint32_t newest_seq; /* 0 when none */
    uint32_t oldest_seq; /* 0 when none */
    size_t count;        /* how many slots hold a valid record */
} log_scan_t;

/* Reads `slots` consecutive record images. Always fills *out; returns
 * false when the ring holds nothing valid, which is what a new device
 * and a wiped chip both look like. */
bool log_ring_scan(const uint8_t *image, size_t slots, log_scan_t *out);

/* The sequence number the next append should carry.
 *
 * Takes last_acked as well as the ring, so that a replaced EEPROM with
 * intact NVS does not restart numbering. Reusing a sequence number
 * would be worse than losing one: the backend's primary key is
 * (gate_id, seq), so the new event would be silently discarded as a
 * duplicate of something unrelated. */
uint32_t log_ring_next_seq(const log_scan_t *s, uint32_t last_acked);

/* Which slot the next append overwrites. */
int log_ring_next_slot(const log_scan_t *s, size_t slots);

/* How many records were overwritten before they could be uploaded.
 *
 * Derived rather than counted: everything between the last acknowledged
 * sequence number and the oldest one still on the chip is gone for
 * good. That needs no counter in NVS, cannot drift from the truth, and
 * reports the same number on a retried upload.
 *
 * The permanent record of a loss is the hole in the sequence numbers at
 * the backend; this is what tells it the hole will never be filled. */
uint32_t log_ring_dropped(const log_scan_t *s, uint32_t last_acked);

/* Collects up to `max` records with seq > last_acked, oldest first.
 *
 * Returns how many were written to `out`. Order matters: the backend
 * acknowledges the highest sequence number it stored, so sending them
 * out of order would acknowledge records that had not arrived. */
size_t log_ring_collect(const uint8_t *image, size_t slots, uint32_t last_acked,
                        log_rec_t *out, size_t max);

#ifdef __cplusplus
}
#endif

#endif /* LOG_RING_H */
