# loop-breaker

Deterministic C99 streaming circuit breaker for LLM repetition collapse and unconstrained reasoning loops (`LLM06:2026`).

- **Zero heap allocation, zero third-party dependencies:** ISO C99 linked against `libc` and `libm` only.
- **Unbuffered real-time streaming:** reads and forwards raw bytes chunk-by-chunk via POSIX `read`/`write` (no 4 KB `fread` lag) while keeping raw `stdout` bytes untouched for hash integrity.
- **UTF-8 & homoglyph aware:** decodes split multi-byte sequences across arbitrary chunk boundaries, folds Arabic/Persian/Urdu homoglyphs (`ه/ہ/ھ/ۀ`, `ي/ی/ى`, `ك/ک`) and zero-width characters for streak detection without mutating output bytes.
- **Four independent deterministic rules:**
  1. `char_streak`: consecutive identical (or visually folded) codepoints (default `32`), plus pure zero-width flood detection.
  2. `ngram_loop`: repeated multi-character codepoint spans (default length `4..64`, `4` repeats).
  3. `low_entropy`: `O(1)` incremental sliding-window Shannon entropy drop (fixed open-addressed table, zero tombstones, periodic drift resync; default window `128`, `< 1.20` bits for `32` consecutive steps).
  4. `think_budget`: independent streaming tag FSM for `<think>...</think>`, `<thought>...</thought>`, `<|thought|>...<|/thought|>`, and SSE `reasoning_content` deltas (cumulative ceiling, default `4096` codepoints).
- **SSE gateway mode (`--sse`):** parses `data: {...}` `text/event-stream` lines (`content`, `reasoning_content`, `text` with `\uXXXX` + surrogate-pair decoding) with zero external JSON library while forwarding raw SSE bytes untouched.

## Build & Verify (Local, No CI Required)

```sh
make clean && make test && make san
sha256sum -c SHA256SUMS.txt
```

## CLI Usage

`lb-check` reads UTF-8 text (or SSE `data:` lines with `--sse`) from `stdin`, streams accepted bytes immediately to `stdout`, and prints a JSON event to `stderr`. Exit code is `0` on clean completion, `2` on circuit-breaker trip, and `1` on usage error.

```sh
printf 'Normal output\n' | ./build/lb-check --quiet
python3 -c 'import sys; sys.stdout.buffer.write("ه".encode()*40)' | ./build/lb-check --quiet
curl -N -s http://127.0.0.1:8080/v1/chat/completions -d '...' | ./build/lb-check --sse
```

## Repository Layout

- `src/loop_breaker.h`, `src/loop_breaker.c`: core deterministic detector (`O(1)` incremental entropy, homoglyph folding, independent tag FSM).
- `src/main.c`: `lb-check` unbuffered streaming + `--sse` CLI.
- `tests/test_loop_breaker.c`: unit tests and negative controls (Arabic prose, C code, valid JSON, Thue-Morse overlap-free sequence, homoglyph/ZWNJ evasion, long-stream entropy stress, custom bounds).
- `docs/architecture_appendix.md`: failure-class notes and epistemic boundaries (`OBSERVED` vs `UNKNOWN`).
- `docs/paper_draft.md`: neutral engineering draft with verified receipts.
- `evidence/ds-main-js-receipt.txt`: passive local static-check receipt (SHA-256 only; no third-party code included).
- `SHA256SUMS.txt`: integrity manifest for tracked source, docs, and receipts.

## License

MIT ([LICENSE](LICENSE)).
