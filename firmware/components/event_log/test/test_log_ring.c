/*
 * Unity tests for log_ring.
 *
 * The ring is scanned, not tracked, so the interesting cases are the
 * states a chip can actually be found in: blank, wrapped, half-written,
 * or one record short of the cursor that was supposed to describe it.
 */
#include <string.h>

#include "log_ring.h"
#include "unity.h"

#define SLOTS 8 /* small enough to wrap on purpose */

static uint8_t image[SLOTS * LOG_REC_SIZE];

static void blank_image(void)
{
    memset(image, 0xFF, sizeof(image));
}

static void put(int slot, uint32_t seq, uint8_t event)
{
    log_rec_t r = {
        .seq = seq,
        .ts = 1700000000u + seq,
        .event = event,
        .result = 0,
        .code_id = 0,
        .flags = LOG_FLAG_CLOCK_TRUSTED,
    };
    log_rec_encode(&image[(size_t)slot * LOG_REC_SIZE], &r);
}

/* Appends the way the client will: ask where and with what, then write. */
static void append(uint32_t last_acked, uint8_t event)
{
    log_scan_t s;
    log_ring_scan(image, SLOTS, &s);
    int slot = log_ring_next_slot(&s, SLOTS);
    uint32_t seq = log_ring_next_seq(&s, last_acked);
    put(slot, seq, event);
}

TEST_CASE("a blank ring is empty, and says so", "[log]")
{
    blank_image();
    log_scan_t s;
    TEST_ASSERT_FALSE(log_ring_scan(image, SLOTS, &s));
    TEST_ASSERT_EQUAL_INT(-1, s.slot);
    TEST_ASSERT_EQUAL_UINT(0, s.count);
    TEST_ASSERT_EQUAL_UINT(0, s.newest_seq);
    TEST_ASSERT_EQUAL_UINT(1, log_ring_next_seq(&s, 0));
    TEST_ASSERT_EQUAL_INT(0, log_ring_next_slot(&s, SLOTS));
    TEST_ASSERT_EQUAL_UINT(0, log_ring_dropped(&s, 0));
}

TEST_CASE("appends fill the ring in order", "[log]")
{
    blank_image();
    for (int i = 0; i < 5; i++) {
        append(0, LOG_EV_GRANTED);
    }

    log_scan_t s;
    TEST_ASSERT_TRUE(log_ring_scan(image, SLOTS, &s));
    TEST_ASSERT_EQUAL_UINT(5, s.count);
    TEST_ASSERT_EQUAL_INT(4, s.slot);
    TEST_ASSERT_EQUAL_UINT(5, s.newest_seq);
    TEST_ASSERT_EQUAL_UINT(1, s.oldest_seq);
}

TEST_CASE("the newest record is the highest sequence, not the last slot", "[log]")
{
    /* After a wrap, position says nothing. This is the whole reason
     * records carry their own sequence number. */
    blank_image();
    for (int i = 0; i < SLOTS + 3; i++) {
        append(0, LOG_EV_GRANTED);
    }

    log_scan_t s;
    TEST_ASSERT_TRUE(log_ring_scan(image, SLOTS, &s));
    TEST_ASSERT_EQUAL_UINT(SLOTS, s.count);
    TEST_ASSERT_EQUAL_UINT(SLOTS + 3, s.newest_seq);
    TEST_ASSERT_EQUAL_INT(2, s.slot); /* 11 records into 8 slots */
    TEST_ASSERT_EQUAL_UINT(4, s.oldest_seq);
    TEST_ASSERT_EQUAL_INT(3, log_ring_next_slot(&s, SLOTS));
}

TEST_CASE("a torn record is skipped and the rest still reads", "[log]")
{
    blank_image();
    for (int i = 0; i < 5; i++) {
        append(0, LOG_EV_GRANTED);
    }
    /* Power cut in the middle of writing slot 4. */
    image[4 * LOG_REC_SIZE + 6] ^= 0x20;

    log_scan_t s;
    TEST_ASSERT_TRUE(log_ring_scan(image, SLOTS, &s));
    TEST_ASSERT_EQUAL_UINT(4, s.count);
    TEST_ASSERT_EQUAL_UINT(4, s.newest_seq);
    TEST_ASSERT_EQUAL_INT(3, s.slot);
}

TEST_CASE("numbering continues from NVS when the chip is new", "[log]")
{
    /* A replaced EEPROM with intact NVS. Restarting at 1 would be
     * worse than losing events: the backend's key is (gate_id, seq),
     * so every new record would be discarded as a duplicate of
     * something unrelated. */
    blank_image();
    log_scan_t s;
    log_ring_scan(image, SLOTS, &s);
    TEST_ASSERT_EQUAL_UINT(1001, log_ring_next_seq(&s, 1000));
}

TEST_CASE("numbering continues from the ring when NVS is behind", "[log]")
{
    blank_image();
    put(0, 500, LOG_EV_BOOT);
    log_scan_t s;
    log_ring_scan(image, SLOTS, &s);
    TEST_ASSERT_EQUAL_UINT(501, log_ring_next_seq(&s, 20));
}

