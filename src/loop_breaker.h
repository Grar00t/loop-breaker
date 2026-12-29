#ifndef LOOP_BREAKER_H
#define LOOP_BREAKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LB_MAX_WINDOW 512u
#define LB_FREQ_CAP   1024u /* power of 2, >= 2 * LB_MAX_WINDOW (load <= 0.5) */

typedef enum {
    LB_TRIP_NONE = 0,
    LB_TRIP_CHAR_STREAK,
    LB_TRIP_NGRAM_LOOP,
    LB_TRIP_LOW_ENTROPY,
    LB_TRIP_THINK_BUDGET
} lb_reason;

typedef struct {
    size_t char_streak_max;
    size_t ngram_min_len;
    size_t ngram_max_len;
    size_t ngram_repeats;
    size_t entropy_window;
    double entropy_min_bits;
    size_t entropy_consecutive;
    size_t think_budget_cp;
} lb_config;

typedef struct {
    lb_reason reason;
    size_t byte_count;
    size_t cp_count;
    size_t detail;
    double entropy_bits;
} lb_event;

typedef struct {
    lb_config cfg;
    lb_event ev;
    bool tripped;

    uint8_t utf8_buf[4];
    size_t utf8_len;
    size_t utf8_need;

    uint32_t win[LB_MAX_WINDOW];
    size_t win_head;
    size_t win_count;

    /* O(1) incremental sliding-window frequency table (zero heap, no tombstones) */
    uint32_t freq_key[LB_FREQ_CAP];
    uint16_t freq_cnt[LB_FREQ_CAP];
    double ent_sum_clogc;
    size_t ent_ops;

    uint32_t last_folded_cp;
    size_t streak_len;
    size_t zw_streak_len;
    size_t low_entropy_steps;

    /* Independent streaming tag FSM for <think>/<thought>/<|thought|> */
    char tag_buf[16];
    size_t tag_len;
    bool in_think;
    bool ext_think;
    size_t think_cp_count;

    size_t byte_count;
    size_t cp_count;
} lb_state;

lb_config lb_default_config(void);
void lb_init(lb_state *s, lb_config cfg);
size_t lb_feed(lb_state *s, const uint8_t *data, size_t len);
void lb_set_thinking(lb_state *s, bool active);
bool lb_is_tripped(const lb_state *s);
const char *lb_reason_name(lb_reason r);

#endif
