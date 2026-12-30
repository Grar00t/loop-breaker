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

static void feed_chunked_raw(lb_state *s, const uint8_t *buf, size_t len, size_t chunk) {
    size_t off = 0;
    while (off < len && !lb_is_tripped(s)) {
        size_t n = (len - off < chunk) ? (len - off) : chunk;
        (void)lb_feed(s, buf + off, n);
        off += n;
    }
}

static void feed_chunked_sse(lb_sse_state *sse, const uint8_t *buf, size_t len, size_t chunk) {
    size_t off = 0;
    while (off < len && !lb_is_tripped(sse->lb)) {
        size_t n = (len - off < chunk) ? (len - off) : chunk;
        (void)lb_sse_feed(sse, buf + off, n);
        off += n;
    }
    lb_sse_finish(sse);
}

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

    /* Disabled n-gram, NaN, and +Inf entropy thresholds stay safe on streaming input */
    cfg = lb_default_config();
    cfg.ngram_max_len = 0;
    cfg.entropy_min_bits = (double)NAN;
    lb_init(&s, cfg);
    CHECK(s.cfg.ngram_repeats == 0);
    CHECK(s.cfg.ngram_min_len == 0);
    CHECK(s.cfg.entropy_window == 0);
    CHECK(s.cfg.entropy_consecutive == 0);

    cfg = lb_default_config();
    cfg.entropy_min_bits = (double)INFINITY;
    lb_init(&s, cfg);
    CHECK(s.cfg.entropy_window == 0);
    CHECK(s.cfg.entropy_consecutive == 0);

    const char *rep = "abcdabcdabcdabcdabcdabcd";
    cfg = lb_default_config();
    cfg.ngram_max_len = 0;
    cfg.entropy_min_bits = (double)NAN;
    lb_init(&s, cfg);
    (void)lb_feed(&s, (const uint8_t *)rep, strlen(rep));
    CHECK(!lb_is_tripped(&s));
}

static void test_utf8_strict_and_split_boundaries(void) {
    lb_state s;
    lb_config cfg = lb_default_config();
    cfg.think_budget_cp = 5;
    lb_init(&s, cfg);

    /* Overlong 2-byte '<' (0xC0 0xBC) must NOT smuggle <think> */
    const uint8_t overlong_think[] = {
        0xC0u, 0xBCu, 't', 'h', 'i', 'n', 'k', '>',
        '1', '2', '3', '4', '5', '6', '7', '8', '9', '0'
    };
    feed_chunked_raw(&s, overlong_think, sizeof(overlong_think), 1);
    CHECK(!lb_is_tripped(&s));
    CHECK(!s.in_think);
    CHECK(s.think_cp_count == 0);

    /* Overlong 3-byte, surrogate (U+D800), >U+10FFFF (0xF4 0x90 ..), truncated + ASCII */
    lb_init(&s, lb_default_config());
    const uint8_t bad_utf8[] = {
        0xE0u, 0x80u, 0xAFu,       /* overlong '/' -> 3x U+FFFD */
        0xEDu, 0xA0u, 0x80u,       /* UTF-16 high surrogate -> 3x U+FFFD */
        0xF4u, 0x90u, 0x80u, 0x80u,/* > U+10FFFF -> 4x U+FFFD */
        0xE2u, 0x80u, 'A'          /* truncated 3-byte + valid 'A' -> U+FFFD, 'A' */
    };
    feed_chunked_raw(&s, bad_utf8, sizeof(bad_utf8), 1);
    CHECK(!lb_is_tripped(&s));
    CHECK(s.cp_count == 12);
    CHECK(s.last_folded_cp == (uint32_t)'A');

    /* 4-byte emoji U+1F600 split across 1-, 2-, 3-byte chunks */
    for (size_t chunk = 1; chunk <= 3; chunk++) {
        uint8_t emojis[4 * 32];
        for (size_t i = 0; i < 32; i++) {
            emojis[4 * i + 0] = 0xF0u;
            emojis[4 * i + 1] = 0x9Fu;
            emojis[4 * i + 2] = 0x98u;
            emojis[4 * i + 3] = 0x80u;
        }
        lb_init(&s, lb_default_config());
        feed_chunked_raw(&s, emojis, sizeof(emojis), chunk);
        CHECK(lb_is_tripped(&s));
        CHECK(s.ev.reason == LB_TRIP_CHAR_STREAK);
        CHECK(s.ev.cp_count == 32);
        CHECK(s.ev.byte_count == 128);
    }

    /* Defensive null / zero-len API checks */
    CHECK(lb_feed(NULL, NULL, 10) == 0);
    CHECK(lb_feed(&s, NULL, 0) == 0);
    CHECK(!lb_is_tripped(NULL));
    CHECK(lb_sse_feed(NULL, NULL, 10) == 0);
}

