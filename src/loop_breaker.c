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

static bool lb_ends_with_ascii(const lb_state *s, const char *lit, size_t len) {
    if (s->win_count < len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (lb_win_tail(s, len - 1u - i) != (uint32_t)(unsigned char)lit[i]) {
            return false;
        }
    }
    return true;
}

static double lb_calc_entropy(const lb_state *s, size_t w) {
    uint32_t keys[LB_MAX_WINDOW];
    uint16_t counts[LB_MAX_WINDOW];
    size_t uniq = 0;

    for (size_t i = 0; i < w; i++) {
        uint32_t cp = lb_win_tail(s, i);
        size_t j = 0;
        for (; j < uniq; j++) {
            if (keys[j] == cp) {
                counts[j]++;
                break;
            }
        }
        if (j == uniq) {
            keys[uniq] = cp;
            counts[uniq] = 1;
            uniq++;
        }
    }

    double h = 0.0;
    double dw = (double)w;
    for (size_t i = 0; i < uniq; i++) {
        double p = (double)counts[i] / dw;
        h -= p * log2(p);
    }
    return h;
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
    lb_win_push(s, cp);

    if (!s->in_think) {
        if (lb_ends_with_ascii(s, "<think>", 7)) {
            s->in_think = true;
        }
    } else {
        if (lb_ends_with_ascii(s, "</think>", 8)) {
            s->in_think = false;
        } else {
            s->think_cp_count++;
            if (s->cfg.think_budget_cp > 0 && s->think_cp_count > s->cfg.think_budget_cp) {
                lb_trip(s, LB_TRIP_THINK_BUDGET, s->think_cp_count, 0.0);
                return;
            }
        }
    }

    if (s->cp_count == 1 || cp != s->last_cp) {
        s->last_cp = cp;
        s->streak_len = 1;
    } else {
        s->streak_len++;
    }
    if (s->cfg.char_streak_max > 0 && s->streak_len >= s->cfg.char_streak_max) {
        lb_trip(s, LB_TRIP_CHAR_STREAK, s->streak_len, 0.0);
        return;
    }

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

    if (s->cfg.entropy_window > 0 && s->cfg.entropy_consecutive > 0 &&
        s->win_count >= s->cfg.entropy_window) {
        double h = lb_calc_entropy(s, s->cfg.entropy_window);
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
