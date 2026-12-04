#!/usr/bin/env python3
"""Exercise identity-checker rejection paths without compiling or linking code."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile

sys.dont_write_bytecode = True
HELPER = Path(__file__).with_name("check-phase-build-identity.py").resolve()
SPEC = importlib.util.spec_from_file_location("phase_build_identity_under_test", HELPER)
if SPEC is None or SPEC.loader is None:
    raise RuntimeError("cannot load the identity helper")
helper = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(helper)

checks: list[dict] = []


def accepted(label: str, action) -> None:
    action()
    checks.append({"name": label, "negative_control": False, "passed": True})


def rejected(label: str, reason: str, action) -> None:
    try:
        action()
    except RuntimeError as error:
        if reason not in str(error):
            raise AssertionError(f"{label}: wrong rejection: {error}") from error
        checks.append({"name": label, "negative_control": True, "passed": True,
                       "observed_rejection": str(error)})
        return
    raise AssertionError(f"{label}: checker accepted the false-pass fixture")


def member(name: str, content: bytes) -> bytes:
    header = f"{name:<16}{0:<12}{0:<6}{0:<6}{'644':<8}{len(content):<10}`\n".encode("ascii")
    assert len(header) == 60
    return header + content + (b"\n" if len(content) % 2 else b"")


def archive(path: Path, objects: list[tuple[str, bytes]]) -> None:
    table = bytearray()
    names = []
    for name, _ in objects:
        if len(name.encode("utf-8")) + 1 <= 16:
            names.append(name + "/")
        else:
            names.append("/" + str(len(table)))
            table.extend(name.encode("utf-8") + b"/\n")
    data = b"!<arch>\n" + member("/", b"\x00\x00\x00\x00")
    if table:
        data += member("//", bytes(table))
    for name, (_, content) in zip(names, objects, strict=True):
        data += member(name, content)
    path.write_bytes(data)


def archive_cases(directory: Path) -> list[dict]:
    objects = [("node.cpp.o", b"current-node-bytes"),
               ("metadata_collector_with_long_name.cpp.o", b"current-metadata-bytes")]
    entries = []
    for name, content in objects:
        path = directory / "CMakeFiles" / "cupid_core_phase_timing.dir" / "src" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)
        entries.append({"output": str(path), "object_identity": helper.digest(path)})
    path = directory / "libcupid_core_phase_timing.a"
    archive(path, objects)

    def exact() -> None:
        bindings = helper.archive_object_bindings(path, entries)
        assert [value["member"] for value in bindings] == [name for name, _ in objects]
        assert all(value["sha256"] == entry["object_identity"]["sha256"]
                   for value, entry in zip(bindings, entries, strict=True))

    accepted("short and GNU long names bind to exact observed object bytes", exact)
    stale = b"obsolete-node-xxx!"
    assert len(stale) == len(objects[0][1])
    archive(path, [(objects[0][0], stale), objects[1]])
    rejected("stale member with the same basename and length",
             "member bytes differ", lambda: helper.archive_object_bindings(path, entries))
    archive(path, [objects[0], objects[0]])
    rejected("duplicate member basename", "duplicate archive member",
             lambda: helper.archive_object_bindings(path, entries[:1]))
    archive(path, objects[:1])
    rejected("missing compiled member", "missing observed compiled objects",
             lambda: helper.archive_object_bindings(path, entries))
    archive(path, objects + [("unlisted.o", b"extra")])
    rejected("extra archive member", "unexpected object",
             lambda: helper.archive_object_bindings(path, entries))
    archive(path, objects)
    alias = dict(entries[0], output=str(directory / "other" / objects[0][0]))
    rejected("ambiguous compiled basenames", "ambiguous compiled object basename",
             lambda: helper.archive_object_bindings(path, entries + [alias]))
    path.write_bytes(b"!<thin>\n")
    rejected("unvalidated thin archive", "thin archives are not accepted",
             lambda: helper.archive_object_bindings(path, entries))
    path.write_bytes(b"!<arch>\n" + member("#1/4", b"namepayload"))
    rejected("unsupported BSD name encoding", "unsupported BSD",
             lambda: helper.archive_object_bindings(path, entries))
    path.write_bytes(b"!<arch>\n" + member("//", b"long_member_name.cpp.o/\n") + member("/1", b"x"))
    rejected("name offset into the middle of an entry", "string-table boundary",
             lambda: helper.archive_object_bindings(path, entries))
    archive(path, objects)
    path.write_bytes(path.read_bytes()[:-1])
    rejected("truncated archive member", "extends beyond",
             lambda: helper.archive_object_bindings(path, entries))
    archive(path, objects)
    return entries


def ninja_cases(directory: Path, entries: list[dict]) -> None:
    target = "cupid_core_phase_timing"
    library = directory / "libcupid_core_phase_timing.a"
    rule = "CXX_STATIC_LIBRARY_LINKER__cupid_core_phase_timing_Release"

    def query(output: str = library.name, rule_name: str = rule, paths=None) -> str:
        if paths is None:
            paths = [str(Path(entry["output"]).relative_to(directory)) for entry in entries]
        return output + ":\n  input: " + rule_name + "\n" + "".join("    " + path + "\n" for path in paths) + "  outputs:\n    phase_bench\n"

    accepted("exact Ninja library output and full object paths", lambda:
             helper.core_rule(query(), library, target, directory, entries))
    rejected("same basename at an unbound external library path", "output differs",
             lambda: helper.core_rule(query(), directory / "elsewhere" / library.name, target, directory, entries))
    rejected("ordinary target rule substituted for dedicated target", "target-specific",
             lambda: helper.core_rule(query(rule_name="CXX_STATIC_LIBRARY_LINKER__cupid_core_Release"),
                                      library, target, directory, entries))
    rejected("phony alias substituted for actual library rule", "target-specific",
             lambda: helper.core_rule(query(rule_name="phony"), library, target, directory, entries))
    paths = [str(Path(entry["output"]).relative_to(directory)) for entry in entries]
    rejected("Ninja object omission", "object inputs differ", lambda:
             helper.core_rule(query(paths=paths[:-1]), library, target, directory, entries))
    substituted = ["other/" + Path(entries[0]["output"]).name] + paths[1:]
    rejected("same object basename under a different path", "object inputs differ", lambda:
             helper.core_rule(query(paths=substituted), library, target, directory, entries))


def link_cases(directory: Path) -> None:
    accepted("ordinary observed compiler flags", lambda: helper.validate_link_forwarding([
        "/usr/bin/g++", "-O3", "-DNDEBUG", "bench.cpp.o", "-o", "bench", "libcupid_core.a",
        "/dependencies/libcrypto.a", "/dependencies/libsqlite3.a", "-ldl"]))
    accepted("sanitizer and passive forwarded flags", lambda: helper.validate_link_forwarding([
        "/usr/bin/clang++", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-Wl,--as-needed,-z,relro,-rpath,/build", "-Xlinker", "-z", "-Xlinker", "now",
        "-Wl,--build-id=sha1", "-ldl"]))
    cases = [
        ("forwarded ordinary core search", ["-Wl,-L.,-l:libcupid_core.a"], "unsupported forwarded"),
        ("forwarded direct archive", ["-Wl,libcupid_core.a"], "unsupported forwarded"),
        ("Xlinker direct core", ["-Xlinker", "libcupid_core.a"], "unsupported forwarded"),
        ("forwarded object", ["-Wl,other-core.o"], "unsupported forwarded"),
        ("forwarded linker script", ["-Wl,-T,inject.ld"], "unsupported forwarded"),
        ("driver linker script", ["-T", "inject.ld"], "direct linker script"),
        ("joined driver linker script", ["-Tinject.ld"], "direct linker script"),
        ("long-form driver linker script", ["--script", "inject.ld"], "direct linker script"),
        ("assigned driver linker script", ["--script=inject.ld"], "direct linker script"),
        ("forwarded plugin", ["-Wl,--plugin=inject.so"], "unsupported forwarded"),
        ("forwarded response file", ["-Wl,@inject.rsp"], "unsupported forwarded"),
        ("Xlinker response file", ["-Xlinker", "@inject.rsp"], "unsupported forwarded"),
        ("response file as passive operand", ["-Wl,-rpath,@inject.rsp"], "unsupported forwarded operand"),
        ("split core search", ["-l", "cupid_core"], "explicit file input"),
        ("exact-name core search", ["-l:libcupid_core.a"], "explicit file input"),
        ("long-form core search", ["--library=cupid_core"], "explicit file input"),
        ("compiler specs injection", ["-specs=inject.specs"], "indirect compiler configuration"),
        ("missing Xlinker operand", ["-Xlinker"], "missing argument"),
    ]
    for label, arguments, reason in cases:
        rejected(label, reason, lambda arguments=arguments: helper.validate_link_forwarding(["c++"] + arguments))

    class Retained:
        def __init__(self):
            self.files = []

        def file(self, path):
            self.files.append(helper.digest(path))

    response = directory / "outer.rsp"
    inner = directory / "inner.rsp"
    response.write_text("@inner.rsp\n", encoding="utf-8")
    inner.write_text("-Wl,-l:libcupid_core.a\n", encoding="utf-8")
    retained = Retained()
    arguments = helper.expanded(["c++", "@outer.rsp"], directory, retained)
    assert len(retained.files) == 2
    rejected("hidden core behind retained nested compiler response files", "unsupported forwarded",
             lambda: helper.validate_link_forwarding(arguments))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--observed-report", type=Path)
    arguments = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="phase-identity-selftest-", dir=Path(__file__).parent) as temporary:
        directory = Path(temporary).resolve()
        entries = archive_cases(directory)
        ninja_cases(directory, entries)
        link_cases(directory)
    if arguments.observed_report:
        report = json.loads(arguments.observed_report.read_text(encoding="utf-8"))
        for name, value in report["link_commands"].items():
            accepted(f"retained development link arguments: {name}", lambda value=value:
                     helper.validate_link_forwarding(value["argv"]))
    print(json.dumps({"schema": "cupid.private-index-phase-build-identity-selftest.v1", "status": "passed",
                      "helper_sha256": hashlib.sha256(HELPER.read_bytes()).hexdigest(),
                      "selftest_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                      "checks": checks, "check_count": len(checks),
                      "negative_controls": sum(check["negative_control"] for check in checks),
                      "compiler_or_build_commands_executed": 0}, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(f"phase build identity self-test failed: {type(error).__name__}: {error}", file=sys.stderr)
        raise SystemExit(1)