static void test_repetition_collapse_traps(void) {
    lb_state s;

    /* 1. Homoglyph + zero-width jittered n-gram loop (evaded raw-window n-gram) */
    lb_init(&s, lb_default_config());
    const char *variants[4] = {
        "word \xD9\x87 ",              /* ه */
        "word\xE2\x80\x8B \xDB\x81 ",  /* ZWSP + ہ */
        "word\xE2\x80\x8C \xDA\xBE ",  /* ZWNJ + ھ */
        "word\xE2\x81\xA0 \xDB\x95 "   /* WJ + ە */
    };
    for (int i = 0; i < 4 && !lb_is_tripped(&s); i++) {
        (void)lb_feed(&s, (const uint8_t *)variants[i], strlen(variants[i]));
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_NGRAM_LOOP);

    /* 2. Mixed Latin/Cyrillic homoglyph streak ('a' / U+0430) */
    lb_config cfg = lb_default_config();
    cfg.ngram_repeats = 0;
    lb_init(&s, cfg);
    for (int i = 0; i < 20 && !lb_is_tripped(&s); i++) {
        const uint8_t pair[3] = { 'a', 0xD0u, 0xB0u };
        (void)lb_feed(&s, pair, sizeof(pair));
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_CHAR_STREAK);
    CHECK(s.ev.detail == 32);

    /* 3. Extended invisible format character flood (U+2060 WJ, U+2066 LRI, U+00AD SHY) */
    lb_init(&s, cfg);
    const uint8_t invis[] = {
        0xE2u, 0x81u, 0xA0u, /* U+2060 */
        0xE2u, 0x81u, 0xA6u, /* U+2066 */
        0xC2u, 0xADu         /* U+00AD */
    };
    for (int i = 0; i < 15 && !lb_is_tripped(&s); i++) {
        (void)lb_feed(&s, invis, sizeof(invis));
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_CHAR_STREAK);

    /* 4. Homoglyph-varied Thue-Morse low-entropy collapse (folds to 2 symbols) */
    cfg = lb_default_config();
    cfg.char_streak_max = 0;
    cfg.ngram_repeats = 0;
    lb_init(&s, cfg);
    const char *heh_var[4] = { "\xD9\x87", "\xDB\x81", "\xDA\xBE", "\xDB\x95" };
    const char *yeh_var[4] = { "\xD9\x8A", "\xDB\x8C", "\xD9\x89", "\xDB\x92" };
    for (unsigned i = 0; i < 220 && !lb_is_tripped(&s); i++) {
        unsigned x = i, p = 0;
        while (x) { p ^= (x & 1u); x >>= 1; }
        const char *sym = p ? yeh_var[i & 3u] : heh_var[i & 3u];
        (void)lb_feed(&s, (const uint8_t *)sym, strlen(sym));
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_LOW_ENTROPY);
}

