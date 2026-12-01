#!/usr/bin/env python3
"""Transform generated code_page_*.cpp + dispatch.cpp to add straight-line
basic-block fallthrough and in-page batching (compiled_block_step)."""

import glob
import os
import re
from pathlib import Path

GEN_DIR = Path(__file__).resolve().parent.parent / "generated" / "wa1-recomp"
NATIVE_HOOKS = {
    0x0041C258, 0x0041D92F, 0x00421E70, 0x004222A0, 0x004222F0, 0x00422750,
    0x00422800, 0x00427E08, 0x00439D7B, 0x0045E660, 0x0045E6A4, 0x0045E72F,
    0x0048D080, 0x0048E380, 0x0048E3A0, 0x0049CFCC, 0x004A9D00, 0x004AA740,
    0x004AA760, 0x004AA780, 0x004AA880, 0x004B21DE, 0x004B57D0, 0x004B6730,
    0x004B6803, 0x004BC4B0, 0x004BE040, 0x004E9AFC, 0x004EB620, 0x004EB780,
    0x004ED290, 0x0050A97E, 0x0050DCB0, 0x0050EF30,
}

CASE_RE = re.compile(r"^case 0x([0-9a-fA-F]+)u: \{")
SEIP_RET_RE = re.compile(r"^s\.eip=0x([0-9a-fA-F]+)u;\nreturn true; \}$")


def transform_page(path: Path) -> int:
    text = path.read_text()
    m = re.search(r"code_page_(\d+)\.cpp$", path.name)
    if not m:
        return -1
    page_num = int(m.group(1))

    # Idempotency check
    if f"unsigned block_page_{page_num}(" in text:
        return page_num

    header_pat = f"bool code_page_{page_num}(wr::Cpu& s,wr::Memory& m,std::uint64_t& budget) {{ (void)budget;switch(s.eip) {{"
    idx = text.find(header_pat)
    if idx < 0:
        raise RuntimeError(f"Header not found in {path.name}")

    prefix = text[:idx]
    body = text[idx + len(header_pat):]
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
            cur_lines = [line]
        else:
            cur_lines.append(line)
    if cur_pc is not None:
        cases.append((cur_pc, cur_lines))

    # Rewrite each case with straight-line fallthrough when next case matches
    out_cases = []
    fallthroughs = 0
    for i, (pc, clines) in enumerate(cases):
        next_pc = cases[i + 1][0] if i + 1 < len(cases) else None
        next_has_fault = (
            any("GuestFault" in l for l in cases[i + 1][1])
            if i + 1 < len(cases)
            else True
        )
        # Check if last 2 lines are "s.eip=0xNEXTu;" and "return true; }"
        if (
            len(clines) >= 3
            and clines[-1] == "return true; }"
            and clines[-2].startswith("s.eip=0x")
            and clines[-2].endswith("u;")
        ):
            target_hex = clines[-2][8:-2]
            target_pc = int(target_hex, 16)
            if (
                next_pc is not None
                and target_pc == next_pc
                and next_pc not in NATIVE_HOOKS
                and not next_has_fault
            ):
                clines = clines[:-2] + [
                    f"if (++n >= limit) {{ s.eip=0x{target_hex}u; return n; }} }}"
                ]
                fallthroughs += 1
            else:
                clines = clines[:-1] + ["++n; break; }"]
        elif clines[-1] == "return true; }":
            clines = clines[:-1] + ["++n; break; }"]
        else:
            # e.g., GuestFault throws directly
            pass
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
    path.write_text(prefix + new_fn)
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
    (GEN_DIR / "dispatch.cpp").write_text("\n".join(lines) + "\n")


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
