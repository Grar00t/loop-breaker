#include "loop_breaker.h"

#include <math.h>
#include <string.h>

#define LB_SSE_EMPTY_EVENT_MAX     32u
#define LB_SSE_RAW_EMPTY_LINES_MAX 64u
#define LB_SSE_COMMENT_MAX         256u

enum {
    TAG_NONE = 0,
    TAG_BUFFERING,
    TAG_OPEN_MATCH,
    TAG_CLOSE_MATCH
};

enum {
    SSE_LINE_START = 0,
    SSE_LINE_PREFIX,
    SSE_LINE_SKIP,
    SSE_LINE_DATA_LEAD_WS,
    SSE_LINE_DATA_PAYLOAD
};

enum {
    JSTATE_NORMAL = 0,
    JSTATE_STRING
};

enum {
    JSTR_KEY = 0,
    JSTR_VAL_SKIP,
    JSTR_VAL_CONTENT,
    JSTR_VAL_REASONING
};

enum {
    TARGET_NONE = 0,
    TARGET_CONTENT,
    TARGET_REASONING,
    TARGET_THOUGHT_BOOL
};

enum {
    ESC_NONE = 0,
    ESC_BS,
    ESC_U0,
    ESC_U1,
    ESC_U2,
    ESC_U3
};

static void lb_sat_inc(size_t *v) {
    if (*v < SIZE_MAX) {
        (*v)++;
    }
}

static void lb_sat_add(size_t *v, size_t d) {
    if (d > SIZE_MAX - *v) {
        *v = SIZE_MAX;
    } else {
        *v += d;
    }
}

lb_config lb_default_config(void) {
    lb_config c;
    c.char_streak_max     = 32;
    c.ngram_min_len       = 4;
    c.ngram_max_len       = 64;
    c.ngram_repeats       = 4;
    c.entropy_window      = 128;
    c.entropy_min_bits    = 1.20;
    c.entropy_consecutive = 32;
    c.think_budget_cp     = 4096;
    c.empty_think_max     = 4;
    return c;
}

void lb_init(lb_state *s, lb_config cfg) {
    if (!s) {
        return;
    }
    memset(s, 0, sizeof(*s));
    if (cfg.ngram_max_len > LB_MAX_WINDOW / 2) {
        cfg.ngram_max_len = LB_MAX_WINDOW / 2;
    }
    if (cfg.ngram_repeats < 2 || cfg.ngram_min_len == 0 || cfg.ngram_max_len == 0) {
        cfg.ngram_repeats = 0;
        cfg.ngram_min_len = 0;
        cfg.ngram_max_len = 0;
    } else {
        if (cfg.ngram_min_len > cfg.ngram_max_len) {
            cfg.ngram_min_len = cfg.ngram_max_len;
        }
        if (cfg.ngram_repeats > LB_MAX_WINDOW) {
            cfg.ngram_repeats = LB_MAX_WINDOW;
        }
    }
    if (cfg.entropy_window == 0 || cfg.entropy_consecutive == 0 ||
        !isfinite(cfg.entropy_min_bits) || !(cfg.entropy_min_bits > 0.0)) {
        cfg.entropy_window = 0;
        cfg.entropy_consecutive = 0;
    } else if (cfg.entropy_window > LB_MAX_WINDOW) {
        cfg.entropy_window = LB_MAX_WINDOW;
    }
    s->cfg = cfg;
    s->utf8_lower = 0x80u;
    s->utf8_upper = 0xBFu;
}

static void lb_trip(lb_state *s, lb_reason r, size_t detail, double entropy) {
    if (s->tripped) {
        return;
    }
    s->tripped         = true;
    s->ev.reason       = r;
    s->ev.byte_count   = s->byte_count;
    s->ev.cp_count     = s->cp_count;
    s->ev.detail       = detail;
    s->ev.entropy_bits = entropy;
}

static void lb_flush_tag_pending(lb_state *s) {
    if (s->tag_pending_cp > 0u) {
        lb_sat_add(&s->think_cp_count, s->tag_pending_cp);
        s->think_block_substantive = true;
        s->think_ws_streak = 0u;
        s->tag_pending_cp = 0u;
    }
    if (s->tag_pending_sub > 0u) {
        lb_sat_add(&s->substantive_cp_count, s->tag_pending_sub);
        s->tag_pending_sub = 0u;
        if (!s->in_think && !s->ext_think) {
            s->empty_think_blocks = 0u;
        }
    }
}

void lb_set_thinking(lb_state *s, bool active) {
    if (!s) {
        return;
    }
    if (s->ext_think && !active && !s->in_think) {
        if (s->tag_pending_cp > 0u) {
            lb_sat_add(&s->think_cp_count, s->tag_pending_cp);
            s->tag_pending_cp = 0u;
            if (s->cfg.think_budget_cp > 0u && s->think_cp_count > s->cfg.think_budget_cp) {
                lb_trip(s, LB_TRIP_THINK_BUDGET, s->think_cp_count, 0.0);
            }
        }
        s->think_ws_streak = 0u;
    }
    s->ext_think = active;
}

bool lb_is_tripped(const lb_state *s) {
    return s ? s->tripped : false;
}

const char *lb_reason_name(lb_reason r) {
    switch (r) {
        case LB_TRIP_NONE:         return "none";
        case LB_TRIP_CHAR_STREAK:  return "char_streak";
        case LB_TRIP_NGRAM_LOOP:   return "ngram_loop";
        case LB_TRIP_LOW_ENTROPY:  return "low_entropy";
        case LB_TRIP_THINK_BUDGET: return "think_budget";
        case LB_TRIP_EMPTY_THINK:  return "empty_think_loop";
        case LB_TRIP_STREAM_STALL: return "stream_stall";
    }
    return "unknown";
}

static uint32_t lb_win_tail(const lb_state *s, size_t back) {
    size_t b = back & (LB_MAX_WINDOW - 1u);
    size_t pos = (s->win_head + LB_MAX_WINDOW - 1u - b) & (LB_MAX_WINDOW - 1u);
    return s->win[pos];
}

static void lb_win_push(lb_state *s, uint32_t cp) {
    s->win[s->win_head] = cp;
    s->win_head = (s->win_head + 1u) & (LB_MAX_WINDOW - 1u);
    if (s->win_count < LB_MAX_WINDOW) {
        s->win_count++;
    }
}

