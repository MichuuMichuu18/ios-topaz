#!/usr/bin/env python3
"""Generate eagl_gen.h for userland/gpu/eagl.c from eagl_slots.txt, gl.xml, and exported-gl.txt."""

import argparse
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

EXT_SUFFIXES = ("OES", "EXT", "APPLE", "IMG", "KHR", "NV", "QCOM")


def load_exports(path: Path) -> set[str]:
    syms = set()
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        # Handle nm output ("addr T _glFoo") while ignoring undefined ("U") entries.
        if len(parts) >= 2 and parts[-2] in ("U", "u"):
            continue
        sym = parts[-1].lstrip("_")
        if re.fullmatch(r"gl[A-Z][A-Za-z0-9_]*", sym):
            syms.add(sym)
    return syms


def load_slots(path: Path) -> tuple[dict[int, list[str]], dict[str, int]]:
    by_off: dict[int, list[str]] = {}
    by_name: dict[str, int] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        off_s, name = line.split()
        off = int(off_s, 16)
        if off <= 0 or (off % 8) != 0:
            raise ValueError(f"bad slot offset 0x{off:x} for {name}")
        by_off.setdefault(off, []).append(name)
        by_name[name] = off
    return by_off, by_name


def parse_eagl_c(path: Path) -> tuple[dict[int, str], set[str]]:
    src = path.read_text(encoding="utf-8")
    hand_by_off: dict[int, str] = {}
    hand_by_name: dict[str, int] = {}
    cur_fn = None
    for line in src.splitlines():
        m = re.match(r"^(my_gl[A-Za-z0-9_]+)\(", line)
        if m:
            cur_fn = m.group(1)
        m2 = re.search(r"EAGL_ENTER\([^,]+,\s*(0x[0-9a-fA-F]+)\)", line)
        if m2 and cur_fn:
            off = int(m2.group(1), 16)
            if off in hand_by_off and hand_by_off[off] != cur_fn:
                raise ValueError(f"duplicate hand-written offset 0x{off:x}: {hand_by_off[off]} vs {cur_fn}")
            hand_by_off[off] = cur_fn
            hand_by_name[cur_fn[3:]] = off
            cur_fn = None

    no_comments = re.sub(r"/\*.*?\*/|//[^\n]*", "", src, flags=re.S)
    no_strings = re.sub(r'"(?:\\.|[^"\\])*"', '""', no_comments)
    direct_gl = set(re.findall(r"\b(gl[A-Z][A-Za-z0-9_]*)\s*\(", no_strings))
    return hand_by_off, direct_gl


def split_decl_before_name(el: ET.Element, name_el: ET.Element) -> tuple[str, str]:
    pre, suf = [], []
    seen = False
    if el.text:
        pre.append(el.text)
    for child in el:
        if child is name_el:
            seen = True
            if child.tail:
                suf.append(child.tail)
        else:
            txt = "".join(child.itertext()) + (child.tail or "")
            (suf if seen else pre).append(txt)
    return " ".join("".join(pre).split()), " ".join("".join(suf).split())


def load_gl_xml(path: Path) -> dict[str, tuple[str, list[tuple[str, str]]]]:
    root = ET.parse(path).getroot()
    cmds: dict[str, tuple[str, list[tuple[str, str]]]] = {}
    for cmd in root.findall("./commands/command"):
        proto = cmd.find("proto")
        if proto is None:
            continue
        name_el = proto.find("name")
        if name_el is None or not name_el.text:
            continue
        ret, _ = split_decl_before_name(proto, name_el)
        params = []
        for p in cmd.findall("param"):
            pname_el = p.find("name")
            if pname_el is not None:
                params.append(split_decl_before_name(p, pname_el))
            else:
                params.append((" ".join("".join(p.itertext()).split()), ""))
        cmds[name_el.text] = (ret, params)
    return cmds


def strip_ext(name: str) -> str:
    for sfx in EXT_SUFFIXES:
        if name.endswith(sfx):
            return name[: -len(sfx)]
    return name


def slot_display_name(names: list[str], canon: str) -> str:
    distinct_bases = sorted({strip_ext(n) for n in names})
    if len(distinct_bases) > 1:
        return "/".join(sorted(names))
    return canon


def rank_name(name: str, exports: set[str]) -> tuple[int, int, int, str]:
    is_ext = 1 if any(name.endswith(s) for s in EXT_SUFFIXES) else 0
    return (0 if name in exports else 1, is_ext, len(name), name)


def fmt_params(params: list[tuple[str, str]], with_names: bool) -> str:
    if not params:
        return "void"
    out = []
    for i, (pfx, sfx) in enumerate(params):
        if with_names:
            out.append(f"{pfx} a{i}{sfx}")
        else:
            out.append(f"{pfx}{sfx}")
    return ", ".join(out)


