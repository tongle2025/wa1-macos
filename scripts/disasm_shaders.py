#!/usr/bin/env python3
"""Minimal SM4.0/SM5.0 DXBC SHDR/SHEX bytecode disassembler for WA1.exe."""
import hashlib
import struct
import sys
from pathlib import Path

OPCODES = {
    0: "add", 1: "and", 2: "break", 3: "breakc", 4: "call", 5: "callc", 6: "case",
    7: "continue", 8: "continuec", 9: "cut", 10: "default", 11: "deriv_rtx",
    12: "deriv_rty", 13: "discard", 14: "div", 15: "dp2", 16: "dp3", 17: "dp4",
    18: "else", 19: "emit", 20: "emitThenCut", 21: "endif", 22: "endloop",
    23: "endswitch", 24: "eq", 25: "exp", 26: "frc", 27: "ftoi", 28: "ftou",
    29: "ge", 30: "iadd", 31: "if", 32: "ieq", 33: "ige", 34: "ilt", 35: "imad",
    36: "imax", 37: "imin", 38: "imul", 39: "ine", 40: "ineg", 41: "ishl",
    42: "ishr", 43: "itof", 44: "label", 45: "ld", 46: "ld_ms", 47: "log",
    48: "loop", 49: "lt", 50: "mad", 51: "min", 52: "max", 53: "customdata",
    54: "mov", 55: "movc", 56: "mul", 57: "ne", 58: "nop", 59: "not", 60: "or",
    61: "resinfo", 62: "ret", 63: "retc", 64: "round_ne", 65: "round_ni",
    66: "round_pi", 67: "round_z", 68: "rsq", 69: "sample", 70: "sample_c",
    71: "sample_c_lz", 72: "sample_l", 73: "sample_d", 74: "sample_b", 75: "sqrt",
    76: "switch", 77: "sincos", 78: "udiv", 79: "ult", 80: "uge", 81: "umul",
    82: "umad", 83: "umax", 84: "umin", 85: "ushr", 86: "utof", 87: "xor",
    88: "dcl_resource", 89: "dcl_constantbuffer", 90: "dcl_sampler",
    91: "dcl_indexrange", 92: "dcl_gs_output_topology", 93: "dcl_gs_input_primitive",
    94: "dcl_max_out_verts", 95: "dcl_input", 96: "dcl_input_sgv",
    97: "dcl_input_siv", 98: "dcl_input_ps", 99: "dcl_input_ps_sgv",
    100: "dcl_input_ps_siv", 101: "dcl_output", 102: "dcl_output_sgv",
    103: "dcl_output_siv", 104: "dcl_temps", 105: "dcl_indexabletemp",
    106: "dcl_globalflags",
}

OP_TYPES = {
    0: "r", 1: "v", 2: "o", 3: "x", 4: "l", 5: "l64", 6: "s", 7: "t",
    8: "cb", 9: "icb", 10: "label", 11: "primID", 12: "oDepth", 13: "null",
}

COMP = "xyzw"

