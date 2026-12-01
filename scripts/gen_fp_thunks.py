#!/usr/bin/env python3
"""Generate portable ARM64 extern "C" FP/SSE thunks for all lifted code_page_*.cpp files."""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GEN = ROOT / "generated/wa1-recomp"

x87_syms = set()
sse_syms = set()
for p in sorted(GEN.glob("code_page_*.cpp")):
    txt = p.read_text()
    x87_syms.update(re.findall(r"\bwr_x87_[0-9]+_[mr][0-9]+\b", txt))
    sse_syms.update(re.findall(r"\bwr_sse_[a-zA-Z0-9_]+\b", txt))

lines = [
    "// Auto-generated portable x87/SSE thunks for ARM64",
    '#include "fp/sse_wa1.hpp"',
    '#include "fp/x87_kernel.hpp"',
    "",
    'extern "C" {',
]

for sym in sorted(x87_syms):
    m = re.match(r"^wr_x87_(\d+)_([mr])(\d+)$", sym)
    op, kind, enc = int(m.group(1)), m.group(2), int(m.group(3))
    mem = "true" if kind == "m" else "false"
    lines.append(f"void {sym}(void* s, void* o, std::uint32_t* f) {{ wa2::aot::fp::x87<{op}, {enc}, {mem}>(s, o, f); }}")

for sym in sorted(sse_syms):
    m = re.match(r"^wr_sse_to_i32_(\d+)_m$", sym)
    if m:
        op = int(m.group(1))
        lines.append(f"void {sym}(void* s, void* o, std::uint32_t* f) {{ wa1::fp::sse_to_i32<{op}, 0, true>(s, o, f); }}")
        continue
    m = re.match(r"^wr_sse_to_i32_(\d+)_r(\d+)$", sym)
    if m:
        op, rm = int(m.group(1)), int(m.group(2))
        lines.append(f"void {sym}(void* s, void* o, std::uint32_t* f) {{ wa1::fp::sse_to_i32<{op}, {rm}, false>(s, o, f); }}")
        continue
    m = re.match(r"^wr_sse_(\d+)_(\d+)_([mr])(\d+)(?:_i(\d+))?$", sym)
    if m:
        pref, op, kind, enc = int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4))
        imm = int(m.group(5)) if m.group(5) is not None else 0
        mem = "true" if kind == "m" else "false"
        lines.append(f"void {sym}(void* s, void* o, std::uint32_t* f) {{ wa1::fp::sse<{pref}, {op}, {enc}, {mem}, {imm}>(s, o, f); }}")
        continue
    raise RuntimeError(f"Unrecognized SSE symbol: {sym}")

lines.append('} // extern "C"')
out = GEN / "fp_thunks.cpp"
out.write_text("\n".join(lines) + "\n")
print(f"Generated {out}: {len(x87_syms)} x87 + {len(sse_syms)} SSE thunks.")
