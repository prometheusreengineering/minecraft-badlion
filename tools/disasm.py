#!/usr/bin/env python3
"""Disassemble a BLD3 .dump: resolve the constant pool and print each method's
bytecode with resolved invoke / field / ldc targets. Read-only analysis.

Usage:
    python disasm.py <file.dump> [name-filter]

With a name filter, only methods whose name contains that substring are shown.
"""
import sys
import struct

# Windows consoles default to a non-UTF-8 codepage; some constant strings
# contain non-ASCII, so force UTF-8 output and never crash on an odd character.
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass


# --------------------------------------------------------------------------- #
#  Constant pool                                                              #
# --------------------------------------------------------------------------- #

def parse_cp(b, count):
    """Parse a constant pool into {index -> (tag_name, payload)}."""
    ent = {}
    i = 0
    idx = 1
    while idx < count:
        tag = b[i]
        i += 1
        if tag == 1:
            ln = struct.unpack_from(">H", b, i)[0]; i += 2
            ent[idx] = ("Utf8", b[i:i + ln].decode("utf-8", "replace")); i += ln
        elif tag in (3, 4):
            ent[idx] = ("Int" if tag == 3 else "Float",
                        struct.unpack_from(">i" if tag == 3 else ">f", b, i)[0]); i += 4
        elif tag in (5, 6):
            ent[idx] = ("Long" if tag == 5 else "Double",
                        struct.unpack_from(">q" if tag == 5 else ">d", b, i)[0]); i += 8
        elif tag == 7:
            ent[idx] = ("Class", struct.unpack_from(">H", b, i)[0]); i += 2
        elif tag == 8:
            ent[idx] = ("String", struct.unpack_from(">H", b, i)[0]); i += 2
        elif tag in (9, 10, 11):
            ent[idx] = ({9: "Fieldref", 10: "Methodref", 11: "IMethodref"}[tag],
                        struct.unpack_from(">HH", b, i)); i += 4
        elif tag == 12:
            ent[idx] = ("NameAndType", struct.unpack_from(">HH", b, i)); i += 4
        elif tag == 15:
            ent[idx] = ("MethodHandle", struct.unpack_from(">BH", b, i)); i += 3
        elif tag == 16:
            ent[idx] = ("MethodType", struct.unpack_from(">H", b, i)[0]); i += 2
        elif tag in (17, 18):
            ent[idx] = ("Dynamic" if tag == 17 else "InvokeDynamic",
                        struct.unpack_from(">HH", b, i)); i += 4
        elif tag in (19, 20):
            ent[idx] = ("Module" if tag == 19 else "Package",
                        struct.unpack_from(">H", b, i)[0]); i += 2
        else:
            ent[idx] = ("?tag%d" % tag, None); break
        idx += 2 if tag in (5, 6) else 1   # long/double take two slots
    return ent


def utf(cp, i):
    e = cp.get(i)
    return e[1] if e and e[0] == "Utf8" else "#%d?" % i


def clsname(cp, i):
    e = cp.get(i)
    return utf(cp, e[1]) if e and e[0] == "Class" else "#%d?" % i


def nat(cp, i):
    """Resolve a NameAndType to (name, type)."""
    e = cp.get(i)
    if e and e[0] == "NameAndType":
        return utf(cp, e[1][0]), utf(cp, e[1][1])
    return "?", "?"


def ref(cp, i):
    """Resolve a Field/Method/InterfaceMethod ref to 'Class.nameType'."""
    e = cp.get(i)
    if e and e[0] in ("Fieldref", "Methodref", "IMethodref"):
        c = clsname(cp, e[1][0])
        n, t = nat(cp, e[1][1])
        return "%s.%s%s" % (c, n, t)
    return "#%d?" % i


def ldc(cp, i):
    """Render the operand of an ldc / ldc_w / ldc2_w."""
    e = cp.get(i)
    if not e:
        return "#%d?" % i
    if e[0] == "String":
        return "String %r" % utf(cp, e[1])
    if e[0] == "Class":
        return "Class %s" % clsname(cp, e[1])
    if e[0] in ("Int", "Long", "Float", "Double"):
        return "%s %s" % (e[0], e[1])
    return "%s" % (e,)