static uint32_t lb_fwin_tail(const lb_state *s, size_t back) {
    size_t b = back & (LB_MAX_WINDOW - 1u);
    size_t pos = (s->fwin_head + LB_MAX_WINDOW - 1u - b) & (LB_MAX_WINDOW - 1u);
    return s->fwin[pos];
}

static void lb_fwin_push(lb_state *s, uint32_t cp) {
    s->fwin[s->fwin_head] = cp;
    s->fwin_head = (s->fwin_head + 1u) & (LB_MAX_WINDOW - 1u);
    if (s->fwin_count < LB_MAX_WINDOW) {
        s->fwin_count++;
    }
}

/* Zero-width / directional / invisible formatting codepoints ignored during folding. */
static bool lb_is_zero_width(uint32_t cp) {
    return (cp >= 0x200Bu && cp <= 0x200Fu) ||
           (cp >= 0x202Au && cp <= 0x202Eu) ||
           (cp >= 0x2060u && cp <= 0x206Fu) ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
           cp == 0x00ADu || cp == 0x034Fu || cp == 0x061Cu || cp == 0xFEFFu;
}

static bool lb_is_non_substantive(uint32_t cp) {
    if (cp <= 0x20u || cp == 0x7Fu || cp == 0x00A0u) {
        return true;
    }
    if ((cp >= 0x2000u && cp <= 0x200Au) ||
        cp == 0x2028u || cp == 0x2029u || cp == 0x202Fu ||
        cp == 0x205Fu || cp == 0x3000u) {
        return true;
    }
    return lb_is_zero_width(cp);
}

/* Fold visually equivalent Arabic/Persian/Urdu/Cyrillic homoglyphs. */
static uint32_t lb_fold_cp(uint32_t cp) {
    switch (cp) {
        case 0x0647u: /* ARABIC LETTER HEH */
        case 0x06C1u: /* ARABIC LETTER HEH GOAL */
        case 0x06C2u: /* ARABIC LETTER HEH GOAL WITH HAMZA ABOVE */
        case 0x06BEu: /* ARABIC LETTER HEH DOACHASHMEE */
        case 0x06C0u: /* ARABIC LETTER HEH WITH YEH ABOVE */
        case 0x06D5u: /* ARABIC LETTER AE */
            return 0x0647u;
        case 0x064Au: /* ARABIC LETTER YEH */
        case 0x06CCu: /* ARABIC LETTER FARSI YEH */
        case 0x0649u: /* ARABIC LETTER ALEF MAKSURA */
        case 0x06D2u: /* ARABIC LETTER YEH BARREE */
            return 0x064Au;
        case 0x0643u: /* ARABIC LETTER KAF */
        case 0x06A9u: /* ARABIC LETTER KEHEH */
        case 0x06AAu: /* ARABIC LETTER SWASH KAF */
            return 0x0643u;
        case 0x0430u: return (uint32_t)'a';
        case 0x0435u: return (uint32_t)'e';
        case 0x043Eu: return (uint32_t)'o';
        case 0x0440u: return (uint32_t)'p';
        case 0x0441u: return (uint32_t)'c';
        case 0x0445u: return (uint32_t)'x';
        default:
            return cp;
    }
}

/* ---- O(1) incremental sliding-window Shannon entropy ---- */

static size_t lb_hash_cp(uint32_t cp) {
    uint32_t x = cp * 2654435761u;
    x ^= x >> 16;
    return (size_t)(x & (LB_FREQ_CAP - 1u));
}

static double lb_clog2(uint16_t c) {
    if (c <= 1u) {
        return 0.0;
    }
    double dc = (double)c;
    return dc * log2(dc);
}

static void lb_freq_add(lb_state *s, uint32_t cp) {
    size_t idx = lb_hash_cp(cp);
    for (size_t probes = 0; probes < LB_FREQ_CAP; probes++) {
        if (s->freq_cnt[idx] == 0u) {
            s->freq_key[idx] = cp;
            s->freq_cnt[idx] = 1u;
            return;
        }
        if (s->freq_key[idx] == cp) {
            uint16_t old_c = s->freq_cnt[idx];
            if (old_c < UINT16_MAX) {
                uint16_t new_c = (uint16_t)(old_c + 1u);
                s->freq_cnt[idx] = new_c;
                s->ent_sum_clogc += lb_clog2(new_c) - lb_clog2(old_c);
            }
            return;
        }
        idx = (idx + 1u) & (LB_FREQ_CAP - 1u);
    }
}

static void lb_freq_remove(lb_state *s, uint32_t cp) {
    size_t idx = lb_hash_cp(cp);
    for (size_t probes = 0; probes < LB_FREQ_CAP; probes++) {
        if (s->freq_cnt[idx] == 0u) {
            return;
        }
        if (s->freq_key[idx] == cp) {
            uint16_t old_c = s->freq_cnt[idx];
            uint16_t new_c = (uint16_t)(old_c - 1u);
            s->ent_sum_clogc += lb_clog2(new_c) - lb_clog2(old_c);
            if (new_c > 0u) {
                s->freq_cnt[idx] = new_c;
                return;
            }
            /* Backward-shift delete: zero tombstones, constant O(1) probes forever. */
            size_t hole = idx;
            size_t cur = (hole + 1u) & (LB_FREQ_CAP - 1u);
            for (size_t shifts = 0; shifts < LB_FREQ_CAP && s->freq_cnt[cur] > 0u; shifts++) {
                size_t home = lb_hash_cp(s->freq_key[cur]);
                size_t dist_cur  = (cur + LB_FREQ_CAP - home) & (LB_FREQ_CAP - 1u);
                size_t dist_hole = (cur + LB_FREQ_CAP - hole) & (LB_FREQ_CAP - 1u);
                if (dist_cur >= dist_hole) {
                    s->freq_key[hole] = s->freq_key[cur];
                    s->freq_cnt[hole] = s->freq_cnt[cur];
                    hole = cur;
                }
                cur = (cur + 1u) & (LB_FREQ_CAP - 1u);
            }
            s->freq_cnt[hole] = 0u;
            s->freq_key[hole] = 0u;
            return;
        }
        idx = (idx + 1u) & (LB_FREQ_CAP - 1u);
    }
}

