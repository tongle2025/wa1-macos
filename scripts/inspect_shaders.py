#!/usr/bin/env python3
"""Inspect all embedded DXBC shaders in WA1.exe (RDEF/ISGN/OSGN)."""
import hashlib
import struct
import sys
from pathlib import Path

def read_cstr(buf, off):
    end = buf.index(b"\0", off)
    return buf[off:end].decode("latin1")

def parse_sgn(buf):
    cnt, _ = struct.unpack_from("<II", buf, 0)
    res = []
    for i in range(cnt):
        name_off, sem_idx, sysval, comp_type, reg, mask, rw_mask = struct.unpack_from("<IIIIIBB", buf, 8 + i * 24)
        name = read_cstr(buf, name_off)
        res.append(f"{name}{sem_idx}(v{reg},m={mask:#x})")
    return res

def parse_rdef(buf):
    cb_cnt, cb_off, rb_cnt, rb_off, ver, flags, creator_off = struct.unpack_from("<IIIIIII", buf, 0)
    cbs = []
    for i in range(cb_cnt):
        off = cb_off + i * 24
        name_off, var_cnt, var_off, size, cb_flags, cb_type = struct.unpack_from("<IIIIII", buf, off)
        name = read_cstr(buf, name_off)
        vars_list = []
        for v in range(var_cnt):
            voff = var_off + v * 24
            vname_off, start_off, vsize, vflags, type_off, def_off = struct.unpack_from("<IIIIII", buf, voff)
            vars_list.append(f"{read_cstr(buf, vname_off)}@{start_off}+{vsize}")
        joined = ", ".join(vars_list)
        cbs.append(f"CB {name}({size}B): [{joined}]")
    rbs = []
    tmap = {0: "CB", 1: "TBUF", 2: "TEX", 3: "SAMP"}
    for i in range(rb_cnt):
        off = rb_off + i * 32
        name_off, rtype, ret_type, dim, num_samples, bind_pt, bind_cnt, rflags = struct.unpack_from("<IIIIIIII", buf, off)
        rbs.append(f"{tmap.get(rtype, rtype)}:{read_cstr(buf, name_off)}@{bind_pt}")
    return cbs, rbs

def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else str(Path(__file__).resolve().parent.parent / "input" / "WA1.exe")
    data = open(exe, "rb").read()
    smap = {0: "PS", 1: "VS", 2: "GS", 3: "HS", 4: "DS", 5: "CS"}
    seen = {}
    idx = 0
    n = 0
    while True:
        idx = data.find(b"DXBC", idx)
        if idx == -1:
            break
        total_size = struct.unpack_from("<I", data, idx + 24)[0]
        blob = data[idx : idx + total_size]
        h = hashlib.sha256(blob).hexdigest()[:12]
        chunk_count = struct.unpack_from("<I", blob, 28)[0]
        isgn = osgn = cbs = rbs = []
        shdr_type = "?"
        shdr_len = 0
        for c in range(chunk_count):
            coff = struct.unpack_from("<I", blob, 32 + c * 4)[0]
            tag = blob[coff : coff + 4].decode("latin1")
            csize = struct.unpack_from("<I", blob, coff + 4)[0]
            cbuf = blob[coff + 8 : coff + 8 + csize]
            if tag == "ISGN":
                isgn = parse_sgn(cbuf)
            elif tag == "OSGN":
                osgn = parse_sgn(cbuf)
            elif tag == "RDEF":
                cbs, rbs = parse_rdef(cbuf)
            elif tag in ("SHDR", "SHEX"):
                ver = struct.unpack_from("<I", cbuf, 0)[0]
                sname = smap.get((ver >> 16) & 0xFFFF, "?")
                shdr_type = f"{sname}_{(ver >> 4) & 0xF}_{ver & 0xF}"
                shdr_len = csize
        dup = f" (DUP of #{seen[h]})" if h in seen else ""
        if h not in seen:
            seen[h] = n
        print(f"#{n:02d} [{h}] {shdr_type} shdr={shdr_len}B{dup}")
        if not dup:
            print(f"    IN : {isgn}")
            print(f"    OUT: {osgn}")
            print(f"    RES: {rbs}")
            for cb in cbs:
                print(f"    {cb}")
        n += 1
        idx += 4
    print(f"\nTotal: {n}, Unique: {len(seen)}")

if __name__ == "__main__":
    main()
