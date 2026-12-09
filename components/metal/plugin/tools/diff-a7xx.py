#!/usr/bin/env python3
"""What the driver writes that the A7xx generation (the Quest 3's Adreno 740) takes differently.

    python3 -I tools/diff-a7xx.py [MESA_REGISTERS_DIR] [A6XX_HPP] [PM4_HPP]

MESA_REGISTERS_DIR is Mesa's src/freedreno/registers/adreno (the register XML, not the generated headers); when it is not
given, the environment variable HAKIOS_MESA_REGS is. Any Mesa from 25.0 on describes both generations in one database,
each register, field and value marked with the chips it applies to (`variants="A6XX"`, `"A7XX-"`, `"A6XX-A7XX"`).

Mesa renamed many registers after 25.0.7, the version a6xx.hpp's names come from, so registers are matched by OFFSET,
fields by their BITS inside the register, and enum values by VALUE inside an enum of the same name. For every register
constant `REG_A6XX_NAME = OFFSET` in a6xx.hpp, the report says one of:
  same      the register at that offset applies to A7XX too and every field the driver uses has the same bits there;
  fields    the register is there on A7XX, but a field the driver uses is not, or is narrower or wider;
  moved     the offset holds the register on A6XX only; on A7XX a register of the same name is at another offset;
  gone      the offset holds the register on A6XX only, and A7XX has nothing of that name;
  unknown   Mesa's database has no A6XX register at that offset (a renamed array element, a scratch name).
Then the enum values and the packet opcodes the driver uses that A7XX defines differently or not at all.

The report is a map for the port, not a proof: a register that is `same` can still need a different value on the 740,
and A7XX adds registers that the A6XX path never writes (turnip's `CHIP >= A7XX` branches are the reference for those).
"""
import os
import re
import sys
import xml.etree.ElementTree as ET

A6, A7 = 6, 7


def parse_variants(text, chips):
    """'A6XX' | 'A7XX-' | 'A6XX-A7XX' | comma lists -> set of chip numbers; None means every chip."""
    if not text:
        return None
    if not all(p.strip().rstrip("-").split("-")[0] in chips for p in text.split(",")):
        return None  # variants of another varset (a packet's mode, a descriptor's type): not about the chip
    out = set()
    for part in text.split(","):
        part = part.strip()
        if part.endswith("-"):
            out |= {v for v in chips.values() if v >= chips[part[:-1]]}
        elif "-" in part:
            lo, hi = part.split("-")
            out |= {v for v in chips.values() if chips[lo] <= v <= chips[hi]}
        else:
            out.add(chips[part])
    return out


def applies(variants, chip):
    return variants is None or chip in variants


def strip_ns(tag):
    return tag.split("}")[-1]


