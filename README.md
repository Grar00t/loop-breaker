# loop-breaker

Deterministic C99 streaming circuit breaker for LLM repetition collapse and unconstrained reasoning loops (`LLM06:2026`).

- **Zero heap allocation, zero third-party dependencies:** ISO C99 linked against `libc` and `libm` only (`build/lb-check` ~17 KB).
- **UTF-8 aware:** decodes split multi-byte sequences across arbitrary stream chunks (including Arabic `U+0647` / `ه`).
- **Four independent deterministic rules:**
  1. `char_streak`: consecutive identical codepoints (default `32`).
  2. `ngram_loop`: repeated multi-character codepoint spans (default length `4..64`, `4` repeats).
  3. `low_entropy`: sliding-window Shannon entropy drop (default window `128`, `< 1.20` bits for `32` consecutive steps).
  4. `think_budget`: cumulative `<think>...</think>` codepoint ceiling that does not reset across multiple thinking blocks (default `4096`).

## Build & Verify (Local, No CI Required)

```sh
make clean && make test && make san
sha256sum -c SHA256SUMS.txt
```

## CLI Usage

`lb-check` reads UTF-8 text from `stdin`, streams accepted bytes to `stdout`, and prints a JSON event to `stderr`. Exit code is `0` on clean completion, `2` on circuit-breaker trip, and `1` on usage error.

```sh
printf 'Normal output\n' | ./build/lb-check --quiet
python3 -c 'import sys; sys.stdout.buffer.write("ه".encode()*40)' | ./build/lb-check --quiet
```

## Repository Layout

- `src/loop_breaker.h`, `src/loop_breaker.c`: core deterministic detector.
- `src/main.c`: `lb-check` streaming CLI.
- `tests/test_loop_breaker.c`: unit tests and negative controls (Arabic prose, C code, Thue-Morse overlap-free sequence).
- `docs/architecture_appendix.md`: failure-class notes and epistemic boundaries (`OBSERVED` vs `UNKNOWN`).
- `evidence/ds-main-js-receipt.txt`: passive local static-check receipt (SHA-256 only; no third-party code included).
- `SHA256SUMS.txt`: integrity manifest for tracked source, docs, and receipts.

## License

MIT ([LICENSE](LICENSE)).
