#include "loop_breaker.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(void) {
    fprintf(stderr,
            "usage: lb-check [--streak N] [--ngram-min N] [--ngram-max N] "
            "[--ngram-rep N] [--entropy-win N] [--entropy-min F] "
            "[--entropy-steps N] [--think-budget N] [--quiet]\n");
}

int main(int argc, char **argv) {
    lb_config cfg = lb_default_config();
    bool quiet = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quiet") == 0) {
            quiet = true;
        } else if (strcmp(argv[i], "--streak") == 0 && i + 1 < argc) {
            cfg.char_streak_max = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--ngram-min") == 0 && i + 1 < argc) {
            cfg.ngram_min_len = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--ngram-max") == 0 && i + 1 < argc) {
            cfg.ngram_max_len = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--ngram-rep") == 0 && i + 1 < argc) {
            cfg.ngram_repeats = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--entropy-win") == 0 && i + 1 < argc) {
            cfg.entropy_window = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--entropy-min") == 0 && i + 1 < argc) {
            cfg.entropy_min_bits = strtod(argv[++i], NULL);
        } else if (strcmp(argv[i], "--entropy-steps") == 0 && i + 1 < argc) {
            cfg.entropy_consecutive = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--think-budget") == 0 && i + 1 < argc) {
            cfg.think_budget_cp = (size_t)strtoul(argv[++i], NULL, 10);
        } else {
            usage();
            return 1;
        }
    }

    lb_state st;
    lb_init(&st, cfg);

    uint8_t buf[4096];
    size_t nread = 0;
    while ((nread = fread(buf, 1, sizeof(buf), stdin)) > 0) {
        size_t used = lb_feed(&st, buf, nread);
        if (!quiet && used > 0) {
            (void)fwrite(buf, 1, used, stdout);
        }
        if (lb_is_tripped(&st)) {
            fprintf(stderr,
                    "{\"tripped\":true,\"reason\":\"%s\",\"bytes\":%zu,"
                    "\"codepoints\":%zu,\"detail\":%zu,\"entropy_bits\":%.4f}\n",
                    lb_reason_name(st.ev.reason),
                    st.ev.byte_count,
                    st.ev.cp_count,
                    st.ev.detail,
                    st.ev.entropy_bits);
            return 2;
        }
    }

    fprintf(stderr,
            "{\"tripped\":false,\"reason\":\"none\",\"bytes\":%zu,\"codepoints\":%zu}\n",
            st.byte_count,
            st.cp_count);
    return 0;
}
