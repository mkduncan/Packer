#!/usr/bin/env python3
"""Export prebuilt third-party libraries into a relocatable CMake package cache.

Usage:
    python3 scripts/thirdparty-cache.py export --build-dir build/win-release --out /path/to/cache
    python3 scripts/thirdparty-cache.py --self-test
"""
from __future__ import annotations

import argparse
import pathlib
import re
import shutil
import sys
import tempfile

KEEP_EXTS = {".h", ".hpp", ".hxx", ".hh", ".inl", ".inc", ".def", ".tcc", ".ipp", ""}
SKIP_EXTS = {".c", ".cc", ".cpp", ".cxx", ".m", ".mm", ".s", ".S", ".o", ".obj", ".a", ".lib", ".pdb", ".ilk", ".exe", ".dll", ".so", ".dylib"}
SKIP_DIRS = {"CMakeFiles", ".git", "tests", "test", "examples", "docs", "doc"}


def norm_path(p: str) -> str:
    return p.replace("\\", "/").rstrip("/")


def split_cmake_list(raw: str) -> list[str]:
    """Split a CMake semicolon-separated list without breaking balanced $<...>."""
    if not raw:
        return []
    out: list[str] = []
    buf: list[str] = []
    depth = 0
    i = 0
    n = len(raw)
    while i < n:
        ch = raw[i]
        if ch == "$" and i + 1 < n and raw[i + 1] == "<":
            depth += 1
            buf.append("$<")
            i += 2
            continue
        if ch == ">" and depth > 0:
            depth -= 1
            buf.append(">")
            i += 1
            continue
        if ch == ";" and depth == 0:
            item = "".join(buf).strip()
            if item:
                out.append(item)
            buf = []
            i += 1
            continue
        buf.append(ch)
        i += 1
    item = "".join(buf).strip()
    if item:
        out.append(item)
    return out


def _find_matching_gt(s: str, start: int) -> int:
    depth = 1
    i = start
    while i < len(s):
        if s[i] == "$" and i + 1 < len(s) and s[i + 1] == "<":
            depth += 1
            i += 2
            continue
        if s[i] == ">":
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def unwrap_genex(val: str) -> list[str]:
    """Unwrap BUILD_INTERFACE/LINK_ONLY generator expressions; drop INSTALL_INTERFACE."""
    items = split_cmake_list(val)
    result: list[str] = []
    for item in items:
        s = item.strip()
        if not s:
            continue
        # Repeatedly unwrap whole-item $<BUILD_INTERFACE:...> and $<LINK_ONLY:...>.
        while s.startswith("$<") and _find_matching_gt(s, 2) == len(s) - 1:
            inner = s[2:-1]
            colon = inner.find(":")
            if colon < 0:
                break
            op = inner[:colon]
            arg = inner[colon + 1 :]
            if op == "INSTALL_INTERFACE":
                s = ""
                break
            if op in ("BUILD_INTERFACE", "LINK_ONLY", "TARGET_NAME", "TARGET_NAME_IF_EXISTS"):
                # May expand into multiple semicolon-separated items.
                sub = unwrap_genex(arg)
                result.extend(sub)
                s = ""
                break
            break
        if s:
            # Drop any stray INSTALL_INTERFACE references.
            if "$<INSTALL_INTERFACE:" in s:
                continue
            result.append(s)
    return result


