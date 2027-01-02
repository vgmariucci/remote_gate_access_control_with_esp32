/*
 * net_retry - when to try the house Wi-Fi again.
 *
 * Pure C99. A gate that cannot reach its router must keep trying: the
 * router will come back, and nobody is going to walk out and press a
 * button when it does. But retrying every second forever is how a
 * device ends up blamed for a congested network, and it burns power
 * for nothing.
 *
 * So: exponential backoff from one second, doubling, capped. It never
 * gives up, because giving up means a gate that stays offline until
 * someone notices.
 *
 * It also keeps track of whether an attempt is already with the driver.
 * The driver refuses a second connect while one is in flight, and
 * refuses any connect while associated; counting those refusals as
 * failures inflated the backoff (2 s, 16 s, 60 s within 15 s of boot),
 * and retrying into an association that never got an address left the
 * gate offline until a power cycle. An attempt that has produced no
 * address after NET_RETRY_STALL_MS is abandoned, so no driver state is
 * a dead end.
 *
 * Note what this does NOT gate: opening the lock. Validation is
 * offline (ADR 0001), so a gate with no network still works. What it
 * delays is the clock sync and the arrival of new codes.
 */
#ifndef NET_RETRY_H
#define NET_RETRY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NET_RETRY_FIRST_MS 1000u
#define NET_RETRY_MAX_MS 60000u

/* Attempts before the log drops to one line per retry rather than one
 * per attempt. The gate keeps trying either way. */
#define NET_RETRY_QUIET_AFTER 5

/* How long an attempt may go without progress - connect to
 * association, or association to an address - before it is abandoned.
 * A refused password or a missing network ends an attempt in seconds
 * with a disconnect event; this is for the attempts that end in
 * nothing, such as a router whose DHCP server never answers. */
#define NET_RETRY_STALL_MS 30000u

typedef struct {
    bool connected;
    bool in_flight;       /* a connect is with the driver, no outcome yet */
    bool associated;      /* ... and it has joined, but has no address */
    uint8_t failures;     /* saturates; only the backoff cares */
    uint32_t delay_ms;    /* current backoff */
    uint32_t next_try_ms; /* when the next attempt is due */
    uint32_t progress_ms; /* when the attempt in flight last moved */
} net_retry_t;

/* What net_retry_tick asks the link to do. */
typedef enum {
    NET_RETRY_WAIT = 0, /* nothing */
    NET_RETRY_CONNECT,  /* call connect, then report started or refused */
    NET_RETRY_LET_GO,   /* disconnect: the attempt in flight is stuck */
} net_retry_action_t;

/* What a disconnect event meant, so the link can say so in the log. */
typedef enum {
    NET_RETRY_LOST_NOTHING = 0, /* no attempt and no link: already counted */
    NET_RETRY_LOST_ATTEMPT,     /* an attempt failed; backing off */
    NET_RETRY_LOST_LINK,        /* a working link dropped; retry at once */
} net_retry_lost_t;

/* Ready to try immediately. */
void net_retry_init(net_retry_t *r, uint32_t now_ms);

/* True when an attempt is due. False while backing off, false while
 * an attempt is in flight, and false while connected. */
bool net_retry_due(const net_retry_t *r, uint32_t now_ms);

/* Record the outcome of an attempt. */
void net_retry_failed(net_retry_t *r, uint32_t now_ms);
void net_retry_connected(net_retry_t *r);

/* The link dropped: try again immediately rather than waiting out the
 * backoff from whenever it last failed. A router that reboots should
 * not cost a minute of downtime. */
void net_retry_disconnected(net_retry_t *r, uint32_t now_ms);

/* Decide this tick. LET_GO has already recorded the abandoned attempt
 * as a failure; CONNECT records nothing until the caller reports what
 * the driver said. */
net_retry_action_t net_retry_tick(net_retry_t *r, uint32_t now_ms);

/* The driver accepted a connect: it is in flight until an address or a
 * disconnect, and nothing more is attempted meanwhile. */
void net_retry_started(net_retry_t *r, uint32_t now_ms);

/* The driver refused a connect - typically because one is already in
 * flight. Not an attempt, so not a failure: the backoff stays as it
 * is, and the next try waits out the current delay rather than
 * asking again on the very next tick. */
void net_retry_refused(net_retry_t *r, uint32_t now_ms);

/* The station joined the network; an address should follow. Also
 * marks an attempt in flight, whoever started it. */
void net_retry_associated(net_retry_t *r, uint32_t now_ms);

/* The station disconnected: fail the attempt in flight, or restart
 * after a working link dropped, or nothing when neither was there. */
net_retry_lost_t net_retry_lost(net_retry_t *r, uint32_t now_ms);

bool net_retry_in_flight(const net_retry_t *r);

/* True when this failure deserves a log line. */
bool net_retry_should_log(const net_retry_t *r);

uint32_t net_retry_delay_ms(const net_retry_t *r);

#ifdef __cplusplus
}
#endif

#endif /* NET_RETRY_H */