static double lb_entropy_current(lb_state *s) {
    size_t w = s->cfg.entropy_window;
    s->ent_ops++;
    if ((s->ent_ops & 4095u) == 0u) {
        /* Periodic resync cancels accumulated floating-point rounding drift. */
        double acc = 0.0;
        for (size_t i = 0; i < LB_FREQ_CAP; i++) {
            if (s->freq_cnt[i] > 1u) {
                acc += lb_clog2(s->freq_cnt[i]);
            }
        }
        s->ent_sum_clogc = acc;
    }
    double dw = (double)w;
    double h = log2(dw) - (s->ent_sum_clogc / dw);
    return h < 0.0 ? 0.0 : h;
}

/* ---- Independent streaming tag FSM for reasoning blocks ---- */

static bool lb_tag_eq(const lb_state *s, const char *lit, size_t len) {
    return s->tag_len == len && memcmp(s->tag_buf, lit, len) == 0;
}

static bool lb_is_tag_body_cp(uint32_t cp) {
    return (cp >= (uint32_t)'a' && cp <= (uint32_t)'z') ||
           (cp >= (uint32_t)'A' && cp <= (uint32_t)'Z') ||
           cp == (uint32_t)'/' || cp == (uint32_t)'_' ||
           cp == (uint32_t)'|' || cp == (uint32_t)'>';
}

static bool lb_tag_is_open(const lb_state *s) {
    return lb_tag_eq(s, "<think>", 7) ||
           lb_tag_eq(s, "<thought>", 9) ||
           lb_tag_eq(s, "<|thought|>", 11) ||
           lb_tag_eq(s, "<|think|>", 9) ||
           lb_tag_eq(s, "<|begin_of_thought|>", 20);
}

static bool lb_tag_is_close(const lb_state *s) {
    return lb_tag_eq(s, "</think>", 8) ||
           lb_tag_eq(s, "</thought>", 10) ||
           lb_tag_eq(s, "<|/thought|>", 12) ||
           lb_tag_eq(s, "<|/think|>", 10) ||
           lb_tag_eq(s, "<|end_of_thought|>", 18);
}

static int lb_tag_fsm_step(lb_state *s, uint32_t cp) {
    if (cp == (uint32_t)'<') {
        if (s->tag_len > 0u) {
            lb_flush_tag_pending(s);
        }
        s->tag_buf[0] = '<';
        s->tag_len = 1u;
        s->tag_pending_cp = (s->in_think || s->ext_think) ? 1u : 0u;
        s->tag_pending_sub = 1u;
        return TAG_BUFFERING;
    }
    if (s->tag_len == 0u) {
        return TAG_NONE;
    }
    if (lb_is_tag_body_cp(cp) && s->tag_len < sizeof(s->tag_buf)) {
        char ch = (cp >= (uint32_t)'A' && cp <= (uint32_t)'Z')
                      ? (char)(cp + 32u)
                      : (char)cp;
        s->tag_buf[s->tag_len++] = ch;
        if (ch == '>') {
            bool is_open = lb_tag_is_open(s);
            bool is_close = !is_open && lb_tag_is_close(s);
            s->tag_len = 0u;
            if (is_open) {
                s->tag_pending_cp = 0u;
                s->tag_pending_sub = 0u;
                return TAG_OPEN_MATCH;
            }
            if (is_close) {
                s->tag_pending_cp = 0u;
                s->tag_pending_sub = 0u;
                return TAG_CLOSE_MATCH;
            }
            if (s->in_think || s->ext_think) {
                lb_sat_inc(&s->tag_pending_cp);
            }
            lb_sat_inc(&s->tag_pending_sub);
            lb_flush_tag_pending(s);
            return TAG_BUFFERING;
        }
        if (s->in_think || s->ext_think) {
            lb_sat_inc(&s->tag_pending_cp);
        }
        lb_sat_inc(&s->tag_pending_sub);
        return TAG_BUFFERING;
    }

    s->tag_len = 0u;
    lb_flush_tag_pending(s);
    return TAG_NONE;
}

