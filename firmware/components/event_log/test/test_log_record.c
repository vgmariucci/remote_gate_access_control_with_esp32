/*
 * Unity tests for log_record.
 *
 * Sixteen bytes on a chip that loses power without warning. The cases
 * that matter are the ones where what comes back is not what went in:
 * a blank slot, a torn write, a record from a format that no longer
 * exists.
 */
#include <string.h>

#include "log_record.h"
#include "unity.h"

static log_rec_t sample(void)
{
    log_rec_t r = {
        .seq = 4242,
        .ts = 1795402016u,
        .event = LOG_EV_GRANTED,
        .result = 0,
        .code_id = 0xa1b2c3d4u,
        .flags = LOG_FLAG_CLOCK_TRUSTED | LOG_FLAG_HAS_CODE,
    };
    return r;
}

TEST_CASE("a record survives the round trip", "[log]")
{
    log_rec_t in = sample();
    uint8_t img[LOG_REC_SIZE];
    log_rec_encode(img, &in);

    log_rec_t out;
    memset(&out, 0, sizeof(out));
    TEST_ASSERT_TRUE(log_rec_decode(img, &out));

    TEST_ASSERT_EQUAL_UINT(in.seq, out.seq);
    TEST_ASSERT_EQUAL_UINT(in.ts, out.ts);
    TEST_ASSERT_EQUAL_UINT8(in.event, out.event);
    TEST_ASSERT_EQUAL_UINT8(in.result, out.result);
    TEST_ASSERT_EQUAL_HEX32(in.code_id, out.code_id);
    TEST_ASSERT_EQUAL_UINT8(in.flags, out.flags);
}

TEST_CASE("a record is exactly sixteen bytes, two to a page", "[log]")
{
    TEST_ASSERT_EQUAL_INT(16, LOG_REC_SIZE);
    TEST_ASSERT_EQUAL_INT(0, 32 % LOG_REC_SIZE);
    TEST_ASSERT_EQUAL_INT(1408, LOG_REGION_LEN);
    TEST_ASSERT_EQUAL_INT(88, LOG_SLOTS);
}

TEST_CASE("a blank slot is not a record", "[log]")
{
    /* An erased AT24C32 reads 0xFF. There is no magic number in the
     * record; the version nibble does that work, and 0xF is not 1. */
    uint8_t blank[LOG_REC_SIZE];
    memset(blank, 0xFF, sizeof(blank));
    TEST_ASSERT_FALSE(log_rec_decode(blank, NULL));
}

TEST_CASE("an all-zero slot is not a record either", "[log]")
{
    uint8_t zeros[LOG_REC_SIZE];
    memset(zeros, 0x00, sizeof(zeros));
    TEST_ASSERT_FALSE(log_rec_decode(zeros, NULL));
}

TEST_CASE("a torn write fails its CRC", "[log]")
{
    log_rec_t in = sample();
    uint8_t img[LOG_REC_SIZE];

    /* Every single-bit flip, anywhere in the record, must be caught. */
    for (size_t byte = 0; byte < LOG_REC_SIZE; byte++) {
        for (int bit = 0; bit < 8; bit++) {
            log_rec_encode(img, &in);
            img[byte] ^= (uint8_t)(1u << bit);
            TEST_ASSERT_FALSE(log_rec_decode(img, NULL));
        }
    }
}

TEST_CASE("a record from another format version is refused", "[log]")
{
    log_rec_t in = sample();
    uint8_t img[LOG_REC_SIZE];
    log_rec_encode(img, &in);

    /* Bump the version nibble and repair the CRC, which is what a
     * future firmware's record would look like to this one. */
    img[14] = (uint8_t)((img[14] & 0x0F) | (2 << 4));
    log_rec_t ignored;
    TEST_ASSERT_FALSE(log_rec_decode(img, &ignored));
}

TEST_CASE("an event type this build cannot name is refused", "[log]")
{
    log_rec_t in = sample();
    in.event = LOG_EV__COUNT + 3;
    uint8_t img[LOG_REC_SIZE];
    log_rec_encode(img, &in);

    /* Not merely unknown: forwarding it would make the backend refuse
     * the whole batch, taking the good records with it. */
    TEST_ASSERT_FALSE(log_rec_decode(img, NULL));
}

TEST_CASE("the version nibble does not leak into the flags", "[log]")
{
    log_rec_t in = sample();
    in.flags = 0xFF; /* a caller setting bits it should not */
    uint8_t img[LOG_REC_SIZE];
    log_rec_encode(img, &in);

    log_rec_t out;
    TEST_ASSERT_TRUE(log_rec_decode(img, &out));
    TEST_ASSERT_EQUAL_UINT8(LOG_FLAG_MASK, out.flags);
    TEST_ASSERT_EQUAL_UINT8(LOG_VERSION, img[14] >> 4);
}

TEST_CASE("zero is a usable code id", "[log]")
{
    /* "00000000" is a perfectly good backend id, so presence cannot be
     * signalled by the value. */
    log_rec_t in = sample();
    in.code_id = 0;
    in.flags = LOG_FLAG_HAS_CODE;

    uint8_t img[LOG_REC_SIZE];
    log_rec_encode(img, &in);

    log_rec_t out;
    TEST_ASSERT_TRUE(log_rec_decode(img, &out));
    TEST_ASSERT_EQUAL_HEX32(0, out.code_id);
    TEST_ASSERT_TRUE((out.flags & LOG_FLAG_HAS_CODE) != 0);
}

TEST_CASE("an id round-trips through its eight hex characters", "[log]")
{
    const char *ids[] = {"a1b2c3d4", "00000000", "ffffffff", "0f0f0f0f"};
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        uint32_t v = 0;
        TEST_ASSERT_TRUE(log_id_parse(ids[i], &v));
        char back[9];
        log_id_format(v, back);
        TEST_ASSERT_EQUAL_STRING(ids[i], back);
    }
}

TEST_CASE("anything that is not eight lowercase hex is not an id", "[log]")
{
    /* The device refuses what the backend refuses, so that a delivered
     * code can never collide with a console-created one. */
    const char *bad[] = {"A1B2C3D4", "a1b2c3d", "a1b2c3d44", "a1b2c3dg", "", "dev00001"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_FALSE(log_id_parse(bad[i], NULL));
    }
    TEST_ASSERT_FALSE(log_id_parse(NULL, NULL));
}

TEST_CASE("the event names are the ones the backend accepts", "[log]")
{
    TEST_ASSERT_EQUAL_STRING("boot", log_event_name(LOG_EV_BOOT));
    TEST_ASSERT_EQUAL_STRING("granted", log_event_name(LOG_EV_GRANTED));
    TEST_ASSERT_EQUAL_STRING("denied", log_event_name(LOG_EV_DENIED));
    TEST_ASSERT_EQUAL_STRING("lockout", log_event_name(LOG_EV_LOCKOUT));
    TEST_ASSERT_EQUAL_STRING("session_open", log_event_name(LOG_EV_SESSION_OPEN));
    TEST_ASSERT_EQUAL_STRING("session_close", log_event_name(LOG_EV_SESSION_CLOSE));
    TEST_ASSERT_NULL(log_event_name(LOG_EV__COUNT));
}