static void test_empty_think_and_tag_hardening(void) {
    lb_state s;
    lb_config cfg = lb_default_config();
    cfg.think_budget_cp = 5;

    /* 1. Exact think budget boundary: closing </think> must NOT consume budget */
    lb_init(&s, cfg);
    const char *exact = "<think>12345</think>visible answer";
    feed_chunked_raw(&s, (const uint8_t *)exact, strlen(exact), 1);
    CHECK(!lb_is_tripped(&s));
    CHECK(s.think_cp_count == 5);

    /* 2. Exceeding budget by 1 codepoint trips think_budget */
    lb_init(&s, cfg);
    const char *over = "<think>123456</think>";
    feed_chunked_raw(&s, (const uint8_t *)over, strlen(over), 1);
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_THINK_BUDGET);

    /* 3. Fake/empty Thoughts loop across heterogeneous tag variants & whitespace */
    lb_init(&s, lb_default_config());
    const char *empty_loop =
        "<think></think>\n"
        "<thought>   \t </thought>"
        "<|thought|>\xE2\x80\x8B<|/thought|>"
        "<|begin_of_thought|>\r\n<|end_of_thought|>";
    feed_chunked_raw(&s, (const uint8_t *)empty_loop, strlen(empty_loop), 1);
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_EMPTY_THINK);
    CHECK(s.ev.detail == 4);

    /* 4. Case-insensitive empty <THINK></THINK> and unmatched closing tags */
    lb_init(&s, lb_default_config());
    const char *case_empty = "<THINK></THINK><Think> </Think><THOUGHT></THOUGHT><|THINK|><|/THINK|>";
    (void)lb_feed(&s, (const uint8_t *)case_empty, strlen(case_empty));
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_EMPTY_THINK);

    lb_init(&s, lb_default_config());
    const char *unmatched = "</think></thought><|/thought|><|/think|>";
    (void)lb_feed(&s, (const uint8_t *)unmatched, strlen(unmatched));
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_EMPTY_THINK);

    /* 5. Mixed whitespace-only stall inside an open <think> block */
    cfg = lb_default_config();
    cfg.ngram_repeats = 0;
    lb_init(&s, cfg);
    const char *open_ws = "<think>";
    (void)lb_feed(&s, (const uint8_t *)open_ws, strlen(open_ws));
    const char *ws_mix = " \n\t\r  \n \t\r \n  \t \r\n";
    for (int i = 0; i < 10 && !lb_is_tripped(&s); i++) {
        (void)lb_feed(&s, (const uint8_t *)ws_mix, strlen(ws_mix));
    }
    CHECK(lb_is_tripped(&s));
    CHECK(s.ev.reason == LB_TRIP_EMPTY_THINK);

    /* 6. Comparisons '<' and '>' inside real <think> block must not corrupt count */
    cfg = lb_default_config();
    cfg.think_budget_cp = 30;
    lb_init(&s, cfg);
    const char *cmp_think = "<think>if (a < b && c > d) ok</think>done";
    feed_chunked_raw(&s, (const uint8_t *)cmp_think, strlen(cmp_think), 1);
    CHECK(!lb_is_tripped(&s));
    CHECK(s.think_cp_count == strlen("if (a < b && c > d) ok"));
}

