#!/usr/bin/env python3
"""Retain read-only compile, link and symbol evidence for the phase variant."""

from __future__ import annotations

import argparse
from collections import Counter
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys


PROFILE = "CUPID_PRIVATE_INDEX_PHASE_TIMING"
CORE = "cupid_core"
PHASE_CORE = "cupid_core_phase_timing"
CONTROL = "private_index_collection_bench"
PHASE = "private_index_collection_phase_bench"
TARGETS = {CORE: False, PHASE_CORE: True, CONTROL: False, PHASE: True}
SYMBOL_NAMESPACE = "private_index_timing::"


def require(condition: bool, reason: str) -> None:
    if not condition:
        raise RuntimeError(reason)


def resolved(path: str | Path, directory: Path) -> Path:
    value = Path(path)
    return (value if value.is_absolute() else directory / value).resolve()


def digest(path: Path) -> dict:
    require(path.is_file(), f"required file is absent: {path}")
    before = path.stat()
    sha = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            sha.update(block)
    after = path.stat()
    require((before.st_size, before.st_mtime_ns, before.st_ino) ==
            (after.st_size, after.st_mtime_ns, after.st_ino), f"file changed during hashing: {path}")
    return {"path": str(path), "bytes": after.st_size, "sha256": sha.hexdigest()}


class Evidence:
    def __init__(self, build: Path, output: Path):
        self.build = build
        self.output = output
        self.files: dict[str, dict] = {}
        self.data = {
            "schema": "cupid.private-index-phase-build-identity.v1",
            "status": "incomplete",
            "created_utc": datetime.now(timezone.utc).isoformat(),
            "build_directory": str(build),
            "helper": self.file(Path(__file__).resolve()),
            "python": sys.version,
            "checks": [],
            "commands": [],
            "limitations": [
                "The compilation database and Ninja expose configured commands; build logs establish which commands executed.",
                "Artifact hashes, archive members and defined symbols are inspected separately. This does not establish a runtime guarantee.",
                "Recorder symbols are matched by demangled namespace, without depending on addresses or weak/local symbol letters.",
                "This helper supports a completed Linux Ninja build with available object files and symbol tables. It never builds or executes the benchmarks.",
            ],
        }

    def check(self, name: str, condition: bool) -> None:
        self.data["checks"].append({"name": name, "passed": bool(condition)})
        require(condition, name)

    def file(self, path: Path) -> dict:
        key = str(path)
        if key not in self.files:
            self.files[key] = digest(path)
        return self.files[key]

    def run(self, name: str, argv: list[str], *, retain_stdout: bool = True) -> tuple[str, dict]:
        require(all(isinstance(argument, str) and argument for argument in argv), "command arguments must be explicit strings")
        environment = os.environ.copy()
        environment["LC_ALL"] = "C"
        record = {"name": name, "argv": argv, "cwd": str(self.build), "locale": "C"}
        self.data["commands"].append(record)
        result = subprocess.run(argv, cwd=self.build, env=environment, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, check=False, timeout=60)
        stdout = result.stdout.decode("utf-8", errors="strict")
        stderr = result.stderr.decode("utf-8", errors="strict")
        record.update({"exit_code": result.returncode, "stdout_bytes": len(result.stdout),
                       "stdout_sha256": hashlib.sha256(result.stdout).hexdigest(),
                       "stdout_lines": len(stdout.splitlines()), "stderr": stderr})
        if retain_stdout:
            record["stdout"] = stdout
        require(result.returncode == 0, f"{name} exited {result.returncode}: {stderr.strip()}")
        return stdout, record

    def unchanged(self) -> None:
        for path, original in self.files.items():
            current = digest(Path(path))
            self.check(f"retained input stayed unchanged: {path}", current == original)

    def write(self) -> None:
        self.data["files"] = list(self.files.values())
        self.output.parent.mkdir(parents=True, exist_ok=True)
        with self.output.open("x", encoding="utf-8", newline="\n") as destination:
            json.dump(self.data, destination, indent=2, sort_keys=True)
            destination.write("\n")


def read_cache(path: Path) -> dict[str, str]:
    values = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith(("#", "//")) or not line:
            continue
        match = re.fullmatch(r"([^:]+):[^=]+=(.*)", line)
        if match:
            values[match[1]] = match[2]
    return values


def tool(cache: dict[str, str], key: str, fallback: str) -> str:
    value = cache.get(key) or shutil.which(fallback)
    require(value is not None and not value.endswith("-NOTFOUND"), f"cannot locate {fallback}")
    selected = Path(value).resolve()
    require(selected.is_file() and os.access(selected, os.X_OK), f"tool is not executable: {selected}")
    return str(selected)


