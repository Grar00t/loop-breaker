# Architecture Appendix: Deterministic Circuit Breaking for Inference Stability

## 1. Scope and Epistemic Contract

This note follows a strict evidence boundary (`NO CLAIM BEYOND THE HASH`):

- **OBSERVED:** client-side repetition collapse (`U+0647` / Arabic `ه` streaks and extended reasoning traces) on hosted chat interfaces, public upstream issue/PR discussions in open-source inference engines, and local `loop-breaker` test execution.
- **UNKNOWN:** server-side root causes, decoding parameters, or quantization configurations of closed hosted services. No claim is made about internal server defects in third-party closed gateways.

## 2. Why Gateway/Stream-Level Hard Abort Is Needed

Public discussions in open-source inference engines document why token-level penalties alone do not close this failure class:

- In `ggml-org/llama.cpp#28430`, users reported multi-turn agentic loops where DRY and presence penalties converted exact repeats into near-duplicate hallucinations rather than terminating generation, concluding that a hard abort is required.
- In `ggml-org/llama.cpp#22007`, a segment-level repetition sampler remained unmerged after maintainers expressed reluctance to add a new sampler for model-level looping, while users reported loops persisting at `temperature = 1.0` and DRY degrading exact-match tool calls even at `0.05`.
- In `vllm-project/vllm#52673`, engine-level request repetition detection (`RepetitionDetectionParams`) and reasoning loop breakers were introduced as a dedicated mitigation layer.

Placing a deterministic circuit breaker at the streaming boundary decouples loop termination from model weights, sampler chains, and grammar constraints, avoiding token-weight distortion on valid tool calls or code.

## 3. Passive Client-Side Artifact Receipt

`evidence/ds-main-js-receipt.txt` records a local, read-only static inspection (no execution, no network requests) of a third-party client bundle (`main.ff33742169.js`, `1,691,466` bytes, SHA-256 `766c9fc7ac4ab137651a84237377a34f8d45fc8c86269bb538a94cf4d3633327`). The third-party file itself is excluded from this repository.

## 4. Verification Summary (`v0.1.0`)

- **Compiler:** `cc -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror` (zero warnings).
- **Sanitizers:** AddressSanitizer + UndefinedBehaviorSanitizer (`make san`, `5/5` tests pass).
- **Negative controls:** natural Arabic prose and C source with bounded `<think>` block pass without false trips.