static void test_sse_split_chunks_escapes_and_long_lines(void) {
    lb_state st;
    lb_sse_state sse;

    /* 1. BOM + CRLF + bare CR + multiline JSON + split surrogate pairs + escaped key */
    const char *sse_ok =
        "\xEF\xBB\xBF"
        "data: {\"choices\":[{\"delta\":{\"cont\\u0065nt\":\"Hi \\uD83D\\uDE00 \"}}]}\r\n\r\n"
        "data: {\"choices\":[{\"delta\":\r"
        "data: {\"content\":\"\\uD83D\\uD83D\\uDE00 \\uD83Dx \\uDC00 \\u12\\\" \\u0000\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"\xD9\"}}]}\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"\x87 ok\"}}]}\n\n"
        "data: [DONE]\n\n";

    for (size_t chunk = 1; chunk <= 7; chunk++) {
        lb_init(&st, lb_default_config());
        lb_sse_init(&sse, &st);
        feed_chunked_sse(&sse, (const uint8_t *)sse_ok, strlen(sse_ok), chunk);
        CHECK(!lb_is_tripped(&st));
        CHECK(st.cp_count > 10);
    }

    /* 2. Split \u0647 / \u06c1 homoglyph streak fed 1 byte at a time across surrogate/escape boundaries */
    lb_config cfg = lb_default_config();
    cfg.ngram_repeats = 0;
    lb_init(&st, cfg);
    lb_sse_init(&sse, &st);
    const char *sse_trip_chunk = "data: {\"choices\":[{\"delta\":{\"content\":\"\\u0647\\u06c1\"}}]}\n";
    for (int i = 0; i < 20 && !lb_is_tripped(&st); i++) {
        for (size_t j = 0; j < strlen(sse_trip_chunk) && !lb_is_tripped(&st); j++) {
            (void)lb_sse_feed(&sse, (const uint8_t *)&sse_trip_chunk[j], 1);
        }
    }
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_CHAR_STREAK);
    CHECK(st.ev.detail == 32);

    /* 3. Single >20 KB SSE line (exceeds old 16384 buffer) with repetition after byte 18,000 */
    static uint8_t huge_line[24576];
    size_t pos = 0;
    const char *hdr = "data: {\"meta\":\"";
    memcpy(huge_line + pos, hdr, strlen(hdr));
    pos += strlen(hdr);
    for (size_t i = 0; i < 18000; i++) {
        huge_line[pos++] = (uint8_t)('a' + (i % 26u));
    }
    const char *mid = "\",\"choices\":[{\"delta\":{\"content\":\"";
    memcpy(huge_line + pos, mid, strlen(mid));
    pos += strlen(mid);
    for (size_t i = 0; i < 40; i++) {
        memcpy(huge_line + pos, "\\u0647", 6);
        pos += 6;
    }
    const char *trl = "\"}}]}\n";
    memcpy(huge_line + pos, trl, strlen(trl));
    pos += strlen(trl);

    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    feed_chunked_sse(&sse, huge_line, pos, 137);
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_CHAR_STREAK);

    /* 4. Gemini "thought": true + "text" and "reasoning" / "thinking" keys */
    cfg = lb_default_config();
    cfg.think_budget_cp = 15;
    lb_init(&st, cfg);
    lb_sse_init(&sse, &st);
    const char *gem_sse =
        "data: {\"candidates\":[{\"content\":{\"parts\":[{\"thought\":true,\"text\":\"0123456789\"}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"thinking\":\"abcdefgh\"}}]}\n\n";
    feed_chunked_sse(&sse, (const uint8_t *)gem_sse, strlen(gem_sse), 1);
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_THINK_BUDGET);
}

static void test_sse_empty_thoughts_and_stall_traps(void) {
    lb_state st;
    lb_sse_state sse;

    /* 1. Empty reasoning_content: "" flood */
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    const char *empty_rc = "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"\"}}]}\n\n";
    for (int i = 0; i < 20 && !lb_is_tripped(&st); i++) {
        (void)lb_sse_feed(&sse, (const uint8_t *)empty_rc, strlen(empty_rc));
    }
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_EMPTY_THINK);

    /* 2. Whitespace-only reasoning_content flood (alternating tokens) */
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    const char *ws_rc[4] = {
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\" \"}}]}\n",
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"\\n\"}}]}\n",
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"\\t\"}}]}\n",
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"\\u200B\"}}]}\n"
    };
    for (int i = 0; i < 20 && !lb_is_tripped(&st); i++) {
        const char *l = ws_rc[i & 3];
        (void)lb_sse_feed(&sse, (const uint8_t *)l, strlen(l));
    }
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_EMPTY_THINK);

    /* 3. Empty SSE delta stall flood */
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    const char *empty_delta = "data: {\"choices\":[{\"delta\":{}}]}\n\n";
    for (int i = 0; i < 40 && !lb_is_tripped(&st); i++) {
        (void)lb_sse_feed(&sse, (const uint8_t *)empty_delta, strlen(empty_delta));
    }
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_STREAM_STALL);

    /* 4. Unclosed JSON data: stall flood */
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    const char *unclosed = "data: {\"choices\":[{\"delta\":\n";
    for (int i = 0; i < 80 && !lb_is_tripped(&st); i++) {
        (void)lb_sse_feed(&sse, (const uint8_t *)unclosed, strlen(unclosed));
    }
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_STREAM_STALL);

    /* 5. SSE comment heartbeat flood */
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    const char *comment = ": keep-alive\n";
    for (int i = 0; i < 300 && !lb_is_tripped(&st); i++) {
        (void)lb_sse_feed(&sse, (const uint8_t *)comment, strlen(comment));
    }
    CHECK(lb_is_tripped(&st));
    CHECK(st.ev.reason == LB_TRIP_STREAM_STALL);

    /* 6. Healthy stream with spaces/newlines between words and [DONE] passes */
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    const char *healthy =
        "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"Check\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\" \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"bounds.\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"Result\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\" \"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"is 42.\"}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";
    feed_chunked_sse(&sse, (const uint8_t *)healthy, strlen(healthy), 3);
    CHECK(!lb_is_tripped(&st));
}

