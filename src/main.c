#define _POSIX_C_SOURCE 200809L

#include "loop_breaker.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void) {
    fprintf(stderr,
            "usage: lb-check [--streak N] [--ngram-min N] [--ngram-max N] "
            "[--ngram-rep N] [--entropy-win N] [--entropy-min F] "
            "[--entropy-steps N] [--think-budget N] [--sse] [--quiet]\n");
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

static int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static bool parse_hex4(const uint8_t *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int d = hex_val(p[i]);
        if (d < 0) return false;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return true;
}

static size_t encode_utf8(uint32_t cp, uint8_t out[4]) {
    if (cp <= 0x7Fu) {
        out[0] = (uint8_t)cp;
        return 1;
    }
    if (cp <= 0x7FFu) {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp <= 0xFFFFu) {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    if (cp <= 0x10FFFFu) {
        out[0] = (uint8_t)(0xF0u | (cp >> 18));
        out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 4;
    }
    out[0] = 0xEFu;
    out[1] = 0xBFu;
    out[2] = 0xBDu;
    return 3;
}

/* Decode a JSON string starting right after the opening '"' into out[0..cap).
 * Advances *pos to the byte after the closing '"'. Returns decoded byte count. */
static size_t decode_json_string(const uint8_t *s, size_t len, size_t *pos,
                                 uint8_t *out, size_t cap) {
    size_t i = *pos;
    size_t n = 0;
    while (i < len) {
        uint8_t c = s[i++];
        if (c == '"') {
            *pos = i;
            return n;
        }
        if (c != '\\') {
            if (n < cap) out[n++] = c;
            continue;
        }
        if (i >= len) break;
        uint8_t esc = s[i++];
        uint8_t tmp[4];
        size_t tlen = 1;
        switch (esc) {
            case '"':  tmp[0] = '"';  break;
            case '\\': tmp[0] = '\\'; break;
            case '/':  tmp[0] = '/';  break;
            case 'b':  tmp[0] = '\b'; break;
            case 'f':  tmp[0] = '\f'; break;
            case 'n':  tmp[0] = '\n'; break;
            case 'r':  tmp[0] = '\r'; break;
            case 't':  tmp[0] = '\t'; break;
            case 'u': {
                uint32_t cp = 0xFFFDu;
                if (i + 4 <= len && parse_hex4(s + i, &cp)) {
                    i += 4;
                    if (cp >= 0xD800u && cp <= 0xDBFFu &&
                        i + 6 <= len && s[i] == '\\' && s[i + 1] == 'u') {
                        uint32_t lo = 0;
                        if (parse_hex4(s + i + 2, &lo) && lo >= 0xDC00u && lo <= 0xDFFFu) {
                            i += 6;
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                        }
                    }
                }
                tlen = encode_utf8(cp, tmp);
                break;
            }
            default:
                tmp[0] = esc;
                break;
        }
        for (size_t k = 0; k < tlen && n < cap; k++) {
            out[n++] = tmp[k];
        }
    }
    *pos = i;
    return n;
}

/* Extract "content", "reasoning_content", or "text" JSON string values from
 * an SSE "data: {...}" line and feed decoded UTF-8 into loop_breaker. */
static void sse_process_line(lb_state *st, const uint8_t *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        len--;
    }
    if (len < 5 || memcmp(line, "data:", 5) != 0) {
        return;
    }
    size_t i = 5;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    if (i + 6 <= len && memcmp(line + i, "[DONE]", 6) == 0) {
        return;
    }

    static uint8_t dec[16384];
    while (i < len && !lb_is_tripped(st)) {
        if (line[i] != '"') {
            i++;
            continue;
        }
        i++;
        size_t kstart = i;
        while (i < len && line[i] != '"') {
            if (line[i] == '\\' && i + 1 < len) {
                i += 2;
            } else {
                i++;
            }
        }
        size_t klen = i - kstart;
        if (i < len && line[i] == '"') {
            i++;
        }

        size_t j = i;
        while (j < len && (line[j] == ' ' || line[j] == '\t')) {
            j++;
        }
        if (j >= len || line[j] != ':') {
            continue;
        }
        j++;
        while (j < len && (line[j] == ' ' || line[j] == '\t')) {
            j++;
        }
        if (j >= len || line[j] != '"') {
            i = j;
            continue;
        }

        bool is_reasoning = (klen == 17 && memcmp(line + kstart, "reasoning_content", 17) == 0);
        bool is_content   = (klen == 7  && memcmp(line + kstart, "content", 7) == 0);
        bool is_text      = (klen == 4  && memcmp(line + kstart, "text", 4) == 0);

        j++; /* skip opening '"' of value */
        if (is_reasoning || is_content || is_text) {
            size_t dlen = decode_json_string(line, len, &j, dec, sizeof(dec));
            if (dlen > 0) {
                if (is_reasoning) lb_set_thinking(st, true);
                (void)lb_feed(st, dec, dlen);
                if (is_reasoning) lb_set_thinking(st, false);
            }
        } else {
            /* Skip non-target JSON string value safely. */
            while (j < len && line[j] != '"') {
                if (line[j] == '\\' && j + 1 < len) {
                    j += 2;
                } else {
                    j++;
                }
            }
            if (j < len && line[j] == '"') j++;
        }
        i = j;
    }
}

static bool parse_size_arg(const char *s, size_t *out) {
    if (!s || s[0] == '\0' || s[0] == '-') return false;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') return false;
    *out = (size_t)v;
    return true;
}

static bool parse_double_arg(const char *s, double *out) {
    if (!s || s[0] == '\0') return false;
    char *end = NULL;
    errno = 0;
    double v = strtod(s, &end);
    if (errno != 0 || end == s || *end != '\0') return false;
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
        } else {
            usage();
            return 1;
        }
    }

    lb_state st;
    lb_init(&st, cfg);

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
            if (!quiet && used > 0) {
                (void)write_all(STDOUT_FILENO, buf, used);
            }
            if (lb_is_tripped(&st)) {
                print_trip_event(&st);
                return 2;
            }
        } else {
            for (ssize_t k = 0; k < nread; k++) {
                uint8_t b = buf[k];
                if (sse_len < sizeof(sse_line)) {
                    sse_line[sse_len++] = b;
                }
                if (b == '\n' || sse_len == sizeof(sse_line)) {
                    if (!quiet) {
                        (void)write_all(STDOUT_FILENO, sse_line, sse_len);
                    }
                    sse_process_line(&st, sse_line, sse_len);
                    sse_len = 0;
                    if (lb_is_tripped(&st)) {
                        print_trip_event(&st);
                        return 2;
                    }
                }
            }
        }
    }

    if (sse_mode && sse_len > 0) {
        if (!quiet) {
            (void)write_all(STDOUT_FILENO, sse_line, sse_len);
        }
        sse_process_line(&st, sse_line, sse_len);
        if (lb_is_tripped(&st)) {
            print_trip_event(&st);
            return 2;
        }
    }

    fprintf(stderr,
            "{\"tripped\":false,\"reason\":\"none\",\"bytes\":%zu,\"codepoints\":%zu}\n",
            st.byte_count,
            st.cp_count);
    return 0;
}
