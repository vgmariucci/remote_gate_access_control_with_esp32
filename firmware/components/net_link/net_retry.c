#include "net_retry.h"

#include <string.h>

void net_retry_init(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return;
    }
    memset(r, 0, sizeof(*r));
    r->delay_ms = NET_RETRY_FIRST_MS;
    r->next_try_ms = now_ms; /* the first attempt waits for nothing */
}

bool net_retry_due(const net_retry_t *r, uint32_t now_ms)
{
    /* Never a second connect on top of one in flight: the driver
     * refuses it, and a retry loop that cannot see that is how the
     * gate sat associated with no address until a power cycle. */
    if (r == NULL || r->connected || r->in_flight) {
        return false;
    }
    /* Signed difference, so the comparison survives the millisecond
     * counter wrapping. */
    return (int32_t)(now_ms - r->next_try_ms) >= 0;
}

void net_retry_failed(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return;
    }
    r->connected = false;
    r->in_flight = false;
    r->associated = false;
    if (r->failures < 255) {
        r->failures++;
    }
    r->next_try_ms = now_ms + r->delay_ms;

    uint32_t next = r->delay_ms * 2;
    r->delay_ms = (next > NET_RETRY_MAX_MS || next < r->delay_ms) ? NET_RETRY_MAX_MS : next;
}

void net_retry_connected(net_retry_t *r)
{
    if (r == NULL) {
        return;
    }
    /* A fresh start: the next outage gets the full fast retry again. */
    r->connected = true;
    r->in_flight = false;
    r->associated = false;
    r->failures = 0;
    r->delay_ms = NET_RETRY_FIRST_MS;
}

void net_retry_disconnected(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return;
    }
    r->connected = false;
    r->in_flight = false;
    r->associated = false;
    r->failures = 0;
    r->delay_ms = NET_RETRY_FIRST_MS;
    r->next_try_ms = now_ms;
}

net_retry_action_t net_retry_tick(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL || r->connected) {
        return NET_RETRY_WAIT;
    }
    if (r->in_flight) {
        if ((int32_t)(now_ms - r->progress_ms) < (int32_t)NET_RETRY_STALL_MS) {
            return NET_RETRY_WAIT;
        }
        /* Counted here, not when the disconnect this asks for comes
         * back: the driver may have nothing to disconnect and send no
         * event, and the gate must not wait on one that never comes. */
        net_retry_failed(r, now_ms);
        return NET_RETRY_LET_GO;
    }
    return net_retry_due(r, now_ms) ? NET_RETRY_CONNECT : NET_RETRY_WAIT;
}

void net_retry_started(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return;
    }
    r->connected = false;
    r->in_flight = true;
    r->associated = false;
    r->progress_ms = now_ms;
}

void net_retry_refused(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return;
    }
    /* No failure counted and no doubling: nothing was attempted. But
     * not due at once either, or a refusal that persists becomes a
     * call per tick. */
    r->next_try_ms = now_ms + r->delay_ms;
}

void net_retry_associated(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL || r->connected) {
        return;
    }
    r->in_flight = true;
    r->associated = true;
    r->progress_ms = now_ms; /* the address gets its own full allowance */
}

net_retry_lost_t net_retry_lost(net_retry_t *r, uint32_t now_ms)
{
    if (r == NULL) {
        return NET_RETRY_LOST_NOTHING;
    }
    if (r->connected) {
        net_retry_disconnected(r, now_ms);
        return NET_RETRY_LOST_LINK;
    }
    if (r->in_flight) {
        net_retry_failed(r, now_ms);
        return NET_RETRY_LOST_ATTEMPT;
    }
    /* The echo of a disconnect already accounted for, such as the one
     * net_retry_tick asked for. Counting it again would double the
     * backoff for a single attempt. */
    return NET_RETRY_LOST_NOTHING;
}

bool net_retry_in_flight(const net_retry_t *r)
{
    return r != NULL && r->in_flight;
}

bool net_retry_should_log(const net_retry_t *r)
{
    if (r == NULL) {
        return false;
    }
    /* Every one of the first few, then only when the backoff is at its
     * ceiling, so a week offline is a line a minute and not a flood. */
    return r->failures <= NET_RETRY_QUIET_AFTER || r->delay_ms >= NET_RETRY_MAX_MS;
}

uint32_t net_retry_delay_ms(const net_retry_t *r)
{
    return r == NULL ? 0 : r->delay_ms;
}