def decode_operand(toks, pos):
    tok = toks[pos]
    pos += 1
    num_comp = tok & 3
    sel_mode = (tok >> 2) & 3
    op_type = (tok >> 12) & 0xFF
    idx_dim = (tok >> 20) & 3
    extended = (tok >> 31) & 1

    neg = False
    abs_mod = False
    while extended:
        ext = toks[pos]
        pos += 1
        if (ext & 0x3F) == 1:
            neg = bool((ext >> 6) & 1)
            abs_mod = bool((ext >> 7) & 1)
        extended = (ext >> 31) & 1

    name = OP_TYPES.get(op_type, f"op{op_type}")
    if op_type == 4:  # immediate32
        n = 1 if num_comp == 1 else 4
        vals = [struct.unpack("<f", struct.pack("<I", toks[pos + i]))[0] for i in range(n)]
        pos += n
        s = "l(" + ", ".join(f"{v:.6g}" for v in vals) + ")"
        return s, pos

    indices = []
    for d in range(idx_dim):
        rep = (tok >> (22 + d * 3)) & 7
        if rep == 0:  # imm32
            indices.append(str(toks[pos]))
            pos += 1
        elif rep == 2:  # rel
            sub, pos = decode_operand(toks, pos)
            indices.append(sub)
        elif rep == 3:  # imm32 + rel
            imm = toks[pos]
            pos += 1
            sub, pos = decode_operand(toks, pos)
            indices.append(f"{sub}+{imm}")
        else:
            indices.append(f"?rep{rep}")

    suffix = ""
    if num_comp == 2:  # 4-comp
        if sel_mode == 0:  # mask
            m = (tok >> 4) & 0xF
            suffix = "." + "".join(COMP[i] for i in range(4) if m & (1 << i))
        elif sel_mode == 1:  # swizzle
            sw = (tok >> 4) & 0xFF
            s = "".join(COMP[(sw >> (i * 2)) & 3] for i in range(4))
            if s != "xyzw":
                suffix = "." + s
        elif sel_mode == 2:  # scalar
            suffix = "." + COMP[(tok >> 4) & 3]

    if len(indices) == 1:
        res = f"{name}{indices[0]}{suffix}"
    elif len(indices) == 2:
        res = f"{name}{indices[0]}[{indices[1]}]{suffix}"
    else:
        res = f"{name}{suffix}"

    if abs_mod:
        res = f"|{res}|"
    if neg:
        res = f"-{res}"
    return res, pos

def disasm_shdr(cbuf):
    toks = struct.unpack(f"<{len(cbuf)//4}I", cbuf)
    lines = []
    pos = 2  # skip version, length
    while pos < len(toks):
        tok = toks[pos]
        op = tok & 0x7FF
        opname = OPCODES.get(op, f"op_{op}")
        if op == 53:  # customdata
            length = toks[pos + 1]
            pos += length
            continue
        length = (tok >> 24) & 0x7F
        if length == 0:
            break
        end = pos + length
        if op >= 88 and op <= 106:
            pos = end
            continue
        sat = "_sat" if (tok & (1 << 13)) else ""
        # skip extended opcode tokens
        p = pos + 1
        ext = (tok >> 31) & 1
        while ext and p < end:
            ext = (toks[p] >> 31) & 1
            p += 1
        ops = []
        while p < end:
            o, p = decode_operand(toks, p)
            ops.append(o)
        # condition flag for if/discard/breakc/retc
        cond = ""
        if op in (3, 5, 8, 13, 31, 63):
            cond = "_nz" if ((tok >> 18) & 1) else "_z"
        lines.append(f"  {opname}{cond}{sat} " + ", ".join(ops))
        pos = end
    return lines

def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else str(Path(__file__).resolve().parent.parent / "input" / "WA1.exe")
    data = open(exe, "rb").read()
    smap = {0: "PS", 1: "VS", 2: "GS", 3: "HS", 4: "DS", 5: "CS"}
    seen = set()
    idx = 0
    n = 0
    while True:
        idx = data.find(b"DXBC", idx)
        if idx == -1:
            break
        total_size = struct.unpack_from("<I", data, idx + 24)[0]
        blob = data[idx : idx + total_size]
        h = hashlib.sha256(blob).hexdigest()[:12]
        if h not in seen:
            seen.add(h)
            chunk_count = struct.unpack_from("<I", blob, 28)[0]
            for c in range(chunk_count):
                coff = struct.unpack_from("<I", blob, 32 + c * 4)[0]
                tag = blob[coff : coff + 4].decode("latin1")
                csize = struct.unpack_from("<I", blob, coff + 4)[0]
                cbuf = blob[coff + 8 : coff + 8 + csize]
                if tag in ("SHDR", "SHEX"):
                    ver = struct.unpack_from("<I", cbuf, 0)[0]
                    sname = smap.get((ver >> 16) & 0xFFFF, "?")
                    print(f"=== #{n:02d} [{h}] {sname} size={total_size}B ===")
                    for line in disasm_shdr(cbuf):
                        print(line)
        n += 1
        idx += 4

if __name__ == "__main__":
    main()
