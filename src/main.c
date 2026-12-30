#define _POSIX_C_SOURCE 200809L

#include "loop_breaker.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void) {
    fprintf(stderr,
            "usage: lb-check [--streak N] [--ngram-min N] [--ngram-max N] "
            "[--ngram-rep N] [--entropy-win N] [--entropy-min F] "
            "[--entropy-steps N] [--think-budget N] [--empty-think N] "
            "[--sse] [--quiet]\n");
}

static bool write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        off += (size_t)w;
    }
    return true;
}

static bool parse_size_arg(const char *s, size_t *out) {
    if (!s || s[0] < '0' || s[0] > '9') {
        return false;
    }
    for (const char *p = s; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v > (unsigned long)SIZE_MAX) {
        return false;
    }
    *out = (size_t)v;
    return true;
}

static bool parse_double_arg(const char *s, double *out) {
    if (!s || s[0] == '\0' || s[0] == ' ' || s[0] == '\t' || s[0] == '\n' || s[0] == '\r') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0' || !isfinite(v) || v < 0.0) {
        return false;
    }
    *out = v;
    return true;
}

static void print_trip_event(const lb_state *st) {
    fprintf(stderr,
            "{\"tripped\":true,\"reason\":\"%s\",\"bytes\":%zu,"
            "\"codepoints\":%zu,\"detail\":%zu,\"entropy_bits\":%.4f}\n",
            lb_reason_name(st->ev.reason),
            st->ev.byte_count,
            st->ev.cp_count,
            st->ev.detail,
            st->ev.entropy_bits);
}

int main(int argc, char **argv) {
    lb_config cfg = lb_default_config();
    bool quiet = false;
    bool sse_mode = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quiet") == 0) {
            quiet = true;
        } else if (strcmp(argv[i], "--sse") == 0) {
            sse_mode = true;
        } else if (strcmp(argv[i], "--streak") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.char_streak_max)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--ngram-min") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.ngram_min_len)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--ngram-max") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.ngram_max_len)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--ngram-rep") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.ngram_repeats)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--entropy-win") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.entropy_window)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--entropy-min") == 0 && i + 1 < argc) {
            if (!parse_double_arg(argv[++i], &cfg.entropy_min_bits)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--entropy-steps") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.entropy_consecutive)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--think-budget") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.think_budget_cp)) { usage(); return 1; }
        } else if (strcmp(argv[i], "--empty-think") == 0 && i + 1 < argc) {
            if (!parse_size_arg(argv[++i], &cfg.empty_think_max)) { usage(); return 1; }
        } else {
            usage();
            return 1;
        }
    }

    lb_state st;
    lb_init(&st, cfg);

    lb_sse_state sse;
    if (sse_mode) {
        lb_sse_init(&sse, &st);
    }

    uint8_t buf[4096];
    static uint8_t sse_line[16384];
    size_t sse_len = 0;

    for (;;) {
        ssize_t nread = read(STDIN_FILENO, buf, sizeof(buf));
        if (nread < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        if (nread == 0) {
            break;
        }

        if (!sse_mode) {
            size_t used = lb_feed(&st, buf, (size_t)nread);
            if (lb_is_tripped(&st)) {
                size_t safe = (used >= st.last_cp_bytes) ? (used - st.last_cp_bytes) : 0u;
                if (!quiet && safe > 0u) {
                    (void)write_all(STDOUT_FILENO, buf, safe);
                }
                print_trip_event(&st);
                return 2;
            }
            if (!quiet && used > 0u) {
                if (!write_all(STDOUT_FILENO, buf, used)) {
                    return 1;
                }
            }
        } else {
            for (ssize_t k = 0; k < nread; k++) {
                uint8_t b = buf[k];
                if (sse_len < sizeof(sse_line)) {
                    sse_line[sse_len++] = b;
                }
                (void)lb_sse_feed(&sse, &b, 1u);
                if (lb_is_tripped(&st)) {
                    /* Suppress the tripping SSE line before reaching stdout. */
                    print_trip_event(&st);
                    return 2;
                }
                if (b == (uint8_t)'\n' || b == (uint8_t)'\r' || sse_len == sizeof(sse_line)) {
                    if (!quiet && sse_len > 0u) {
                        if (!write_all(STDOUT_FILENO, sse_line, sse_len)) {
                            return 1;
                        }
                    }
                    sse_len = 0u;
                }
            }
        }
    }

    if (sse_mode) {
        lb_sse_finish(&sse);
        if (lb_is_tripped(&st)) {
            print_trip_event(&st);
            return 2;
        }
        if (!quiet && sse_len > 0u) {
            if (!write_all(STDOUT_FILENO, sse_line, sse_len)) {
                return 1;
            }
        }
    }

    fprintf(stderr,
            "{\"tripped\":false,\"reason\":\"none\",\"bytes\":%zu,\"codepoints\":%zu}\n",
            st.byte_count,
            st.cp_count);
    return 0;
}
