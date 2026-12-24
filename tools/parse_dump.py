#!/usr/bin/env python3
"""Read a BLD3 .dump file (written by bldump3.c) and print a class summary:
superclass, interfaces, fields, methods, and the UTF-8 constant-pool strings.

`rd()` is the shared reader used by disasm.py too, so its return shape is stable:
    (name, flags, super, interfaces, cp_count, cp_bytes, fields, methods)

Usage:
    python parse_dump.py <file.dump> [--nostr]      # --nostr hides the strings
"""
import sys
import struct

# Constant-pool tag -> (name, payload size in bytes). Utf8 (tag 1) is
# length-prefixed and handled separately.
CP_TAGS = {
    1:  ("Utf8", None),
    3:  ("Int", 4),       4:  ("Float", 4),
    5:  ("Long", 8),      6:  ("Double", 8),
    7:  ("Class", 2),     8:  ("String", 2),
    9:  ("Fieldref", 4), 10:  ("Methodref", 4), 11: ("IfaceMethodref", 4),
    12: ("NameAndType", 4),
    15: ("MethodHandle", 3), 16: ("MethodType", 2),
    17: ("Dynamic", 4), 18: ("InvokeDynamic", 4),
    19: ("Module", 2),  20: ("Package", 2),
}


def parse_cp(b, count):
    """Parse a constant pool. Returns (utf, raw):
       utf : {index -> string}  for Utf8 entries
       raw : {index -> (name, string-or-bytes)}  for every entry
    """
    utf = {}
    raw = {}
    i = 0
    idx = 1
    while idx < count:
        tag = b[i]
        i += 1
        if tag == 1:                               # Utf8: u2 length + bytes
            ln = struct.unpack_from(">H", b, i)[0]
            i += 2
            s = b[i:i + ln].decode("utf-8", "replace")
            i += ln
            utf[idx] = s
            raw[idx] = ("Utf8", s)
        else:
            name, size = CP_TAGS.get(tag, ("?", 2))
            raw[idx] = (name, b[i:i + size])
            i += size
        # Long and Double each occupy two constant-pool slots.
        idx += 2 if tag in (5, 6) else 1
    return utf, raw


def rd(f):
    """Read one BLD3 class body (after the 'BLD3' magic) from file f."""
    name_len = struct.unpack(">H", f.read(2))[0]
    name = f.read(name_len).decode("utf-8", "replace")

    flags = struct.unpack(">H", f.read(2))[0]

    sup_len = struct.unpack(">H", f.read(2))[0]
    sup = f.read(sup_len).decode("utf-8", "replace")

    iface_n = struct.unpack(">H", f.read(2))[0]
    ifaces = []
    for _ in range(iface_n):
        ln = struct.unpack(">H", f.read(2))[0]
        ifaces.append(f.read(ln).decode("utf-8", "replace"))

    cp_count = struct.unpack(">H", f.read(2))[0]
    cp_bytes = struct.unpack(">I", f.read(4))[0]
    cp = f.read(cp_bytes)

    field_n = struct.unpack(">H", f.read(2))[0]
    fields = []
    for _ in range(field_n):
        ln = struct.unpack(">H", f.read(2))[0]; fn = f.read(ln).decode("utf-8", "replace")
        ln = struct.unpack(">H", f.read(2))[0]; fs = f.read(ln).decode("utf-8", "replace")
        fm = struct.unpack(">H", f.read(2))[0]
        fields.append((fn, fs, fm))

    method_n = struct.unpack(">H", f.read(2))[0]
    methods = []
    for _ in range(method_n):
        ln = struct.unpack(">H", f.read(2))[0]; mn = f.read(ln).decode("utf-8", "replace")
        ln = struct.unpack(">H", f.read(2))[0]; ms = f.read(ln).decode("utf-8", "replace")
        mm = struct.unpack(">H", f.read(2))[0]
        code_len = struct.unpack(">I", f.read(4))[0]
        code = b"" if code_len == 0xffffffff else f.read(code_len)   # 0xffffffff = native/abstract
        methods.append((mn, ms, mm, code))

    return name, flags, sup, ifaces, cp_count, cp, fields, methods


def main(path, show_strings=True):
    with open(path, "rb") as f:
        magic = f.read(4)
        assert magic == b"BLD3", magic
        name, flags, sup, ifaces, cp_count, cp, fields, methods = rd(f)

    utf, _raw = parse_cp(cp, cp_count)

    print(f"class {name}  flags=0x{flags:x}  extends {sup}")
    for i in ifaces:
        print(f"  implements {i}")
    print(f"  cpCount={cp_count} utf8s={len(utf)} fields={len(fields)} methods={len(methods)}")

    print("  -- fields --")
    for fn, fs, fm in fields:
        print(f"    {fn} : {fs}  (0x{fm:x})")

    print("  -- methods --")
    for mn, ms, mm, code in methods:
        print(f"    {mn}{ms}  (0x{mm:x})  code={len(code)}B")

    if show_strings:
        print("  -- utf8 constants --")
        for k in sorted(utf):
            s = utf[k]
            if s.strip():
                print(f"    #{k}: {s!r}")


if __name__ == "__main__":
    main(sys.argv[1], "--nostr" not in sys.argv)