# --------------------------------------------------------------------------- #
#  Opcodes                                                                    #
# --------------------------------------------------------------------------- #
# opcode -> (mnemonic, operand_len, kind). `kind` selects how the operand is
# rendered: "" none, cp1/cp2 constant-pool index, i1/i2 immediate, br2/br4
# branch offset, iinc, invokeinterface, invokedynamic, wide, table/lookupswitch.
OPS = {
0x00:("nop",0,""),0x01:("aconst_null",0,""),
0x02:("iconst_m1",0,""),0x03:("iconst_0",0,""),0x04:("iconst_1",0,""),0x05:("iconst_2",0,""),0x06:("iconst_3",0,""),0x07:("iconst_4",0,""),0x08:("iconst_5",0,""),
0x09:("lconst_0",0,""),0x0a:("lconst_1",0,""),0x0b:("fconst_0",0,""),0x0c:("fconst_1",0,""),0x0d:("fconst_2",0,""),
0x0e:("dconst_0",0,""),0x0f:("dconst_1",0,""),
0x10:("bipush",1,"i1"),0x11:("sipush",2,"i2"),
0x12:("ldc",1,"cp1"),0x13:("ldc_w",2,"cp2"),0x14:("ldc2_w",2,"cp2"),
0x15:("iload",1,"i1"),0x16:("lload",1,"i1"),0x17:("fload",1,"i1"),0x18:("dload",1,"i1"),0x19:("aload",1,"i1"),
**{0x1a+i:("iload_%d"%i,0,"") for i in range(4)},
**{0x1e+i:("lload_%d"%i,0,"") for i in range(4)},
**{0x22+i:("fload_%d"%i,0,"") for i in range(4)},
**{0x26+i:("dload_%d"%i,0,"") for i in range(4)},
**{0x2a+i:("aload_%d"%i,0,"") for i in range(4)},
0x2e:("iaload",0,""),0x2f:("laload",0,""),0x32:("aaload",0,""),0x34:("caload",0,""),
0x36:("istore",1,"i1"),0x37:("lstore",1,"i1"),0x38:("fstore",1,"i1"),0x39:("dstore",1,"i1"),0x3a:("astore",1,"i1"),
**{0x3b+i:("istore_%d"%i,0,"") for i in range(4)},
**{0x3f+i:("lstore_%d"%i,0,"") for i in range(4)},
**{0x43+i:("fstore_%d"%i,0,"") for i in range(4)},
**{0x47+i:("dstore_%d"%i,0,"") for i in range(4)},
**{0x4b+i:("astore_%d"%i,0,"") for i in range(4)},
0x53:("aastore",0,""),0x57:("pop",0,""),0x58:("pop2",0,""),0x59:("dup",0,""),0x5a:("dup_x1",0,""),0x5f:("swap",0,""),
0x60:("iadd",0,""),0x64:("isub",0,""),0x68:("imul",0,""),0x6c:("idiv",0,""),
0x84:("iinc",2,"iinc"),
0x99:("ifeq",2,"br2"),0x9a:("ifne",2,"br2"),0x9b:("iflt",2,"br2"),0x9c:("ifge",2,"br2"),0x9d:("ifgt",2,"br2"),0x9e:("ifle",2,"br2"),
0x9f:("if_icmpeq",2,"br2"),0xa0:("if_icmpne",2,"br2"),0xa1:("if_icmplt",2,"br2"),0xa2:("if_icmpge",2,"br2"),0xa3:("if_icmpgt",2,"br2"),0xa4:("if_icmple",2,"br2"),
0xa5:("if_acmpeq",2,"br2"),0xa6:("if_acmpne",2,"br2"),
0xa7:("goto",2,"br2"),0xa8:("jsr",2,"br2"),
0xaa:("tableswitch",-1,"tableswitch"),0xab:("lookupswitch",-1,"lookupswitch"),
0xac:("ireturn",0,""),0xad:("lreturn",0,""),0xae:("freturn",0,""),0xaf:("dreturn",0,""),0xb0:("areturn",0,""),0xb1:("return",0,""),
0xb2:("getstatic",2,"cp2"),0xb3:("putstatic",2,"cp2"),0xb4:("getfield",2,"cp2"),0xb5:("putfield",2,"cp2"),
0xb6:("invokevirtual",2,"cp2"),0xb7:("invokespecial",2,"cp2"),0xb8:("invokestatic",2,"cp2"),
0xb9:("invokeinterface",4,"invokeinterface"),0xba:("invokedynamic",4,"invokedynamic"),
0xbb:("new",2,"cp2"),0xbc:("newarray",1,"i1"),0xbd:("anewarray",2,"cp2"),0xbe:("arraylength",0,""),0xbf:("athrow",0,""),
0xc0:("checkcast",2,"cp2"),0xc1:("instanceof",2,"cp2"),0xc2:("monitorenter",0,""),0xc3:("monitorexit",0,""),
0xc4:("wide",-1,"wide"),0xc6:("ifnull",2,"br2"),0xc7:("ifnonnull",2,"br2"),0xc8:("goto_w",4,"br4"),
}