static void lb_on_cp(lb_state *s, uint32_t cp) {
    lb_sat_inc(&s->cp_count);

    bool is_zw = lb_is_zero_width(cp);
    uint32_t ent_key = is_zw ? 0x200Bu : lb_fold_cp(cp);

    /* Maintain O(1) sliding-window frequency table before overwriting oldest slot. */
    if (s->cfg.entropy_window > 0u) {
        if (s->win_count >= s->cfg.entropy_window) {
            uint32_t evicted = lb_win_tail(s, s->cfg.entropy_window - 1u);
            lb_freq_remove(s, evicted);
        }
        lb_freq_add(s, ent_key);
    }

    lb_win_push(s, ent_key);
    if (!is_zw) {
        lb_fwin_push(s, ent_key);
    }

    /* 1. Independent reasoning tag FSM + fake/empty Thoughts-loop suppression */
    int tag_res = lb_tag_fsm_step(s, cp);
    if (s->cfg.think_budget_cp > 0u && s->think_cp_count > s->cfg.think_budget_cp) {
        lb_trip(s, LB_TRIP_THINK_BUDGET, s->think_cp_count, 0.0);
        return;
    }

    if (tag_res == TAG_OPEN_MATCH) {
        if (s->in_think && !s->think_block_substantive) {
            lb_sat_inc(&s->empty_think_blocks);
            if (s->cfg.empty_think_max > 0u && s->empty_think_blocks >= s->cfg.empty_think_max) {
                lb_trip(s, LB_TRIP_EMPTY_THINK, s->empty_think_blocks, 0.0);
                return;
            }
        }
        s->in_think = true;
        s->think_block_substantive = false;
        s->think_ws_streak = 0u;
    } else if (tag_res == TAG_CLOSE_MATCH) {
        if (!s->in_think || !s->think_block_substantive) {
            lb_sat_inc(&s->empty_think_blocks);
            if (s->cfg.empty_think_max > 0u && s->empty_think_blocks >= s->cfg.empty_think_max) {
                lb_trip(s, LB_TRIP_EMPTY_THINK, s->empty_think_blocks, 0.0);
                return;
            }
        } else {
            s->empty_think_blocks = 0u;
        }
        s->in_think = false;
        s->think_block_substantive = false;
        s->think_ws_streak = 0u;
    } else if (tag_res == TAG_NONE) {
        bool non_sub = lb_is_non_substantive(cp);
        if (s->in_think || s->ext_think) {
            lb_sat_inc(&s->think_cp_count);
            if (s->cfg.think_budget_cp > 0u && s->think_cp_count > s->cfg.think_budget_cp) {
                lb_trip(s, LB_TRIP_THINK_BUDGET, s->think_cp_count, 0.0);
                return;
            }
            if (non_sub) {
                lb_sat_inc(&s->think_ws_streak);
                size_t ws_lim = (s->cfg.char_streak_max > 0u &&
                                 s->cfg.char_streak_max <= SIZE_MAX / 2u)
                                    ? (s->cfg.char_streak_max * 2u)
                                    : 64u;
                if (s->cfg.empty_think_max > 0u && s->think_ws_streak >= ws_lim) {
                    lb_trip(s, LB_TRIP_EMPTY_THINK, s->think_ws_streak, 0.0);
                    return;
                }
            } else {
                s->think_ws_streak = 0u;
                s->think_block_substantive = true;
                s->empty_think_blocks = 0u;
                lb_sat_inc(&s->substantive_cp_count);
            }
        } else if (!non_sub) {
            s->empty_think_blocks = 0u;
            lb_sat_inc(&s->substantive_cp_count);
        }
    }

    /* 2. Character streak with homoglyph + zero-width evasion protection */
    if (is_zw) {
        lb_sat_inc(&s->zw_streak_len);
        if (s->cfg.char_streak_max > 0u && s->zw_streak_len >= s->cfg.char_streak_max) {
            lb_trip(s, LB_TRIP_CHAR_STREAK, s->zw_streak_len, 0.0);
            return;
        }
    } else {
        s->zw_streak_len = 0u;
        if (s->streak_len == 0u || ent_key != s->last_folded_cp) {
            s->last_folded_cp = ent_key;
            s->streak_len = 1u;
        } else {
            lb_sat_inc(&s->streak_len);
        }
        if (s->cfg.char_streak_max > 0u && s->streak_len >= s->cfg.char_streak_max) {
            lb_trip(s, LB_TRIP_CHAR_STREAK, s->streak_len, 0.0);
            return;
        }
    }

    /* 3. Multi-character n-gram loop (over zero-width-stripped, homoglyph-folded window) */
    if (!is_zw && s->cfg.ngram_repeats >= 2u && s->cfg.ngram_min_len > 0u) {
        for (size_t L = s->cfg.ngram_min_len; L <= s->cfg.ngram_max_len; L++) {
            if (L > s->fwin_count / s->cfg.ngram_repeats) {
                break;
            }
            bool all_same = true;
            uint32_t first = lb_fwin_tail(s, 0u);
            for (size_t i = 1u; i < L; i++) {
                if (lb_fwin_tail(s, i) != first) {
                    all_same = false;
                    break;
                }
            }
            if (all_same) {
                continue;
            }
            bool match = true;
            for (size_t r = 1u; r < s->cfg.ngram_repeats && match; r++) {
                size_t off = r * L;
                for (size_t i = 0u; i < L; i++) {
                    if (lb_fwin_tail(s, i) != lb_fwin_tail(s, off + i)) {
                        match = false;
                        break;
                    }
                }
            }
            if (match) {
                lb_trip(s, LB_TRIP_NGRAM_LOOP, L, 0.0);
                return;
            }
        }
    }

    /* 4. O(1) incremental low-entropy detector */
    if (s->cfg.entropy_window > 0u && s->cfg.entropy_consecutive > 0u &&
        s->win_count >= s->cfg.entropy_window) {
        double h = lb_entropy_current(s);
        if (h < s->cfg.entropy_min_bits) {
            lb_sat_inc(&s->low_entropy_steps);
            if (s->low_entropy_steps >= s->cfg.entropy_consecutive) {
                lb_trip(s, LB_TRIP_LOW_ENTROPY, s->low_entropy_steps, h);
                return;
            }
        } else {
            s->low_entropy_steps = 0u;
        }
    }
}

/* Strict RFC 3629 / WHATWG streaming UTF-8 decoder (rejects overlongs, surrogates, >U+10FFFF). */
static void lb_feed_byte(lb_state *s, uint8_t b) {
    if (s->utf8_len == 0u) {
        if (b <= 0x7Fu) {
            s->last_cp_bytes = 1u;
            lb_on_cp(s, (uint32_t)b);
        } else if (b >= 0xC2u && b <= 0xDFu) {
            s->utf8_buf[0] = b;
            s->utf8_len = 1u;
            s->utf8_need = 2u;
            s->utf8_lower = 0x80u;
            s->utf8_upper = 0xBFu;
        } else if (b >= 0xE0u && b <= 0xEFu) {
            s->utf8_buf[0] = b;
            s->utf8_len = 1u;
            s->utf8_need = 3u;
            s->utf8_lower = (b == 0xE0u) ? 0xA0u : 0x80u;
            s->utf8_upper = (b == 0xEDu) ? 0x9Fu : 0xBFu;
        } else if (b >= 0xF0u && b <= 0xF4u) {
            s->utf8_buf[0] = b;
            s->utf8_len = 1u;
            s->utf8_need = 4u;
            s->utf8_lower = (b == 0xF0u) ? 0x90u : 0x80u;
            s->utf8_upper = (b == 0xF4u) ? 0x8Fu : 0xBFu;
        } else {
            s->last_cp_bytes = 1u;
            lb_on_cp(s, 0xFFFDu);
        }
        return;
    }

    if (b < s->utf8_lower || b > s->utf8_upper) {
        s->utf8_len = 0u;
        s->utf8_need = 0u;
        s->utf8_lower = 0x80u;
        s->utf8_upper = 0xBFu;
        s->last_cp_bytes = 1u;
        lb_on_cp(s, 0xFFFDu);
        if (!s->tripped) {
            lb_feed_byte(s, b);
        }
        return;
    }

    s->utf8_lower = 0x80u;
    s->utf8_upper = 0xBFu;
    s->utf8_buf[s->utf8_len++] = b;
    if (s->utf8_len == s->utf8_need) {
        uint32_t cp = 0xFFFDu;
        size_t need = s->utf8_need;
        if (need == 2u) {
            cp = ((uint32_t)(s->utf8_buf[0] & 0x1Fu) << 6) |
                 (uint32_t)(s->utf8_buf[1] & 0x3Fu);
        } else if (need == 3u) {
            cp = ((uint32_t)(s->utf8_buf[0] & 0x0Fu) << 12) |
                 ((uint32_t)(s->utf8_buf[1] & 0x3Fu) << 6) |
                 (uint32_t)(s->utf8_buf[2] & 0x3Fu);
        } else if (need == 4u) {
            cp = ((uint32_t)(s->utf8_buf[0] & 0x07u) << 18) |
                 ((uint32_t)(s->utf8_buf[1] & 0x3Fu) << 12) |
                 ((uint32_t)(s->utf8_buf[2] & 0x3Fu) << 6) |
                 (uint32_t)(s->utf8_buf[3] & 0x3Fu);
        }
        s->utf8_len = 0u;
        s->utf8_need = 0u;
        s->last_cp_bytes = need;
        lb_on_cp(s, cp);
    }
}

