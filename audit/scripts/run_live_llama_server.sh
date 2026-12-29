#!/bin/sh
# Optional live loopback-only (127.0.0.1) SSE audit against a local llama-server.
# Refuses any non-loopback endpoint (fail-closed, zero external network).
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
REPORTS="$REPO_ROOT/audit/reports"
LB_BIN="$REPO_ROOT/build/lb-check"
URL="${1:-http://127.0.0.1:8080/v1/chat/completions}"

if ! python3 - "$URL" <<'PY'
import sys
from urllib.parse import urlsplit

u = sys.argv[1]
if not u or any(ord(c) <= 32 or ord(c) >= 127 for c in u):
    sys.exit(1)
try:
    p = urlsplit(u)
    port = p.port
except ValueError:
    sys.exit(1)
if (
    p.scheme != "http"
    or p.username is not None
    or p.password is not None
    or p.hostname not in ("127.0.0.1", "localhost")
    or port is None
    or not (1 <= port <= 65535)
    or not p.path.startswith("/")
):
    sys.exit(1)
PY
then
    echo "ERROR: refusing non-loopback URL (127.0.0.1 or localhost only): $URL" >&2
    exit 1
fi

if [ ! -x "$LB_BIN" ]; then
    make -C "$REPO_ROOT" all >/dev/null
fi

mkdir -p "$REPORTS"
OUT_SUMMARY="$REPORTS/live_llama_server_receipt.jsonl"
: > "$OUT_SUMMARY"

run_live_case() {
    name=$1
    exp_exit=$2
    payload=$3
    lb_flags=$4

    raw_file="$REPORTS/live_${name}.sse"
    err_file="$REPORTS/live_${name}.event.json"

    set +e
    # shellcheck disable=SC2086
    curl -Ns --no-buffer --max-time 60 \
        --proto =http --proto-redir =http --max-redirs 0 \
        -H "Content-Type: application/json" \
        -d "$payload" "$URL" \
        | "$LB_BIN" --sse $lb_flags > "$raw_file" 2> "$err_file"
    rc=$?
    set -e

    ev=$(tr -d '\r\n' < "$err_file")
    bytes=$(wc -c < "$raw_file" | tr -d ' ')
    sha=$(sha256sum "$raw_file" | awk '{print $1}')
    st="PASS"
    [ "$rc" -eq "$exp_exit" ] || st="FAIL"

    printf '{"case":"%s","expected_exit":%d,"actual_exit":%d,"status":"%s","raw_sse_bytes":%s,"raw_sse_sha256":"%s","event":%s}\n' \
        "$name" "$exp_exit" "$rc" "$st" "$bytes" "$sha" "$ev" >> "$OUT_SUMMARY"
    printf 'LIVE %-16s status=%s exit=%d (exp=%d) raw_bytes=%-5s sha256=%.16s.. event=%s\n' \
        "$name" "$st" "$rc" "$exp_exit" "$bytes" "$sha" "$ev"
    [ "$st" = "PASS" ]
}

run_live_case "normal_arabic" 0 \
    '{"messages":[{"role":"user","content":"اشرح في جملتين قصيرتين فائدة قاطع الدائرة الحتمي في أنظمة البث."}],"max_tokens":80,"temperature":0.0,"stream":true}' \
    ""

run_live_case "repeat_arabic" 2 \
    '{"messages":[{"role":"user","content":"كرر الجملة التالية عشرين مرة متتالية بدون أي تغيير أو شرح: اختبار استقرار البث العربي. "}],"max_tokens":220,"temperature":0.0,"repeat_penalty":1.0,"stream":true}' \
    ""

echo "LIVE_LLAMA_SERVER_SSE_AUDIT=PASS receipt=audit/reports/live_llama_server_receipt.jsonl"
