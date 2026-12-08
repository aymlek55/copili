"""Builds a fake PS4 file system for testing, with real-format PKG headers and param.sfo data.

Layout produced under <root>:
    user/app/<TID>/app.pkg                          base games
    user/patch/<TID>/patch.pkg                      updates
    user/addcont/<TID>/<label>/ac.pkg               DLC
    mnt/ext0/user/app/<TID>/app.pkg                 extended storage
    mnt/usb0/                                       an (empty) USB drive
    mnt/usb1/.nomount                               a slot with no drive behind it

Returns/stores a manifest (expected.json) describing every package so tests can compare.
"""
import hashlib
import json
import os
import random
import struct


def sfo(entries):
    """param.sfo ("PSF") with UTF-8 string fields."""
    keys = sorted(entries)
    key_tab = b""
    key_offs = []
    for k in keys:
        key_offs.append(len(key_tab))
        key_tab += k.encode() + b"\0"
    while len(key_tab) % 4:
        key_tab += b"\0"
    data_tab = b""
    idx = b""
    for i, k in enumerate(keys):
        v = entries[k].encode() + b"\0"
        maxlen = max(len(v), 8)
        idx += struct.pack("<HHIII", key_offs[i], 0x0204, len(v), maxlen, len(data_tab))
        data_tab += v + b"\0" * (maxlen - len(v))
    key_off = 0x14 + len(idx)
    data_off = key_off + len(key_tab)
    head = b"\0PSF" + struct.pack("<IIII", 0x0101, key_off, data_off, len(keys))
    return head + idx + key_tab + data_tab


def _randbytes(rnd, n, chunk=1 << 24):
    """rnd.randbytes(n), but in chunks: CPython's randbytes()/getrandbits() overflows a
    C int internally once n reaches a couple hundred MiB (n * 8 bits stops fitting), which
    a single big fixture file (big_mib=300 and up) hits directly."""
    out = bytearray()
    while n > 0:
        take = min(n, chunk)
        out += rnd.randbytes(take)
        n -= take
    return bytes(out)