static void test_sse_malformed_truncated_and_fuzz_stress(void) {
    lb_state st;
    lb_sse_state sse;

    /* 1. Corpus of malformed/truncated payloads followed by clean recovery */
    const char *malformed_corpus[] = {
        "\xEF\xBBx: bad bom\ndata: {\"content\":\"ok\"}\n",
        "data: {\"content\":\"unterminated string\ndata: {\"content\":\"recovered\"}\n",
        "data: {\"content\":\"trailing backslash\\\ndata: {\"content\":\"ok\"}\n",
        "data: {\"content\":\"\\uD83D\\\ndata: {\"content\":\"ok\"}\n",
        "data: {\"content\":\"\\u12\ndata: {\"content\":\"ok\"}\n",
        "data: }}}}}]]]]]]{\"content\":\"ok\"}\n",
        "data: not_json_at_all\n\ndata: {\"content\":\"ok\"}\n",
        "data: {\"thought\":trueX,\"text\":\"plain\"}\n",
        "data: {\"content\":\"truncated_at_eof\\uD83D"
    };
    const size_t n_corpus = sizeof(malformed_corpus) / sizeof(malformed_corpus[0]);
    const size_t chunks[4] = { 1, 2, 5, 64 };
    for (size_t c = 0; c < n_corpus; c++) {
        for (size_t ci = 0; ci < 4; ci++) {
            lb_init(&st, lb_default_config());
            lb_sse_init(&sse, &st);
            feed_chunked_sse(&sse, (const uint8_t *)malformed_corpus[c],
                             strlen(malformed_corpus[c]), chunks[ci]);
            CHECK(!lb_is_tripped(&st));
        }
    }

    /* 2. Deep JSON nesting (> LB_SSE_MAX_DEPTH = 64) without OOB or UB */
    uint8_t deep[600];
    size_t dpos = 0;
    memcpy(deep + dpos, "data: ", 6);
    dpos += 6;
    for (size_t i = 0; i < 200; i++) deep[dpos++] = '{';
    for (size_t i = 0; i < 200; i++) deep[dpos++] = '}';
    deep[dpos++] = '\n';
    memcpy(deep + dpos, "data: {\"content\":\"after deep\"}\n", 32);
    dpos += 32;
    lb_init(&st, lb_default_config());
    lb_sse_init(&sse, &st);
    feed_chunked_sse(&sse, deep, dpos, 7);
    CHECK(!lb_is_tripped(&st));
    CHECK(st.cp_count == 10);

    /* 3. Deterministic fuzz-style stress (400 randomized SSE & raw streams) */
    static const char *frags[] = {
        "data: ", "data:", ":comment\n", "\n", "\r", "\r\n", "{", "}", "[", "]",
        "\"content\":", "\"reasoning_content\":", "\"text\":", "\"thought\":true,",
        "\"other\":", "\"", "\\", "\\u0647", "\\uD83D", "\\uDE00", "\\u00",
        "\\n", "<think>", "</think>", "<|thought|>", "<|/thought|>",
        "[DONE]", "\xD9\x87", "\xF0\x9F\x98\x80", "\xC0\xAF", "\xED\xA0\x80",
        "\xE2\x80\x8B", "\xFF", "abc123"
    };
    const size_t n_frags = sizeof(frags) / sizeof(frags[0]);
    uint32_t rng = 0xC0FFEE42u;
    uint8_t fuzz_buf[1024];

    for (unsigned iter = 0; iter < 1000; iter++) {
        size_t flen = 0;
        unsigned pieces = 4u + (iter % 32u);
        for (unsigned p = 0; p < pieces; p++) {
            rng = rng * 1664525u + 1013904223u;
            const char *f = frags[(rng >> 16) % n_frags];
            size_t l = strlen(f);
            if (flen + l <= sizeof(fuzz_buf)) {
                memcpy(fuzz_buf + flen, f, l);
                flen += l;
            }
        }
        /* Occasionally inject embedded NUL or partial BOM byte to stress raw binary safety */
        if ((iter & 7u) == 0u && flen > 4u) {
            fuzz_buf[iter % flen] = 0x00u;
        }
        rng = rng * 1664525u + 1013904223u;
        size_t chunk = 1u + ((rng >> 20) % 31u);

        lb_init(&st, lb_default_config());
        lb_sse_init(&sse, &st);
        feed_chunked_sse(&sse, fuzz_buf, flen, chunk);

        lb_init(&st, lb_default_config());
        feed_chunked_raw(&st, fuzz_buf, flen, chunk);
    }
}