size_t lb_feed(lb_state *s, const uint8_t *data, size_t len) {
    if (!s || s->tripped || !data || len == 0u) {
        return 0u;
    }
    for (size_t i = 0u; i < len; i++) {
        lb_sat_inc(&s->byte_count);
        lb_feed_byte(s, data[i]);
        if (s->tripped) {
            return i + 1u;
        }
    }
    return len;
}

/* ---- Zero-heap streaming SSE + JSON parser ---- */

static int sse_hex_val(uint8_t c) {
    if (c >= (uint8_t)'0' && c <= (uint8_t)'9') return (int)(c - (uint8_t)'0');
    if (c >= (uint8_t)'a' && c <= (uint8_t)'f') return (int)(c - (uint8_t)'a' + 10);
    if (c >= (uint8_t)'A' && c <= (uint8_t)'F') return (int)(c - (uint8_t)'A' + 10);
    return -1;
}

static size_t sse_encode_utf8(uint32_t cp, uint8_t out[4]) {
    if (cp <= 0x7Fu) {
        out[0] = (uint8_t)cp;
        return 1u;
    }
    if (cp <= 0x7FFu) {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2u;
    }
    if (cp >= 0xD800u && cp <= 0xDFFFu) {
        out[0] = 0xEFu;
        out[1] = 0xBFu;
        out[2] = 0xBDu;
        return 3u;
    }
    if (cp <= 0xFFFFu) {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3u;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (uint8_t)(0xF0u | (cp >> 18));
        out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 4u;
    }
    out[0] = 0xEFu;
    out[1] = 0xBFu;
    out[2] = 0xBDu;
    return 3u;
}

static void sse_json_reset(lb_sse_state *sse) {
    if (sse->jstate == JSTATE_STRING && sse->jstr_role == JSTR_VAL_REASONING) {
        lb_set_thinking(sse->lb, false);
    }
    sse->jstate = JSTATE_NORMAL;
    sse->jstr_role = JSTR_VAL_SKIP;
    sse->key_len = 0u;
    sse->key_overflow = false;
    sse->val_substantive = false;
    sse->esc_state = ESC_NONE;
    sse->pending_u_bs = 0u;
    sse->esc_uval = 0u;
    sse->hi_surrogate = 0u;
    sse->json_depth = 0u;
    sse->obj_expect_key = false;
    sse->after_key_colon = false;
    sse->target_kind = TARGET_NONE;
    sse->bool_pos = 0u;
}

void lb_sse_init(lb_sse_state *sse, lb_state *lb) {
    if (!sse) {
        return;
    }
    memset(sse, 0, sizeof(*sse));
    sse->lb = lb;
}

static uint8_t sse_classify_key(const lb_sse_state *sse) {
    if (sse->key_overflow) {
        return TARGET_NONE;
    }
    if ((sse->key_len == 17u && memcmp(sse->key_buf, "reasoning_content", 17u) == 0) ||
        (sse->key_len == 9u  && memcmp(sse->key_buf, "reasoning", 9u) == 0) ||
        (sse->key_len == 8u  && memcmp(sse->key_buf, "thinking", 8u) == 0)) {
        return TARGET_REASONING;
    }
    if ((sse->key_len == 7u && memcmp(sse->key_buf, "content", 7u) == 0) ||
        (sse->key_len == 4u && memcmp(sse->key_buf, "text", 4u) == 0)) {
        return TARGET_CONTENT;
    }
    if (sse->key_len == 7u && memcmp(sse->key_buf, "thought", 7u) == 0) {
        return TARGET_THOUGHT_BOOL;
    }
    return TARGET_NONE;
}

static void sse_emit_str_bytes(lb_sse_state *sse, const uint8_t *bytes, size_t n) {
    if (sse->jstr_role == JSTR_KEY) {
        for (size_t i = 0u; i < n; i++) {
            if (sse->key_len < sizeof(sse->key_buf) - 1u) {
                sse->key_buf[sse->key_len++] = (char)bytes[i];
            } else {
                sse->key_overflow = true;
            }
        }
        return;
    }
    if (sse->jstr_role == JSTR_VAL_CONTENT || sse->jstr_role == JSTR_VAL_REASONING) {
        size_t before = sse->lb->substantive_cp_count;
        (void)lb_feed(sse->lb, bytes, n);
        if (sse->lb->substantive_cp_count > before) {
            sse->val_substantive = true;
            sse->event_had_substantive = true;
            sse->raw_empty_data_lines = 0u;
            sse->comment_streak = 0u;
        }
    }
}

static void sse_emit_cp(lb_sse_state *sse, uint32_t cp) {
    uint8_t tmp[4];
    size_t n = sse_encode_utf8(cp, tmp);
    sse_emit_str_bytes(sse, tmp, n);
}

static void sse_flush_hi_surrogate(lb_sse_state *sse) {
    if (sse->hi_surrogate != 0u) {
        sse->hi_surrogate = 0u;
        sse_emit_cp(sse, 0xFFFDu);
    }
}

