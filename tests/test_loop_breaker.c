#include "loop_breaker.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void test_arabic_char_streak(void) {
    lb_state s;
    lb_init(&s, lb_default_config());

    uint8_t buf[80];
    for (size_t i = 0; i < 40; i++) {
        buf[2 * i]     = 0xD9u; /* UTF-8 for U+0647 ARABIC LETTER HEH */
        buf[2 * i + 1] = 0x87u;
    }

    /* Feed 1 byte at a time to test split UTF-8 sequences */
    size_t total = 0;
    for (size_t i = 0; i < sizeof(buf); i++) {
        total += lb_feed(&s, &buf[i], 1);
        if (lb_is_tripped(&s)) {
            break;
        }
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_CHAR_STREAK);
    CHECK(s.ev.cp_count == 32);
    CHECK(s.ev.byte_count == 64);
    CHECK(total == 64);
}

static void test_homoglyph_and_zw_evasion(void) {
    lb_state s;
    lb_init(&s, lb_default_config());

    /* Mixed U+0647 (ه), U+06C1 (ہ), U+06BE (ھ) interleaved with U+200C ZWNJ */
    const char *mix =
        "\xD9\x87\xE2\x80\x8C\xDB\x81\xDA\xBE"
        "\xD9\x87\xE2\x80\x8C\xDB\x81\xDA\xBE"
        "\xD9\x87\xE2\x80\x8C\xDB\x81\xDA\xBE"
        "\xD9\x87\xE2\x80\x8C\xDB\x81\xDA\xBE";
    /* Disable n-gram so we verify char_streak homoglyph folding specifically */
    lb_config cfg = lb_default_config();
    cfg.ngram_repeats = 0;
    lb_init(&s, cfg);
    for (int i = 0; i < 4 && !lb_is_tripped(&s); i++) {
        (void)lb_feed(&s, (const uint8_t *)mix, strlen(mix));
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_CHAR_STREAK);
    CHECK(s.ev.detail == 32);

    /* Pure zero-width flood (U+200B x 40) must also trip char_streak */
    lb_init(&s, cfg);
    for (int i = 0; i < 40 && !lb_is_tripped(&s); i++) {
        const uint8_t zwsp[3] = { 0xE2u, 0x80u, 0x8Bu };
        (void)lb_feed(&s, zwsp, 3);
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_CHAR_STREAK);
    CHECK(s.ev.detail == 32);
}

static void test_ngram_loop(void) {
    lb_state s;
    lb_init(&s, lb_default_config());

    const char *phrase = "alpha beta ";
    size_t plen = strlen(phrase);
    for (int i = 0; i < 6 && !lb_is_tripped(&s); i++) {
        (void)lb_feed(&s, (const uint8_t *)phrase, plen);
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_NGRAM_LOOP);
    CHECK(s.ev.detail == plen);
}

static void test_low_entropy_thue_morse(void) {
    lb_state s;
    lb_init(&s, lb_default_config());

    /* Thue-Morse is overlap-free: never triggers streak or 4x n-gram loop */
    uint8_t seq[256];
    for (unsigned i = 0; i < 256; i++) {
        unsigned x = i, p = 0;
        while (x) {
            p ^= (x & 1u);
            x >>= 1;
        }
        seq[i] = (uint8_t)(p ? 'b' : 'a');
    }

    (void)lb_feed(&s, seq, sizeof(seq));
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_LOW_ENTROPY);
    CHECK(s.ev.entropy_bits <= 1.01);
}

static void test_incremental_entropy_long_stream(void) {
    lb_config cfg = lb_default_config();
    cfg.entropy_window = LB_MAX_WINDOW;
    cfg.entropy_consecutive = 16;
    cfg.ngram_repeats = 0;
    cfg.char_streak_max = 0;

    lb_state s;
    lb_init(&s, cfg);

    /* Feed 10,000 pseudorandom printable ASCII bytes (>2x 4096-op resync) */
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < 10000; i++) {
        rng = rng * 1664525u + 1013904223u;
        uint8_t c = (uint8_t)(33u + ((rng >> 24) % 90u));
        (void)lb_feed(&s, &c, 1);
        CHECK(!lb_is_tripped(&s));
    }

    /* Now transition to a 2-symbol Thue-Morse burst: must trip low_entropy cleanly */
    for (unsigned i = 0; i < 700 && !lb_is_tripped(&s); i++) {
        unsigned x = i, p = 0;
        while (x) {
            p ^= (x & 1u);
            x >>= 1;
        }
        uint8_t c = (uint8_t)(p ? 'y' : 'x');
        (void)lb_feed(&s, &c, 1);
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_LOW_ENTROPY);
    CHECK(s.ev.entropy_bits <= 1.05);
}

