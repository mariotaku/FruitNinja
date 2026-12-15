#!/usr/bin/env python3
"""MATCH / COSMETIC verdict rule -- one rule, two consumers.

asm-verify.py assigns the verdict; classify-divergences.py re-derives it from a
row's diff so a MATCH/COSMETIC it is about to skip is checked, not trusted (an
older report scored those by LCS percentage).

The verdict is DEFINITIONAL, not a score:

  MATCH       the two normalized streams are identical.
  COSMETIC    the streams have the same length and differ only at lines that
              become identical under cosmetic_mask() -- i.e. every differing
              line is a register rename or a literal-pool / PC-relative offset
              change AT THE SAME POSITION. No line may be added, removed or
              reordered.
  otherwise   SUSPICIOUS when LCS similarity >= SUSPICIOUS_MIN_SIM, else
              DIVERGE. The similarity is reported as information only.

asm-verify.py's _norm_instr already abstracts register NAMES (GREG/VREG/DREG)
and literal-pool load offsets ([pc, #POOL]), so those differences are identical
by construction. cosmetic_mask() adds exactly three things on top:

  1. Register LISTS ({...} of push/pop/ldm/stm/vpush/vpop/vldm/vstm): a run of
     same-class register entries (GREG, VREG, DREG, or a range of them)
     collapses to one `<CLASS>*` token, so callee-saved-register COUNT drift is
     cosmetic. sp/lr/pc stay distinct inside the list (`pop {.., pc}` vs
     `pop {.., lr}` is return vs fall-through).
  2. A zero-offset literal-pool load `[pc]` equals `[pc, #POOL]`.
  3. The immediate of a PC-relative address computation
     (`adr|add|addw|sub|subw GREG, pc, #N`) becomes `#PCREL`.

Everything _norm_instr keeps strict stays strict: immediates, struct
displacements ([GREG, #off]), stack offsets ([sp, #off]), predication / condition
codes, CALL targets, --resolve-operands annotations, literal-pool `.word`
values, and line count / order.
"""
import re

SUSPICIOUS_MIN_SIM = 60.0

_REGLIST_RE      = re.compile(r'\{([^}]*)\}')
_REGLIST_ITEM_RE = re.compile(r'^(GREG|VREG|DREG)(?:-(?:GREG|VREG|DREG))?$')
_PC_ZERO_RE      = re.compile(r'\[pc\]')
_PCREL_IMM_RE    = re.compile(r'^((?:adr|addw?|subw?)\s+GREG,\s*pc,\s*)#-?\d+')


def _collapse_reglist(m):
    out = []
    for item in (x.strip() for x in m.group(1).split(',')):
        rm = _REGLIST_ITEM_RE.match(item)
        tok = rm.group(1) + '*' if rm else item
        if not (out and rm and out[-1] == tok):
            out.append(tok)
    return '{' + ', '.join(out) + '}'


def cosmetic_mask(line):
    """Mask exactly the differences COSMETIC tolerates (see module docstring).
    Never used for the asm_hash or the rendered diff."""
    line = _REGLIST_RE.sub(_collapse_reglist, line)
    line = _PC_ZERO_RE.sub('[pc, #POOL]', line)
    line = _PCREL_IMM_RE.sub(r'\1#PCREL', line)
    return line


def clean_verdict(port_lines, bin_lines):
    """'MATCH', 'COSMETIC', or None (= not clean; caller uses the LCS split)."""
    if port_lines == bin_lines:
        return "MATCH"
    if (len(port_lines) == len(bin_lines)
            and [cosmetic_mask(l) for l in port_lines]
            == [cosmetic_mask(l) for l in bin_lines]):
        return "COSMETIC"
    return None


def verdict(port_lines, bin_lines, sim):
    """Full verdict for a paired symbol; `sim` is the LCS similarity in %."""
    v = clean_verdict(port_lines, bin_lines)
    if v:
        return v
    return "SUSPICIOUS" if sim >= SUSPICIOUS_MIN_SIM else "DIVERGE"


def streams_from_diff(diff):
    """Rebuild (port_lines, bin_lines) from a report row's LCS-aligned diff
    ("  " common, "- " binary-only, "+ " port-only). Exact: the renderer emits
    every line of both normalized streams in order."""
    port, binary = [], []
    for line in diff or []:
        tag, body = line[:2], line[2:]
        if tag == "  ":
            port.append(body)
            binary.append(body)
        elif tag == "- ":
            binary.append(body)
        elif tag == "+ ":
            port.append(body)
    return port, binary


def clean_verdict_from_diff(diff):
    """clean_verdict() of the streams a report row's diff encodes."""
    port, binary = streams_from_diff(diff)
    return clean_verdict(port, binary)