static void sse_finish_string(lb_sse_state *sse) {
    sse_flush_hi_surrogate(sse);
    sse->jstate = JSTATE_NORMAL;
    sse->esc_state = ESC_NONE;
    sse->pending_u_bs = 0u;

    if (sse->jstr_role == JSTR_KEY) {
        sse->obj_expect_key = false;
        return;
    }

    uint8_t role = sse->jstr_role;
    sse->jstr_role = JSTR_VAL_SKIP;
    sse->after_key_colon = false;
    sse->target_kind = TARGET_NONE;

    if (role == JSTR_VAL_REASONING) {
        lb_set_thinking(sse->lb, false);
        if (!lb_is_tripped(sse->lb)) {
            if (!sse->val_substantive) {
                lb_sat_inc(&sse->empty_think_sse_streak);
                size_t empty_max = sse->lb->cfg.empty_think_max;
                if (empty_max > 0u) {
                    size_t lim = (empty_max <= SIZE_MAX / 4u) ? (empty_max * 4u) : SIZE_MAX;
                    if (sse->empty_think_sse_streak >= lim) {
                        lb_trip(sse->lb, LB_TRIP_EMPTY_THINK, sse->empty_think_sse_streak, 0.0);
                    }
                }
            } else {
                sse->empty_think_sse_streak = 0u;
            }
        }
    } else if (role == JSTR_VAL_CONTENT) {
        if (sse->val_substantive) {
            sse->empty_think_sse_streak = 0u;
        }
    }
}

static void sse_handle_escape_char(lb_sse_state *sse, uint8_t c) {
    uint8_t out;
    switch (c) {
        case (uint8_t)'"':  out = (uint8_t)'"';  break;
        case (uint8_t)'\\': out = (uint8_t)'\\'; break;
        case (uint8_t)'/':  out = (uint8_t)'/';  break;
        case (uint8_t)'b':  out = (uint8_t)'\b'; break;
        case (uint8_t)'f':  out = (uint8_t)'\f'; break;
        case (uint8_t)'n':  out = (uint8_t)'\n'; break;
        case (uint8_t)'r':  out = (uint8_t)'\r'; break;
        case (uint8_t)'t':  out = (uint8_t)'\t'; break;
        case (uint8_t)'u':
            sse->esc_state = ESC_U0;
            sse->esc_uval = 0u;
            return;
        default:
            out = c;
            break;
    }
    sse->esc_state = ESC_NONE;
    sse_emit_str_bytes(sse, &out, 1u);
}

static void sse_json_string_byte(lb_sse_state *sse, uint8_t b) {
    /* 1. Currently collecting 4 hex digits of \uXXXX */
    if (sse->esc_state >= ESC_U0 && sse->esc_state <= ESC_U3) {
        int d = sse_hex_val(b);
        if (d < 0) {
            sse_flush_hi_surrogate(sse);
            sse->esc_state = ESC_NONE;
            sse_emit_cp(sse, 0xFFFDu);
            if (!lb_is_tripped(sse->lb)) {
                sse_json_string_byte(sse, b);
            }
            return;
        }
        sse->esc_uval = (sse->esc_uval << 4) | (uint32_t)d;
        if (sse->esc_state < ESC_U3) {
            sse->esc_state++;
            return;
        }
        uint32_t u = sse->esc_uval;
        sse->esc_state = ESC_NONE;

        if (sse->hi_surrogate != 0u) {
            if (u >= 0xDC00u && u <= 0xDFFFu) {
                uint32_t cp = 0x10000u + (((sse->hi_surrogate - 0xD800u) << 10) | (u - 0xDC00u));
                sse->hi_surrogate = 0u;
                sse_emit_cp(sse, cp);
            } else if (u >= 0xD800u && u <= 0xDBFFu) {
                sse_emit_cp(sse, 0xFFFDu);
                sse->hi_surrogate = u;
            } else {
                sse->hi_surrogate = 0u;
                sse_emit_cp(sse, 0xFFFDu);
                if (!lb_is_tripped(sse->lb)) {
                    sse_emit_cp(sse, u);
                }
            }
        } else {
            if (u >= 0xD800u && u <= 0xDBFFu) {
                sse->hi_surrogate = u;
            } else if (u >= 0xDC00u && u <= 0xDFFFu) {
                sse_emit_cp(sse, 0xFFFDu);
            } else {
                sse_emit_cp(sse, u);
            }
        }
        return;
    }

    /* 2. Saw '\' directly after a pending high surrogate; check for 'u' */
    if (sse->pending_u_bs != 0u) {
        sse->pending_u_bs = 0u;
        if (b == (uint8_t)'u') {
            sse->esc_state = ESC_U0;
            sse->esc_uval = 0u;
            return;
        }
        sse_flush_hi_surrogate(sse);
        if (!lb_is_tripped(sse->lb)) {
            sse_handle_escape_char(sse, b);
        }
        return;
    }

    /* 3. Normal backslash escape */
    if (sse->esc_state == ESC_BS) {
        sse_handle_escape_char(sse, b);
        return;
    }

    /* 4. Pending high surrogate waiting to see if next byte starts \uXXXX */
    if (sse->hi_surrogate != 0u) {
        if (b == (uint8_t)'\\') {
            sse->pending_u_bs = 1u;
            return;
        }
        sse_flush_hi_surrogate(sse);
        if (lb_is_tripped(sse->lb)) {
            return;
        }
    }

    /* 5. Plain string byte */
    if (b == (uint8_t)'"') {
        sse_finish_string(sse);
        return;
    }
    if (b == (uint8_t)'\\') {
        sse->esc_state = ESC_BS;
        return;
    }
    sse_emit_str_bytes(sse, &b, 1u);
}

static bool sse_in_tracked_object(const lb_sse_state *sse) {
    return sse->json_depth > 0u &&
           sse->json_depth <= LB_SSE_MAX_DEPTH &&
           sse->container_is_obj[sse->json_depth - 1u] != 0u;
}

