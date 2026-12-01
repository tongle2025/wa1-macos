#!/usr/bin/env python3
"""Transform generated code_page_*.cpp + dispatch.cpp to add straight-line
basic-block fallthrough and in-page batching (compiled_block_step)."""

from __future__ import annotations

import glob
import os
import re
from pathlib import Path

GEN_DIR = Path(__file__).resolve().parent.parent / "generated" / "wa1-recomp"
NATIVE_HOOKS = {
    0x0041C258, 0x0041D92F, 0x00421E70, 0x004222A0, 0x004222F0, 0x00422750,
    0x00422800, 0x00427E08, 0x00439D7B, 0x0045E660, 0x0045E6A4, 0x0045E72F,
    0x0048D080, 0x0048D170, 0x0048E380, 0x0048E3A0, 0x0048E3F0, 0x0048E430,
    0x0049CFCC, 0x004A9D00, 0x004AA740, 0x004AA760, 0x004AA780, 0x004AA880,
    0x004B21DE, 0x004B57D0, 0x004B6730, 0x004B6803, 0x004BC4B0, 0x004BE040,
    0x004E9AFC, 0x004EB620, 0x004EB780, 0x004ED290, 0x0050A97E, 0x0050DCB0,
    0x0050EF30,
}

CASE_RE = re.compile(r"^case 0x([0-9a-fA-F]+)u: (?:\w+:\s*)?\{")
JCC_RE = re.compile(r"^s\.eip=(.+)\?0x([0-9a-fA-F]+)u:0x([0-9a-fA-F]+)u;$")
JMP_RE = re.compile(r"^\{auto target=0x([0-9a-fA-F]+)u;s\.eip=target;\}$")
CALL_RE = re.compile(r"^\{auto target=0x([0-9a-fA-F]+)u;wr::push\(s,m,(0x[0-9a-fA-F]+u)\); s\.eip=target;\}$")
SEIP_CONST_RE = re.compile(r"^s\.eip=0x([0-9a-fA-F]+)u;$")
FALLTHROUGH_TAIL_RE = re.compile(r"^if \(\+\+n >= limit\) \{ s\.eip=0x([0-9a-fA-F]+)u; return n; \} \}$")