def fmt_wrap_sig(fn_name: str, ret: str, params: list[tuple[str, str]]) -> str:
    args = ["void *_ctx"] + [f"{pfx} a{i}{sfx}" for i, (pfx, sfx) in enumerate(params)]
    return f"static {ret} {fn_name}({', '.join(args)})"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--slots", type=Path, default=Path("userland/gpu/eagl_slots.txt"))
    ap.add_argument("--eagl", type=Path, default=Path("userland/gpu/eagl.c"))
    ap.add_argument("--gl-xml", type=Path, required=True)
    ap.add_argument("--exports", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--list-aliases", action="store_true")
    args = ap.parse_args()

    exports = load_exports(args.exports)
    by_off, by_name = load_slots(args.slots)
    hand_by_off, direct_gl = parse_eagl_c(args.eagl)
    xml_cmds = load_gl_xml(args.gl_xml)

    # Sanity-check every hand-written offset against the slot table.
    missing_hand = sorted(off for off in hand_by_off if off not in by_off)
    if missing_hand:
        raise SystemExit(f"hand-written offsets missing from slots: {[hex(o) for o in missing_hand]}")

    missing_direct = sorted(direct_gl - exports)
    if missing_direct:
        raise SystemExit(f"direct gl* calls missing from exports: {missing_direct}")
    missing_direct_xml = sorted(direct_gl - set(xml_cmds))
    if missing_direct_xml:
        raise SystemExit(f"direct gl* calls missing from gl.xml: {missing_direct_xml}")

    max_off = max(by_off)
    table_size = max_off + 8

    # Decide each slot's backing entry.
    used_externs: set[str] = set(direct_gl)
    wrappers: list[tuple[int, str, str, str]] = []  # (off, sym, target, kind)
    display_names: dict[int, str] = {}
    alias_candidates = []

    for off in sorted(by_off):
        names = by_off[off]
        canon = sorted(names, key=lambda n: rank_name(n, exports))[0]
        display_names[off] = slot_display_name(names, canon)
        if off in hand_by_off:
            continue
        if canon in exports and canon in xml_cmds:
            used_externs.add(canon)
            wrappers.append((off, f"eagl_w_{off:04x}", canon, "wrap"))
        else:
            # Report unsuffixed alias candidates with identical parameter/return signatures.
            base = strip_ext(canon)
            if base != canon and base in exports and base in xml_cmds and canon in xml_cmds:
                if xml_cmds[base] == xml_cmds[canon]:
                    alias_candidates.append((off, canon, base))
            wrappers.append((off, f"eagl_m_{off:04x}", canon, "miss"))

    if args.list_aliases and alias_candidates:
        print("Matching unsuffixed alias candidates (not enabled):")
        for off, canon, base in alias_candidates:
            print(f"  0x{off:04x}  {canon} -> {base}")

    lines: list[str] = [
        "/* Generated by tools/mkeagl.py — do not edit by hand. */",
        "",
        "#ifdef EAGL_GEN_DECLARATIONS",
    ]
    for sym in sorted(used_externs):
        ret, params = xml_cmds[sym]
        lines.append(f"extern {ret} {sym}({fmt_params(params, False)});")
    lines.extend([
        "#endif /* EAGL_GEN_DECLARATIONS */",
        "",
        "#ifdef EAGL_GEN_TABLE",
        f"#define EAGL_TABLE_SIZE 0x{table_size:04x}",
        "",
        "static const char *",
        "eagl_slot_name(unsigned offset)",
        "{",
        "\tswitch (offset) {",
    ])
    for off in sorted(by_off):
        lines.append(f'\tcase 0x{off:04x}: return "{display_names[off]}";')
    lines.extend([
        '\tdefault: return "?";',
        "\t}",
        "}",
        "",
    ])

    for off, fn_name, target, kind in wrappers:
        if kind == "wrap":
            ret, params = xml_cmds[target]
            call_args = ", ".join(f"a{i}" for i in range(len(params)))
            lines.append(fmt_wrap_sig(fn_name, ret, params))
            lines.append("{")
            lines.append(f"\tEAGL_ENTER(_ctx, 0x{off:04x});")
            if ret == "void":
                lines.append(f"\t{target}({call_args});")
                lines.append(f"\tEAGL_LEAVE(_ctx, 0x{off:04x});")
            else:
                lines.append(f"\t{ret} _r = {target}({call_args});")
                lines.append(f"\tEAGL_LEAVE(_ctx, 0x{off:04x});")
                lines.append("\treturn _r;")
            lines.append("}")
        else:
            if target in xml_cmds:
                ret, params = xml_cmds[target]
                lines.append(fmt_wrap_sig(fn_name, ret, params))
                lines.append("{")
                for i in range(len(params)):
                    lines.append(f"\t(void)a{i};")
                lines.append(f"\teagl_missing(_ctx, 0x{off:04x});")
                if ret != "void":
                    lines.append(f"\treturn ({ret})0;")
                lines.append("}")
            else:
                lines.append(f"static long {fn_name}(void *_ctx)")
                lines.append("{")
                lines.append(f"\treturn eagl_missing(_ctx, 0x{off:04x});")
                lines.append("}")
        lines.append("")

    lines.extend([
        "static void",
        "eagl_fill_table(void **table)",
        "{",
    ])
    for off in sorted(by_off):
        if off in hand_by_off:
            fn = hand_by_off[off]
        else:
            fn = next(w[1] for w in wrappers if w[0] == off)
        lines.append(f"\ttable[0x{off:04x} / 8] = (void *){fn};")
    lines.extend([
        "}",
        "#endif /* EAGL_GEN_TABLE */",
        "",
    ])

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text("\n".join(lines), encoding="utf-8")

    n_hand = len(hand_by_off)
    n_wrap = sum(1 for w in wrappers if w[3] == "wrap")
    n_miss = sum(1 for w in wrappers if w[3] == "miss")
    print(f"wrote {args.out}: slots={len(by_off)} hand={n_hand} wrapped={n_wrap} missing={n_miss} externs={len(used_externs)} table_size=0x{table_size:04x}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