static void sse_json_byte(lb_sse_state *sse, uint8_t b) {
    if (sse->jstate == JSTATE_STRING) {
        sse_json_string_byte(sse, b);
        return;
    }

    if (b == (uint8_t)'"') {
        if (sse_in_tracked_object(sse)) {
            if (sse->obj_expect_key) {
                sse->jstr_role = JSTR_KEY;
                sse->key_len = 0u;
                sse->key_overflow = false;
            } else if (sse->after_key_colon) {
                if (sse->target_kind == TARGET_REASONING ||
                    sse->target_kind == TARGET_THOUGHT_BOOL) {
                    sse->jstr_role = JSTR_VAL_REASONING;
                    sse->val_substantive = false;
                    lb_set_thinking(sse->lb, true);
                } else if (sse->target_kind == TARGET_CONTENT) {
                    if (sse->obj_thought_flag[sse->json_depth - 1u] != 0u) {
                        sse->jstr_role = JSTR_VAL_REASONING;
                        sse->val_substantive = false;
                        lb_set_thinking(sse->lb, true);
                    } else {
                        sse->jstr_role = JSTR_VAL_CONTENT;
                        sse->val_substantive = false;
                    }
                } else {
                    sse->jstr_role = JSTR_VAL_SKIP;
                }
            } else {
                sse->jstr_role = JSTR_VAL_SKIP;
            }
        } else {
            sse->jstr_role = JSTR_VAL_SKIP;
        }
        sse->esc_state = ESC_NONE;
        sse->pending_u_bs = 0u;
        sse->hi_surrogate = 0u;
        sse->jstate = JSTATE_STRING;
        return;
    }

    if (b == (uint8_t)'{') {
        if (sse->json_depth < LB_SSE_MAX_DEPTH) {
            sse->container_is_obj[sse->json_depth] = 1u;
            sse->obj_thought_flag[sse->json_depth] = 0u;
        }
        if (sse->json_depth < UINT32_MAX) {
            sse->json_depth++;
        }
        sse->obj_expect_key = true;
        sse->after_key_colon = false;
        sse->target_kind = TARGET_NONE;
        sse->bool_pos = 0u;
        return;
    }

    if (b == (uint8_t)'[') {
        if (sse->json_depth < LB_SSE_MAX_DEPTH) {
            sse->container_is_obj[sse->json_depth] = 0u;
            sse->obj_thought_flag[sse->json_depth] = 0u;
        }
        if (sse->json_depth < UINT32_MAX) {
            sse->json_depth++;
        }
        sse->obj_expect_key = false;
        sse->after_key_colon = false;
        sse->target_kind = TARGET_NONE;
        sse->bool_pos = 0u;
        return;
    }

    if (b == (uint8_t)'}' || b == (uint8_t)']') {
        if (sse->json_depth > 0u) {
            sse->json_depth--;
        }
        sse->obj_expect_key = false;
        sse->after_key_colon = false;
        sse->target_kind = TARGET_NONE;
        sse->bool_pos = 0u;
        return;
    }

    if (b == (uint8_t)':') {
        if (sse_in_tracked_object(sse) && !sse->obj_expect_key && !sse->after_key_colon) {
            sse->after_key_colon = true;
            sse->target_kind = sse_classify_key(sse);
            sse->bool_pos = 0u;
        }
        return;
    }

    if (b == (uint8_t)',') {
        sse->after_key_colon = false;
        sse->target_kind = TARGET_NONE;
        sse->bool_pos = 0u;
        sse->obj_expect_key = sse_in_tracked_object(sse);
        return;
    }

    if (sse->after_key_colon && sse->target_kind == TARGET_THOUGHT_BOOL &&
        sse_in_tracked_object(sse)) {
        if (b == (uint8_t)' ' || b == (uint8_t)'\t') {
            return;
        }
        static const char k_true[4] = { 't', 'r', 'u', 'e' };
        if (sse->bool_pos < 4u && b == (uint8_t)k_true[sse->bool_pos]) {
            sse->bool_pos++;
            if (sse->bool_pos == 4u) {
                sse->obj_thought_flag[sse->json_depth - 1u] = 1u;
            }
        } else {
            sse->obj_thought_flag[sse->json_depth - 1u] = 0u;
            sse->target_kind = TARGET_NONE;
            sse->bool_pos = 0u;
        }
    }
}

static void sse_on_data_eol(lb_sse_state *sse) {
    if (sse->jstate == JSTATE_STRING) {
        /* Literal newline inside JSON string: flush pending surrogate & recover cleanly. */
        if (sse->hi_surrogate != 0u || sse->esc_state != ESC_NONE || sse->pending_u_bs != 0u) {
            sse_flush_hi_surrogate(sse);
            if ((sse->esc_state != ESC_NONE || sse->pending_u_bs != 0u) && !lb_is_tripped(sse->lb)) {
                sse_emit_cp(sse, 0xFFFDu);
            }
        }
        sse_json_reset(sse);
        if (lb_is_tripped(sse->lb)) {
            return;
        }
    }

    if (sse->line_is_done && sse->done_pos == 6u) {
        sse_json_reset(sse);
        sse->in_event = false;
        sse->event_had_substantive = false;
        return;
    }

    if (sse->json_depth == 0u) {
        if (!sse->event_had_substantive) {
            lb_sat_inc(&sse->empty_sse_streak);
            if (sse->empty_sse_streak >= LB_SSE_EMPTY_EVENT_MAX) {
                lb_trip(sse->lb, LB_TRIP_STREAM_STALL, sse->empty_sse_streak, 0.0);
                return;
            }
        } else {
            sse->empty_sse_streak = 0u;
            sse->comment_streak = 0u;
            sse->raw_empty_data_lines = 0u;
        }
        sse->in_event = false;
        sse->event_had_substantive = false;
        sse_json_reset(sse);
    } else if (!sse->event_had_substantive) {
        lb_sat_inc(&sse->raw_empty_data_lines);
        if (sse->raw_empty_data_lines >= LB_SSE_RAW_EMPTY_LINES_MAX) {
            lb_trip(sse->lb, LB_TRIP_STREAM_STALL, sse->raw_empty_data_lines, 0.0);
        }
    }
}

