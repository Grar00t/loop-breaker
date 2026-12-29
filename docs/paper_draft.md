# Streaming Repetition Collapse and Deterministic Boundary Circuit Breaking (Draft)

## Scope and Epistemic Contract

This note follows a strict evidence boundary (`NO CLAIM BEYOND THE HASH`):

- **OBSERVED:** client-side repetition streaks (including Arabic `U+0647`) during hosted chat sessions, public upstream inference-engine issue/PR records (`ggml-org/llama.cpp#28430`, `ggml-org/llama.cpp#22007`, `vllm-project/vllm#52673`), passive local static keyword counts on a saved client bundle, and local `Grar00t/loop-breaker` build/test runs (`v0.1.0` tag `972d2c2`, `main` `52a0a38`).
- **UNKNOWN:** server-side model weights, decoding parameters, quantization states, and internal root causes of closed hosted gateways. Client-side bundles do not prove shared weights or identical server stacks across vendors.

## 1. Failure Class (`LLM06:2026`)

Autoregressive decoder-only transformers can enter degenerate repetition loops (single-character streaks, multi-character n-gram cycles, or unbounded reasoning blocks). Public upstream engineering threads document two operational limits of token-level sampler penalties alone:

- `ggml-org/llama.cpp#28430`: DRY and presence penalties converted exact repeats into near-duplicate loops in multi-turn agentic runs instead of terminating generation, motivating a hard stream abort.
- `ggml-org/llama.cpp#22007`: loops persisted at `temperature = 1.0`, while DRY degraded exact-match structured tool calls even at `0.05`.
- `vllm-project/vllm#52673`: engine-level request repetition detection (`RepetitionDetectionParams`) and reasoning loop breakers were introduced as a dedicated mitigation layer.

## 2. Passive Client-Bundle Static Receipt

Local read-only static inspection (no execution, no network requests) of `main.ff33742169.js` (`1,691,466` bytes; SHA-256 `766c9fc7ac4ab137651a84237377a34f8d45fc8c86269bb538a94cf4d3633327`), recorded in `evidence/ds-main-js-receipt.txt` (SHA-256 `c7feab1534f9fc6abd924b25556ead1366f20238ac075c69ec4d3d28bd5ef5c1`), observed literal keyword counts:

- `finish_reason`: `6`
- `truncated`: `2`
- `stop_reason`: `0`
- `max_tokens`: `0`

Boundary caveat: literal keyword absence in a minified client bundle does **not** prove the absence of obfuscated or differently named client-side guards. The third-party bundle itself is excluded from this repository.

## 3. Reliability & Fail-Closed Requirement for Downstream Pipelines

For latency-bounded or safety-critical downstream consumers (such as local agent tool runners or embedded assistive text-to-speech pipelines), an unbounded repetition stream causes resource exhaustion, blocked audio/UI output, and degraded user trust. Reliability requires separating two independent concerns:

1. **Stream stability (`fail-closed` abort):** deterministic, constant-memory detection and hard termination at the UTF-8 stream boundary, independent of upstream model weights or sampler chains.
2. **Output policy / tone auditing:** evaluated separately using anonymized, timestamped prompt-output fixtures with all personal identifiers, accounts, and endpoints redacted.

## 4. Reference Mitigation (`Grar00t/loop-breaker`)

`Grar00t/loop-breaker` implements a zero-heap, zero-third-party-dependency ISO C99 streaming circuit breaker (`libc` + `libm` only) operating on UTF-8 codepoint streams (not internal server token IDs):

- Rules: `char_streak` (default `32`), `ngram_loop` (`4..64`, `4` repeats), `low_entropy` (window `128`, `< 1.20` bits for `32` steps), and cumulative `think_budget` (default `4096` codepoints across `<think>...</think>` blocks).
- Verification: `cc -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror` (`5/5` tests pass, including Arabic prose, C source, and overlap-free Thue-Morse negative controls) and `ASan+UBSan` (`make san`, `5/5` pass).
