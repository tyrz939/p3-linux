#!/usr/bin/env bash
set -euo pipefail

# Static binary ISA audit: ensure no unexpected SSE2+ instructions leaked into target ELF binaries.
# Pentium III (Tualatin) supports MMX + SSE1 only (NO SSE2/SSE3/SSSE3/SSE4/AVX).

TARGET_DIR="/work/output/target"
OBJDUMP="/work/output/host/bin/i686-buildroot-linux-musl-objdump"

if [ ! -x "$OBJDUMP" ]; then
  echo "Cross objdump not found: $OBJDUMP" >&2
  exit 1
fi

# SSE2+ mnemonics: double-precision scalar/packed, SSE2 integer-128 XMM ops, and SSE2 barriers
# Note: use [[:blank:]] (not literal \t, which GNU grep -E treats as 't')
SSE2_REGEX='[[:blank:]](addsd|subsd|mulsd|divsd|sqrtsd|addpd|subpd|mulpd|divpd|movapd|movupd|movdqa|movdqu|movsd|cvtsi2sd|cvtsd2si|cvttsd2si|cvtss2sd|cvtsd2ss|ucomisd|comisd|xorpd|andpd|orpd|paddq|psubq|pmuludq|punpcklqdq|punpckhqdq|pshufd|pshuflw|pshufhw|lfence|mfence|clflush)\b'
SSE2_XMM_INT_REGEX='[[:blank:]](pxor|por|pand|pandn|padd[bwd]|psub[bwd]|paddus[bw]|psubus[bw]|padds[bw]|psubs[bw]|pmullw|pmulhw|pmulhuw|pmaddwd|packsswb|packssdw|packuswb|punpck[hl](bw|wd|dq)|pcmpeq[bwd]|pcmpgt[bwd]|psll[wdq]|psrl[wdq]|psra[wd]|pslldq|psrldq|movd|movq|movdq2q|movq2dq)\b.*%xmm'

# Allowlist:
#  - libcrypto.so* / ossl-modules/legacy.so: OpenSSL runtime CPUID-dispatched SSE2/clflush routines
#  - libgcc_s.so*: GCC soft-fp / bf16 helpers not called by integer/float/double P3 code
ALLOWLIST_REGEX='/(libcrypto\.so|ossl-modules/legacy\.so|libgcc_s\.so)'

echo "==> Scanning target ELF binaries in $TARGET_DIR for SSE2 instructions..."
SCANNED=0
FAILED=0

while IFS= read -r -d '' bin; do
  # Skip kernel modules, firmware, grub BIOS modules, and non-ELF files
  case "$bin" in
    */lib/modules/*|*/lib/firmware/*|*/lib/grub/*) continue ;;
  esac
  if ! head -c 4 "$bin" 2>/dev/null | grep -q $'\x7fELF'; then
    continue
  fi
  SCANNED=$((SCANNED + 1))

  if echo "$bin" | grep -qE "$ALLOWLIST_REGEX"; then
    continue
  fi

  DISASM=$("$OBJDUMP" -d "$bin") || {
    echo "FAIL: objdump failed on $bin" >&2
    FAILED=$((FAILED + 1))
    continue
  }
  HITS=$(printf '%s\n' "$DISASM" | grep -E "$SSE2_REGEX|$SSE2_XMM_INT_REGEX" | head -n 5 || true)
  if [ -n "$HITS" ]; then
    echo "FAIL: Unexpected SSE2 instruction(s) found in $bin:" >&2
    echo "$HITS" >&2
    FAILED=$((FAILED + 1))
  fi
done < <(find "$TARGET_DIR" -type f -print0)

echo "==> Scanned $SCANNED target ELF binaries."
if [ "$SCANNED" -eq 0 ]; then
  echo "FAIL: Zero ELF binaries scanned in $TARGET_DIR!" >&2
  exit 1
fi
if [ "$FAILED" -gt 0 ]; then
  echo "FAIL: $FAILED binary(ies) contained unexpected SSE2 instructions!" >&2
  exit 1
fi

echo "==> PASS: Zero unexpected SSE2 instructions in target userland!"
