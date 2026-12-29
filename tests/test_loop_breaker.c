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

static void test_think_budget_cumulative(void) {
    lb_config cfg = lb_default_config();
    cfg.think_budget_cp = 20;

    lb_state s;
    lb_init(&s, cfg);

    const char *payload = "<think>abcdefghijklmno</think>ok<think>pqrstuvwxyz01234</think>";
    (void)lb_feed(&s, (const uint8_t *)payload, strlen(payload));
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
    test_ngram_loop();
    test_low_entropy_thue_morse();
    test_think_budget_cumulative();
    test_negative_controls();
    test_custom_config_bounds();
    printf("test_loop_breaker: OK (6/6)\n");
    return 0;
}