static void test_ring_buffer_wrap_and_partial_sse_edges(void) {
    /* 1. Stress ring buffer wraparound & backward-shift hash deletions over 20,000 CPs */
    lb_config cfg = lb_default_config();
    cfg.entropy_window = LB_MAX_WINDOW;
    cfg.entropy_consecutive = 16;
    cfg.ngram_repeats = 0;
    cfg.char_streak_max = 0;
    lb_state s;
    lb_init(&s, cfg);

    uint32_t rng = 0xDEADBEEFu;
    for (size_t i = 0; i < 20000; i++) {
        rng = rng * 1664525u + 1013904223u;
        uint8_t c = (uint8_t)(33u + ((rng >> 24) % 94u));
        (void)lb_feed(&s, &c, 1u);
        CHECK(!lb_is_tripped(&s));
    }
    /* Verify frequency table sum matches exact window size (no lost/leaked counts) */
    size_t total_freq = 0;
    for (size_t i = 0; i < LB_FREQ_CAP; i++) {
        total_freq += s.freq_cnt[i];
    }
    CHECK(total_freq == LB_MAX_WINDOW);
    CHECK(s.win_count == LB_MAX_WINDOW);
    CHECK(s.fwin_count == LB_MAX_WINDOW);

    /* 2. Partial BOM (1-byte and 2-byte EOF) + embedded NUL + oversized JSON key (>32B) */
    lb_sse_state sse;
    const uint8_t bom1[1] = { 0xEFu };
    const uint8_t bom2[2] = { 0xEFu, 0xBBu };
    lb_init(&s, lb_default_config());
    lb_sse_init(&sse, &s);
    (void)lb_sse_feed(&sse, bom1, sizeof(bom1));
    lb_sse_finish(&sse);
    CHECK(!lb_is_tripped(&s));

    lb_init(&s, lb_default_config());
    lb_sse_init(&sse, &s);
    (void)lb_sse_feed(&sse, bom2, sizeof(bom2));
    lb_sse_finish(&sse);
    CHECK(!lb_is_tripped(&s));

    const uint8_t nul_and_bigkey[] =
        "data: {\"very_long_key_name_exceeding_32_bytes_buffer\":\"ignored\x00val\","
        "\"content\":\"ok\\uD83D\\uDE00\"}\r\n";
    for (size_t chunk = 1; chunk <= 5; chunk++) {
        lb_init(&s, lb_default_config());
        lb_sse_init(&sse, &s);
        feed_chunked_sse(&sse, nul_and_bigkey, sizeof(nul_and_bigkey) - 1u, chunk);
        CHECK(!lb_is_tripped(&s));
        CHECK(s.cp_count == 3u); /* 'o', 'k', U+1F600 */
    }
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
    test_utf8_strict_and_split_boundaries();
    test_repetition_collapse_traps();
    test_empty_think_and_tag_hardening();
    test_sse_split_chunks_escapes_and_long_lines();
    test_sse_empty_thoughts_and_stall_traps();
    test_sse_malformed_truncated_and_fuzz_stress();
    test_ring_buffer_wrap_and_partial_sse_edges();
    printf("test_loop_breaker: OK (15/15)\n");
    return 0;
}
