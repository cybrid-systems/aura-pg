#!/bin/sh
# run-tests.sh — unit tests (no server) and, when PGHOST is set, the live
# integration test. AURA defaults to `aura` on PATH.
set -u
AURA=${AURA:-aura}
cd "$(dirname "$0")"
fail=0
for t in wire scram decode client; do
  out=$("$AURA" "tests/${t}_test.aura" 2>&1)
  if [ "$out" = "$(cat "tests/expected/$t.out")" ]; then
    echo "ok   $t"
  else
    echo "FAIL $t"; printf '%s\n' "$out" | diff "tests/expected/$t.out" - | head -20; fail=1
  fi
done
# the package declares ["network"]; without a grant the connect is refused
out=$(PGHOST=127.0.0.1 PGPORT=9 "$AURA" tests/integration_test.aura 2>&1)
case "$out" in
  *"effect-denied: network not granted to package aura-pg"*) echo "ok   network denied without grant" ;;
  *) echo "FAIL network denied without grant"; printf '%s\n' "$out" | head -5; fail=1 ;;
esac
if [ -n "${PGHOST:-}" ]; then
  out=$("$AURA" --grant network tests/integration_test.aura 2>&1)
  printf '%s\n' "$out" | grep -v '^aura: preset='
  case "$out" in *"ALL PASSED"*) ;; *) fail=1 ;; esac
  if [ "${AURA_PG_BENCH:-0}" = 1 ]; then
    "$AURA" --grant network tests/bench_decode.aura 2>&1 | grep -v '^aura: preset='
  fi
fi
exit $fail
