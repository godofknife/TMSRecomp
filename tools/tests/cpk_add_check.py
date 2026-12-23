"""Check the tables hle_fs.cpp writes when a mod adds files to a pack (#38).

Usage: run the game with NX_VCPK_OUT=<empty dir> and a mod that adds files, then
    python tools/tests/cpk_add_check.py <data folder> <dir>
For each pack: the names are in CRI's order, every original file keeps its place and size (unless a mod replaced it),
the header points at the new table, and every group link still names the same file.
"""
import glob, os, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import cpk


def links(gtoc, paths):
    g = cpk.read_utf(gtoc, 0x10)[1][0]
    return [paths[f["Child"]] if f["Child"] >= 0 else f["Child"] for f in cpk.read_utf(g["Fdata"])[1]]


data, out = sys.argv[1:3]
packs = {}
for f in glob.glob(os.path.join(out, "*.*")):
    name, off = os.path.basename(f).rsplit(".", 1)
    packs.setdefault(name, {})[int(off)] = open(f, "rb").read()
assert packs, "no tables in " + out
for name, t in sorted(packs.items()):
    mods = sorted(glob.glob(os.path.join(data, "mods", "*", "romfs", "Pack", name + ".cpk")))
    old = cpk.Cpk((mods or [os.path.join(data, "romfs", "Pack", name + ".cpk")])[0])
    head = cpk.read_utf(t[0], 0x10)[1][0]
    toc = t[head["TocOffset"]]
    assert len(toc) == head["TocSize"] and int.from_bytes(toc[8:16], "little") == len(toc) - 16, name
    new = cpk.read_utf(toc, 0x10)[1]
    path = lambda r: (r["DirName"] + "/" if r["DirName"] not in ("", "<NULL>", None) else "") + r["FileName"]
    a, b = [path(r) for r in old.files], [path(r) for r in new]
    assert [p.upper() for p in b] == sorted(p.upper() for p in b), name + ": order"
    assert len(new) == head["Files"] and len({r["ID"] for r in new}) == len(new), name + ": count / IDs"
    size = os.path.getsize(old.f.name)
    now = {path(r): r for r in new}
    keep = ("FileOffset", "FileSize", "ExtractSize", "ID")
    replaced = [p for p, r in zip(a, old.files) if any(now[p][k] != r[k] for k in keep)]
    assert all(now[p]["FileOffset"] + 0x800 >= size for p in replaced), name + ": moved file"
    if old.header["GtocOffset"]:
        old.f.seek(old.header["GtocOffset"])
        assert links(old.f.read(old.header["GtocSize"]), a) == links(t[old.header["GtocOffset"]], b), name + ": group links"
    print(f"{name}: {len(a)} files kept, {len(replaced)} replaced, {len(b) - len(a)} new: OK")
