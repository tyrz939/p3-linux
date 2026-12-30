#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Fail if any of the given objects, archives or programs contains an instruction
# a Pentium III (MMX + SSE1) lacks. Usage: OBJDUMP=... audit-sse2.sh FILE...
set -euo pipefail

# SSE2 instructions with their own mnemonic ...
sse2='(addsd|subsd|mulsd|divsd|sqrtsd|minsd|maxsd|addpd|subpd|mulpd|divpd|sqrtpd|minpd|maxpd'
sse2+='|movapd|movupd|movhpd|movlpd|movmskpd|movntpd|movntdq|movnti|maskmovdqu|movdqa|movdqu|movsd|movdq2q|movq2dq'
sse2+='|cvt(t?sd2si|si2sd|ss2sd|sd2ss|t?pd2pi|pi2pd|pd2ps|ps2pd|t?pd2dq|dq2pd|t?ps2dq|dq2ps)l?'
sse2+='|u?comisd|cmp[a-z]*[sp]d|andn?pd|x?orpd|shufpd|unpck[hl]pd|paddq|psubq|pmuludq'
sse2+='|punpck[hl]qdq|pshufd|pshuf[hl]w|ps[lr]ldq|lfence|mfence|clflush)'
# ... MMX instructions that SSE2 widened to %xmm registers (movd, paddb, ...)
xmm='(movd|movq|p(add|sub|mul|madd|cmp|and|or|xor|sll|srl|sra|ack|unpck|avg|max|min|sad|extr|insr|movmsk)[a-z]*)'
# ... and everything newer, which is VEX encoded or uses its own names.
newer='(v[a-z]+[sp][sd]|vp[a-z]+|vmov[a-z0-9]*|pshufb|palignr|pblend[a-z]*|round[sp][sd]|h(add|sub)p[sd]|movddup|lddqu|popcnt|crc32[a-z]?)'

status=0
for file in "$@"; do
	code=$("$OBJDUMP" -d --no-show-raw-insn "$file")
	insns=$(grep -cE '^ +[0-9a-f]+:' <<<"$code" || true)
	sse1=$(grep -cE '%xmm' <<<"$code" || true)
	bad=$(grep -E "	(rep |repz )?($sse2|$newer)( |$)|	$xmm +.*%xmm" <<<"$code" |
		grep -vE '	(rep |repz )?movsd? +%ds:' || true)
	if [ "$insns" -eq 0 ]; then
		echo "audit: $file: nothing disassembled" >&2
		status=1
	elif [ -n "$bad" ]; then
		echo "audit: $file: $(wc -l <<<"$bad") instructions beyond SSE1, e.g." >&2
		head -n 10 <<<"$bad" >&2
		status=1
	else
		echo "audit: $file: $insns instructions, $sse1 using SSE1, 0 SSE2"
	fi
done
exit $status
