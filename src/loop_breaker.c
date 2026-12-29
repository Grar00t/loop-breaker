#include "loop_breaker.h"

#include <math.h>
#include <string.h>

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
    return c;
}

void lb_init(lb_state *s, lb_config cfg) {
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
    if (cfg.entropy_window == 0 || cfg.entropy_consecutive == 0 || !(cfg.entropy_min_bits > 0.0)) {
        cfg.entropy_window = 0;
        cfg.entropy_consecutive = 0;
    } else if (cfg.entropy_window > LB_MAX_WINDOW) {
        cfg.entropy_window = LB_MAX_WINDOW;
    }
    s->cfg = cfg;
}

void lb_set_thinking(lb_state *s, bool active) {
    s->ext_think = active;
}

bool lb_is_tripped(const lb_state *s) {
    return s->tripped;
}

const char *lb_reason_name(lb_reason r) {
    switch (r) {
        case LB_TRIP_NONE:         return "none";
        case LB_TRIP_CHAR_STREAK:  return "char_streak";
        case LB_TRIP_NGRAM_LOOP:   return "ngram_loop";
        case LB_TRIP_LOW_ENTROPY:  return "low_entropy";
        case LB_TRIP_THINK_BUDGET: return "think_budget";
    }
    return "unknown";
}

static uint32_t lb_win_tail(const lb_state *s, size_t back) {
    size_t pos = (s->win_head + LB_MAX_WINDOW - 1u - back) & (LB_MAX_WINDOW - 1u);
    return s->win[pos];
}

static void lb_win_push(lb_state *s, uint32_t cp) {
    s->win[s->win_head] = cp;
    s->win_head = (s->win_head + 1u) & (LB_MAX_WINDOW - 1u);
    if (s->win_count < LB_MAX_WINDOW) {
        s->win_count++;
    }
}

/* Zero-width / directional formatting codepoints ignored during visual streak folding. */
static bool lb_is_zero_width(uint32_t cp) {
    return (cp >= 0x200Bu && cp <= 0x200Fu) || cp == 0xFEFFu || cp == 0x061Cu;
}