def transform_page(path: Path) -> int:
    text = path.read_text()
    m = re.search(r"code_page_(\d+)\.cpp$", path.name)
    if not m:
        return -1
    page_num = int(m.group(1))

    # Support both raw lift_wa1.py output and previously-transformed block_page_N files
    raw_header = f"bool code_page_{page_num}(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget) {{ (void)budget;switch(s.eip) {{"
    block_header = f"unsigned block_page_{page_num}(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget,unsigned limit) {{"

    if block_header in text:
        idx = text.find(block_header)
        prefix = text[:idx]
        sw = text.find("switch(s.eip) {", idx)
        if sw < 0:
            raise RuntimeError(f"switch not found in {path.name}")
        body = text[sw + len("switch(s.eip) {"):]
        tidx = body.rfind("\n    default: return n;")
        if tidx < 0:
            raise RuntimeError(f"block tail not found in {path.name}")
        cases_text = body[:tidx].lstrip("\n")
    else:
        idx = text.find(raw_header)
        if idx < 0:
            raise RuntimeError(f"Header not found in {path.name}")
        prefix = text[:idx]
        body = text[idx + len(raw_header):]
        tail_marker = "\ndefault:return false;\n}}"
        tidx = body.rfind(tail_marker)
        if tidx < 0:
            tail_marker = "\ndefault: return false;\n}}"
            tidx = body.rfind(tail_marker)
        if tidx < 0:
            raise RuntimeError(f"Tail not found in {path.name}")
        cases_text = body[:tidx].lstrip("\n")

    # Split into individual case blocks
    lines = cases_text.split("\n")
    cases = []  # list of (pc_int, lines_list)
    cur_pc = None
    cur_lines = []
    for line in lines:
        cm = CASE_RE.match(line)
        if cm:
            if cur_pc is not None:
                cases.append((cur_pc, cur_lines))
            cur_pc = int(cm.group(1), 16)
            # Normalize header line (strip any previously injected goto label)
            brace_pos = line.find("{")
            cur_lines = [f"case 0x{cur_pc:x}u: " + line[brace_pos:]]
        else:
            cur_lines.append(line)
    if cur_pc is not None:
        cases.append((cur_pc, cur_lines))

    # Build set of valid in-page direct goto targets (not hooked, not GuestFault)
    valid_targets = set()
    for pc, clines in cases:
        if pc in NATIVE_HOOKS:
            continue
        if any("GuestFault" in l for l in clines):
            continue
        valid_targets.add(pc)

    used_labels = set()

    def jump_stmt(target_pc: int, next_pc: int | None, allow_fallthrough: bool) -> str:
        if allow_fallthrough and next_pc is not None and target_pc == next_pc and target_pc in valid_targets:
            return f"if (++n >= limit) {{ s.eip=0x{target_pc:x}u; return n; }}"
        if target_pc in valid_targets:
            used_labels.add(target_pc)
            return f"if (++n >= limit) {{ s.eip=0x{target_pc:x}u; return n; }} goto L_{target_pc:x};"
        return f"s.eip=0x{target_pc:x}u; return ++n;"

    # Rewrite each case with straight-line fallthrough and direct in-page goto
    rewritten = []
    for i, (pc, clines) in enumerate(cases):
        next_pc = cases[i + 1][0] if i + 1 < len(cases) else None

        # Normalize previously-transformed fallthrough tail back to logical form
        if len(clines) >= 2 and FALLTHROUGH_TAIL_RE.match(clines[-1]):
            tm = FALLTHROUGH_TAIL_RE.match(clines[-1])
            target_pc = int(tm.group(1), 16)
            stmt = jump_stmt(target_pc, next_pc, allow_fallthrough=True)
            clines = clines[:-1] + [stmt + " }"]
            rewritten.append((pc, clines))
            continue

        # Normalize raw "return true; }" or previous "++n; break; }"
        if len(clines) >= 2 and clines[-1] in ("return true; }", "++n; break; }"):
            ctrl = clines[-2]
            m_jcc = JCC_RE.match(ctrl)
            m_jmp = JMP_RE.match(ctrl)
            m_call = CALL_RE.match(ctrl)
            m_seip = SEIP_CONST_RE.match(ctrl)
            if m_jcc:
                cond = m_jcc.group(1)
                t1 = int(m_jcc.group(2), 16)
                t2 = int(m_jcc.group(3), 16)
                s1 = jump_stmt(t1, next_pc, allow_fallthrough=False)
                s2 = jump_stmt(t2, next_pc, allow_fallthrough=True)
                clines = clines[:-2] + [f"if ({cond}) {{ {s1} }} {s2} }}"]
            elif m_jmp:
                t = int(m_jmp.group(1), 16)
                s1 = jump_stmt(t, next_pc, allow_fallthrough=True)
                clines = clines[:-2] + [f"{s1} }}"]
            elif m_call:
                t = int(m_call.group(1), 16)
                ret_u = m_call.group(2)
                s1 = jump_stmt(t, next_pc, allow_fallthrough=True)
                clines = clines[:-2] + [f"wr::push(s,m,{ret_u}); {s1} }}"]
            elif m_seip:
                t = int(m_seip.group(1), 16)
                s1 = jump_stmt(t, next_pc, allow_fallthrough=True)
                clines = clines[:-2] + [f"{s1} }}"]
            else:
                # Indirect jump / ret / etc.: keep break to re-check page & dispatch
                clines = clines[:-1] + ["++n; break; }"]
        else:
            # Preserve/update any existing goto L_<hex>; labels when re-running on already-transformed pages
            tail = clines[-1]
            if "goto L_" in tail:
                def _fix_goto(gm: re.Match) -> str:
                    tpc = int(gm.group(1), 16)
                    if tpc in valid_targets:
                        used_labels.add(tpc)
                        return gm.group(0)
                    return f"s.eip=0x{tpc:x}u; return ++n;"
                tail = re.sub(
                    r"if \(\+\+n >= limit\) \{ s\.eip=0x([0-9a-f]+)u; return n; \} goto L_[0-9a-f]+;",
                    _fix_goto,
                    tail,
                )
                clines = clines[:-1] + [tail]
        rewritten.append((pc, clines))

    out_cases = []
    for pc, clines in rewritten:
        if pc in used_labels:
            head = clines[0]
            prefix_case = f"case 0x{pc:x}u: "
            clines[0] = f"case 0x{pc:x}u: L_{pc:x}: " + head[len(prefix_case):]
        out_cases.append("\n".join(clines))

    hook_guard = ""
    hooks_in_page = sorted(h for h in NATIVE_HOOKS if (h >> 12) == page_num)
    if hooks_in_page:
        cond = " || ".join(f"s.eip == 0x{h:08x}u" for h in hooks_in_page)
        hook_guard = f"    if (limit > 1u && ({cond})) return n;\n"

    new_fn = (
        f"unsigned block_page_{page_num}(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget,unsigned limit) {{\n"
        f"  (void)budget;\n"
        f"  unsigned n = 0;\n"
        f"  while (n < limit && (s.eip >> 12) == {page_num}u) {{\n"
        f"{hook_guard}"
        f"    switch(s.eip) {{\n"
        + "\n".join(out_cases)
        + "\n    default: return n;\n"
        f"    }}\n"
        f"  }}\n"
        f"  return n;\n"
        f"}}\n"
        f"bool code_page_{page_num}(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget) {{\n"
        f"  return block_page_{page_num}(s, m, budget, 1u) != 0;\n"
        f"}}\n"
    )
    new_text = prefix + new_fn
    if new_text != text:
        path.write_text(new_text)
    return page_num


