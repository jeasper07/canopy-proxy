"""Offline verifier for Growtopia `items.dat` (format v10 .. v27).

Field order taken from a working v27 reader, so this is no longer a guess: the
upstream proxy's parser stopped at the v24 layout and then tried to *re-sync*
itself by assuming every record starts with its own index. That assumption dies
on v25+, which is why the live file failed at item 17 of 16580.

    python tools\\verify_items.py                          (default cache path)
    python tools\\verify_items.py "C:\\path\\to\\items.dat"
    python tools\\verify_items.py --selftest

Everything is bounds-checked; a truncated or mislabelled file is reported, never
read out of bounds.
"""

import os
import struct
import sys

XOR_KEY = b"PBG892FXX982ABC*"


class ParseError(Exception):
    pass


class Reader:
    def __init__(self, data):
        self.d = data
        self.p = 0

    def need(self, n):
        if self.p + n > len(self.d):
            raise ParseError("truncated at offset %d (needed %d more bytes)" % (self.p, n))

    def u8(self):
        self.need(1)
        value = self.d[self.p]
        self.p += 1
        return value

    def u16(self):
        self.need(2)
        value = self.d[self.p] | (self.d[self.p + 1] << 8)
        self.p += 2
        return value

    def u32(self):
        self.need(4)
        value = struct.unpack_from("<I", self.d, self.p)[0]
        self.p += 4
        return value

    def skip(self, n):
        self.need(n)
        self.p += n

    def pstring(self):
        """u16-length-prefixed raw bytes (Growtopia wire encoding)."""
        n = self.u16()
        self.need(n)
        raw = self.d[self.p:self.p + n]
        self.p += n
        return raw

    def xstring(self, key_start):
        """u16-length-prefixed XOR string; key offset is `id % 16`."""
        n = self.u16()
        self.need(n)
        raw = bytes(
            b ^ XOR_KEY[(key_start + i) % len(XOR_KEY)]
            for i, b in enumerate(self.d[self.p:self.p + n])
        )
        self.p += n
        return raw


def parse_items(raw):
    """Returns (version, [item dict, ...])."""
    r = Reader(bytes(raw))
    version = r.u16()
    count = r.u32()

    items = []
    for _ in range(count):
        it = {}
        it["id"] = r.u32()
        it["flags"] = r.u16()
        it["action_type"] = r.u8()
        it["material"] = r.u8()
        it["name"] = r.xstring(it["id"] % 16).decode("utf-8", "replace")
        it["texture_file_name"] = r.pstring()
        it["texture_hash"] = r.u32()
        it["visual_effect"] = r.u8()
        it["cooking_ingredient"] = r.u32()
        r.skip(4)                      # texture_x, texture_y, render_type, stripey
        it["collision_type"] = r.u8()
        it["block_health"] = r.u8()
        it["drop_chance"] = r.u32()
        it["clothing_type"] = r.u8()
        it["rarity"] = r.u16()
        it["max_item"] = r.u8()
        it["file_name"] = r.pstring()
        it["file_hash"] = r.u32()
        it["audio_volume"] = r.u32()
        it["pet_name"] = r.pstring()
        it["pet_prefix"] = r.pstring()
        it["pet_suffix"] = r.pstring()
        it["pet_ability"] = r.pstring()
        r.skip(4)                      # seed/tree base + overlay sprites
        it["base_color"] = r.u32()
        it["overlay_color"] = r.u32()
        it["ingredient"] = r.u32()
        it["grow_time"] = r.u32()
        r.skip(2)
        it["is_rayman"] = r.u16()
        it["extra_options"] = r.pstring()
        it["texture_path_2"] = r.pstring()
        it["extra_option2"] = r.pstring()
        r.skip(80)

        if version >= 11:
            it["punch_option"] = r.pstring()
        if version >= 12:
            r.skip(13)
        if version >= 13:
            r.skip(4)
        if version >= 14:
            r.skip(4)
        if version >= 15:
            r.skip(25)
            r.pstring()
        if version >= 16:
            r.pstring()
        if version >= 17:
            r.skip(4)
        if version >= 18:
            r.skip(4)
        if version >= 19:
            r.skip(9)
        if version >= 21:
            r.skip(2)
        if version >= 22:
            it["description"] = r.pstring()
        if version >= 23:
            r.skip(4)
        if version >= 24:
            r.skip(1)
        if version >= 25:
            it["hit_sound_fx"] = r.pstring()
            it["hit_sound_fx_hash"] = r.u32()
        if version >= 26:
            r.skip(1)
        if version >= 27:
            it["unk_27"] = r.pstring()

        items.append(it)

    return version, items


def proton_sdk_hash(chunk):
    """Same rolling hash Growtopia uses for items.dat verification / fhash."""
    value = 0x55555555
    for b in chunk:
        value = ((value >> 27) + ((value << 5) & 0xFFFFFFFF) + b) & 0xFFFFFFFF
    return value - 0x100000000 if value & 0x80000000 else value


# ── synthetic builder (--selftest) ───────────────────────────────────────────

def _p16(value):
    return struct.pack("<H", value)


def _p32(value):
    return struct.pack("<I", value)


def _pstr(raw):
    return _p16(len(raw)) + raw


def _xstr(name, key_start):
    raw = bytes(ord(c) ^ XOR_KEY[(key_start + i) % len(XOR_KEY)]
                for i, c in enumerate(name))
    return _p16(len(raw)) + raw


