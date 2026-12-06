#!/bin/sh
# native/build.sh — builds libaura_pg_ext.so (the optional binary DataRow
# decoder, package pg-native). AURA_INCLUDE: directory with aura_ext.h; its
# sibling lib/ (or AURA_LIB) has aura_value_abi.h.
set -eu
cd "$(dirname "$0")"
: "${AURA_INCLUDE:?set AURA_INCLUDE to the directory with aura_ext.h}"
AURA_LIB=${AURA_LIB:-$AURA_INCLUDE/../lib}
${CC:-cc} -std=c11 -O2 -Wall -Wextra -shared -fPIC -I "$AURA_INCLUDE" -I "$AURA_LIB" pg_ext.c -o libaura_pg_ext.so
echo native/libaura_pg_ext.so
