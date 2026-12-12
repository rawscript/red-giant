#!/usr/bin/env bash
# Run concurrent, integrity-checked RGTP file pulls from one puller host.
# Intended for Linux, macOS, and Termux; invoke with `bash`, so an executable
# file mode is not required after a source checkout.
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  bash tools/live-network-matrix.sh \
    --bin-dir build --server HOST:PORT --exposure HEX_ID \
    --aead aead.key --manifest manifest.key --expected-sha SHA256 \
    [--concurrency 4] [--output-dir live-test-results/run-1]

Runs independent pullers concurrently, SHA-256 verifies every output, and
writes summary.tsv plus one stdout/stderr log per puller. Keys are never
printed or copied by this script.
EOF
}

BIN_DIR=build
CONCURRENCY=1
OUTPUT_DIR=live-test-results/"$(date +%Y%m%d-%H%M%S)"
SERVER=
EXPOSURE=
AEAD=
MANIFEST=
EXPECTED_SHA=

while [ "$#" -gt 0 ]; do
  case "$1" in
    --bin-dir) BIN_DIR=$2; shift 2 ;;
    --server) SERVER=$2; shift 2 ;;
    --exposure) EXPOSURE=$2; shift 2 ;;
    --aead) AEAD=$2; shift 2 ;;
    --manifest) MANIFEST=$2; shift 2 ;;
    --expected-sha) EXPECTED_SHA=$2; shift 2 ;;
    --concurrency) CONCURRENCY=$2; shift 2 ;;
    --output-dir) OUTPUT_DIR=$2; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

fail() { echo "Error: $*" >&2; exit 2; }
case "$CONCURRENCY" in ''|*[!0-9]*) fail '--concurrency must be a positive integer' ;; esac
[ "$CONCURRENCY" -gt 0 ] || fail '--concurrency must be a positive integer'
[ -n "$SERVER" ] && [ -n "$EXPOSURE" ] && [ -n "$AEAD" ] && [ -n "$MANIFEST" ] && [ -n "$EXPECTED_SHA" ] || {
  usage >&2; exit 2;
}
EXPECTED_SHA=$(printf '%s' "$EXPECTED_SHA" | tr '[:upper:]' '[:lower:]')
printf '%s' "$EXPECTED_SHA" | grep -Eq '^[0-9a-f]{64}$' ||
  fail '--expected-sha must be a 64-character SHA-256 digest'

PULLER="$BIN_DIR/udp_pull_file"
[ -x "$PULLER" ] || [ -f "$PULLER" ] || fail "puller not found: $PULLER"
[ "$(wc -c < "$AEAD" | tr -d ' ')" = 32 ] || fail "$AEAD must contain exactly 32 raw bytes"
[ "$(wc -c < "$MANIFEST" | tr -d ' ')" = 32 ] || fail "$MANIFEST must contain exactly 32 raw bytes"
command -v sha256sum >/dev/null 2>&1 || fail 'sha256sum is required'

mkdir -p "$OUTPUT_DIR"
[ -z "$(find "$OUTPUT_DIR" -mindepth 1 -maxdepth 1 -print -quit)" ] ||
  fail "output directory is not empty: $OUTPUT_DIR"

now_ns() {
  value=$(date +%s%N 2>/dev/null || true)
  case "$value" in *N|'' ) date +%s000000000 ;; * ) printf '%s\n' "$value" ;; esac
}

run_one() {
  id=$1
  output="$OUTPUT_DIR/output-$id.bin"
  log="$OUTPUT_DIR/puller-$id.log"
  started=$(now_ns)
  set +e
  "$PULLER" "$SERVER" "$EXPOSURE" "$output" "$AEAD" "$MANIFEST" >"$log" 2>&1
  exit_code=$?
  set -e
  ended=$(now_ns)
  elapsed_ns=$((ended - started))
  if [ -f "$output" ]; then
    bytes=$(wc -c < "$output" | tr -d ' ')
    digest=$(sha256sum "$output" | awk '{print $1}')
  else
    bytes=0
    digest=MISSING
  fi
  if [ "$exit_code" -eq 0 ] && [ "$digest" = "$EXPECTED_SHA" ]; then
    result=PASS
  else
    result=FAIL
  fi
  printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$result" "$exit_code" "$elapsed_ns" "$bytes" "$digest" \
    > "$OUTPUT_DIR/result-$id.tsv"
}

printf 'client\tresult\texit_code\telapsed_ns\tbytes\tsha256\n' > "$OUTPUT_DIR/summary.tsv"
started_all=$(now_ns)
pids=()
id=1
while [ "$id" -le "$CONCURRENCY" ]; do
  run_one "$id" &
  pids+=("$!")
  id=$((id + 1))
done

wait_status=0
for pid in "${pids[@]}"; do
  wait "$pid" || wait_status=1
done
ended_all=$(now_ns)
elapsed_all_ns=$((ended_all - started_all))
cat "$OUTPUT_DIR"/result-*.tsv >> "$OUTPUT_DIR/summary.tsv"

passed=$(awk 'NR > 1 && $2 == "PASS" { n++ } END { print n + 0 }' "$OUTPUT_DIR/summary.tsv")
total_bytes=$(awk 'NR > 1 { n += $5 } END { print n + 0 }' "$OUTPUT_DIR/summary.tsv")
seconds=$(awk -v ns="$elapsed_all_ns" 'BEGIN { printf "%.3f", ns / 1000000000 }')
goodput=$(awk -v bytes="$total_bytes" -v ns="$elapsed_all_ns" 'BEGIN {
  if (ns == 0) print "0.00"; else printf "%.2f", bytes / 1048576 / (ns / 1000000000)
}')
printf 'clients=%s passed=%s elapsed_seconds=%s aggregate_mib_per_s=%s\n' \
  "$CONCURRENCY" "$passed" "$seconds" "$goodput" | tee "$OUTPUT_DIR/run-summary.txt"
printf 'Results: %s\n' "$OUTPUT_DIR/summary.tsv"

[ "$passed" -eq "$CONCURRENCY" ] && [ "$wait_status" -eq 0 ]
