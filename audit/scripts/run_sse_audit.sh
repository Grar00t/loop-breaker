#!/bin/sh
# Deterministic local SSE audit runner for loop-breaker (zero external network).
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
FIXTURES="$REPO_ROOT/audit/fixtures"
REPORTS="$REPO_ROOT/audit/reports"
LB_BIN="$REPO_ROOT/build/lb-check"

mkdir -p "$REPORTS"

if [ ! -x "$LB_BIN" ]; then
    make -C "$REPO_ROOT" all >/dev/null
fi

SUMMARY="$REPORTS/sse_audit_summary.jsonl"
: > "$SUMMARY"
FAILURES=0

run_case() {
    case_name=$1
    fixture_rel=$2
    exp_exit=$3
    exp_reason=$4
    extra_flags=$5

    fixture_path="$REPO_ROOT/$fixture_rel"
    raw_out="$REPORTS/${case_name}.sse"
    err_out="$REPORTS/${case_name}.event.json"

    set +e
    # shellcheck disable=SC2086
    python3 "$SCRIPT_DIR/replay_sse.py" "$fixture_path" \
        | "$LB_BIN" --sse $extra_flags > "$raw_out" 2> "$err_out"
    got_exit=$?
    set -e

    event_line=$(tr -d '\r\n' < "$err_out")
    raw_bytes=$(wc -c < "$raw_out" | tr -d ' ')
    raw_sha=$(sha256sum "$raw_out" | awk '{print $1}')
    fix_sha=$(sha256sum "$fixture_path" | awk '{print $1}')

    status="PASS"
    if [ "$got_exit" -ne "$exp_exit" ]; then
        status="FAIL"
    fi
    case "$event_line" in
        *"\"reason\":\"$exp_reason\""*) ;;
        *) status="FAIL" ;;
    esac

    if [ "$status" != "PASS" ]; then
        FAILURES=$((FAILURES + 1))
    fi

    printf '{"case":"%s","fixture":"%s","fixture_sha256":"%s","expected_exit":%d,"actual_exit":%d,"expected_reason":"%s","status":"%s","raw_sse_bytes":%s,"raw_sse_sha256":"%s","event":%s}\n' \
        "$case_name" "$fixture_rel" "$fix_sha" "$exp_exit" "$got_exit" "$exp_reason" "$status" "$raw_bytes" "$raw_sha" "$event_line" \
        >> "$SUMMARY"

    printf 'AUDIT %-16s status=%s exit=%d (exp=%d) raw_bytes=%-4s sha256=%.16s.. event=%s\n' \
        "$case_name" "$status" "$got_exit" "$exp_exit" "$raw_bytes" "$raw_sha" "$event_line"
}

run_case "pass_normal"     "audit/fixtures/pass_normal.jsonl"     0 "none"         ""
run_case "trip_homoglyph"  "audit/fixtures/trip_homoglyph.jsonl"  2 "char_streak"  "--ngram-rep 0"
run_case "trip_think_loop" "audit/fixtures/trip_think_loop.jsonl" 2 "think_budget" "--think-budget 100"
run_case "trip_ngram_json" "audit/fixtures/trip_ngram_json.jsonl" 2 "ngram_loop"   ""

(
    cd "$REPORTS"
    sha256sum \
        pass_normal.sse pass_normal.event.json \
        trip_homoglyph.sse trip_homoglyph.event.json \
        trip_think_loop.sse trip_think_loop.event.json \
        trip_ngram_json.sse trip_ngram_json.event.json \
        sse_audit_summary.jsonl > SHA256SUMS.txt
    sha256sum -c SHA256SUMS.txt >/dev/null
)

if [ "$FAILURES" -ne 0 ]; then
    echo "SSE_AUDIT=FAIL failures=$FAILURES" >&2
    exit 1
fi

echo "SSE_AUDIT=PASS cases=4 reports=audit/reports/SHA256SUMS.txt"
