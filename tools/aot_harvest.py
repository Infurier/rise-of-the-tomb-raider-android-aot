#!/usr/bin/env python3
"""AOT harvester for ROTTR.exe (read-only, stdlib only).

Parses the PE, collects the AOT entry-point set:
  1. every .pdata function start, and
  2. every direct call/jmp rel32 target in .text that lands outside
     .pdata (leaf functions without unwind info), recursively scanned
     from those targets' bytes is left to the translator; this tool
     reports the seed set and coverage statistics.

Usage: aot_harvest.py ROTTR.exe [--json out.json]
The exe is never executed and the output manifest must not be
redistributed with game-derived builds.
"""
import bisect, json, struct, sys

def parse(data):
    assert data[:2] == b"MZ", "not a PE"
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe:pe+4] == b"PE\0\0"
    machine, nsec = struct.unpack_from("<HH", data, pe + 4)
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    entry = struct.unpack_from("<I", data, opt + 16)[0]
    imagebase = struct.unpack_from("<Q", data, opt + 24)[0]
    dirs = [struct.unpack_from("<II", data, opt + 112 + i * 8) for i in range(16)]
    secs = []
    soff = opt + optsz
    for i in range(nsec):
        name = data[soff+i*40:soff+i*40+8].split(b"\0")[0].decode(errors="replace")
        vsize, vaddr, rawsz, rawptr = struct.unpack_from("<IIII", data, soff + i*40 + 8)
        secs.append(dict(name=name, vaddr=vaddr, vsize=vsize, rawptr=rawptr, rawsz=rawsz))
    return machine, entry, imagebase, dirs, secs

def rva2off(secs, rva):
    for s in secs:
        if s["vaddr"] <= rva < s["vaddr"] + max(s["vsize"], s["rawsz"]):
            return s["rawptr"] + (rva - s["vaddr"])
    return None

def main():
    path = sys.argv[1]
    data = open(path, "rb").read()
    machine, entry, imagebase, dirs, secs = parse(data)
    # .pdata functions
    erva, esz = dirs[3]
    funcs = []
    off = rva2off(secs, erva)
    for i in range(esz // 12):
        b, e, _u = struct.unpack_from("<III", data, off + i * 12)
        if b:
            funcs.append((b, e))
    funcs.sort()
    starts = [f[0] for f in funcs]
    start_set = set(starts)
    def inside(rva):
        i = bisect.bisect_right(starts, rva) - 1
        return i >= 0 and funcs[i][0] <= rva < funcs[i][1]
    # imports
    def cstr(o):
        return data[o:data.find(b"\0", o)].decode(errors="replace")
    imports = {}
    irva, _ = dirs[1]
    off = rva2off(secs, irva)
    while True:
        oft, _t, _f, name_rva, ft = struct.unpack_from("<IIIII", data, off)
        if not name_rva:
            break
        dll = cstr(rva2off(secs, name_rva))
        toff = rva2off(secs, oft or ft)
        names = []
        while True:
            val = struct.unpack_from("<Q", data, toff)[0]
            if not val:
                break
            names.append("ord%d" % (val & 0xFFFF) if val >> 63
                         else cstr(rva2off(secs, val & 0x7FFFFFFF) + 2))
            toff += 8
        imports[dll] = names
        off += 20
    # direct rel32 call/jmp scan of .text (seed scan; the translator
    # re-derives exact targets from decoded instructions)
    text = next(s for s in secs if s["name"] == ".text")
    tdata = data[text["rawptr"]:text["rawptr"] + text["rawsz"]]
    targets = set()
    for i in range(len(tdata) - 5):
        if tdata[i] in (0xE8, 0xE9):
            rel = struct.unpack_from("<i", tdata, i + 1)[0]
            dst = text["vaddr"] + i + 5 + rel
            if text["vaddr"] <= dst < text["vaddr"] + text["vsize"]:
                targets.add(dst)
    outside = sorted(t for t in targets if t not in start_set and not inside(t))
    report = dict(
        size=len(data), machine=hex(machine), entry_rva=hex(entry),
        imagebase=hex(imagebase),
        sections=[{k: (hex(v) if isinstance(v, int) else v) for k, v in s.items()} for s in secs],
        pdata_functions=len(funcs),
        pdata_code_bytes=sum(e - b for b, e in funcs),
        import_dlls=len(imports),
        imports_total=sum(len(v) for v in imports.values()),
        imports_by_dll={k: len(v) for k, v in sorted(imports.items())},
        nolauncher=b"-nolauncher" in data,
        denuvo=b"denuvo" in data.lower(),
        direct_targets_seed_scan=len(targets),
        targets_outside_pdata_seed_scan=len(outside),
        harvest_entry_points=len(funcs) + len(outside),
    )
    print(json.dumps(report, indent=2))
    if "--json" in sys.argv:
        out = sys.argv[sys.argv.index("--json") + 1]
        json.dump(report, open(out, "w"), indent=2)

if __name__ == "__main__":
    main()