/* Fold visually equivalent Arabic/Persian/Urdu homoglyphs for streak detection only. */
static uint32_t lb_fold_cp(uint32_t cp) {
    switch (cp) {
        case 0x0647u: /* ه ARABIC LETTER HEH */
        case 0x06C1u: /* ہ ARABIC LETTER HEH GOAL */
        case 0x06BEu: /* ھ ARABIC LETTER HEH DOACHASHMEE */
        case 0x06C0u: /* ۀ ARABIC LETTER HEH WITH YEH ABOVE */
        case 0x06D5u: /* ە ARABIC LETTER AE */
            return 0x0647u;
        case 0x064Au: /* ي ARABIC LETTER YEH */
        case 0x06CCu: /* ی ARABIC LETTER FARSI YEH */
        case 0x0649u: /* ى ARABIC LETTER ALEF MAKSURA */
        case 0x06D2u: /* ے ARABIC LETTER YEH BARREE */
            return 0x064Au;
        case 0x0643u: /* ك ARABIC LETTER KAF */
        case 0x06A9u: /* ک ARABIC LETTER KEHEH */
            return 0x0643u;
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
    while (s->freq_cnt[idx] > 0u) {
        if (s->freq_key[idx] == cp) {
            uint16_t old_c = s->freq_cnt[idx];
            uint16_t new_c = (uint16_t)(old_c + 1u);
            s->freq_cnt[idx] = new_c;
            s->ent_sum_clogc += lb_clog2(new_c) - lb_clog2(old_c);
            return;
        }
        idx = (idx + 1u) & (LB_FREQ_CAP - 1u);
    }
    s->freq_key[idx] = cp;
    s->freq_cnt[idx] = 1u;
}

static void lb_freq_remove(lb_state *s, uint32_t cp) {
    size_t idx = lb_hash_cp(cp);
    while (s->freq_cnt[idx] > 0u) {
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
            while (s->freq_cnt[cur] > 0u) {
                size_t home = lb_hash_cp(s->freq_key[cur]);
                size_t dist_cur  = (cur - home) & (LB_FREQ_CAP - 1u);
                size_t dist_hole = (cur - hole) & (LB_FREQ_CAP - 1u);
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

/* Returns true when cp just completed an opening or closing reasoning tag. */
static bool lb_tag_fsm_step(lb_state *s, uint32_t cp) {
    if (cp == (uint32_t)'<') {
        s->tag_buf[0] = '<';
        s->tag_len = 1u;
        return false;
    }
    if (s->tag_len == 0u) {
        return false;
    }
    if (cp >= 0x20u && cp < 0x7Fu && s->tag_len < sizeof(s->tag_buf)) {
        s->tag_buf[s->tag_len++] = (char)cp;
        if (cp == (uint32_t)'>') {
            bool matched = false;
            if (!s->in_think) {
                if (lb_tag_eq(s, "<think>", 7) ||
                    lb_tag_eq(s, "<thought>", 9) ||
                    lb_tag_eq(s, "<|thought|>", 11)) {
                    s->in_think = true;
                    matched = true;
                }
            } else {
                if (lb_tag_eq(s, "</think>", 8) ||
                    lb_tag_eq(s, "</thought>", 10) ||
                    lb_tag_eq(s, "<|/thought|>", 12)) {
                    s->in_think = false;
                    matched = true;
                }
            }
            s->tag_len = 0u;
            return matched;
        }
        return false;
    }
    s->tag_len = 0u;
    return false;
}

static void lb_trip(lb_state *s, lb_reason r, size_t detail, double entropy) {
    s->tripped         = true;
    s->ev.reason       = r;
    s->ev.byte_count   = s->byte_count;
    s->ev.cp_count     = s->cp_count;
    s->ev.detail       = detail;
    s->ev.entropy_bits = entropy;
}

static void lb_on_cp(lb_state *s, uint32_t cp) {
    s->cp_count++;

    /* Maintain O(1) sliding-window frequency table before overwriting oldest slot. */
    if (s->cfg.entropy_window > 0) {
        if (s->win_count >= s->cfg.entropy_window) {
            uint32_t evicted = lb_win_tail(s, s->cfg.entropy_window - 1u);
            lb_freq_remove(s, evicted);
        }
        lb_freq_add(s, cp);
    }

    lb_win_push(s, cp);

    /* 1. Independent reasoning tag FSM + external reasoning_content state */
    bool was_think = s->in_think;
    bool tag_boundary = lb_tag_fsm_step(s, cp);
    if ((was_think && !tag_boundary) || s->ext_think) {
        s->think_cp_count++;
        if (s->cfg.think_budget_cp > 0 && s->think_cp_count > s->cfg.think_budget_cp) {
            lb_trip(s, LB_TRIP_THINK_BUDGET, s->think_cp_count, 0.0);
            return;
        }
    }

    /* 2. Character streak with homoglyph + zero-width evasion protection */
    if (lb_is_zero_width(cp)) {
        s->zw_streak_len++;
        if (s->cfg.char_streak_max > 0 && s->zw_streak_len >= s->cfg.char_streak_max) {
            lb_trip(s, LB_TRIP_CHAR_STREAK, s->zw_streak_len, 0.0);
            return;
        }
    } else {
        uint32_t fcp = lb_fold_cp(cp);
        s->zw_streak_len = 0;
        if (s->streak_len == 0 || fcp != s->last_folded_cp) {
            s->last_folded_cp = fcp;
            s->streak_len = 1;
        } else {
            s->streak_len++;
        }
        if (s->cfg.char_streak_max > 0 && s->streak_len >= s->cfg.char_streak_max) {
            lb_trip(s, LB_TRIP_CHAR_STREAK, s->streak_len, 0.0);
            return;
        }
    }

    /* 3. Multi-character n-gram loop */
    if (s->cfg.ngram_repeats >= 2 && s->cfg.ngram_min_len > 0) {
        for (size_t L = s->cfg.ngram_min_len; L <= s->cfg.ngram_max_len; L++) {
            if (L * s->cfg.ngram_repeats > s->win_count) {
                break;
            }
            bool all_same = true;
            uint32_t first = lb_win_tail(s, 0);
            for (size_t i = 1; i < L; i++) {
                if (lb_win_tail(s, i) != first) {
                    all_same = false;
                    break;
                }
            }
            if (all_same) {
                continue;
            }
            bool match = true;
            for (size_t r = 1; r < s->cfg.ngram_repeats && match; r++) {
                size_t off = r * L;
                for (size_t i = 0; i < L; i++) {
                    if (lb_win_tail(s, i) != lb_win_tail(s, off + i)) {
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
    if (s->cfg.entropy_window > 0 && s->cfg.entropy_consecutive > 0 &&
        s->win_count >= s->cfg.entropy_window) {
        double h = lb_entropy_current(s);
        if (h < s->cfg.entropy_min_bits) {
            s->low_entropy_steps++;
            if (s->low_entropy_steps >= s->cfg.entropy_consecutive) {
                lb_trip(s, LB_TRIP_LOW_ENTROPY, s->low_entropy_steps, h);
                return;
            }
        } else {
            s->low_entropy_steps = 0;
        }
    }
}

static void lb_feed_byte(lb_state *s, uint8_t b) {
    if (s->utf8_len == 0) {
        if ((b & 0x80u) == 0u) {
            lb_on_cp(s, (uint32_t)b);
        } else if ((b & 0xE0u) == 0xC0u) {
            s->utf8_buf[0] = b;
            s->utf8_len = 1;
            s->utf8_need = 2;
        } else if ((b & 0xF0u) == 0xE0u) {
            s->utf8_buf[0] = b;
            s->utf8_len = 1;
            s->utf8_need = 3;
        } else if ((b & 0xF8u) == 0xF0u) {
            s->utf8_buf[0] = b;
            s->utf8_len = 1;
            s->utf8_need = 4;
        } else {
            lb_on_cp(s, 0xFFFDu);
        }
        return;
    }

    if ((b & 0xC0u) != 0x80u) {
        s->utf8_len = 0;
        s->utf8_need = 0;
        lb_on_cp(s, 0xFFFDu);
        if (!s->tripped) {
            lb_feed_byte(s, b);
        }
        return;
    }

    s->utf8_buf[s->utf8_len++] = b;
    if (s->utf8_len == s->utf8_need) {
        uint32_t cp = 0xFFFDu;
        if (s->utf8_need == 2) {
            cp = ((uint32_t)(s->utf8_buf[0] & 0x1Fu) << 6) |
                 (uint32_t)(s->utf8_buf[1] & 0x3Fu);
        } else if (s->utf8_need == 3) {
            cp = ((uint32_t)(s->utf8_buf[0] & 0x0Fu) << 12) |
                 ((uint32_t)(s->utf8_buf[1] & 0x3Fu) << 6) |
                 (uint32_t)(s->utf8_buf[2] & 0x3Fu);
        } else if (s->utf8_need == 4) {
            cp = ((uint32_t)(s->utf8_buf[0] & 0x07u) << 18) |
                 ((uint32_t)(s->utf8_buf[1] & 0x3Fu) << 12) |
                 ((uint32_t)(s->utf8_buf[2] & 0x3Fu) << 6) |
                 (uint32_t)(s->utf8_buf[3] & 0x3Fu);
        }
        s->utf8_len = 0;
        s->utf8_need = 0;
        lb_on_cp(s, cp);
    }
}

size_t lb_feed(lb_state *s, const uint8_t *data, size_t len) {
    if (s->tripped) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        s->byte_count++;
        lb_feed_byte(s, data[i]);
        if (s->tripped) {
            return i + 1u;
        }
    }
    return len;
}