def build_items_file(version, names):
    """Exact inverse of parse_items; item id == its index, as in the real file."""
    out = bytearray()
    out += _p16(version)
    out += _p32(len(names))

    for index, name in enumerate(names):
        out += _p32(index)              # id
        out += _p16(0)                  # flags
        out += bytes((0, 0))            # action_type, material
        out += _xstr(name, index % 16)
        out += _pstr(b"")               # texture_file_name
        out += _p32(0)                  # texture_hash
        out += bytes((0,))              # visual_effect
        out += _p32(0)                  # cooking_ingredient
        out += bytes((0, 0, 0, 0))      # texture_x/y, render_type, stripey
        out += bytes((0, 0))            # collision_type, block_health
        out += _p32(0)                  # drop_chance
        out += bytes((0,))              # clothing_type
        out += _p16(0)                  # rarity
        out += bytes((0,))              # max_item
        out += _pstr(b"")               # file_name
        out += _p32(0)                  # file_hash
        out += _p32(0)                  # audio_volume
        for _ in range(4):
            out += _pstr(b"")           # pet_name/prefix/suffix/ability
        out += bytes((0, 0, 0, 0))      # sprites
        out += _p32(0) * 4              # base/overlay color, ingredient, grow_time
        out += bytes((0, 0)) + _p16(0)  # unused u16 + is_rayman
        out += _pstr(b"") + _pstr(b"") + _pstr(b"")
        out += bytes(80)

        if version >= 11:
            out += _pstr(b"")
        if version >= 12:
            out += bytes(13)
        if version >= 13:
            out += bytes(4)
        if version >= 14:
            out += bytes(4)
        if version >= 15:
            out += bytes(25) + _pstr(b"")
        if version >= 16:
            out += _pstr(b"")
        if version >= 17:
            out += bytes(4)
        if version >= 18:
            out += bytes(4)
        if version >= 19:
            out += bytes(9)
        if version >= 21:
            out += bytes(2)
        if version >= 22:
            out += _pstr(b"")
        if version >= 23:
            out += bytes(4)
        if version >= 24:
            out += bytes((0,))
        if version >= 25:
            out += _pstr(b"") + _p32(0)
        if version >= 26:
            out += bytes((0,))
        if version >= 27:
            out += _pstr(b"")

    return bytes(out)


# ── reporting ───────────────────────────────────────────────────────────────

KNOWN_ITEMS = {
    242: "World Lock",
    1796: "Diamond Lock",
    7188: "Blue Gem Lock",
    7162: "Hour Glass",
    5706: "Small Seed Pack",
}


def report(path):
    raw = open(path, "rb").read()

    print("file      : %s" % path)
    print("size      : %d bytes" % len(raw))
    print("sdk hash  : %d" % proton_sdk_hash(raw))

    try:
        version, items = parse_items(raw)
    except ParseError as exc:
        print("RESULT    : FAILED -- %s" % exc)
        return 1

    print("version   : %d" % version)
    print("items     : %d" % len(items))

    ids = [it["id"] for it in items]
    print("ids 0..n-1: %s" % ("yes" if ids == list(range(len(ids))) else "NO"))

    named = sum(1 for it in items if it["name"])
    print("named     : %d / %d" % (named, len(items)))

    print()
    print("known items:")
    by_id = {it["id"]: it for it in items}
    for item_id in sorted(KNOWN_ITEMS):
        expected = KNOWN_ITEMS[item_id]
        found = by_id.get(item_id)
        if not found:
            print("  [--] %-6d missing (expected %r)" % (item_id, expected))
        else:
            mark = "OK" if found["name"] == expected else "??"
            print("  [%s] %-6d %r" % (mark, item_id, found["name"]))

    if items:
        print()
        print("first 3   : %s" % ", ".join("%d=%r" % (i["id"], i["name"]) for i in items[:3]))
        print("last 3    : %s" % ", ".join("%d=%r" % (i["id"], i["name"]) for i in items[-3:]))

    return 0


def selftest():
    failures = []

    def check(name, ok, detail=""):
        if ok:
            print("PASS  " + name)
        else:
            print("FAIL  " + name + ("  -> " + detail if detail else ""))
            failures.append(name)

    names = ["Dirt", "Grass", "World Lock", "Small Seed Pack", "Hour Glass"]

    version, items = parse_items(build_items_file(27, names))
    check("v27 round-trip",
          version == 27
          and [i["name"] for i in items] == names
          and [i["id"] for i in items] == list(range(len(names))),
          "v=%d names=%s" % (version, [i["name"] for i in items]))

    version, items = parse_items(build_items_file(24, names))
    check("v24 round-trip (older cache)",
          version == 24 and [i["name"] for i in items] == names,
          "v=%d" % version)

    try:
        parse_items(build_items_file(27, names)[:20])
        check("truncated file is rejected", False, "no exception")
    except ParseError:
        check("truncated file is rejected", True)

    empty = parse_items(build_items_file(27, []))
    check("empty table is valid", empty == (27, []), str(empty))

    check("sdk hash is non-zero", proton_sdk_hash(build_items_file(27, names)) != 0)

    print()
    if failures:
        print("%d TEST(S) FAILED" % len(failures))
        return 1
    print("ALL PARSER TESTS PASSED")
    return 0


def main(argv):
    # The console code page (cp857/cp1252) cannot encode Turkish path characters,
    # and a report must never die on its own output.
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass

    if "--selftest" in argv:
        return selftest()

    positional = [a for a in argv[1:] if not a.startswith("-")]
    path = positional[0] if positional else os.path.join(
        os.environ.get("LOCALAPPDATA", ""), "Growtopia", "cache", "items.dat")

    if not os.path.isfile(path):
        print("items.dat not found: %s" % path)
        print("Pass the path explicitly, or start Growtopia once so the client")
        print("writes it into its cache.")
        return 2

    return report(path)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
