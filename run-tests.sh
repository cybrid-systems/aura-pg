#!/bin/sh
# run-tests.sh — unit tests (no server) and, when PGHOST is set, the live
# integration test. AURA defaults to `aura` on PATH.
# The PGHOST run also executes tests/features_integration_test.aura
# (COPY / migrate / router / queue) with --grant network,write.
# AURA_PG_TLS=1 adds the TLS integration test; set AURA_TLS_ROOT to the
# aura-tls checkout and AURA_PG_CA to the CA that signed the server cert.
set -u
AURA=${AURA:-aura}
cd "$(dirname "$0")"
fail=0
for t in wire scram decode client pool; do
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
  *"network not granted"*) echo "ok   network denied without grant" ;;
  *) echo "FAIL network denied without grant"; printf '%s\n' "$out" | head -5; fail=1 ;;
esac
if [ -n "${PGHOST:-}" ]; then
  out=$("$AURA" --grant network tests/integration_test.aura 2>&1)
  printf '%s\n' "$out" | grep -v '^aura: preset='
  case "$out" in *"ALL PASSED"*) ;; *) fail=1 ;; esac
  out=$("$AURA" --grant network,write tests/features_integration_test.aura 2>&1)
  printf '%s\n' "$out" | grep -v '^aura: preset='
  case "$out" in *"ALL PASSED"*) ;; *) echo "FAIL features_integration_test.aura"; fail=1 ;; esac
  if [ "${AURA_PG_TLS:-0}" = 1 ]; then
  : "${AURA_TLS_ROOT:?set AURA_TLS_ROOT to the aura-tls checkout}"
  ROOT=$(pwd)
  export AURA_TLS_EXT="${AURA_TLS_EXT:-$AURA_TLS_ROOT/native/libaura_tls_ext.so}"
  APP=$(mktemp -d "${TMPDIR:-/tmp}/pg-tls.XXXXXX")
  printf '[package]\nname = "pgtls"\nversion = "0.0.0"\n\n[allow-native]\naura-tls = true\n' > "$APP/aura.toml"
  cp tests/tls_integration_test.aura "$APP/"
  out=$( cd "$APP" && "$AURA" add aura-pg --path "$ROOT" >/dev/null && "$AURA" add aura-tls --path "$AURA_TLS_ROOT" >/dev/null &&
         "$AURA" run --grant network,ffi tls_integration_test.aura 2>&1 )
  printf '%s\n' "$out" | grep -v '^aura: \(preset\|project\)='
  case "$out" in *"ALL PASSED"*) ;; *) echo "FAIL tls_integration_test.aura"; fail=1 ;; esac
  rm -rf "$APP"
fi

if [ "${AURA_PG_BENCH:-0}" = 1 ]; then
    out=$("$AURA" --grant network tests/bench_decode.aura 2>&1) || fail=1
    printf '%s\n' "$out" | grep -v '^aura: preset=' || true
    # with the native decoder (aura-pg#7): a throwaway app that depends on
    # aura-pg and pg-native (native/, needs [allow-native]); AURA_PG_EXT
    # defaults to native/libaura_pg_ext.so (build: see README)
    ROOT=$(pwd)
    export AURA_PG_EXT="${AURA_PG_EXT:-$ROOT/native/libaura_pg_ext.so}"
    APP=$(mktemp -d "${TMPDIR:-/tmp}/pg-bench.XXXXXX")
    printf '[package]\nname = "pg-bench"\nversion = "0.0.0"\n\n[allow-native]\npg-native = true\n' > "$APP/aura.toml"
    cp tests/bench_body.aura tests/bench_native.aura "$APP/"
    out=$( cd "$APP" && "$AURA" add aura-pg --path "$ROOT" >/dev/null && "$AURA" add pg-native --path "$ROOT/native" >/dev/null &&
      "$AURA" run --grant network,ffi bench_native.aura 2>&1 ) || fail=1
    printf '%s\n' "$out" | grep -v '^aura: \(preset\|project\)=' || true
    rm -rf "$APP"
  fi
fi

# When the optional native extension is built (or AURA_PG_EXT is set), verify
# native_full_test.aura and client_test.aura under full-path native mode (#28).
NATIVE_SO=${AURA_PG_EXT:-$(pwd)/native/libaura_pg_ext.so}
if [ -f "$NATIVE_SO" ]; then
  ROOT=$(pwd)
  APP=$(mktemp -d "${TMPDIR:-/tmp}/pg-native-test.XXXXXX")
  printf '[package]\nname = "pg-native-test"\nversion = "0.0.0"\n\n[allow-native]\npg-native = true\n' > "$APP/aura.toml"
  cp tests/native_full_test.aura "$APP/"
  {
    echo '(require "aura-pg/decode" all:)'
    echo '(require "pg-native/native" all:)'
    echo '(unless (pg-install-native! (pg-native-load)) (error "pg-native-load failed"))'
    cat tests/client_test.aura
  } > "$APP/client_native_test.aura"
  ( cd "$APP" && "$AURA" add aura-pg --path "$ROOT" >/dev/null && "$AURA" add pg-native --path "$ROOT/native" >/dev/null )
  out=$( cd "$APP" && AURA_PG_EXT="$NATIVE_SO" "$AURA" run --grant network,ffi native_full_test.aura 2>&1 | grep -v '^aura: \(preset\|project\)=' )
  case "$out" in
    *"ALL NATIVE FULL TESTS PASSED"*) echo "ok   native_full" ;;
    *) echo "FAIL native_full"; printf '%s\n' "$out" | head -20; fail=1 ;;
  esac
  out=$( cd "$APP" && AURA_PG_EXT="$NATIVE_SO" "$AURA" run --grant network,ffi client_native_test.aura 2>&1 | grep -v '^aura: \(preset\|project\)=' )
  if [ "$out" = "$(cat "tests/expected/client.out")" ]; then
    echo "ok   client (native)"
  else
    echo "FAIL client (native)"; printf '%s\n' "$out" | diff "tests/expected/client.out" - | head -20; fail=1
  fi
  rm -rf "$APP"
fi

exit $fail
