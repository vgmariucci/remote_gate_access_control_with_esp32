/*
 * Unity tests for log_proto.
 *
 * Going up, the body is what the backend will believe. Coming back,
 * the acknowledgement is an instruction to forget - so the cases that
 * matter are the hostile ones: a forged ack, a truncated one, one
 * addressed to another gate.
 */
#include <string.h>

#include "log_proto.h"
#include "unity.h"

/* A stand-in for hmac-sha256: the tests need "matches" and "does not
 * match", not real crypto. The real one is mbedtls, on the target. */
static bool fake_mac(const char *region, size_t len, char out[LOG_MAC_HEX_LEN + 1], void *user)
{
    bool *should_fail = (bool *)user;
    if (should_fail != NULL && *should_fail) {
        memset(out, 'f', LOG_MAC_HEX_LEN);
        out[LOG_MAC_HEX_LEN] = '\0';
        return true;
    }
    unsigned h = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ (unsigned char)region[i]) * 16777619u;
    }
    for (int i = 0; i < LOG_MAC_HEX_LEN; i++) {
        out[i] = "0123456789abcdef"[(h >> ((i % 8) * 4)) & 0xF];
    }
    out[LOG_MAC_HEX_LEN] = '\0';
    return true;
}

static log_rec_t rec(uint32_t seq, uint8_t event, uint8_t result, uint32_t id, uint8_t flags)
{
    log_rec_t r = {
        .seq = seq,
        .ts = 1700000000u,
        .event = event,
        .result = result,
        .code_id = id,
        .flags = flags,
    };
    return r;
}

/* Signs a body the way the backend would, so the parser sees a real
 * one rather than one built by the thing being tested. */
static void sign(char *dst, size_t cap, const char *body)
{
    char mac[LOG_MAC_HEX_LEN + 1];
    fake_mac(body, strlen(body), mac, NULL);
    size_t n = strlen(body);
    memcpy(dst, body, n);
    memcpy(dst + n, "mac ", 4);
    memcpy(dst + n + 4, mac, LOG_MAC_HEX_LEN);
    dst[n + 4 + LOG_MAC_HEX_LEN] = '\n';
    dst[n + 5 + LOG_MAC_HEX_LEN] = '\0';
    (void)cap;
}

/* ------------------------------------------------------------- batch */

TEST_CASE("a batch has the shape the backend parses", "[log]")
{
    log_rec_t recs[] = {
        rec(1, LOG_EV_BOOT, 6, 0, 0),
        rec(2, LOG_EV_GRANTED, 0, 0xa1b2c3d4u, LOG_FLAG_CLOCK_TRUSTED | LOG_FLAG_HAS_CODE),
        rec(3, LOG_EV_DENIED, 1, 0, LOG_FLAG_CLOCK_TRUSTED),
    };

    char out[LOG_BATCH_MAX];
    int n = log_build_batch(out, sizeof(out), "portao-01", 7, recs, 3, fake_mac, NULL);
    TEST_ASSERT_GREATER_OR_EQUAL(0, n);
    TEST_ASSERT_EQUAL_UINT((unsigned)n, (unsigned)strlen(out));

    TEST_ASSERT_NOT_NULL(strstr(out, "portao-log v1\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "gate portao-01\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "dropped 7\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "event 1 1700000000 boot 6 - 0\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "event 2 1700000000 granted - a1b2c3d4 3\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "event 3 1700000000 denied 1 - 1\n"));
    TEST_ASSERT_NOT_NULL(strstr(out, "\nend\nmac "));
}

TEST_CASE("an empty batch is still well formed", "[log]")
{
    /* The device has nothing to say but still has a dropped counter to
     * report, and the backend must be able to record that. */
    char out[LOG_BATCH_MAX];
    int n = log_build_batch(out, sizeof(out), "portao-01", 3, NULL, 0, fake_mac, NULL);
    TEST_ASSERT_GREATER_OR_EQUAL(0, n);
    TEST_ASSERT_NOT_NULL(strstr(out, "dropped 3\nend\nmac "));
}

TEST_CASE("the signature covers the whole body through end", "[log]")
{
    log_rec_t r = rec(9, LOG_EV_GRANTED, 0, 0xdeadbeefu, LOG_FLAG_HAS_CODE);

    char a[LOG_BATCH_MAX];
    char b[LOG_BATCH_MAX];
    TEST_ASSERT_GREATER_OR_EQUAL(
        0, log_build_batch(a, sizeof(a), "portao-01", 0, &r, 1, fake_mac, NULL));

    r.seq = 10; /* one field differs */
    TEST_ASSERT_GREATER_OR_EQUAL(
        0, log_build_batch(b, sizeof(b), "portao-01", 0, &r, 1, fake_mac, NULL));

    TEST_ASSERT_NOT_EQUAL(0, strcmp(strstr(a, "mac "), strstr(b, "mac ")));
}

TEST_CASE("the dropped counter is signed too", "[log]")
{
    char a[LOG_BATCH_MAX];
    char b[LOG_BATCH_MAX];
    log_build_batch(a, sizeof(a), "portao-01", 0, NULL, 0, fake_mac, NULL);
    log_build_batch(b, sizeof(b), "portao-01", 5, NULL, 0, fake_mac, NULL);
    TEST_ASSERT_NOT_EQUAL(0, strcmp(strstr(a, "mac "), strstr(b, "mac ")));
}

TEST_CASE("a record this build cannot name is refused here", "[log]")
{
    /* Refused where the record still exists, rather than at the far
     * end where it would take the whole batch down with it. */
    log_rec_t r = rec(1, LOG_EV__COUNT, 0, 0, 0);
    char out[LOG_BATCH_MAX];
    TEST_ASSERT_EQUAL_INT(
        -1, log_build_batch(out, sizeof(out), "portao-01", 0, &r, 1, fake_mac, NULL));
}

TEST_CASE("a batch that does not fit is refused, not truncated", "[log]")
{
    log_rec_t r = rec(1, LOG_EV_GRANTED, 0, 0, 0);
    char small[40];
    TEST_ASSERT_EQUAL_INT(
        -1, log_build_batch(small, sizeof(small), "portao-01", 0, &r, 1, fake_mac, NULL));
}

TEST_CASE("a full batch fits the buffer it is given", "[log]")
{
    log_rec_t recs[LOG_BATCH_RECORDS];
    for (int i = 0; i < LOG_BATCH_RECORDS; i++) {
        recs[i] = rec((uint32_t)(4000000000u + i), LOG_EV_SESSION_CLOSE, 255, 0xffffffffu,
                      LOG_FLAG_CLOCK_TRUSTED | LOG_FLAG_HAS_CODE);
    }
    char out[LOG_BATCH_MAX];
    int n = log_build_batch(out, sizeof(out), "a-gate-id-of-some-length", 4294967295u, recs,
                            LOG_BATCH_RECORDS, fake_mac, NULL);
    TEST_ASSERT_GREATER_OR_EQUAL(0, n);
}

/* --------------------------------------------------------------- ack */

TEST_CASE("a well-formed acknowledgement is accepted", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked 42\nend\n");

    uint32_t acked = 0;
    TEST_ASSERT_EQUAL_INT(LOG_ACK_OK,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, &acked));
    TEST_ASSERT_EQUAL_UINT(42, acked);
}

TEST_CASE("acknowledging nothing is a legitimate answer", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked 0\nend\n");

    uint32_t acked = 99;
    TEST_ASSERT_EQUAL_INT(LOG_ACK_OK,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, &acked));
    TEST_ASSERT_EQUAL_UINT(0, acked);
}

