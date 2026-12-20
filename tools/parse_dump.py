import sys, struct

CP_TAGS = {
 1:("Utf8",None),3:("Int",4),4:("Float",4),5:("Long",8),6:("Double",8),
 7:("Class",2),8:("String",2),9:("Fieldref",4),10:("Methodref",4),
 11:("IfaceMethodref",4),12:("NameAndType",4),15:("MethodHandle",3),
 16:("MethodType",2),17:("Dynamic",4),18:("InvokeDynamic",4),
 19:("Module",2),20:("Package",2),
}

def parse_cp(b, count):
    utf = {}
    raw = {}
    i = 0; idx = 1
    while idx < count:
        tag = b[i]; i += 1
        if tag == 1:
            ln = struct.unpack_from(">H", b, i)[0]; i += 2
            s = b[i:i+ln].decode("utf-8","replace"); i += ln
            utf[idx] = s; raw[idx] = ("Utf8", s)
        else:
            name, size = CP_TAGS.get(tag, ("?",2))
            data = b[i:i+size]; i += size
            raw[idx] = (name, data)
        idx += 1 + (1 if tag in (5,6) else 0)  # long/double take 2 slots
        if tag in (5,6):
            pass
    return utf, raw

def rd(f):
    name_len = struct.unpack(">H", f.read(2))[0]
    name = f.read(name_len).decode("utf-8","replace")
    flags = struct.unpack(">H", f.read(2))[0]
    sl = struct.unpack(">H", f.read(2))[0]; sup = f.read(sl).decode("utf-8","replace")
    ic = struct.unpack(">H", f.read(2))[0]
    ifs = []
    for _ in range(ic):
        l = struct.unpack(">H", f.read(2))[0]; ifs.append(f.read(l).decode("utf-8","replace"))
    cpCount = struct.unpack(">H", f.read(2))[0]
    cpBytes = struct.unpack(">I", f.read(4))[0]
    cp = f.read(cpBytes)
    fc = struct.unpack(">H", f.read(2))[0]
    fields = []
    for _ in range(fc):
        l=struct.unpack(">H",f.read(2))[0]; fn=f.read(l).decode("utf-8","replace")
        l=struct.unpack(">H",f.read(2))[0]; fs=f.read(l).decode("utf-8","replace")
        fm=struct.unpack(">H",f.read(2))[0]; fields.append((fn,fs,fm))
    mc = struct.unpack(">H", f.read(2))[0]
    methods=[]
    for _ in range(mc):
        l=struct.unpack(">H",f.read(2))[0]; mn=f.read(l).decode("utf-8","replace")
        l=struct.unpack(">H",f.read(2))[0]; ms=f.read(l).decode("utf-8","replace")
        mm=struct.unpack(">H",f.read(2))[0]
        clen=struct.unpack(">I",f.read(4))[0]
        code=b"" if clen==0xffffffff else f.read(clen)
        methods.append((mn,ms,mm,code))
    return name,flags,sup,ifs,cpCount,cp,fields,methods

def main(path, show_strings=True):
    with open(path,"rb") as f:
        magic=f.read(4)
        assert magic==b"BLD3", magic
        name,flags,sup,ifs,cpCount,cp,fields,methods = rd(f)
    utf,raw = parse_cp(cp, cpCount)
    print(f"class {name}  flags=0x{flags:x}  extends {sup}")
    for i in ifs: print(f"  implements {i}")
    print(f"  cpCount={cpCount} utf8s={len(utf)} fields={len(fields)} methods={len(methods)}")
    print("  -- fields --")
    for fn,fs,fm in fields: print(f"    {fn} : {fs}  (0x{fm:x})")
    print("  -- methods --")
    for mn,ms,mm,code in methods: print(f"    {mn}{ms}  (0x{mm:x})  code={len(code)}B")
    if show_strings:
        print("  -- utf8 constants --")
        for k in sorted(utf):
            s=utf[k]
            if s.strip(): print(f"    #{k}: {s!r}")

if __name__=="__main__":
    main(sys.argv[1], "--nostr" not in sys.argv)