TEST_CASE("an unbroken chain has dropped nothing", "[log]")
{
    blank_image();
    for (int i = 0; i < 5; i++) {
        append(0, LOG_EV_GRANTED);
    }
    log_scan_t s;
    log_ring_scan(image, SLOTS, &s);

    TEST_ASSERT_EQUAL_UINT(0, log_ring_dropped(&s, 0));
    TEST_ASSERT_EQUAL_UINT(0, log_ring_dropped(&s, 3));
    TEST_ASSERT_EQUAL_UINT(0, log_ring_dropped(&s, 5));
}

TEST_CASE("a wrap past the last acknowledgement is counted", "[log]")
{
    blank_image();
    for (int i = 0; i < SLOTS + 3; i++) { /* seqs 1..11, holding 4..11 */
        append(0, LOG_EV_GRANTED);
    }
    log_scan_t s;
    log_ring_scan(image, SLOTS, &s);

    /* Nothing acknowledged: 1, 2 and 3 are gone for good. */
    TEST_ASSERT_EQUAL_UINT(3, log_ring_dropped(&s, 0));
    /* Acknowledged up to 2: only 3 is lost. */
    TEST_ASSERT_EQUAL_UINT(1, log_ring_dropped(&s, 2));
    /* Acknowledged past the oldest retained: the chain is unbroken. */
    TEST_ASSERT_EQUAL_UINT(0, log_ring_dropped(&s, 3));
    TEST_ASSERT_EQUAL_UINT(0, log_ring_dropped(&s, 9));
}

TEST_CASE("collect returns the unacknowledged records, oldest first", "[log]")
{
    blank_image();
    for (int i = 0; i < 6; i++) {
        append(0, LOG_EV_GRANTED);
    }

    log_rec_t out[16];
    size_t n = log_ring_collect(image, SLOTS, 2, out, 16);
    TEST_ASSERT_EQUAL_UINT(4, n);
    for (size_t i = 0; i < n; i++) {
        TEST_ASSERT_EQUAL_UINT(3 + i, out[i].seq);
    }
}

TEST_CASE("collect is in sequence order even after a wrap", "[log]")
{
    /* Slot order is not sequence order once the ring has turned over,
     * and the backend's acknowledgement is only meaningful if the
     * oldest went first. */
    blank_image();
    for (int i = 0; i < SLOTS + 3; i++) {
        append(0, LOG_EV_GRANTED);
    }

    log_rec_t out[16];
    size_t n = log_ring_collect(image, SLOTS, 0, out, 16);
    TEST_ASSERT_EQUAL_UINT(SLOTS, n);
    for (size_t i = 0; i < n; i++) {
        TEST_ASSERT_EQUAL_UINT(4 + i, out[i].seq);
    }
}

TEST_CASE("collect respects its limit and keeps the oldest", "[log]")
{
    blank_image();
    for (int i = 0; i < SLOTS + 3; i++) {
        append(0, LOG_EV_GRANTED);
    }

    log_rec_t out[3];
    size_t n = log_ring_collect(image, SLOTS, 0, out, 3);
    TEST_ASSERT_EQUAL_UINT(3, n);
    /* The oldest three, so that a bounded batch still advances the
     * acknowledgement instead of leaving a permanent hole. */
    TEST_ASSERT_EQUAL_UINT(4, out[0].seq);
    TEST_ASSERT_EQUAL_UINT(5, out[1].seq);
    TEST_ASSERT_EQUAL_UINT(6, out[2].seq);
}

TEST_CASE("collect returns nothing when everything is acknowledged", "[log]")
{
    blank_image();
    for (int i = 0; i < 5; i++) {
        append(0, LOG_EV_GRANTED);
    }
    log_rec_t out[16];
    TEST_ASSERT_EQUAL_UINT(0, log_ring_collect(image, SLOTS, 5, out, 16));
    TEST_ASSERT_EQUAL_UINT(0, log_ring_collect(image, SLOTS, 99, out, 16));
}

TEST_CASE("collect skips torn records rather than failing", "[log]")
{
    blank_image();
    for (int i = 0; i < 5; i++) {
        append(0, LOG_EV_GRANTED);
    }
    image[2 * LOG_REC_SIZE + 1] ^= 0x01; /* seq 3 is now unreadable */

    log_rec_t out[16];
    size_t n = log_ring_collect(image, SLOTS, 0, out, 16);
    TEST_ASSERT_EQUAL_UINT(4, n);
    TEST_ASSERT_EQUAL_UINT(1, out[0].seq);
    TEST_ASSERT_EQUAL_UINT(2, out[1].seq);
    TEST_ASSERT_EQUAL_UINT(4, out[2].seq); /* the hole is visible */
    TEST_ASSERT_EQUAL_UINT(5, out[3].seq);
}