def load(regdir):
    """The A6XX domain's registers, with their fields, plus the bitsets and enums they name."""
    files = {}

    def read(name):
        if name in files:
            return
        path = os.path.join(regdir, os.path.basename(name))
        if not os.path.exists(path):
            return
        root = ET.parse(path).getroot()
        files[name] = root
        for el in root.iter():
            if strip_ns(el.tag) == "import":
                read(el.get("file"))

    read("a6xx.xml")
    chips = {}
    bitsets, enums = {}, {}
    for root in files.values():
        for el in root.iter():
            tag = strip_ns(el.tag)
            if tag == "enum" and el.get("name") == "chip":
                for v in el:
                    if strip_ns(v.tag) == "value":
                        chips[v.get("name")] = int(v.get("value"), 0)
    for root in files.values():
        for el in root.iter():
            tag = strip_ns(el.tag)
            if tag == "bitset":
                bitsets[el.get("name")] = el
            elif tag == "enum":
                vals = []
                for v in el:
                    if strip_ns(v.tag) == "value" and v.get("value") is not None:
                        vals.append((v.get("name"), int(v.get("value"), 0), parse_variants(v.get("variants"), chips)))
                enums.setdefault(el.get("name"), []).extend(vals)

    def fields_of(el, inherited):
        """[(name, low, high, variants)] of a register: its own bitfields and those of the bitset its type names."""
        out = []
        for f in el:
            if strip_ns(f.tag) != "bitfield":
                continue
            var = parse_variants(f.get("variants"), chips) or inherited
            if f.get("pos") is not None:
                lo = hi = int(f.get("pos"), 0)
            else:
                lo, hi = int(f.get("low"), 0), int(f.get("high"), 0)
            out.append((f.get("name"), lo, hi, var))
        t = el.get("type")
        if t and t in bitsets:
            bs = bitsets[t]
            out += fields_of(bs, parse_variants(bs.get("variants"), chips) or inherited)
        return out

    regs = []  # (name, offset, width, variants, fields, stride or None)

    def walk(el, base, inherited, prefix):
        for c in el:
            tag = strip_ns(c.tag)
            var = parse_variants(c.get("variants"), chips) or inherited
            if tag in ("reg32", "reg64"):
                off = base + int(c.get("offset"), 0)
                regs.append((prefix + c.get("name"), off, 64 if tag == "reg64" else 32, var, fields_of(c, var), None))
            elif tag == "array":
                off = base + int(c.get("offset"), 0)
                stride = int(c.get("stride"), 0)
                name = prefix + c.get("name")
                regs.append((name, off, 32, var, [], stride))
                walk(c, off, var, name + "_")
            elif tag == "stripe":
                walk(c, base + int(c.get("offset") or "0", 0), var, prefix)

    domain = next(el for root in files.values() for el in root.iter()
                  if strip_ns(el.tag) == "domain" and el.get("name") == "A6XX")
    walk(domain, 0, None, "")
    # the packets' payloads: a domain named for the packet (CP_LOAD_STATE6), a reg32 per payload word
    packets = {}
    for root in files.values():
        for el in root.iter():
            if strip_ns(el.tag) != "domain" or not el.get("name", "").startswith("CP_"):
                continue
            words = {}
            # the words of a packet may sit in stripes of the packet's own modes (CP_WAIT_TIMESTAMP's RAM or on-chip
            # address); every mode's words are taken
            kids = [c for c in el if strip_ns(c.tag) != "stripe"]
            kids += [g for c in el if strip_ns(c.tag) == "stripe" for g in c]
            for c in kids:
                if strip_ns(c.tag) in ("reg32", "reg64"):
                    var = parse_variants(c.get("variants"), chips)
                    off = int(c.get("offset"), 0)
                    fields = fields_of(c, var) or [(c.get("name"), 0, 31, var)]  # a whole word (an address, a value)
                    words.setdefault(off, []).append((c.get("name"), var, fields))
                    if strip_ns(c.tag) == "reg64":  # its high word, as the driver's _HI constants name it
                        hi = [(f[0], f[1] - 32, f[2] - 32, f[3]) for f in fields_of(c, var) if f[2] >= 32]
                        words.setdefault(off + 1, []).append((c.get("name") + "_HI", var, hi or [(c.get("name"), 0, 31, var)]))
            packets[el.get("name")] = words
    return regs, enums, packets


def driver_constants(path):
    consts = []
    for line in open(path, encoding="utf-8"):
        m = re.match(r"\s*inline constexpr \w+ (\w+) = (0x[0-9a-fA-F]+|\d+)u?;", line)
        if m:
            consts.append((m.group(1), int(m.group(2), 0)))
    return consts


def driver_enums(path):
    """{enum name: [(enumerator, value)]} for the enums a6xx.hpp declares."""
    out, cur = {}, None
    for line in open(path, encoding="utf-8"):
        m = re.match(r"enum (\w+) : \w+ \{", line)
        if m:
            cur = m.group(1)
            out[cur] = []
            continue
        if cur and line.startswith("}"):
            cur = None
            continue
        if cur:
            m = re.match(r"\s*(\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+),", line)
            if m:
                out[cur].append((m.group(1), int(m.group(2), 0)))
    return out


def bits(mask):
    lo = (mask & -mask).bit_length() - 1
    hi = mask.bit_length() - 1
    return lo, hi