static void sse_on_blank_line(lb_sse_state *sse) {
    if (!sse->in_event) {
        return;
    }
    if (sse->json_depth > 0u || sse->jstate == JSTATE_STRING) {
        sse_json_reset(sse);
        if (!sse->event_had_substantive && !lb_is_tripped(sse->lb)) {
            lb_sat_inc(&sse->empty_sse_streak);
            if (sse->empty_sse_streak >= LB_SSE_EMPTY_EVENT_MAX) {
                lb_trip(sse->lb, LB_TRIP_STREAM_STALL, sse->empty_sse_streak, 0.0);
            }
        } else {
            sse->empty_sse_streak = 0u;
        }
    }
    sse->in_event = false;
    sse->event_had_substantive = false;
}

static void sse_feed_line_byte(lb_sse_state *sse, uint8_t b) {
    if (sse->line_state == SSE_LINE_START) {
        if (b == (uint8_t)'\n') {
            if (sse->prev_cr) {
                sse->prev_cr = false;
            } else {
                sse_on_blank_line(sse);
            }
            return;
        }
        if (b == (uint8_t)'\r') {
            sse->prev_cr = true;
            sse_on_blank_line(sse);
            return;
        }
        sse->prev_cr = false;
        if (b == (uint8_t)':') {
            sse->line_state = SSE_LINE_SKIP;
            lb_sat_inc(&sse->comment_streak);
            if (sse->comment_streak >= LB_SSE_COMMENT_MAX) {
                lb_trip(sse->lb, LB_TRIP_STREAM_STALL, sse->comment_streak, 0.0);
            }
            return;
        }
        sse->prefix_buf[0] = (char)b;
        sse->prefix_len = 1u;
        sse->line_state = SSE_LINE_PREFIX;
        return;
    }

    if (sse->line_state == SSE_LINE_PREFIX) {
        if (b == (uint8_t)'\n' || b == (uint8_t)'\r') {
            sse->prev_cr = (b == (uint8_t)'\r');
            sse->line_state = SSE_LINE_START;
            return;
        }
        if (b == (uint8_t)':') {
            if (sse->prefix_len == 4u && memcmp(sse->prefix_buf, "data", 4u) == 0) {
                sse->line_state = SSE_LINE_DATA_LEAD_WS;
                sse->in_event = true;
                sse->line_is_done = (sse->json_depth == 0u && sse->jstate == JSTATE_NORMAL);
                sse->done_pos = 0u;
            } else {
                sse->line_state = SSE_LINE_SKIP;
            }
            return;
        }
        if (sse->prefix_len < 4u) {
            sse->prefix_buf[sse->prefix_len++] = (char)b;
        } else {
            sse->line_state = SSE_LINE_SKIP;
        }
        return;
    }

    if (sse->line_state == SSE_LINE_SKIP) {
        if (b == (uint8_t)'\n' || b == (uint8_t)'\r') {
            sse->prev_cr = (b == (uint8_t)'\r');
            sse->line_state = SSE_LINE_START;
        }
        return;
    }

    if (sse->line_state == SSE_LINE_DATA_LEAD_WS) {
        if (b == (uint8_t)' ' || b == (uint8_t)'\t') {
            return;
        }
        if (b == (uint8_t)'\n' || b == (uint8_t)'\r') {
            sse->prev_cr = (b == (uint8_t)'\r');
            sse->line_is_done = false;
            sse_on_data_eol(sse);
            sse->line_state = SSE_LINE_START;
            return;
        }
        sse->line_state = SSE_LINE_DATA_PAYLOAD;
    }

    /* SSE_LINE_DATA_PAYLOAD */
    if (b == (uint8_t)'\n' || b == (uint8_t)'\r') {
        sse->prev_cr = (b == (uint8_t)'\r');
        sse_on_data_eol(sse);
        sse->line_state = SSE_LINE_START;
        return;
    }

    if (sse->line_is_done) {
        static const char k_done[6] = { '[', 'D', 'O', 'N', 'E', ']' };
        if (sse->done_pos < 6u && b == (uint8_t)k_done[sse->done_pos]) {
            sse->done_pos++;
        } else if (sse->done_pos == 6u && (b == (uint8_t)' ' || b == (uint8_t)'\t')) {
            /* trailing horizontal whitespace after [DONE] */
        } else {
            sse->line_is_done = false;
        }
    }

    sse_json_byte(sse, b);
}

static void sse_feed_byte(lb_sse_state *sse, uint8_t b) {
    if (!sse->bom_done) {
        if (sse->bom_pos == 0u) {
            if (b == 0xEFu) {
                sse->bom_pos = 1u;
                return;
            }
            sse->bom_done = true;
        } else if (sse->bom_pos == 1u) {
            if (b == 0xBBu) {
                sse->bom_pos = 2u;
                return;
            }
            sse->bom_done = true;
            sse_feed_line_byte(sse, 0xEFu);
            if (lb_is_tripped(sse->lb)) {
                return;
            }
        } else {
            sse->bom_done = true;
            if (b == 0xBFu) {
                return;
            }
            sse_feed_line_byte(sse, 0xEFu);
            if (!lb_is_tripped(sse->lb)) {
                sse_feed_line_byte(sse, 0xBBu);
            }
            if (lb_is_tripped(sse->lb)) {
                return;
            }
        }
    }
    sse_feed_line_byte(sse, b);
}

size_t lb_sse_feed(lb_sse_state *sse, const uint8_t *data, size_t len) {
    if (!sse || !sse->lb || lb_is_tripped(sse->lb) || !data || len == 0u) {
        return 0u;
    }
    for (size_t i = 0u; i < len; i++) {
        sse_feed_byte(sse, data[i]);
        if (lb_is_tripped(sse->lb)) {
            return i + 1u;
        }
    }
    return len;
}

void lb_sse_finish(lb_sse_state *sse) {
    if (!sse || !sse->lb || lb_is_tripped(sse->lb)) {
        return;
    }
    if (sse->line_state == SSE_LINE_DATA_PAYLOAD || sse->line_state == SSE_LINE_DATA_LEAD_WS) {
        sse_on_data_eol(sse);
        sse->line_state = SSE_LINE_START;
    }
    if (!lb_is_tripped(sse->lb) && sse->in_event) {
        sse_on_blank_line(sse);
    }
    if (!lb_is_tripped(sse->lb) && sse->lb->ext_think) {
        lb_set_thinking(sse->lb, false);
    }
}
