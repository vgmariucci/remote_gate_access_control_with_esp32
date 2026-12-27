/*
 * log_proto - the wire format for uploading events (ADR 0008).
 *
 * Pure C99, no crypto library: the MAC function is injected, as in
 * tg_proto and sync_parse, so the tests can drive a matching and a
 * mismatching signature without owning a key.
 *
 * Going up:
 *
 *   portao-log v1
 *   gate <device-id>
 *   dropped <n>
 *   event <seq> <ts> <type> <result> <id|-> <flags>
 *   event ...
 *   end
 *   mac <hex>
 *
 * Coming back:
 *
 *   portao-ack v1
 *   gate <device-id>
 *   acked <seq>
 *   end
 *   mac <hex>
 *
 * The MAC covers everything up to and including "end\n", as in the
 * sync format. Signing a terminator rather than stopping at the last
 * record means a truncated body cannot verify.
 *
 * The first line is the domain separator. One key signs three message
 * types - "portao-sync v1" coming down, "portao-log v1" going up and
 * "portao-ack v1" coming back - and because the magic sits inside the
 * signed region, no message of one kind can be presented as another,
 * whatever later versions do to the fields underneath.
 *
 * The acknowledgement is signed because, from this side, it is a delete
 * primitive: it is the instruction to forget events. An unsigned one
 * would let anyone who can answer the device tell it to discard the
 * record of what just happened at the door.
 */
#ifndef LOG_PROTO_H
#define LOG_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "log_record.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Twenty-four records is about 1.6 KB of body. The ring holds 88, so a
 * full one drains in four uploads - which is cheaper than asking a
 * controller with 320 KB of RAM to hold an 8 KB request. */
#define LOG_BATCH_RECORDS 24
#define LOG_BATCH_MAX 2048
#define LOG_ACK_MAX 256
#define LOG_MAC_HEX_LEN 64
#define LOG_GATE_ID_MAX 32

typedef bool (*log_mac_fn)(const char *signed_region, size_t len,
                           char out_hex[LOG_MAC_HEX_LEN + 1], void *user);

typedef enum {
    LOG_ACK_OK = 0,
    LOG_ACK_FORMAT,    /* not the right shape */
    LOG_ACK_VERSION,   /* a version this build does not speak */
    LOG_ACK_GATE,      /* addressed to a different gate */
    LOG_ACK_MAC,       /* signature does not verify */
    LOG_ACK_TRUNCATED, /* no end marker: the body was cut short */
} log_ack_result_t;

/* Builds a signed batch into `out`. Returns its length, or -1 when it
 * does not fit, a record cannot be named, or the MAC function fails.
 *
 * `n` records are emitted in the order given, which must be oldest
 * first: the acknowledgement names the highest sequence number stored,
 * so an out-of-order batch would acknowledge records that never
 * arrived. */
int log_build_batch(char *out, size_t cap, const char *gate_id, uint32_t dropped,
                    const log_rec_t *recs, size_t n, log_mac_fn mac, void *user);

/* Parses and authenticates an acknowledgement.
 *
 * The signature is checked before any field is believed, so a forged
 * reply cannot steer the parser with its contents. On LOG_ACK_OK,
 * *out_acked receives the highest sequence number the backend has
 * stored; everything at or below it may be forgotten. */
log_ack_result_t log_parse_ack(const char *body, const char *gate_id, log_mac_fn mac,
                               void *user, uint32_t *out_acked);

const char *log_ack_text(log_ack_result_t r);

#ifdef __cplusplus
}
#endif

#endif /* LOG_PROTO_H */