def main():
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    regdir = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("HAKIOS_MESA_REGS")
    if not regdir:
        sys.exit(__doc__)
    hpp = sys.argv[2] if len(sys.argv) > 2 else os.path.join(here, "include/hakios-metal/a6xx.hpp")
    pm4 = sys.argv[3] if len(sys.argv) > 3 else os.path.join(here, "include/hakios-metal/pm4.hpp")
    regs, enums, packets = load(regdir)
    consts = driver_constants(hpp)

    by_off6 = {}
    for r in regs:
        if applies(r[3], A6):
            by_off6.setdefault(r[1], []).append(r)
    a7_by_name = {}
    a7_by_off = {}
    for r in regs:
        if applies(r[3], A7):
            a7_by_name.setdefault(r[0], []).append(r)
            a7_by_off.setdefault(r[1], []).append(r)

    # the driver's register constants, and the field masks that belong to each (A6XX_<REG>_<FIELD>__MASK, or a bare
    # one-bit A6XX_<REG>_<FIELD> = power of two)
    # TEX_CONST_n / TEX_SAMP_n are descriptor words, in a database without chip variants (a6xx_descriptors.xml):
    # A7XX reads the same descriptors (A8XX has its own)
    descriptors = [n for n, _ in consts if re.match(r"REG_A6XX_TEX_(CONST|SAMP)_\d+$", n)]
    reg_consts = [(n[len("REG_A6XX_"):], v) for n, v in consts
                  if n.startswith("REG_A6XX_") and not n.endswith("__STRIDE") and n not in descriptors]
    reg_names = sorted((n for n, _ in reg_consts), key=len, reverse=True)
    field_masks = {}
    for n, v in consts:
        if not n.startswith("A6XX_"):
            continue
        body = n[len("A6XX_"):]
        if body.endswith("__SHIFT") or body.endswith("__SCALE") or body.endswith("__MUL"):
            continue
        if body.endswith("__MASK"):
            body = body[:-len("__MASK")]
        elif v == 0 or v & (v - 1):
            continue  # not a mask and not a single bit
        owner = next((r for r in reg_names if body.startswith(r + "_")), None)
        if owner:
            field_masks.setdefault(owner, []).append((body[len(owner) + 1:], v))

    rows = {"same": [], "fields": [], "redefined": [], "moved": [], "gone": [], "unknown": []}
    for name, off in reg_consts:
        cands = by_off6.get(off, [])
        if not cands:
            rows["unknown"].append((name, off, "no A6XX register at this offset in Mesa's database"))
            continue
        a7 = [r for r in cands if applies(r[3], A7)]
        if a7:
            r = a7[0]
            problems = []
            for fname, mask in field_masks.get(name, []):
                lo, hi = bits(mask)
                on6 = [f for f in r[4] if applies(f[3], A6) and f[1] == lo and f[2] == hi]
                on7 = [f for f in r[4] if applies(f[3], A7) and f[1] == lo and f[2] == hi]
                if on6 and not on7:
                    over = [f"{f[0]}[{f[1]}:{f[2]}]" for f in r[4] if applies(f[3], A7) and f[1] <= hi and f[2] >= lo]
                    problems.append(f"{fname}[{lo}:{hi}] not on A7XX" + (f" (there: {', '.join(over)})" if over else ""))
            mesa = r[0] if r[0] != name else ""
            if problems:
                rows["fields"].append((name, off, (f"Mesa: {mesa}; " if mesa else "") + "; ".join(problems)))
            else:
                rows["same"].append((name, off, f"Mesa: {mesa}" if mesa else ""))
            continue
        r = cands[0]
        elsewhere = [x for x in a7_by_name.get(r[0], []) if x[1] != off]
        here7 = [x[0] for x in a7_by_off.get(off, [])]
        note = f" ({hex(off)} on A7XX: {', '.join(here7)})" if here7 else ""
        if here7 and r[0] in here7:
            r7 = next(x for x in a7_by_off[off] if x[0] == r[0])
            problems = []
            for fname, mask in field_masks.get(name, []):
                lo, hi = bits(mask)
                if not [f for f in r7[4] if applies(f[3], A7) and f[1] == lo and f[2] == hi]:
                    over = [f"{f[0]}[{f[1]}:{f[2]}]" for f in r7[4] if applies(f[3], A7) and f[1] <= hi and f[2] >= lo]
                    problems.append(f"{fname}[{lo}:{hi}] not on A7XX" + (f" (there: {', '.join(over)})" if over else ""))
            gained = sorted({f"{f[0]}[{f[1]}:{f[2]}]" for f in r7[4] if applies(f[3], A7)}
                            - {f"{f[0]}[{f[1]}:{f[2]}]" for f in r[4] if applies(f[3], A6)})
            why = (f"Mesa: {r[0]}; " if r[0] != name else "") + ("; ".join(problems) if problems else "the driver's fields are there")
            if gained:
                why += "; A7XX adds " + ", ".join(gained)
            rows["redefined"].append((name, off, why))
        elif elsewhere:
            rows["moved"].append((name, off, f"Mesa: {r[0]} at {hex(elsewhere[0][1])} on A7XX{note}"))
        else:
            rows["gone"].append((name, off, f"Mesa: {r[0]}, A6XX only{note}"))

    print(f"{len(reg_consts)} register constants in {os.path.relpath(hpp, here)}, against {regdir}")
    print(f"({len(descriptors)} descriptor words left out: the same descriptor layout on A6XX and A7XX)\n")
    for kind in ("moved", "redefined", "gone", "fields", "unknown", "same"):
        print(f"== {kind}: {len(rows[kind])}")
        if kind == "same":
            continue
        for name, off, why in sorted(rows[kind], key=lambda x: x[1]):
            print(f"  {hex(off):>8}  {name:<42} {why}")
        print()

    print("== enum values")
    renamed_packets = {}
    for ename, vals in driver_enums(hpp).items():
        xml = enums.get({"Opcode": "adreno_pm4_type3_packets"}.get(ename, ename))
        if not xml:
            continue
        for vname, v in vals:
            on6 = [x for x in xml if x[1] == v and applies(x[2], A6)]
            on7 = [x for x in xml if x[1] == v and applies(x[2], A7)]
            if on6 and not on7:
                print(f"  {ename}.{vname} = {v}: not on A7XX")
            elif on6 and on7 and {x[0] for x in on6} != {x[0] for x in on7}:
                print(f"  {ename}.{vname} = {v}: A7XX names it {', '.join(x[0] for x in on7)}")
                if ename == "Opcode":
                    renamed_packets[vname] = on7[0][0]
    print()

    print("== the payload of a packet A7XX renames, read as the new packet")
    for old6, new7 in renamed_packets.items():
        words7 = packets.get(new7, {})
        for n, v in consts:
            m = re.match(re.escape(old6) + r"_(\d+)_(\w+?)(__MASK)?$", n)
            if not m or n.endswith("__SHIFT") or (not m.group(3) and (v == 0 or v & (v - 1))):
                continue
            lo, hi = bits(v)
            word = int(m.group(1))
            same = [f for w in words7.get(word, []) for f in w[2] if applies(f[3], A7) and f[1] == lo and f[2] == hi]
            if same:
                continue
            there = [f"{f[0]}[{f[1]}:{f[2]}]" for w in words7.get(word, []) for f in w[2]
                     if applies(f[3], A7) and f[1] <= hi and f[2] >= lo]
            where = f"word {word} of {new7}" if word in words7 else f"{new7}, which has no word {word}"
            print(f"  {n} [{lo}:{hi}]: not in {where}" + (f" (there: {', '.join(there)})" if there else ""))
    print()

    print("== packet payload fields")
    for n, v in consts:
        m = re.match(r"(CP_\w+?)_(\d+)_(\w+)__MASK$", n)
        if not m or m.group(1) not in packets:
            continue
        words = packets[m.group(1)].get(int(m.group(2)), [])
        lo, hi = bits(v)
        on6 = [f for w in words if applies(w[1], A6) for f in w[2] if applies(f[3], A6) and f[1] == lo and f[2] == hi]
        on7 = [f for w in words if applies(w[1], A7) for f in w[2] if applies(f[3], A7) and f[1] == lo and f[2] == hi]
        if on6 and not on7:
            print(f"  {n}: bits [{lo}:{hi}] not on A7XX")
    print()

    print("== packet opcodes (pm4.hpp)")
    ops = enums.get("adreno_pm4_type3_packets", [])
    for line in open(pm4, encoding="utf-8"):
        m = re.match(r"\s*k\w+ = (0x[0-9a-fA-F]+),\s*// (CP_\w+)", line)
        if not m:
            continue
        v, cname = int(m.group(1), 0), m.group(2)
        on7 = [x[0] for x in ops if x[1] == v and applies(x[2], A7)]
        if cname not in on7:
            print(f"  {cname} = {hex(v)}: on A7XX {', '.join(on7) if on7 else 'nothing'}")


if __name__ == "__main__":
    main()
