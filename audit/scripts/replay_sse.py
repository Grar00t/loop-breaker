#!/usr/bin/env python3
"""Deterministic local SSE (text/event-stream) replayer for loop-breaker audit fixtures.

Reads a JSONL fixture where each line contains {"delta": {...}} and emits
OpenAI/llama-server-compatible SSE chunks on stdout with immediate flush.
Zero external dependencies; zero network I/O.
"""
import argparse
import json
import signal
import sys
import time
from pathlib import Path


def main() -> int:
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    ap = argparse.ArgumentParser(description="Replay a JSONL delta fixture as SSE.")
    ap.add_argument("fixture", type=Path, help="Path to JSONL delta fixture")
    ap.add_argument("--delay-ms", type=float, default=0.0,
                    help="Optional inter-chunk delay in milliseconds (default: 0)")
    args = ap.parse_args()

    out = sys.stdout.buffer
    with args.fixture.open("r", encoding="utf-8") as fh:
        for idx, raw in enumerate(fh):
            line = raw.strip()
            if not line:
                continue
            obj = json.loads(line)
            delta = obj.get("delta", {})
            payload = {
                "id": f"audit-{idx}",
                "object": "chat.completion.chunk",
                "choices": [{"index": 0, "delta": delta, "finish_reason": None}],
            }
            chunk = f"data: {json.dumps(payload, ensure_ascii=True, separators=(',', ':'))}\n\n"
            try:
                out.write(chunk.encode("utf-8"))
                out.flush()
            except BrokenPipeError:
                return 0
            if args.delay_ms > 0.0:
                time.sleep(args.delay_ms / 1000.0)

    try:
        out.write(b"data: [DONE]\n\n")
        out.flush()
    except BrokenPipeError:
        return 0
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