def expanded(arguments: list[str], directory: Path, evidence: Evidence, depth: int = 0) -> list[str]:
    require(depth < 8, "response-file nesting exceeds the inspection limit")
    result = []
    for argument in arguments:
        if argument.startswith("@"):
            response = resolved(argument[1:], directory)
            evidence.file(response)
            result.extend(expanded(shlex.split(response.read_text(encoding="utf-8"), posix=True),
                                   directory, evidence, depth + 1))
        else:
            result.append(argument)
    return result


def option(arguments: list[str], name: str) -> str | None:
    values = []
    for index, argument in enumerate(arguments):
        if argument == name:
            require(index + 1 < len(arguments), f"missing argument after {name}")
            values.append(arguments[index + 1])
        elif name == "-o" and argument.startswith("-o") and len(argument) > 2:
            values.append(argument[2:])
    require(len(values) <= 1, f"ambiguous repeated {name} option")
    return values[0] if values else None


def target_for(path: Path) -> str | None:
    parts = path.parts
    for index in range(len(parts) - 1):
        if parts[index] == "CMakeFiles":
            for target in TARGETS:
                if parts[index + 1] == target + ".dir":
                    return target
    return None


def profile_flags(arguments: list[str]) -> dict:
    definitions, undefinitions = [], []
    for index, argument in enumerate(arguments):
        kind, value = None, None
        if argument in ("-D", "-U"):
            require(index + 1 < len(arguments), f"missing argument after {argument}")
            kind, value = argument, arguments[index + 1]
        elif argument.startswith(("-D", "-U")):
            kind, value = argument[:2], argument[2:]
        if value is not None and value.partition("=")[0] == PROFILE:
            if kind == "-D":
                definitions.append(value.partition("=")[2] if "=" in value else "1")
            else:
                undefinitions.append(value)
    return {"definitions": definitions, "undefinitions": undefinitions}


def validate_flags(evidence: Evidence, target: str, arguments: list[str], label: str) -> dict:
    flags = profile_flags(arguments)
    expected = ["1"] if TARGETS[target] else []
    evidence.check(f"{label}: {target} has its expected profiling definition",
                   flags["definitions"] == expected and not flags["undefinitions"])
    return flags


def compilation_database(evidence: Evidence) -> dict[str, list[dict]]:
    path = evidence.build / "compile_commands.json"
    evidence.file(path)
    database = json.loads(path.read_text(encoding="utf-8"))
    require(isinstance(database, list) and database, "compilation database must be a nonempty array")
    selected = {target: [] for target in TARGETS}
    for entry in database:
        require(isinstance(entry, dict) and isinstance(entry.get("directory"), str) and
                isinstance(entry.get("file"), str), "compilation entry lacks directory/file strings")
        directory = resolved(entry["directory"], evidence.build)
        if "arguments" in entry:
            arguments = entry["arguments"]
            require(isinstance(arguments, list) and arguments and all(isinstance(item, str) for item in arguments),
                    "compilation arguments must be a nonempty string array")
            if "command" in entry:
                require(shlex.split(entry["command"], posix=True) == arguments,
                        "compilation command and argument forms disagree")
        else:
            require(isinstance(entry.get("command"), str), "compilation entry lacks command/arguments")
            arguments = shlex.split(entry["command"], posix=True)
        arguments = expanded(arguments, directory, evidence)
        raw_output = option(arguments, "-o")
        require(raw_output is not None, "compilation command lacks an explicit output")
        output = resolved(raw_output, directory)
        if "output" in entry:
            require(isinstance(entry["output"], str) and resolved(entry["output"], directory) == output,
                    "compilation output field disagrees with command")
        target = target_for(output)
        if target is None:
            continue
        source = resolved(entry["file"], directory)
        compiled_source = option(arguments, "-c")
        require(compiled_source is not None and resolved(compiled_source, directory) == source,
                "compilation source field disagrees with command")
        flags = validate_flags(evidence, target, arguments, f"compile database {source}")
        selected[target].append({"entry": entry, "argv": arguments, "source": str(source),
                                 "output": str(output), "profile_flags": flags,
                                 "source_identity": evidence.file(source),
                                 "object_identity": evidence.file(output)})
    for target, entries in selected.items():
        evidence.check(f"{target} has observed compilation entries", bool(entries))
        evidence.check(f"{target} has no duplicate source entries",
                       len({entry["source"] for entry in entries}) == len(entries))
        evidence.check(f"{target} has no duplicate object entries",
                       len({entry["output"] for entry in entries}) == len(entries))
    evidence.data["compile_targets"] = selected
    evidence.data["source_counts"] = {target: len(entries) for target, entries in selected.items()}
    evidence.check("ordinary and dedicated core translation-unit sets match exactly",
                   {item["source"] for item in selected[CORE]} == {item["source"] for item in selected[PHASE_CORE]})
    evidence.check("both benchmark targets compile the same single source",
                   len(selected[CONTROL]) == len(selected[PHASE]) == 1 and
                   selected[CONTROL][0]["source"] == selected[PHASE][0]["source"])
    return selected