def parse_export(text: str) -> dict:
    meta: dict = {
        "source_dir": "",
        "binary_dir": "",
        "has_gui": False,
        "has_tests": False,
        "blake3_vectors": "",
        "deps": [],
        "targets": [],
    }
    cur: dict | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip("\r")
        if not line:
            continue
        if line.startswith("SOURCE_DIR="):
            meta["source_dir"] = norm_path(line.split("=", 1)[1])
        elif line.startswith("BINARY_DIR="):
            meta["binary_dir"] = norm_path(line.split("=", 1)[1])
        elif line.startswith("HAS_GUI="):
            meta["has_gui"] = line.split("=", 1)[1].strip() == "1"
        elif line.startswith("HAS_TESTS="):
            meta["has_tests"] = line.split("=", 1)[1].strip() == "1"
        elif line.startswith("BLAKE3_VECTORS="):
            meta["blake3_vectors"] = norm_path(line.split("=", 1)[1])
        elif line.startswith("DEP|"):
            parts = line.split("|", 7)
            if len(parts) != 8:
                raise ValueError(f"Malformed DEP line: {line!r}")
            _, name, lc, grp, dist, src_dir, lic_rel, patches_raw = parts
            patches = [p for p in patches_raw.split("|||") if p] if patches_raw else []
            meta["deps"].append(
                {
                    "name": name,
                    "lc": lc,
                    "grp": grp,
                    "dist": dist,
                    "src_dir": norm_path(src_dir),
                    "lic_rel": norm_path(lic_rel),
                    "patches": patches,
                }
            )
        elif line.startswith("TARGET_BEGIN|"):
            parts = line.split("|")
            if len(parts) != 4:
                raise ValueError(f"Malformed TARGET_BEGIN line: {line!r}")
            cur = {
                "name": parts[1],
                "grp": parts[2],
                "kind": parts[3],
                "file": "",
                "inc": "",
                "defs": "",
                "opts": "",
                "libs": "",
                "lopts": "",
            }
        elif line == "TARGET_END":
            if cur is None:
                raise ValueError("Unexpected TARGET_END without TARGET_BEGIN")
            meta["targets"].append(cur)
            cur = None
        elif cur is not None:
            k, v = line.split("=", 1)
            key_map = {
                "TARGET_FILE": "file",
                "TARGET_INC": "inc",
                "TARGET_DEFS": "defs",
                "TARGET_OPTS": "opts",
                "TARGET_LIBS": "libs",
                "TARGET_LOPTS": "lopts",
            }
            if k not in key_map:
                raise ValueError(f"Unknown target field: {k!r}")
            cur[key_map[k]] = v
        else:
            raise ValueError(f"Unrecognized line in thirdparty-export.txt: {line!r}")
    if cur is not None:
        raise ValueError("Unclosed TARGET_BEGIN block")
    if not meta["source_dir"] or not meta["binary_dir"]:
        raise ValueError("thirdparty-export.txt missing SOURCE_DIR or BINARY_DIR")
    return meta