TEST_CASE("a forged acknowledgement is refused", "[log]")
{
    /* The important one: an ack is an instruction to forget. Anyone who
     * can answer the device must not be able to tell it to discard the
     * record of what just happened at the door. */
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked 42\nend\n");
    bool fail = true;
    TEST_ASSERT_EQUAL_INT(LOG_ACK_MAC,
                          log_parse_ack(body, "portao-01", fake_mac, &fail, NULL));
}

TEST_CASE("changing the acknowledged number breaks the signature", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked 42\nend\n");
    char *at = strstr(body, "acked 42");
    at[6] = '9'; /* 42 -> 92, forgetting fifty more records */
    TEST_ASSERT_EQUAL_INT(LOG_ACK_MAC, log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("an acknowledgement for another gate is refused", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-02\nacked 42\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_GATE,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("a version this build does not speak is refused", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v2\ngate portao-01\nacked 42\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_VERSION,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("a sync body cannot be passed off as an acknowledgement", "[log]")
{
    /* One key signs three message types. The magic is inside the signed
     * region precisely so this cannot work. */
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-sync v1\ngate portao-01\ngen 42\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_VERSION,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("a truncated acknowledgement cannot verify", "[log]")
{
    TEST_ASSERT_EQUAL_INT(
        LOG_ACK_TRUNCATED,
        log_parse_ack("portao-ack v1\ngate portao-01\nacked 42\n"
                      "mac 0000000000000000000000000000000000000000000000000000000000000000\n",
                      "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("junk after the terminator is refused", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked 42\nend\nextra x\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_TRUNCATED,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("a body with no mac line at all is refused", "[log]")
{
    TEST_ASSERT_EQUAL_INT(LOG_ACK_FORMAT,
                          log_parse_ack("portao-ack v1\ngate portao-01\nacked 42\nend\n",
                                        "portao-01", fake_mac, NULL, NULL));
    TEST_ASSERT_EQUAL_INT(LOG_ACK_FORMAT,
                          log_parse_ack("", "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("a malformed acked value is refused", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked 4294967296\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_FORMAT,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));

    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nacked -1\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_FORMAT,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}

TEST_CASE("an acknowledgement missing a field is refused", "[log]")
{
    char body[LOG_ACK_MAX];
    sign(body, sizeof(body), "portao-ack v1\ngate portao-01\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_FORMAT,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));

    sign(body, sizeof(body), "portao-ack v1\nacked 42\nend\n");
    TEST_ASSERT_EQUAL_INT(LOG_ACK_FORMAT,
                          log_parse_ack(body, "portao-01", fake_mac, NULL, NULL));
}
