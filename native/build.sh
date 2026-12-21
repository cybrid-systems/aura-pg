#!/bin/sh
# native/build.sh — builds libaura_pg_ext.so (the optional native protocol/DataRow
# extension, package pg-native).
# Env:
#   AURA_INCLUDE: directory with aura_ext.h (or set AURA_ROOT / AURA_BIN)
#   AURA_LIB:     directory with aura_value_abi.h (default: $AURA_INCLUDE/../lib)
#   OUT:          output path (default: native/libaura_pg_ext.so)
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"

if [ -z "${AURA_INCLUDE:-}" ] && [ -n "${AURA_ROOT:-}" ] && [ -f "$AURA_ROOT/include/aura_ext.h" ]; then
  AURA_INCLUDE="$AURA_ROOT/include"
fi
if [ -z "${AURA_INCLUDE:-}" ] && [ -n "${AURA_BIN:-}" ]; then
  BIN_DIR="$(cd "$(dirname "$AURA_BIN")" && pwd)"
  for cand in "$BIN_DIR/../include" "$BIN_DIR/../../include"; do
    if [ -f "$cand/aura_ext.h" ]; then
      AURA_INCLUDE="$(cd "$cand" && pwd)"
      break
    fi
  done
fi
: "${AURA_INCLUDE:?set AURA_INCLUDE (or AURA_ROOT) to the directory with aura_ext.h}"
AURA_LIB=${AURA_LIB:-$AURA_INCLUDE/../lib}
OUT=${OUT:-libaura_pg_ext.so}
mkdir -p "$(dirname "$OUT")"
${CC:-cc} -std=c11 -O2 -Wall -Wextra -shared -fPIC -I "$AURA_INCLUDE" -I "$AURA_LIB" pg_ext.c -o "$OUT"
if [ "$OUT" = "libaura_pg_ext.so" ]; then
  echo native/libaura_pg_ext.so
else
  echo "$OUT"
fi