def shell_segments(command: str) -> list[list[str]]:
    lexer = shlex.shlex(command, posix=True, punctuation_chars=";&|")
    lexer.whitespace_split = True
    lexer.commenters = ""
    segments, segment = [], []
    for token in lexer:
        if token in ("&&", ";"):
            if segment:
                segments.append(segment)
                segment = []
        else:
            require(token not in ("|", "||", "&"), "unsupported shell pipeline in configured build command")
            segment.append(token)
    if segment:
        segments.append(segment)
    return segments


def ninja_graph(evidence: Evidence, ninja: str, entries: dict[str, list[dict]]) -> dict[str, Path]:
    artifacts = {}
    evidence.data["link_commands"] = {}
    for executable, core in ((CONTROL, CORE), (PHASE, PHASE_CORE)):
        output, _ = evidence.run(f"Ninja configured commands for {executable}",
                                 [ninja, "-C", str(evidence.build), "-t", "commands", executable])
        observed, links = {}, []
        for command in output.splitlines():
            for segment in shell_segments(command):
                arguments = expanded(segment, evidence.build, evidence)
                raw_output = option(arguments, "-o")
                if raw_output is None:
                    continue
                path = resolved(raw_output, evidence.build)
                raw_source = option(arguments, "-c")
                if raw_source is not None:
                    target = target_for(path)
                    if target is None:
                        continue
                    evidence.check(f"{executable} graph uses only its own core and benchmark objects",
                                   target in (executable, core))
                    validate_flags(evidence, target, arguments, f"Ninja command {path}")
                    require(str(path) not in observed, "Ninja graph repeats a selected compilation output")
                    observed[str(path)] = str(resolved(raw_source, evidence.build))
                elif path == evidence.build / executable:
                    links.append({"command": command, "argv": arguments})
        expected = {entry["output"]: entry["source"] for target in (executable, core) for entry in entries[target]}
        evidence.check(f"{executable} Ninja compile graph matches the compilation database", observed == expected)
        evidence.check(f"{executable} has exactly one explicit link command", len(links) == 1)
        link = links[0]
        libraries = [argument for argument in link["argv"] if
                     re.fullmatch(r"libcupid_core(?:_phase_timing)?\.(?:a|so(?:\.[0-9.]+)?)", Path(argument).name)]
        expected_name = "libcupid_core_phase_timing.a" if executable == PHASE else None
        evidence.check(f"{executable} links exactly one CupidCoin core library", len(libraries) == 1)
        library = resolved(libraries[0], evidence.build)
        if expected_name:
            evidence.check("phase benchmark links the dedicated static archive", library.name == expected_name)
        else:
            evidence.check("ordinary control links ordinary core", library.name.startswith("libcupid_core.") and
                           not library.name.startswith("libcupid_core_phase_timing."))
        evidence.check(f"{executable} has no hidden CupidCoin -l link argument",
                       not any(argument.startswith(("-lcupid_core", "-l:cupid_core", "-l:libcupid_core"))
                               for argument in link["argv"]))
        direct_objects = [str(resolved(argument, evidence.build)) for argument in link["argv"]
                          if argument.endswith(".o")]
        evidence.check(f"{executable} direct objects match only its benchmark compilation",
                       Counter(direct_objects) == Counter(entry["output"] for entry in entries[executable]))
        link["core_library"] = str(library)
        evidence.data["link_commands"][executable] = link
        artifacts[core], artifacts[executable] = library, evidence.build / executable
    query, _ = evidence.run("Ninja dedicated archive rule",
                            [ninja, "-C", str(evidence.build), "-t", "query", artifacts[PHASE_CORE].name])
    rules = re.findall(r"^\s+input:\s+(\S+)\s*$", query, re.MULTILINE)
    evidence.check("dedicated core uses a CMake static-library rule",
                   len(rules) == 1 and rules[0].startswith("CXX_STATIC_LIBRARY_LINKER__"))
    evidence.data["dedicated_archive_rule"] = rules[0]
    return artifacts


