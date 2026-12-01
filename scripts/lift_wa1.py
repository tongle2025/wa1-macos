#!/usr/bin/env python3
"""Lift WA1.exe into generated/wa1-recomp with full reloc + jump-table seeds."""
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EXE = Path(sys.argv[1]) if len(sys.argv) > 1 else (ROOT / "input/WA1.exe")
TOOL = ROOT / "build/winrecomp/winrecomp"
OUT = ROOT / "generated/wa1-recomp"
NORETURN = [0x4D70E0, 0x4AC830]
EXTRA_SEEDS = {0x490180}
EXCLUDE_SEEDS = set()


def collect_seeds(exe_path: Path):
    data = exe_path.read_bytes()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    _, num_sec, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    img_base = struct.unpack_from("<I", data, opt_off + 28)[0]
    reloc_rva, reloc_size = struct.unpack_from("<II", data, opt_off + 96 + 40)

    secs = []
    sec_off = opt_off + opt_size
    for _ in range(num_sec):
        name = data[sec_off : sec_off + 8].rstrip(b"\0").decode("latin1")
        vsize, vrva, rsize, roff, _, _, _, _, schars = struct.unpack_from("<IIIIIIHHI", data, sec_off + 8)
        secs.append((name, vrva, vsize, roff, rsize, schars))
        sec_off += 40

    def rva2off(rva):
        for _, vrva, vsize, roff, rsize, _ in secs:
            if vrva <= rva < vrva + max(vsize, rsize):
                return roff + (rva - vrva)
        return None

    def rva2sec(rva):
        for name, vrva, vsize, roff, rsize, _ in secs:
            if vrva <= rva < vrva + max(vsize, rsize):
                return name
        return None

    text_sec = [s for s in secs if s[0] == ".text"][0]
    text_start = img_base + text_sec[1]
    text_end = text_start + text_sec[2]

    # Step 1: Collect all HIGHLOW relocations whose value points into .text.
    # Also detect inline jump tables in .text (arrays of 32-bit VAs into .text):
    # the table address itself is DATA (must NOT be a seed), while its entries ARE code targets!
    reloc_locs = []
    off = rva2off(reloc_rva)
    end_off = off + reloc_size
    while off < end_off:
        page_rva, blk_size = struct.unpack_from("<II", data, off)
        if blk_size == 0:
            break
        count = (blk_size - 8) // 2
        for i in range(count):
            entry = struct.unpack_from("<H", data, off + 8 + i * 2)[0]
            if (entry >> 12) == 3:
                target_rva = page_rva + (entry & 0xFFF)
                toff = rva2off(target_rva)
                if toff is not None and toff + 4 <= len(data):
                    val = struct.unpack_from("<I", data, toff)[0]
                    if text_start <= val < text_end:
                        reloc_locs.append((img_base + target_rva, rva2sec(target_rva), toff, val))
        off += blk_size

    # Any .text address that is itself the start of a consecutive run of >=2 relocs in .text is a jump table (data),
    # and all values stored inside that table are real code targets.
    text_reloc_addrs = {va for va, sec, _, _ in reloc_locs if sec == ".text"}
    jump_table_addrs = set()
    for va in text_reloc_addrs:
        if (va + 4) in text_reloc_addrs or (va - 4) in text_reloc_addrs:
            jump_table_addrs.add(va)

    seeds = set()
    for va, sec, toff, val in reloc_locs:
        if val in jump_table_addrs:
            continue  # Never seed a jump table's data address!
        if sec in (".rdata", ".data"):
            seeds.add(val)
        elif sec == ".text":
            if va in jump_table_addrs:
                # Entry inside a jump table -> real branch target!
                seeds.add(val)
            elif toff >= 1 and data[toff - 1] in (0x68, 0xB8, 0xB9, 0xBA, 0xBB, 0xBE, 0xBF, 0xC7):
                seeds.add(val)
            elif (val & 0xF) == 0 and (
                (toff >= 2 and data[toff - 2] in (0xC7, 0x81)) or
                (toff >= 3 and data[toff - 3] in (0xC7, 0x81)) or
                (toff >= 4 and data[toff - 4] in (0xC7, 0x81))
            ):
                # 16-byte aligned MSVC function prologue stored via mov/cmp [mem], fn_ptr
                seeds.add(val)

    seeds |= EXTRA_SEEDS
    seeds -= EXCLUDE_SEEDS
    return sorted(seeds)


def run_cfg(seeds):
    cfg_path = ROOT / "logs/cfg_auto.json"
    args = [str(TOOL), "cfg", str(EXE), str(cfg_path)]
    for nr in NORETURN:
        args += ["--noreturn", hex(nr)]
    for s in seeds:
        args += ["--seed", hex(s)]
    subprocess.run(args, check=True)
    return json.loads(cfg_path.read_text())


def main():
    seeds = collect_seeds(EXE)
    print(f"Initial candidate seeds (reloc + jump-table targets): {len(seeds)}")
    # Iteratively prune any bad seed causing an overlap diagnostic
    for it in range(5):
        cfg = run_cfg(seeds)
        diags = cfg.get("diagnostics", [])
        print(f"  iter {it}: instructions={len(cfg['instructions'])}, diagnostics={len(diags)}")
        if not diags:
            break
        bad = set()
        for d in diags:
            print("    diag:", d)
            if "0x" in d:
                addr = int(d.split("0x")[-1].strip(), 16)
                bad.add(addr)
        if not (bad & set(seeds)):
            raise RuntimeError(f"Diagnostics not removable via seed pruning: {diags}")
        seeds = [s for s in seeds if s not in bad]

    (ROOT / "logs/final_seeds.json").write_text(json.dumps({"seeds": seeds}, indent=2))
    tmp_out = ROOT / "generated/.wa1-recomp-tmp"
    if tmp_out.exists():
        shutil.rmtree(tmp_out)
    args = [str(TOOL), "project", str(EXE), str(tmp_out), "--trap-unsupported"]
    for nr in NORETURN:
        args += ["--noreturn", hex(nr)]
    for s in seeds:
        args += ["--seed", hex(s)]
    subprocess.run(args, check=True)
    # Diff-sync into OUT so unchanged code_page_*.cpp keep their mtime for fast incremental builds
    OUT.mkdir(parents=True, exist_ok=True)
    updated = 0
    new_names = set()
    for src in tmp_out.iterdir():
        new_names.add(src.name)
        dst = OUT / src.name
        data = src.read_bytes()
        if not dst.exists() or dst.read_bytes() != data:
            dst.write_bytes(data)
            updated += 1
    for old in OUT.iterdir():
        if old.name not in new_names and old.name != "fp_thunks.cpp":
            old.unlink()
    shutil.rmtree(tmp_out)
    print(f"Synced generated/wa1-recomp: {updated} files updated.")
    subprocess.run([sys.executable, str(ROOT / "scripts/gen_fp_thunks.py")], check=True)
    print("Lift complete!")


if __name__ == "__main__":
    main()