def write_dispatch(pages: list[int]) -> None:
    pages = sorted(pages)
    min_p, max_p = pages[0], pages[-1]
    page_set = set(pages)
    lines = ["#include <winrecomp/compiled.hpp>"]
    for p in pages:
        lines.append(f"bool code_page_{p}(wr::Cpu&,wr::Memory&,std::uint64_t&);")
        lines.append(f"unsigned block_page_{p}(wr::Cpu&,wr::Memory&,std::uint64_t&,unsigned);")
    lines.append("")
    lines.append("using BlockPageFn = unsigned(*)(wr::Cpu&,wr::Memory&,std::uint64_t&,unsigned);")
    lines.append(f"static constexpr wr::U32 kMinPage = {min_p}u;")
    lines.append(f"static constexpr wr::U32 kMaxPage = {max_p}u;")
    lines.append("static constexpr BlockPageFn kBlockPages[] = {")
    for p in range(min_p, max_p + 1):
        lines.append(f"  block_page_{p}," if p in page_set else "  nullptr,")
    lines.append("};")
    lines.append("")
    lines.append("unsigned compiled_block_step(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget,unsigned limit,wr::U32 return_pc) {")
    lines.append("  unsigned total = 0;")
    lines.append("  while (total < limit && s.eip != return_pc) {")
    lines.append("    const wr::U32 pg = s.eip >> 12;")
    lines.append("    if (pg < kMinPage || pg > kMaxPage) break;")
    lines.append("    const BlockPageFn fn = kBlockPages[pg - kMinPage];")
    lines.append("    if (!fn) break;")
    lines.append("    const unsigned stepped = fn(s, m, budget, limit - total);")
    lines.append("    if (!stepped) break;")
    lines.append("    total += stepped;")
    lines.append("  }")
    lines.append("  return total;")
    lines.append("}")
    lines.append("")
    lines.append("bool compiled_step(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget) {")
    lines.append("  const wr::U32 pg = s.eip >> 12;")
    lines.append("  if (pg < kMinPage || pg > kMaxPage) return false;")
    lines.append("  const BlockPageFn fn = kBlockPages[pg - kMinPage];")
    lines.append("  return fn ? (fn(s, m, budget, 1u) != 0) : false;")
    lines.append("}")
    out_text = "\n".join(lines) + "\n"
    disp_path = GEN_DIR / "dispatch.cpp"
    if not disp_path.exists() or disp_path.read_text() != out_text:
        disp_path.write_text(out_text)


def main() -> None:
    pages = []
    for p in sorted(GEN_DIR.glob("code_page_*.cpp")):
        pn = transform_page(p)
        if pn >= 0:
            pages.append(pn)
    write_dispatch(pages)
    print(f"Transformed {len(pages)} code pages + dispatch.cpp (min={min(pages)}, max={max(pages)})")


if __name__ == "__main__":
    main()