def disasm(cp, code):
    """Return a list of disassembled lines for one method's bytecode."""
    out = []
    i = 0
    n = len(code)
    while i < n:
        pc = i
        op = code[i]
        i += 1
        m = OPS.get(op)
        if not m:
            out.append("%4d: 0x%02x ??" % (pc, op))
            continue
        mn, olen, kind = m

        if kind == "":
            out.append("%4d: %s" % (pc, mn))
        elif kind in ("cp2", "cp1"):
            idx = code[i] if kind == "cp1" else struct.unpack_from(">H", code, i)[0]
            i += olen
            if op in (0x12, 0x13, 0x14):                                   # ldc*
                tgt = ldc(cp, idx)
            elif op in (0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8):         # get/put/invoke
                tgt = ref(cp, idx)
            elif op in (0xbb, 0xbd, 0xc0, 0xc1):                          # new/anewarray/cast
                tgt = clsname(cp, idx)
            else:
                tgt = "#%d" % idx
            out.append("%4d: %-16s %s" % (pc, mn, tgt))
        elif kind == "i1":
            out.append("%4d: %-16s %d" % (pc, mn, code[i])); i += 1
        elif kind == "i2":
            out.append("%4d: %-16s %d" % (pc, mn, struct.unpack_from(">h", code, i)[0])); i += 2
        elif kind == "br2":
            out.append("%4d: %-16s %d" % (pc, mn, pc + struct.unpack_from(">h", code, i)[0])); i += 2
        elif kind == "br4":
            out.append("%4d: %-16s %d" % (pc, mn, pc + struct.unpack_from(">i", code, i)[0])); i += 4
        elif kind == "iinc":
            out.append("%4d: %-16s %d, %d" % (pc, mn, code[i], struct.unpack_from(">b", code, i + 1)[0])); i += 2
        elif kind == "invokeinterface":
            out.append("%4d: %-16s %s" % (pc, mn, ref(cp, struct.unpack_from(">H", code, i)[0]))); i += 4
        elif kind == "invokedynamic":
            out.append("%4d: %-16s indy#%d" % (pc, mn, struct.unpack_from(">H", code, i)[0])); i += 4
        elif kind == "wide":
            wop = code[i]; i += 1
            if wop == 0x84:
                out.append("%4d: wide iinc" % pc); i += 4
            else:
                out.append("%4d: wide %02x" % (pc, wop)); i += 2
        elif kind in ("tableswitch", "lookupswitch"):
            i += (4 - (i % 4)) % 4   # pad to a 4-byte boundary
            if kind == "tableswitch":
                _dflt, lo, hi = struct.unpack_from(">iii", code, i); i += 12; i += 4 * (hi - lo + 1)
                out.append("%4d: tableswitch [%d..%d]" % (pc, lo, hi))
            else:
                _dflt, npairs = struct.unpack_from(">ii", code, i); i += 8; i += 8 * npairs
                out.append("%4d: lookupswitch n=%d" % (pc, npairs))
    return out


def main():
    from parse_dump import rd
    path = sys.argv[1]
    name_filter = sys.argv[2] if len(sys.argv) > 2 else None

    with open(path, "rb") as f:
        assert f.read(4) == b"BLD3"
        name, flags, sup, ifaces, cp_count, cp_bytes, fields, methods = rd(f)

    cp = parse_cp(cp_bytes, cp_count)
    print("class %s extends %s  impl %s" % (name, sup, ifaces))
    for mn, ms, mm, code in methods:
        if name_filter and name_filter not in mn:
            continue
        print("\n--- %s%s (0x%x) %dB ---" % (mn, ms, mm, len(code)))
        if code:
            for line in disasm(cp, code):
                print("  " + line)


if __name__ == "__main__":
    main()
