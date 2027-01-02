/*
 * Unity tests for net_retry's view of an attempt in flight.
 *
 * Two bugs seen on the gate on 2027-01-01 are what these pin down:
 * retries issued on top of a connect already in flight, whose
 * refusals inflated the backoff to a minute within seconds of boot;
 * and a station associated with no address, retried into forever by a
 * driver that will not connect again until it lets go.
 */
#include "net_retry.h"
#include "unity.h"

static net_retry_t r;

TEST_CASE("nothing is attempted while a connect is in flight", "[net]")
{
    net_retry_init(&r, 0);
    TEST_ASSERT_EQUAL(NET_RETRY_CONNECT, net_retry_tick(&r, 0));
    net_retry_started(&r, 0);

    for (uint32_t t = 0; t < NET_RETRY_STALL_MS; t += 100) {
        TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, t));
        TEST_ASSERT_FALSE(net_retry_due(&r, t));
    }
    /* Waiting is not failing. */
    TEST_ASSERT_EQUAL_UINT32(NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
}

TEST_CASE("an attempt refused because one is in flight does not lengthen the backoff", "[net]")
{
    net_retry_init(&r, 0);
    net_retry_started(&r, 0);  /* the connect from STA_START */
    net_retry_refused(&r, 50); /* a second connect, refused by the driver */
    net_retry_refused(&r, 900);
    TEST_ASSERT_EQUAL_UINT32(NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
    TEST_ASSERT_TRUE(net_retry_in_flight(&r));

    /* The real attempt fails once, and costs one step of backoff. */
    TEST_ASSERT_EQUAL(NET_RETRY_LOST_ATTEMPT, net_retry_lost(&r, 3000));
    TEST_ASSERT_FALSE(net_retry_due(&r, 3999));
    TEST_ASSERT_TRUE(net_retry_due(&r, 4000));
    TEST_ASSERT_EQUAL_UINT32(2 * NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
}

TEST_CASE("a refusal waits out the current delay rather than asking every tick", "[net]")
{
    net_retry_init(&r, 0);
    TEST_ASSERT_EQUAL(NET_RETRY_CONNECT, net_retry_tick(&r, 0));
    net_retry_refused(&r, 0);

    TEST_ASSERT_FALSE(net_retry_in_flight(&r));
    TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, 500));
    TEST_ASSERT_EQUAL(NET_RETRY_CONNECT, net_retry_tick(&r, NET_RETRY_FIRST_MS));
    TEST_ASSERT_EQUAL_UINT32(NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
}

TEST_CASE("a boot whose first attempts fail backs off one step per real failure", "[net]")
{
    /* The observed regression was 2 s, 16 s, 60 s within 15 s of boot.
     * Ticking every 100 ms, each real failure must double the delay
     * exactly once. */
    net_retry_init(&r, 0);
    net_retry_started(&r, 0); /* STA_START */

    uint32_t expected = NET_RETRY_FIRST_MS;
    uint32_t fail_at = 2000; /* each attempt fails 2 s after it starts */
    for (uint32_t t = 0; t <= 15000; t += 100) {
        if (net_retry_in_flight(&r) && t >= fail_at) {
            TEST_ASSERT_EQUAL(NET_RETRY_LOST_ATTEMPT, net_retry_lost(&r, t));
            expected = expected * 2 > NET_RETRY_MAX_MS ? NET_RETRY_MAX_MS : expected * 2;
            TEST_ASSERT_EQUAL_UINT32(expected, net_retry_delay_ms(&r));
        }
        if (net_retry_tick(&r, t) == NET_RETRY_CONNECT) {
            net_retry_started(&r, t);
            fail_at = t + 2000;
        }
    }
    /* Fails at 2 s, waits 1; fails at 5 s, waits 2; fails at 9 s,
     * waits 4; fails at 15 s. Four failures, so 16 s for the next. */
    TEST_ASSERT_EQUAL_UINT32(16 * NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
}

TEST_CASE("a station associated without an address is made to let go", "[net]")
{
    net_retry_init(&r, 0);
    net_retry_started(&r, 0);
    net_retry_associated(&r, 2000); /* joined; DHCP never answers */

    /* The address gets its full allowance from the association. */
    TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, 2000 + NET_RETRY_STALL_MS - 1));
    TEST_ASSERT_EQUAL(NET_RETRY_LET_GO, net_retry_tick(&r, 2000 + NET_RETRY_STALL_MS));

    /* Counted as one failed attempt, and no longer in flight. */
    TEST_ASSERT_FALSE(net_retry_in_flight(&r));
    TEST_ASSERT_EQUAL_UINT32(2 * NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
}

TEST_CASE("after letting go the station tries again, once the backoff allows", "[net]")
{
    const uint32_t stuck = NET_RETRY_STALL_MS;
    net_retry_init(&r, 0);
    net_retry_started(&r, 0);
    net_retry_associated(&r, 0);
    TEST_ASSERT_EQUAL(NET_RETRY_LET_GO, net_retry_tick(&r, stuck));

    TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, stuck + NET_RETRY_FIRST_MS - 1));
    TEST_ASSERT_EQUAL(NET_RETRY_CONNECT, net_retry_tick(&r, stuck + NET_RETRY_FIRST_MS));
}

