#!/bin/bash
# Vector or floating point code inside USB callbacks hangs the console, so the
# build fails if any is found. Functions that save the condition register are
# listed for a manual review.
set -euo pipefail
DIS=$1
MNEMONICS=$(awk -F'\t' '/^ *[0-9a-f]+:/ {print $2}' "$DIS" | awk '{print $1}')
total=$(printf '%s\n' "$MNEMONICS" | wc -l)
addi=$(printf '%s\n' "$MNEMONICS" | grep -cE '^(addi|li)$' || true)
bad=$(printf '%s\n' "$MNEMONICS" | grep -cE '^(v|lv|stv|lf|stf|f[acdimnrs]|mtvscr|mfvscr|dcbz128)' || true)
echo "instructions: $total, addi/li: $addi, vector/floating point: $bad"
[ "$total" -gt 500 ] && [ "$addi" -gt 50 ] || { echo "FAIL: the disassembly was not read correctly"; exit 1; }
[ "$bad" -eq 0 ] || { echo "FAIL: vector or floating point code"; exit 1; }
echo "functions that save the condition register (for review):"
awk '/^[0-9a-f]+ </ {fn=$2} /\tmfcr|\tmfocrf/ {print "  " fn}' "$DIS" | sort -u
echo "audit: OK"