def symbols(evidence: Evidence, nm: str, artifact: Path, target: str) -> dict:
    stdout, command = evidence.run(f"defined symbols in {target}",
                                   [nm, "-A", "--defined-only", "--demangle", "--format=bsd", str(artifact)],
                                   retain_stdout=False)
    normalized, raw = [], []
    for line in stdout.splitlines():
        if SYMBOL_NAMESPACE not in line:
            continue
        match = re.fullmatch(r"(.+?):\s*([0-9a-fA-F]+)\s+([A-Za-z?])\s+(.+)", line)
        require(match is not None, f"cannot parse recorder symbol without guessing: {line}")
        origin, _, kind, name = match.groups()
        normalized.append({"origin": origin, "type": kind, "name": name})
        raw.append(line)
    command["recorder_lines"] = raw
    evidence.check(f"{target} recorder-symbol presence matches its variant", bool(normalized) == TARGETS[target])
    return {"namespace": SYMBOL_NAMESPACE, "defined_symbol_count": len(normalized),
            "symbols": sorted(normalized, key=lambda item: (item["origin"], item["name"], item["type"]))}


def inspect(evidence: Evidence) -> None:
    cache_path = evidence.build / "CMakeCache.txt"
    cache = read_cache(cache_path)
    evidence.check("build uses Ninja", cache.get("CMAKE_GENERATOR") == "Ninja")
    for name in ("CMakeCache.txt", "compile_commands.json", "build.ninja", "CMakeFiles/rules.ninja"):
        evidence.file(evidence.build / name)
    evidence.data["configuration"] = {name: cache.get(name) for name in (
        "CMAKE_GENERATOR", "CMAKE_HOME_DIRECTORY", "CMAKE_BUILD_TYPE", "CMAKE_CXX_COMPILER",
        "BUILD_SHARED_LIBS", "CUPID_BENCHMARKS", "BUILD_TESTING", "CUPID_SANITIZERS", "CUPID_FUZZING")}
    tools = {"compiler": tool(cache, "CMAKE_CXX_COMPILER", "c++"),
             "cmake": tool(cache, "CMAKE_COMMAND", "cmake"),
             "ninja": tool(cache, "CMAKE_MAKE_PROGRAM", "ninja"),
             "nm": tool(cache, "CMAKE_NM", "nm"), "ar": tool(cache, "CMAKE_AR", "ar")}
    evidence.data["tools"] = tools
    for name, executable in tools.items():
        evidence.run(f"{name} version", [executable, "--version"])
    entries = compilation_database(evidence)
    artifacts = ninja_graph(evidence, tools["ninja"], entries)
    evidence.data["artifacts"] = {target: evidence.file(path) for target, path in artifacts.items()}
    evidence.data["archive_members"] = {}
    evidence.data["recorder_symbols"] = {}
    for target, artifact in artifacts.items():
        if artifact.suffix == ".a":
            with artifact.open("rb") as source:
                magic = source.read(8)
            evidence.check(f"{target} is a static ar archive", magic in (b"!<arch>\n", b"!<thin>\n"))
            members, _ = evidence.run(f"archive members in {target}", [tools["ar"], "t", str(artifact)])
            actual_members = members.splitlines()
            expected_members = [Path(entry["output"]).name for entry in entries[target]]
            evidence.check(f"{target} archive members match the complete compiled source set",
                           Counter(Path(member).name for member in actual_members) == Counter(expected_members))
            evidence.data["archive_members"][target] = actual_members
        evidence.data["recorder_symbols"][target] = symbols(evidence, tools["nm"], artifact, target)
    evidence.unchanged()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    arguments = parser.parse_args()
    if not arguments.build_dir.is_absolute() or not arguments.output.is_absolute():
        parser.error("--build-dir and --output must be explicit absolute paths")
    build, output = arguments.build_dir.resolve(), arguments.output.resolve()
    if not build.is_dir():
        parser.error("--build-dir is not an existing directory")
    if output.exists():
        parser.error("--output already exists; use a new evidence filename")
    evidence = Evidence(build, output)
    try:
        inspect(evidence)
        evidence.data["status"] = "passed"
        result = 0
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        evidence.data["status"] = "failed"
        evidence.data["error"] = {"type": type(error).__name__, "message": str(error)}
        result = 1
    evidence.write()
    print(f"phase build identity {evidence.data['status']}: {output}")
    if result:
        print(evidence.data["error"]["message"], file=sys.stderr)
    return result


if __name__ == "__main__":
    raise SystemExit(main())