def cmake_quote(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def copy_include_tree(src: pathlib.Path, dst: pathlib.Path) -> None:
    if not src.exists():
        return
    dst.mkdir(parents=True, exist_ok=True)
    for item in sorted(src.iterdir()):
        if item.name in SKIP_DIRS:
            continue
        if item.is_dir():
            copy_include_tree(item, dst / item.name)
        elif item.is_file():
            ext = item.suffix.lower()
            if ext in SKIP_EXTS:
                continue
            if ext in KEEP_EXTS or (item.suffix == "" and item.stat().st_size < 1024 * 1024):
                shutil.copy2(item, dst / item.name)


def _is_under(path_str: str, root_str: str) -> tuple[bool, str]:
    p = norm_path(path_str)
    r = norm_path(root_str)
    # Case-insensitive prefix check on Windows-style paths (drive letters).
    if p.lower() == r.lower():
        return True, ""
    if p.lower().startswith(r.lower() + "/"):
        return True, p[len(r) + 1 :]
    return False, ""


def export_cache(build_dir: pathlib.Path, out_dir: pathlib.Path) -> None:
    export_file = build_dir / "thirdparty-export.txt"
    if not export_file.is_file():
        raise FileNotFoundError(f"Missing {export_file}; configure the build first")
    meta = parse_export(export_file.read_text(encoding="utf-8"))
    files_map_path = build_dir / "thirdparty-export-files.txt"
    if files_map_path.is_file():
        target_files: dict[str, str] = {}
        for raw_line in files_map_path.read_text(encoding="utf-8").splitlines():
            line = raw_line.strip("\r")
            if not line:
                continue
            tname, tfile = line.split("|", 1)
            target_files[tname] = norm_path(tfile)
        for t in meta["targets"]:
            if t["kind"] == "STATIC" and not t["file"] and t["name"] in target_files:
                t["file"] = target_files[t["name"]]

    if out_dir.exists():
        shutil.rmtree(out_dir)
    lib_dir = out_dir / "lib"
    inc_root = out_dir / "include"
    lic_root = out_dir / "licenses"
    lib_dir.mkdir(parents=True, exist_ok=True)
    inc_root.mkdir(parents=True, exist_ok=True)
    lic_root.mkdir(parents=True, exist_ok=True)

    # Copy license files (and blake3 test vectors).
    for dep in meta["deps"]:
        if not dep["lic_rel"]:
            continue
        src_lic = pathlib.Path(dep["src_dir"]) / dep["lic_rel"]
        if not src_lic.is_file():
            raise FileNotFoundError(f"Missing license file for {dep['name']}: {src_lic}")
        dst_lic = lic_root / dep["lc"] / dep["lic_rel"]
        dst_lic.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_lic, dst_lic)
    if meta["blake3_vectors"]:
        bv_src = pathlib.Path(meta["blake3_vectors"])
        if bv_src.is_file():
            bv_dst = lic_root / "blake3" / "test_vectors" / "test_vectors.json"
            bv_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(bv_src, bv_dst)

    # Relocate unique include directories.
    inc_map: dict[str, str] = {}
    inc_counter = 0

    def relocate_inc(raw_inc: str) -> str:
        nonlocal inc_counter
        p_norm = norm_path(raw_inc)
        key = p_norm.lower()
        if key in inc_map:
            return inc_map[key]
        src_p = pathlib.Path(raw_inc)
        if not src_p.is_dir():
            return ""
        inc_counter += 1
        rel_name = f"inc_{inc_counter:02d}"
        copy_include_tree(src_p, inc_root / rel_name)
        relocated = f"${{CMAKE_CURRENT_LIST_DIR}}/include/{rel_name}"
        inc_map[key] = relocated
        return relocated

    # Copy static libraries preserving basenames.
    copied_libs: dict[str, str] = {}
    for t in meta["targets"]:
        if t["kind"] != "STATIC":
            continue
        src_lib = pathlib.Path(t["file"])
        if not src_lib.is_file():
            raise FileNotFoundError(f"Missing static library for target {t['name']}: {src_lib}")
        base = src_lib.name
        if base in copied_libs and copied_libs[base].lower() != norm_path(str(src_lib)).lower():
            raise ValueError(f"Static library filename collision: {base}")
        copied_libs[base] = norm_path(str(src_lib))
        shutil.copy2(src_lib, lib_dir / base)

    # Emit PrebuiltDeps.cmake.
    lines: list[str] = [
        "# Generated by scripts/thirdparty-cache.py; do not edit by hand.",
        "include_guard(GLOBAL)",
        "",
        "if(NOT WIN32)",
        "  set(THREADS_PREFER_PTHREAD_FLAG ON)",
        "  find_package(Threads REQUIRED)",
        "endif()",
        "",
    ]

    def emit_deps_for_group(grp: str, indent: str = "") -> None:
        for dep in meta["deps"]:
            if dep["grp"] != grp:
                continue
            lc = dep["lc"]
            lines.append(f'{indent}set({lc}_SOURCE_DIR "${{CMAKE_CURRENT_LIST_DIR}}/licenses/{lc}")')
            for patch in dep["patches"]:
                lines.append(
                    f'{indent}set_property(GLOBAL APPEND PROPERTY PACKER_DEP_PATCHES_{dep["name"]} {cmake_quote(patch)})'
                )

    def emit_targets_for_group(grp: str, indent: str = "") -> None:
        static_targets = [t for t in meta["targets"] if t["grp"] == grp and t["kind"] == "STATIC"]
        iface_targets = [t for t in meta["targets"] if t["grp"] == grp and t["kind"] == "INTERFACE"]
        # First declare all targets so cross-references resolve in any order.
        for t in static_targets:
            name = t["name"]
            base = pathlib.Path(t["file"]).name
            lines.append(f"{indent}if(NOT TARGET {name})")
            lines.append(f"{indent}  add_library({name} STATIC IMPORTED GLOBAL)")
            lines.append(f"{indent}  set_target_properties({name} PROPERTIES")
            lines.append(f'{indent}    IMPORTED_LOCATION "${{CMAKE_CURRENT_LIST_DIR}}/lib/{base}")')
            lines.append(f"{indent}endif()")
        for t in iface_targets:
            name = t["name"]
            lines.append(f"{indent}if(NOT TARGET {name})")
            lines.append(f"{indent}  add_library({name} INTERFACE IMPORTED GLOBAL)")
            lines.append(f"{indent}endif()")
        # Alias SDL3::SDL3-static when SDL3-static is present.
        if grp == "gui" and any(t["name"] == "SDL3-static" for t in static_targets):
            lines.append(f"{indent}if(TARGET SDL3-static AND NOT TARGET SDL3::SDL3-static)")
            lines.append(f"{indent}  add_library(SDL3::SDL3-static ALIAS SDL3-static)")
            lines.append(f"{indent}endif()")
        # Now populate interface properties.
        for t in static_targets + iface_targets:
            name = t["name"]
            incs = []
            for raw in unwrap_genex(t["inc"]):
                if "$<" in raw:
                    # Skip non-relocatable conditional expressions that cannot apply cleanly.
                    continue
                rel = relocate_inc(raw)
                if rel and rel not in incs:
                    incs.append(rel)
            defs = [d for d in unwrap_genex(t["defs"]) if "$<INSTALL_INTERFACE:" not in d]
            opts = [o for o in unwrap_genex(t["opts"]) if "$<" not in o]
            lopts = [o for o in unwrap_genex(t["lopts"]) if "$<" not in o]
            libs = []
            for lib in unwrap_genex(t["libs"]):
                # Drop stale source/build absolute paths for internal link entries; keep target names and system libs.
                if lib == "$<TARGET_OBJECTS:" or lib.startswith("$<"):
                    continue
                if lib == "Threads::Threads":
                    libs.append("$<$<NOT:$<BOOL:${WIN32}>>:Threads::Threads>")
                    continue
                libs.append(lib)
            props: list[tuple[str, list[str]]] = [
                ("INTERFACE_INCLUDE_DIRECTORIES", incs),
                ("INTERFACE_COMPILE_DEFINITIONS", defs),
                ("INTERFACE_COMPILE_OPTIONS", opts),
                ("INTERFACE_LINK_LIBRARIES", libs),
                ("INTERFACE_LINK_OPTIONS", lopts),
            ]
            for prop_name, vals in props:
                if not vals:
                    continue
                quoted = " ".join(cmake_quote(v) for v in vals)
                lines.append(f"{indent}set_property(TARGET {name} PROPERTY {prop_name} {quoted})")

    emit_deps_for_group("core")
    lines.append("")
    emit_targets_for_group("core")

    if meta["has_gui"]:
        lines.append("")
        lines.append("if(PACKER_BUILD_GUI)")
        emit_deps_for_group("gui", "  ")
        emit_targets_for_group("gui", "  ")
        lines.append("endif()")

    if meta["has_tests"]:
        lines.append("")
        lines.append("if(PACKER_BUILD_TESTS)")
        emit_deps_for_group("tests", "  ")
        emit_targets_for_group("tests", "  ")
        lines.append("endif()")

    lines.append("")
    (out_dir / "PrebuiltDeps.cmake").write_text("\n".join(lines), encoding="utf-8", newline="\n")
    (out_dir / "manifest.txt").write_text(
        f"libs={len(copied_libs)}\nincludes={len(inc_map)}\nhas_gui={int(meta['has_gui'])}\nhas_tests={int(meta['has_tests'])}\n",
        encoding="utf-8",
        newline="\n",
    )
    print(
        f"Exported {len(copied_libs)} static lib(s), {len(inc_map)} include root(s), "
        f"gui={meta['has_gui']}, tests={meta['has_tests']} -> {out_dir}"
    )