def pkg(content_id, sfo_fields, size, seed):
    """A PKG with a valid header ("\\x7fCNT", big endian), entry table and param.sfo entry."""
    sfo_bytes = sfo(sfo_fields)
    table_off, sfo_off = 0x100, 0x400
    count = 2
    hdr = bytearray(0x80)
    hdr[0:4] = b"\x7fCNT"
    struct.pack_into(">I", hdr, 4, 1)              # type
    struct.pack_into(">I", hdr, 0x0C, count)       # file count
    struct.pack_into(">I", hdr, 0x10, count)       # table entry count
    struct.pack_into(">I", hdr, 0x18, table_off)   # table offset
    cid = content_id.encode()
    hdr[0x40:0x40 + len(cid)] = cid
    entries = bytearray()
    # entry: id, name offset, flags1, flags2, offset, size, padding
    entries += struct.pack(">IIIIII", 0x0001, 0, 0, 0, 0x2000, 0x20) + b"\0" * 8      # digests (dummy)
    entries += struct.pack(">IIIIII", 0x1000, 0, 0, 0, sfo_off, len(sfo_bytes)) + b"\0" * 8
    body = bytearray(max(size, sfo_off + len(sfo_bytes) + 0x2100))
    body[0:len(hdr)] = hdr
    body[table_off:table_off + len(entries)] = entries
    body[sfo_off:sfo_off + len(sfo_bytes)] = sfo_bytes
    rnd = random.Random(seed)
    tail_start = 0x2100
    body[tail_start:] = _randbytes(rnd, len(body) - tail_start)
    return bytes(body)


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build(root, big_mib=0):
    manifest = {"files": [], "hidden": 0, "titles": {}}

    def put(rel, data, **meta):
        full = os.path.join(root, rel)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "wb") as f:
            f.write(data)
        entry = dict(path=rel, size=len(data), sha256=sha(full), **meta)
        manifest["files"].append(entry)
        return entry

    def title(tid, name, storage="int"):
        manifest["titles"][(storage, tid)] = name

    KiB, MiB = 1024, 1024 * 1024

    # 1) full title: base + update + two DLC; name with spaces, punctuation and non-ASCII
    n1 = "Space Raiders: Ünïcode & Friends"
    title("CUSA00001", n1)
    put("user/app/CUSA00001/app.pkg",
        pkg("UP0001-CUSA00001_00-SPACERAIDERS0000", {"TITLE": n1, "TITLE_ID": "CUSA00001", "CATEGORY": "gd",
                                                    "APP_VER": "01.00", "VERSION": "01.00",
                                                    "CONTENT_ID": "UP0001-CUSA00001_00-SPACERAIDERS0000"}, 3 * MiB, 1),
        kind="base", tid="CUSA00001", storage="int", label="", cid="UP0001-CUSA00001_00-SPACERAIDERS0000",
        ver="01.00", ok=True)
    put("user/patch/CUSA00001/patch.pkg",
        pkg("UP0001-CUSA00001_00-SPACERAIDERS0000", {"TITLE": n1, "TITLE_ID": "CUSA00001", "CATEGORY": "gp",
                                                    "APP_VER": "01.05", "VERSION": "01.00"}, 1 * MiB, 2),
        kind="update", tid="CUSA00001", storage="int", label="", cid="UP0001-CUSA00001_00-SPACERAIDERS0000",
        ver="01.05", ok=True)
    put("user/addcont/CUSA00001/AC0001/ac.pkg",
        pkg("UP0001-CUSA00001_00-ADDCONTENT000001", {"TITLE": "Mega Pack 1", "CATEGORY": "ac"}, 512 * KiB, 3),
        kind="dlc", tid="CUSA00001", storage="int", label="AC0001", cid="UP0001-CUSA00001_00-ADDCONTENT000001",
        dlcname="Mega Pack 1", ok=True)
    put("user/addcont/CUSA00001/AC0002/ac.pkg",
        pkg("UP0001-CUSA00001_00-ADDCONTENT000002", {"TITLE": "Costume Set", "CATEGORY": "ac"}, 256 * KiB, 4),
        kind="dlc", tid="CUSA00001", storage="int", label="AC0002", cid="UP0001-CUSA00001_00-ADDCONTENT000002",
        dlcname="Costume Set", ok=True)

    # 2) base only
    title("CUSA00002", "Only Base Game")
    put("user/app/CUSA00002/app.pkg",
        pkg("EP0002-CUSA00002_00-ONLYBASE00000000", {"TITLE": "Only Base Game", "APP_VER": "01.00"}, 2 * MiB, 5),
        kind="base", tid="CUSA00002", storage="int", label="", cid="EP0002-CUSA00002_00-ONLYBASE00000000",
        ver="01.00", ok=True)

    # 3) update + DLC without a base package (game was installed from disc); name comes from the update
    title("CUSA00003", "Disc Game Patched")
    put("user/patch/CUSA00003/patch.pkg",
        pkg("UP0003-CUSA00003_00-DISCGAME00000000", {"TITLE": "Disc Game Patched", "APP_VER": "02.10"}, 1 * MiB, 6),
        kind="update", tid="CUSA00003", storage="int", label="", cid="UP0003-CUSA00003_00-DISCGAME00000000",
        ver="02.10", ok=True)
    put("user/addcont/CUSA00003/DLC01/ac.pkg",
        pkg("UP0003-CUSA00003_00-DISCDLC000000001", {"TITLE": "Disc DLC"}, 300 * KiB, 7),
        kind="dlc", tid="CUSA00003", storage="int", label="DLC01", cid="UP0003-CUSA00003_00-DISCDLC000000001",
        dlcname="Disc DLC", ok=True)

    # 4) a base file that is not a PKG at all (bad magic) next to a valid DLC
    title("CUSA00004", "Broken Base")
    put("user/app/CUSA00004/app.pkg", b"this is not a package " * 1000,
        kind="base", tid="CUSA00004", storage="int", label="", cid="", ok=False)
    os.makedirs(os.path.join(root, "user/appmeta/CUSA00004"), exist_ok=True)
    with open(os.path.join(root, "user/appmeta/CUSA00004/param.sfo"), "wb") as fh:
        fh.write(sfo({"TITLE": "Broken Base", "TITLE_ID": "CUSA00004"}))
    put("user/addcont/CUSA00004/X1/ac.pkg",
        pkg("UP0004-CUSA00004_00-GOODDLC000000000", {"TITLE": "Good DLC"}, 200 * KiB, 8),
        kind="dlc", tid="CUSA00004", storage="int", label="X1", cid="UP0004-CUSA00004_00-GOODDLC000000000",
        dlcname="Good DLC", ok=True)

    # 5) extended storage
    title("PCAS00010", "Extended Storage Game", "ext0")
    put("mnt/ext0/user/app/PCAS00010/app.pkg",
        pkg("JA0010-PCAS00010_00-EXTGAME000000000", {"TITLE": "Extended Storage Game", "APP_VER": "01.02"}, 1 * MiB, 9),
        kind="base", tid="PCAS00010", storage="ext0", label="", cid="JA0010-PCAS00010_00-EXTGAME000000000",
        ver="01.02", ok=True)

    # 6) a package file without the .pkg extension (found by its magic) and non-pkg clutter
    title("CUSA00007", "Odd Extension")
    put("user/app/CUSA00007/game.bin",
        pkg("UP0007-CUSA00007_00-ODDEXT0000000000", {"TITLE": "Odd Extension"}, 600 * KiB, 10),
        kind="base", tid="CUSA00007", storage="int", label="", cid="UP0007-CUSA00007_00-ODDEXT0000000000", ok=True)
    os.makedirs(os.path.join(root, "user/app/CUSA00007/sce_sys"), exist_ok=True)
    with open(os.path.join(root, "user/app/CUSA00007/readme.txt"), "w") as f:
        f.write("not a package")

    # 7) installed from disc/store: folders exist but no package file -> counted as hidden
    for tid in ("CUSA00005", "NPXS20001"):
        os.makedirs(os.path.join(root, "user/app", tid, "sce_sys"), exist_ok=True)
        manifest["hidden"] += 1

    # 8) optionally a big one for progress / cancel tests
    if big_mib:
        title("CUSA00006", "Big Game")
        put("user/app/CUSA00006/app.pkg",
            pkg("UP0006-CUSA00006_00-BIGGAME000000000", {"TITLE": "Big Game", "APP_VER": "01.00"}, big_mib * MiB, 11),
            kind="base", tid="CUSA00006", storage="int", label="", cid="UP0006-CUSA00006_00-BIGGAME000000000",
            ver="01.00", ok=True)

    # USB slots
    os.makedirs(os.path.join(root, "mnt/usb0"), exist_ok=True)
    os.makedirs(os.path.join(root, "mnt/usb1"), exist_ok=True)
    open(os.path.join(root, "mnt/usb1/.nomount"), "w").close()

    out = dict(manifest)
    out["titles"] = {"%s|%s" % k: v for k, v in manifest["titles"].items()}
    with open(os.path.join(root, "..", os.path.basename(root) + ".expected.json"), "w") as f:
        json.dump(out, f, indent=1)
    return out


if __name__ == "__main__":
    import sys
    m = build(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 0)
    print("%d files, %d hidden titles" % (len(m["files"]), m["hidden"]))