TEST_CASE("the disconnect that follows a let-go is not counted twice", "[net]")
{
    net_retry_init(&r, 0);
    net_retry_started(&r, 0);
    net_retry_associated(&r, 0);
    TEST_ASSERT_EQUAL(NET_RETRY_LET_GO, net_retry_tick(&r, NET_RETRY_STALL_MS));
    uint32_t after_let_go = net_retry_delay_ms(&r);

    TEST_ASSERT_EQUAL(NET_RETRY_LOST_NOTHING, net_retry_lost(&r, NET_RETRY_STALL_MS + 10));
    TEST_ASSERT_EQUAL_UINT32(after_let_go, net_retry_delay_ms(&r));
    TEST_ASSERT_TRUE(net_retry_due(&r, NET_RETRY_STALL_MS + NET_RETRY_FIRST_MS));
}

TEST_CASE("a connect that never resolves is abandoned too", "[net]")
{
    net_retry_init(&r, 0);
    net_retry_started(&r, 0); /* no event of any kind follows */

    TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, NET_RETRY_STALL_MS - 1));
    TEST_ASSERT_EQUAL(NET_RETRY_LET_GO, net_retry_tick(&r, NET_RETRY_STALL_MS));
}

TEST_CASE("an association nobody asked for still holds back a retry", "[net]")
{
    /* Whoever started it, the driver refuses a connect while
     * associated. */
    net_retry_init(&r, 0);
    net_retry_associated(&r, 0);
    TEST_ASSERT_TRUE(net_retry_in_flight(&r));
    TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, 0));
    TEST_ASSERT_EQUAL(NET_RETRY_LET_GO, net_retry_tick(&r, NET_RETRY_STALL_MS));
}

TEST_CASE("an address ends the attempt, and the link is left alone", "[net]")
{
    net_retry_init(&r, 0);
    net_retry_started(&r, 0);
    net_retry_associated(&r, 1000);
    net_retry_connected(&r);

    TEST_ASSERT_FALSE(net_retry_in_flight(&r));
    for (uint32_t t = 0; t < 10 * NET_RETRY_STALL_MS; t += 1000) {
        TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, t));
    }
}

TEST_CASE("a link that had an address and dropped retries at once", "[net]")
{
    net_retry_init(&r, 0);
    net_retry_started(&r, 0);
    net_retry_connected(&r);

    TEST_ASSERT_EQUAL(NET_RETRY_LOST_LINK, net_retry_lost(&r, 500000));
    TEST_ASSERT_EQUAL(NET_RETRY_CONNECT, net_retry_tick(&r, 500000));
    TEST_ASSERT_EQUAL_UINT32(NET_RETRY_FIRST_MS, net_retry_delay_ms(&r));
}

TEST_CASE("the stall deadline survives the millisecond counter wrapping", "[net]")
{
    uint32_t near_wrap = 0xFFFFF000u;
    net_retry_init(&r, near_wrap);
    net_retry_started(&r, near_wrap);

    TEST_ASSERT_EQUAL(NET_RETRY_WAIT, net_retry_tick(&r, near_wrap + 0x2000)); /* wrapped */
    TEST_ASSERT_EQUAL(NET_RETRY_LET_GO, net_retry_tick(&r, near_wrap + NET_RETRY_STALL_MS));
}