def self_test() -> int:
    # 1. Genex unwrapping.
    raw = "$<BUILD_INTERFACE:/a/b>;$<INSTALL_INTERFACE:include>;$<LINK_ONLY:Threads::Threads>;$<TARGET_NAME:SDL3::Headers>;/c/d"
    got = unwrap_genex(raw)
    want = ["/a/b", "Threads::Threads", "SDL3::Headers", "/c/d"]
    if got != want:
        print(f"SELF-TEST FAIL: unwrap_genex got {got}, want {want}", file=sys.stderr)
        return 1

    # Nested BUILD_INTERFACE with semicolon list.
    raw2 = "$<BUILD_INTERFACE:/x;/y>;$<INSTALL_INTERFACE:inc>"
    if unwrap_genex(raw2) != ["/x", "/y"]:
        print(f"SELF-TEST FAIL: nested unwrap_genex failed: {unwrap_genex(raw2)}", file=sys.stderr)
        return 1

    # 2. Full export round-trip with core + gui + tests.
    with tempfile.TemporaryDirectory(prefix="tp-cache-st-") as td:
        root = pathlib.Path(td)
        src = root / "src"
        bld = root / "bld"
        out = root / "out"
        (src / "dep_a" / "inc").mkdir(parents=True)
        (src / "dep_a" / "inc" / "a.h").write_text("#define A 1\n", encoding="utf-8")
        (src / "dep_a" / "inc" / "ignore.c").write_text("int x;\n", encoding="utf-8")
        (src / "dep_a" / "LICENSE").write_text("MIT", encoding="utf-8")
        (src / "dep_gui" / "inc").mkdir(parents=True)
        (src / "dep_gui" / "LICENSE.txt").write_text("zlib", encoding="utf-8")
        (src / "dep_gui" / "inc" / "g.h").write_text("#define G 1\n", encoding="utf-8")
        bld.mkdir(parents=True)
        (bld / "liba.a").write_bytes(b"fake-lib-a")
        (bld / "libSDL3-static.a").write_bytes(b"fake-sdl3")
        (bld / "thirdparty-export.txt").write_text(
            "\n".join(
                [
                    f"SOURCE_DIR={src}",
                    f"BINARY_DIR={bld}",
                    "HAS_GUI=1",
                    "HAS_TESTS=0",
                    f"DEP|depa|depa|core|production|{src / 'dep_a'}|LICENSE|patch note 1",
                    f"DEP|sdl3|sdl3|gui|production|{src / 'dep_gui'}|LICENSE.txt|",
                    "TARGET_BEGIN|packer_depa|core|STATIC",
                    f"TARGET_FILE={bld / 'liba.a'}",
                    f"TARGET_INC=$<BUILD_INTERFACE:{src / 'dep_a' / 'inc'}>;$<INSTALL_INTERFACE:include>",
                    "TARGET_DEFS=DEPA_STATIC",
                    "TARGET_OPTS=",
                    "TARGET_LIBS=Threads::Threads",
                    "TARGET_LOPTS=",
                    "TARGET_END",
                    "TARGET_BEGIN|SDL3-static|gui|STATIC",
                    f"TARGET_FILE={bld / 'libSDL3-static.a'}",
                    f"TARGET_INC={src / 'dep_gui' / 'inc'}",
                    "TARGET_DEFS=",
                    "TARGET_OPTS=",
                    "TARGET_LIBS=",
                    "TARGET_LOPTS=",
                    "TARGET_END",
                ]
            )
            + "\n",
            encoding="utf-8",
        )
        export_cache(bld, out)
        cmake_txt = (out / "PrebuiltDeps.cmake").read_text(encoding="utf-8")
        assert "add_library(packer_depa STATIC IMPORTED GLOBAL)" in cmake_txt
        assert "INSTALL_INTERFACE" not in cmake_txt
        assert "if(PACKER_BUILD_GUI)" in cmake_txt
        assert "add_library(SDL3::SDL3-static ALIAS SDL3-static)" in cmake_txt
        assert "PACKER_DEP_PATCHES_depa" in cmake_txt
        assert (out / "lib" / "liba.a").is_file()
        assert (out / "licenses" / "depa" / "LICENSE").is_file()
        assert list((out / "include").rglob("a.h"))
        assert not list((out / "include").rglob("ignore.c"))

        # Negative case: missing static lib must fail.
        (bld / "liba.a").unlink()
        try:
            export_cache(bld, root / "out2")
        except FileNotFoundError:
            pass
        else:
            print("SELF-TEST FAIL: missing lib did not fail", file=sys.stderr)
            return 1

        # Negative case: malformed export file must fail.
        try:
            parse_export("DEP|bad|line\n")
        except ValueError:
            pass
        else:
            print("SELF-TEST FAIL: malformed DEP line did not fail", file=sys.stderr)
            return 1

    print("thirdparty-cache self-test PASSED (genex unwrap, export, filter, GUI gate, 2 negative cases).")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    sub = ap.add_subparsers(dest="cmd")
    exp = sub.add_parser("export")
    exp.add_argument("--build-dir", required=True, type=pathlib.Path)
    exp.add_argument("--out", required=True, type=pathlib.Path)
    args = ap.parse_args()

    if args.self_test:
        rc = self_test()
        if rc != 0 or not args.cmd:
            return rc
    if args.cmd == "export":
        export_cache(args.build_dir.resolve(), args.out.resolve())
        return 0
    ap.error("specify --self-test or 'export --build-dir ... --out ...'")
    return 2


if __name__ == "__main__":
    sys.exit(main())
