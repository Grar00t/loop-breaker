#ifndef LOOP_BREAKER_H
#define LOOP_BREAKER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LB_MAX_WINDOW    512u
#define LB_FREQ_CAP      1024u /* power of 2, >= 2 * LB_MAX_WINDOW (load <= 0.5) */
#define LB_SSE_MAX_DEPTH 64u

typedef enum {
    LB_TRIP_NONE = 0,
    LB_TRIP_CHAR_STREAK,
    LB_TRIP_NGRAM_LOOP,
    LB_TRIP_LOW_ENTROPY,
    LB_TRIP_THINK_BUDGET,
    LB_TRIP_EMPTY_THINK,
    LB_TRIP_STREAM_STALL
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
    size_t empty_think_max;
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

    /* Strict RFC 3629 UTF-8 incremental decoder */
    uint8_t utf8_buf[4];
    uint8_t utf8_lower;
    uint8_t utf8_upper;
    size_t utf8_len;
    size_t utf8_need;
    size_t last_cp_bytes;

    /* Sliding window for O(1) incremental entropy (folded keys) */
    uint32_t win[LB_MAX_WINDOW];
    size_t win_head;
    size_t win_count;

    /* Zero-width-stripped, homoglyph-folded sliding window for n-gram loops */
    uint32_t fwin[LB_MAX_WINDOW];
    size_t fwin_head;
    size_t fwin_count;

    /* O(1) incremental sliding-window frequency table (zero heap, no tombstones) */
    uint32_t freq_key[LB_FREQ_CAP];
    uint16_t freq_cnt[LB_FREQ_CAP];
    double ent_sum_clogc;
    size_t ent_ops;

    uint32_t last_folded_cp;
    size_t streak_len;
    size_t zw_streak_len;
    size_t low_entropy_steps;

    /* Independent streaming tag FSM for reasoning blocks */
    char tag_buf[32];
    size_t tag_len;
    size_t tag_pending_cp;
    size_t tag_pending_sub;
    bool in_think;
    bool ext_think;
    bool think_block_substantive;
    size_t think_cp_count;
    size_t empty_think_blocks;
    size_t think_ws_streak;

    size_t byte_count;
    size_t cp_count;
    size_t substantive_cp_count;
} lb_state;

typedef struct {
    lb_state *lb;

    /* Optional UTF-8 BOM stripping at stream offset 0 */
    uint8_t bom_pos;
    bool bom_done;

    /* SSE line / event framing */
    uint8_t line_state;
    uint8_t prefix_len;
    char prefix_buf[8];
    bool prev_cr;
    bool in_event;
    bool event_had_substantive;
    bool line_is_done;
    uint8_t done_pos;
    size_t empty_sse_streak;
    size_t empty_think_sse_streak;
    size_t raw_empty_data_lines;
    size_t comment_streak;

    /* Streaming JSON extractor (zero-heap, arbitrary line & chunk splits) */
    uint8_t jstate;
    uint8_t jstr_role;
    char key_buf[32];
    size_t key_len;
    bool key_overflow;
    bool val_substantive;

    /* JSON escape & UTF-16 surrogate pair state across chunk splits */
    uint8_t esc_state;
    uint8_t pending_u_bs;
    uint32_t esc_uval;
    uint32_t hi_surrogate;

    /* Container nesting stack */
    uint32_t json_depth;
    uint8_t container_is_obj[LB_SSE_MAX_DEPTH];
    uint8_t obj_thought_flag[LB_SSE_MAX_DEPTH];
    bool obj_expect_key;
    bool after_key_colon;
    uint8_t target_kind;
    uint8_t bool_pos;
} lb_sse_state;

lb_config lb_default_config(void);
void lb_init(lb_state *s, lb_config cfg);
size_t lb_feed(lb_state *s, const uint8_t *data, size_t len);
void lb_set_thinking(lb_state *s, bool active);
bool lb_is_tripped(const lb_state *s);
const char *lb_reason_name(lb_reason r);

void lb_sse_init(lb_sse_state *sse, lb_state *lb);
size_t lb_sse_feed(lb_sse_state *sse, const uint8_t *data, size_t len);
void lb_sse_finish(lb_sse_state *sse);

#endif