static void test_think_budget_and_tag_fsm(void) {
    lb_config cfg = lb_default_config();
    cfg.think_budget_cp = 20;

    /* 1. Cumulative <think> across multiple blocks fed 1 byte at a time */
    lb_state s;
    lb_init(&s, cfg);
    const char *payload = "<think>abcdefghijklmno</think>ok<think>pqrstuvwxyz01234</think>";
    for (size_t i = 0; i < strlen(payload) && !lb_is_tripped(&s); i++) {
        (void)lb_feed(&s, (const uint8_t *)&payload[i], 1);
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_THINK_BUDGET);

    /* 2. <|thought|> tag variant */
    lb_init(&s, cfg);
    const char *t2 = "<|thought|>0123456789abcdefghijk<|/thought|>";
    (void)lb_feed(&s, (const uint8_t *)t2, strlen(t2));
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_THINK_BUDGET);

    /* 3. External reasoning_content mode (SSE) without literal tags */
    lb_init(&s, cfg);
    lb_set_thinking(&s, true);
    const char *r1 = "step one 0123456789";
    (void)lb_feed(&s, (const uint8_t *)r1, strlen(r1));
    lb_set_thinking(&s, false);
    CHECK(!lb_is_tripped(&s));
    const char *visible = "Visible answer does not consume think budget.";
    (void)lb_feed(&s, (const uint8_t *)visible, strlen(visible));
    CHECK(!lb_is_tripped(&s));
    lb_set_thinking(&s, true);
    const char *r2 = "more reasoning";
    (void)lb_feed(&s, (const uint8_t *)r2, strlen(r2));
    lb_set_thinking(&s, false);
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_THINK_BUDGET);
}

static void test_negative_controls(void) {
    lb_state s;
    lb_init(&s, lb_default_config());

    const char *arabic_ok =
        "تختبر هذه الفقرة نصا عربيا طبيعيا متنوع المفردات للتأكد من عدم تفعيل "
        "قاطع الدائرة الحتمي على الاستجابات السليمة متعددة الجمل مع وجود علامات "
        "ترقيم وأرقام 1234567890 ومصطلحات تقنية مثل UTF-8 و SHA-256.";
    (void)lb_feed(&s, (const uint8_t *)arabic_ok, strlen(arabic_ok));
    CHECK(!lb_is_tripped(&s));

    lb_init(&s, lb_default_config());
    const char *code_ok =
        "<think>Check input bounds and return status.</think>\n"
        "int add_checked(int a, int b) {\n"
        "    if (a > 1000 || b > 1000) {\n"
        "        return -1;\n"
        "    }\n"
        "    return a + b;\n"
        "}\n";
    (void)lb_feed(&s, (const uint8_t *)code_ok, strlen(code_ok));
    CHECK(!lb_is_tripped(&s));

    /* Valid structured JSON array with repeating keys but distinct values */
    lb_init(&s, lb_default_config());
    const char *json_ok =
        "{\"items\":["
        "{\"id\":1,\"sensor\":\"thumb\",\"mv\":12.4,\"state\":\"open\"},"
        "{\"id\":2,\"sensor\":\"index\",\"mv\":48.9,\"state\":\"flex\"},"
        "{\"id\":3,\"sensor\":\"middle\",\"mv\":31.2,\"state\":\"mid\"},"
        "{\"id\":4,\"sensor\":\"ring\",\"mv\":9.7,\"state\":\"rest\"},"
        "{\"id\":5,\"sensor\":\"pinky\",\"mv\":54.1,\"state\":\"grip\"}"
        "],\"ok\":true}";
    (void)lb_feed(&s, (const uint8_t *)json_ok, strlen(json_ok));
    CHECK(!lb_is_tripped(&s));
}

static void test_custom_config_bounds(void) {
    lb_state s;
    lb_config cfg = lb_default_config();

    /* Inverted ngram_min_len > ngram_max_len clamps to ngram_max_len */
    cfg.ngram_min_len = 20;
    cfg.ngram_max_len = 6;
    cfg.ngram_repeats = SIZE_MAX;
    cfg.entropy_window = LB_MAX_WINDOW + 100u;
    cfg.entropy_consecutive = 0;
    lb_init(&s, cfg);
    CHECK(s.cfg.ngram_min_len == 6);
    CHECK(s.cfg.ngram_max_len == 6);
    CHECK(s.cfg.ngram_repeats == LB_MAX_WINDOW);
    CHECK(s.cfg.entropy_window == 0);
    CHECK(s.cfg.entropy_consecutive == 0);

    /* Disabled n-gram & NaN entropy threshold stay safe on streaming input */
    cfg = lb_default_config();
    cfg.ngram_max_len = 0;
    cfg.entropy_min_bits = (double)NAN;
    lb_init(&s, cfg);
    CHECK(s.cfg.ngram_repeats == 0);
    CHECK(s.cfg.ngram_min_len == 0);
    CHECK(s.cfg.entropy_window == 0);
    CHECK(s.cfg.entropy_consecutive == 0);
    const char *rep = "abcdabcdabcdabcdabcdabcd";
    (void)lb_feed(&s, (const uint8_t *)rep, strlen(rep));
    CHECK(!lb_is_tripped(&s));
}

int main(void) {
    test_arabic_char_streak();
    test_homoglyph_and_zw_evasion();
    test_ngram_loop();
    test_low_entropy_thue_morse();
    test_incremental_entropy_long_stream();
    test_think_budget_and_tag_fsm();
    test_negative_controls();
    test_custom_config_bounds();
    printf("test_loop_breaker: OK (8/8)\n");
    return 0;
}
