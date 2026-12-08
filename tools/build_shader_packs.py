#!/usr/bin/env python3
"""Build full and dependency-only ReShade shader packs."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import posixpath
import re
import sys
import uuid
import zipfile
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path


SCHEMA_VERSION = 1
MANIFEST_NAME = "pack.json"

_INCLUDE_RE = re.compile(
    r"^\s*#\s*include\s*(?P<expression>.+?)\s*$",
    re.IGNORECASE,
)
_SHADER_FILE_LITERAL_RE = re.compile(
    r'"(?P<value>(?:\\.|[^"\\])+\.(?:fx|fxh|hlsl))"',
    re.IGNORECASE,
)
_SHADER_EXISTS_RE = re.compile(
    r"^\s*#\s*if\s+exists\s+(?P<expression>.+?)\s*$",
    re.IGNORECASE,
)
_TEXTURE_DECL_RE = re.compile(
    r"\btexture(?:1D|2D|3D|Cube)?\s+[A-Za-z_]\w*\s*<(?P<annotations>.*?)>",
    re.IGNORECASE | re.DOTALL,
)
_TEXTURE_SOURCE_RE = re.compile(
    r"\bsource\s*=\s*(?P<expression>.*?);",
    re.IGNORECASE | re.DOTALL,
)
_DEFINE_RE = re.compile(
    r"^\s*#\s*define\s+(?P<name>[A-Za-z_]\w*)(?P<space>[ \t]*)(?P<body>.*)$",
    re.IGNORECASE,
)
_STRING_LITERAL_RE = re.compile(r'"(?P<value>(?:\\.|[^"\\])*)"')
_IDENTIFIER_RE = re.compile(r"\b[A-Za-z_]\w*\b")
_SEARCH_PATH_RE = re.compile(
    r"^\s*(EffectSearchPaths|TextureSearchPaths)\s*=\s*(.*?)\s*$",
    re.IGNORECASE,
)
_TEXTURE_EXTENSIONS = {
    ".bmp",
    ".cube",
    ".dds",
    ".dib",
    ".exr",
    ".hdr",
    ".jpeg",
    ".jpg",
    ".ktx",
    ".png",
    ".tga",
}
_SHADER_EXTENSIONS = {".fx", ".fxh", ".hlsl"}


class ShaderPackError(ValueError):
    """Raised when a shader pack cannot be built safely."""


@dataclass(frozen=True)
class _FileRef:
    path: Path
    kind: str
    root: Path
    relative_path: str

    @property
    def archive_path(self) -> str:
        folder = "Shaders" if self.kind == "shader" else "Textures"
        return _safe_archive_path(f"{folder}/{self.relative_path}")


@dataclass(frozen=True)
class SourceLayout:
    source: Path
    preset_dir: Path
    shader_roots: tuple[Path, ...]
    texture_roots: tuple[Path, ...]
    config_files: tuple[Path, ...]


@dataclass(frozen=True)
class PackResult:
    kind: str
    zip_path: Path
    manifest: dict[str, object]
    file_count: int
    zip_size: int


def _read_text(path: Path) -> str:
    for encoding in ("utf-8-sig", "gb18030", "latin-1"):
        try:
            return path.read_text(encoding=encoding)
        except UnicodeDecodeError:
            continue
    raise ShaderPackError(f"Unable to decode {path}")


def _strip_comments(text: str) -> str:
    """Replace C/C++ comments with spaces while preserving strings and newlines."""
    result: list[str] = []
    index = 0
    state = "code"
    quote = ""

    while index < len(text):
        char = text[index]
        following = text[index + 1] if index + 1 < len(text) else ""

        if state == "code":
            if char == "/" and following == "/":
                result.extend((" ", " "))
                index += 2
                state = "line_comment"
                continue
            if char == "/" and following == "*":
                result.extend((" ", " "))
                index += 2
                state = "block_comment"
                continue
            if char in ('"', "'"):
                quote = char
                state = "string"
            result.append(char)
        elif state == "line_comment":
            if char == "\n":
                result.append(char)
                state = "code"
            else:
                result.append(" ")
        elif state == "block_comment":
            if char == "*" and following == "/":
                result.extend((" ", " "))
                index += 2
                state = "code"
                continue
            result.append("\n" if char == "\n" else " ")
        else:
            result.append(char)
            if char == "\\" and following:
                result.append(following)
                index += 2
                continue
            if char == quote:
                state = "code"
        index += 1

    return "".join(result)


def _logical_lines(text: str) -> list[str]:
    lines: list[str] = []
    pending: list[str] = []
    for raw_line in text.splitlines():
        stripped = raw_line.rstrip()
        continued = stripped.endswith("\\")
        if continued:
            stripped = stripped[:-1]
        pending.append(stripped)
        if continued:
            continue
        lines.append(" ".join(part.strip() for part in pending).strip())
        pending.clear()
    if pending:
        lines.append(" ".join(part.strip() for part in pending).strip())
    return lines


def _mask_string_literals(text: str) -> str:
    masked = list(text)
    for match in _STRING_LITERAL_RE.finditer(text):
        for index in range(match.start(), match.end()):
            masked[index] = " "
    return "".join(masked)


def _split_ini_list(value: str) -> list[str]:
    result: list[str] = []
    current: list[str] = []
    quote = ""
    escaped = False
    for char in value:
        if escaped:
            current.append(char)
            escaped = False
            continue
        if char == "\\":
            current.append(char)
            escaped = True
            continue
        if char in ('"', "'"):
            if quote == char:
                quote = ""
            elif not quote:
                quote = char
            current.append(char)
            continue
        if not quote and char in ",;":
            candidate = "".join(current).strip()
            if candidate:
                result.append(candidate)
            current.clear()
            continue
        current.append(char)
    candidate = "".join(current).strip()
    if candidate:
        result.append(candidate)
    return result


def _decode_c_string(value: str) -> str:
    result: list[str] = []
    index = 0
    while index < len(value):
        char = value[index]
        if char != "\\" or index + 1 >= len(value):
            result.append(char)
            index += 1
            continue
        following = value[index + 1]
        if following in ('"', "\\", "'"):
            result.append(following)
            index += 2
            continue
        result.extend(("\\", following))
        index += 2
    return "".join(result)


def _extract_macro_definitions(
    shader_files: Iterable[_FileRef],
) -> dict[str, set[str]]:
    macros: dict[str, set[str]] = {}
    for shader in shader_files:
        content = _strip_comments(_read_text(shader.path))
        for line in _logical_lines(content):
            match = _DEFINE_RE.match(line)
            if not match:
                continue
            if not match.group("space") and match.group("body").startswith("("):
                continue
            macros.setdefault(match.group("name"), set()).add(
                match.group("body").strip()
            )
    return macros


def _extract_preprocessor_definitions(
    layout: SourceLayout,
    preset_paths: Iterable[Path] | None = None,
) -> dict[str, set[str]]:
    macros: dict[str, set[str]] = {}
    config_files = list(layout.config_files)
    if preset_paths is None:
        preset_files = sorted(
            layout.preset_dir.glob("*.ini"), key=lambda path: path.name.casefold()
        )
    else:
        preset_files = list(preset_paths)
    config_files.extend(preset_files)
    for config_path in config_files:
        for line in _logical_lines(_read_text(config_path)):
            stripped = line.lstrip()
            if stripped.startswith(("#", ";")):
                continue
            key, separator, value = stripped.partition("=")
            if not separator or key.strip().casefold() != "preprocessordefinitions":
                continue
            for definition in _split_ini_list(value):
                name, has_value, replacement = definition.partition("=")
                name = name.strip()
                if not re.fullmatch(r"[A-Za-z_]\w*", name):
                    continue
                macros.setdefault(name, set()).add(
                    replacement.strip() if has_value else "1"
                )
    return macros


def _expand_macro_expression(
    expression: str,
    macros: dict[str, set[str]],
) -> set[str]:
    pending: list[tuple[str, frozenset[str]]] = [
        (expression.strip(), frozenset())
    ]
    results: set[str] = set()
    seen: set[tuple[str, frozenset[str]]] = set()
    while pending:
        current, used = pending.pop()
        state = (current, used)
        if state in seen:
            continue
        if len(seen) >= 256:
            raise ShaderPackError(
                f"Macro expansion is too complex: {expression}"
            )
        seen.add(state)
        masked = _mask_string_literals(current)
        identifier = next(
            (
                match
                for match in _IDENTIFIER_RE.finditer(masked)
                if match.group(0) in macros and match.group(0) not in used
            ),
            None,
        )
        if not identifier:
            results.add(" ".join(current.split()))
            continue
        name = identifier.group(0)
        for replacement in macros[name]:
            expanded = (
                current[: identifier.start()]
                + replacement
                + current[identifier.end() :]
            )
            pending.append((expanded, used | {name}))
    return results


def _include_paths_from_expression(
    expression: str,
    macros: dict[str, set[str]],
) -> set[str]:
    expression = expression.strip()
    if expression.startswith("<") and expression.endswith(">"):
        return {expression[1:-1].strip()}

    paths: set[str] = set()
    for expanded in _expand_macro_expression(expression, macros):
        literals = [
            _decode_c_string(match.group("value"))
            for match in _STRING_LITERAL_RE.finditer(expanded)
        ]
        if literals:
            paths.add("".join(literals))
            continue
        token = expanded.strip().strip('"').strip()
        if Path(token.replace("\\", "/")).suffix.casefold() in _SHADER_EXTENSIONS:
            paths.add(token)
    if not paths:
        raise ShaderPackError(f"Include expression could not be resolved: {expression}")
    return paths


def _looks_like_texture_file(value: str) -> bool:
    return Path(value.replace("\\", "/")).suffix.casefold() in _TEXTURE_EXTENSIONS


def _texture_source_prefix(expression: str) -> str:
    pieces = [_decode_c_string(match.group("value")) for match in _STRING_LITERAL_RE.finditer(expression)]
    prefix = "".join(pieces).replace("\\", "/")
    if not prefix:
        return ""
    if prefix.endswith("/"):
        return prefix.rstrip("/")
    if "/" in prefix:
        return prefix.rsplit("/", 1)[0].rstrip("/")
    return ""


def _strip_preprocessor_directives(text: str) -> str:
    return "\n".join(
        line
        for line in _logical_lines(text)
        if not line.lstrip().startswith("#")
    )


def _normalize_relative_path(value: str, *, context: str) -> str:
    value = value.strip().replace("\\", "/")
    if not value:
        raise ShaderPackError(f"Empty path in {context}")
    if value.startswith("/") or re.match(r"^[A-Za-z]:", value):
        raise ShaderPackError(f"Absolute path is not allowed in {context}: {value}")
    normalized = posixpath.normpath(value)
    if normalized in ("", "."):
        raise ShaderPackError(f"Invalid path in {context}: {value}")
    return normalized


def _safe_archive_path(value: str) -> str:
    raw_value = value.strip().replace("\\", "/")
    if ".." in raw_value.split("/"):
        raise ShaderPackError(f"Parent traversal is not allowed in archive path: {value}")
    normalized = _normalize_relative_path(value, context="archive")
    if normalized == ".." or normalized.startswith("../"):
        raise ShaderPackError(f"Archive path escapes its root: {value}")
    return normalized


def _is_within(path: Path, root: Path) -> bool:
    try:
        path.resolve().relative_to(root.resolve())
    except ValueError:
        return False
    return True


def _is_excluded(path: Path) -> bool:
    return path.name.casefold() == "full.zip"


def _iter_files(root: Path) -> Iterable[Path]:
    if not root.is_dir():
        return
    for path in sorted(root.rglob("*"), key=lambda item: item.as_posix().casefold()):
        if not path.is_file() or _is_excluded(path):
            continue
        if not _is_within(path, root):
            raise ShaderPackError(f"File escapes search root: {path}")
        yield path


def _split_search_paths(value: str) -> list[str]:
    paths: list[str] = []
    current: list[str] = []
    quote = ""
    for char in value:
        if char in ('"', "'"):
            if quote == char:
                quote = ""
            elif not quote:
                quote = char
            continue
        if not quote and char in ";,":
            candidate = "".join(current).strip()
            if candidate:
                paths.append(candidate)
            current.clear()
            continue
        current.append(char)
    candidate = "".join(current).strip()
    if candidate:
        paths.append(candidate)
    return paths


def _configured_search_paths(
    config_files: Iterable[Path],
) -> tuple[list[Path], list[Path]]:
    effect_paths: list[Path] = []
    texture_paths: list[Path] = []
    for config_path in config_files:
        try:
            content = _read_text(config_path)
        except OSError:
            continue
        for line in content.splitlines():
            if line.lstrip().startswith(("#", ";")):
                continue
            match = _SEARCH_PATH_RE.match(line)
            if not match:
                continue
            target = effect_paths if match.group(1).casefold() == "effectsearchpaths" else texture_paths
            for raw_path in _split_search_paths(match.group(2)):
                expanded = os.path.expandvars(raw_path)
                while expanded.rstrip().endswith("*"):
                    expanded = expanded.rstrip()[:-1]
                expanded = expanded.rstrip("\\/")
                if not expanded:
                    continue
                candidate = Path(expanded)
                if not candidate.is_absolute():
                    candidate = config_path.parent / candidate
                target.append(candidate.resolve())
    return effect_paths, texture_paths


def _select_preset_paths(
    preset_dir: str | Path,
    preset_names: Iterable[str] | None = None,
) -> tuple[Path, ...]:
    preset_path = Path(preset_dir)
    paths = tuple(
        sorted(preset_path.glob("*.ini"), key=lambda item: item.name.casefold())
    )
    if preset_names is None:
        return paths

    requested = [name.strip() for name in preset_names]
    if not requested:
        return ()

    by_name = {item.name.casefold(): item for item in paths}
    selected: list[Path] = []
    missing: list[str] = []
    seen: set[str] = set()
    for name in requested:
        if not re.fullmatch(r"[^\\/]+\.ini", name, re.IGNORECASE):
            raise ShaderPackError(f"Invalid preset name: {name}")
        key = name.casefold()
        if key in seen:
            continue
        seen.add(key)
        item = by_name.get(key)
        if item is None:
            missing.append(name)
            continue
        selected.append(item)
    if missing:
        raise ShaderPackError(f"Preset not found: {', '.join(missing)}")
    return tuple(selected)


def discover_source_layout(source: str | Path) -> SourceLayout:
    source_path = Path(source).expanduser().resolve()
    preset_dir = source_path / "Presets"
    if not preset_dir.is_dir():
        raise ShaderPackError(f"Presets directory not found: {preset_dir}")

    config_files = tuple(
        sorted(
            (
                path
                for path in source_path.iterdir()
                if path.is_file() and path.suffix.casefold() == ".ini"
            ),
            key=lambda path: path.name.casefold(),
        )
    )
    configured_effects, configured_textures = _configured_search_paths(config_files)

    effect_roots = list(configured_effects)
    texture_roots = list(configured_textures)
    for shader_root in (
        source_path / "reshade_shaders" / "Shaders",
        source_path / "Shaders",
    ):
        if shader_root.is_dir():
            effect_roots.append(shader_root.resolve())
            break
    for texture_root in (
        source_path / "reshade_shaders" / "Textures",
        source_path / "Textures",
    ):
        if texture_root.is_dir():
            texture_roots.append(texture_root.resolve())
            break

    effect_roots = _unique_existing_dirs(effect_roots)
    texture_roots = _unique_existing_dirs(texture_roots)
    if not effect_roots:
        raise ShaderPackError(f"Shader search paths not found below {source_path}")

    return SourceLayout(
        source=source_path,
        preset_dir=preset_dir.resolve(),
        shader_roots=tuple(effect_roots),
        texture_roots=tuple(texture_roots),
        config_files=config_files,
    )


def _unique_existing_dirs(paths: Iterable[Path]) -> list[Path]:
    result: list[Path] = []
    seen: set[str] = set()
    for path in paths:
        resolved = path.resolve()
        key = os.path.normcase(str(resolved))
        if key not in seen and resolved.is_dir():
            seen.add(key)
            result.append(resolved)
    return result


def extract_effect_references(
    preset_dir: str | Path,
    *,
    preset_names: Iterable[str] | None = None,
    include_technique_sorting: bool = True,
    include_sections: bool = True,
) -> set[str]:
    """Extract effect paths from the requested preset files.

    ``Techniques`` is the active technique list. ``TechniqueSorting`` only
    controls ordering and per-effect sections only store settings, so both
    are optional and excluded by the active-only helper below.
    """
    preset_path = Path(preset_dir)
    references: set[str] = set()
    for path in _select_preset_paths(preset_path, preset_names):
        for line in _logical_lines(_read_text(path)):
            stripped = line.lstrip()
            if stripped.startswith(("#", ";")):
                continue
            section = re.fullmatch(r"\[([^\]]+\.fx)\]\s*", stripped, re.IGNORECASE)
            if section:
                if include_sections:
                    references.add(section.group(1).strip())
                continue
            key, separator, value = stripped.partition("=")
            if not separator:
                continue
            normalized_key = key.strip().casefold()
            if normalized_key not in ("techniques", "techniquesorting"):
                continue
            if normalized_key == "techniquesorting" and not include_technique_sorting:
                continue
            for item in _split_ini_list(value):
                item = item.strip()
                if not item:
                    continue
                effect_name = item.rsplit("@", 1)[-1].strip()
                if effect_name.casefold().endswith(".fx"):
                    references.add(effect_name)
    return references


def extract_active_effect_references(
    preset_dir: str | Path,
    *,
    preset_names: Iterable[str] | None = None,
) -> set[str]:
    """Return effects enabled by ``Techniques`` only."""
    return extract_effect_references(
        preset_dir,
        preset_names=preset_names,
        include_technique_sorting=False,
        include_sections=False,
    )


class _ShaderResolver:
    def __init__(self, layout: SourceLayout):
        self.layout = layout
        self.records: dict[Path, _FileRef] = {}
        self.relative_index: dict[tuple[str, str], _FileRef] = {}
        self.name_index: dict[str, list[_FileRef]] = {}
        self._record_keys: set[str] = set()

        for root in layout.shader_roots:
            for path in _iter_files(root):
                resolved = path.resolve()
                relative = path.relative_to(root).as_posix()
                record = _FileRef(resolved, "shader", root, relative)
                self._register(record)

    def _register(self, record: _FileRef) -> None:
        key = os.path.normcase(str(record.path))
        if key in self._record_keys:
            return
        self._record_keys.add(key)
        self.records[record.path] = record
        self.relative_index[(os.path.normcase(str(record.root)), record.relative_path.casefold())] = record
        self.name_index.setdefault(Path(record.relative_path).name.casefold(), []).append(record)

    def resolve_reference(self, reference: str) -> _FileRef:
        try:
            normalized = _normalize_relative_path(reference, context="preset effect")
        except ShaderPackError:
            raise

        exact: list[_FileRef] = []
        for root in self.layout.shader_roots:
            record = self.relative_index.get((os.path.normcase(str(root)), normalized.casefold()))
            if record:
                exact.append(record)
        if exact:
            return exact[0]

        matches = sorted(
            self.name_index.get(Path(normalized).name.casefold(), []),
            key=lambda record: (
                self.layout.shader_roots.index(record.root),
                record.relative_path.casefold(),
            ),
        )
        if matches:
            return matches[0]
        raise ShaderPackError(f"Effect referenced by a preset was not found: {reference}")

    def resolve_include(self, including_file: _FileRef, include: str) -> _FileRef:
        normalized = _normalize_relative_path(include, context=f"include in {including_file.relative_path}")

        relative_candidate = posixpath.normpath(
            posixpath.join(posixpath.dirname(including_file.relative_path), normalized)
        )
        relative_record = self.relative_index.get(
            (os.path.normcase(str(including_file.root)), relative_candidate.casefold())
        )
        if relative_record:
            return relative_record

        for root in self.layout.shader_roots:
            record = self.relative_index.get((os.path.normcase(str(root)), normalized.casefold()))
            if record:
                return record

        matches = [
            record
            for record in self.records.values()
            if record.relative_path.casefold() == normalized.casefold()
            or record.relative_path.casefold().endswith("/" + normalized.casefold())
        ]
        if matches:
            including_parent = [part.casefold() for part in Path(including_file.relative_path).parts[:-1]]
            return min(
                matches,
                key=lambda record: (
                    -_common_suffix_length(
                        including_parent,
                        [part.casefold() for part in Path(record.relative_path).parts[:-1]],
                    ),
                    self.layout.shader_roots.index(record.root),
                    record.relative_path.casefold(),
                ),
            )
        raise ShaderPackError(
            f"Include not found: {include} (from {including_file.relative_path})"
        )

    def collect_dependencies(
        self,
        references: Iterable[str],
        extra_macros: dict[str, set[str]] | None = None,
    ) -> set[_FileRef]:
        selected: set[_FileRef] = set()
        pending = [self.resolve_reference(reference) for reference in references]
        macros = _extract_macro_definitions(self.records.values())
        for name, values in (extra_macros or {}).items():
            macros.setdefault(name, set()).update(values)

        while pending:
            current = pending.pop()
            if current in selected:
                continue
            selected.add(current)
            content = _strip_comments(_read_text(current.path))
            for line in _logical_lines(content):
                match = _INCLUDE_RE.match(line)
                if not match:
                    continue
                for include in _include_paths_from_expression(
                    match.group("expression"), macros
                ):
                    pending.append(self.resolve_include(current, include))

            for line in _logical_lines(content):
                match = _SHADER_EXISTS_RE.match(line)
                if not match:
                    continue
                try:
                    references = _include_paths_from_expression(
                        match.group("expression"), macros
                    )
                except ShaderPackError:
                    continue
                for reference in references:
                    try:
                        pending.append(
                            self.resolve_include(current, reference)
                        )
                    except ShaderPackError:
                        continue

            for match in _SHADER_FILE_LITERAL_RE.finditer(content):
                reference = _decode_c_string(match.group("value"))
                try:
                    pending.append(self.resolve_include(current, reference))
                except ShaderPackError:
                    # Non-include strings may be examples or user-facing text.
                    continue
        return selected


class _TextureResolver:
    def __init__(self, layout: SourceLayout):
        self.layout = layout
        self.records: list[_FileRef] = []
        self.exact_index: dict[tuple[str, str], _FileRef] = {}
        self.name_index: dict[str, list[_FileRef]] = {}

        for root in layout.texture_roots:
            for path in _iter_files(root):
                resolved = path.resolve()
                relative = path.relative_to(root).as_posix()
                record = _FileRef(resolved, "texture", root, relative)
                self.records.append(record)
                self.exact_index[(os.path.normcase(str(root)), relative.casefold())] = record
                self.name_index.setdefault(Path(relative).name.casefold(), []).append(record)

    def resolve(self, shader: _FileRef, source: str) -> _FileRef:
        source = os.path.expandvars(source).replace("\\", "/")
        normalized = _normalize_relative_path(source, context=f"texture in {shader.relative_path}")

        shader_adjacent = shader.path.parent / Path(normalized)
        if shader_adjacent.is_file() and not _is_excluded(shader_adjacent):
            return _FileRef(
                shader_adjacent.resolve(),
                "shader",
                shader.root,
                shader_adjacent.resolve().relative_to(shader.root).as_posix(),
            )

        shader_parent = posixpath.dirname(shader.relative_path)
        for root in self.layout.texture_roots:
            candidates: list[str] = []
            if shader_parent:
                candidates.append(posixpath.join(shader_parent, normalized))
            candidates.append(normalized)
            for candidate in candidates:
                record = self.exact_index.get((os.path.normcase(str(root)), candidate.casefold()))
                if record:
                    return record

        matches = [
            record
            for record in self.name_index.get(Path(normalized).name.casefold(), [])
            if record.relative_path.casefold().endswith(normalized.casefold())
        ]
        if matches:
            shader_parts = [part.casefold() for part in Path(shader_parent).parts]
            return min(
                matches,
                key=lambda record: (
                    -_common_suffix_length(
                        shader_parts,
                        [part.casefold() for part in Path(record.relative_path).parts[:-1]],
                    ),
                    self.layout.texture_roots.index(record.root),
                    record.relative_path.casefold(),
                ),
            )
        raise ShaderPackError(
            f"Texture not found: {source} (referenced by {shader.relative_path})"
        )

    def resolve_prefix(self, shader: _FileRef, prefix: str) -> set[_FileRef]:
        normalized = _normalize_relative_path(
            prefix, context=f"texture prefix in {shader.relative_path}"
        )
        shader_parent = posixpath.dirname(shader.relative_path)
        candidates: list[str] = []
        if shader_parent:
            candidates.append(posixpath.join(shader_parent, normalized))
        candidates.append(normalized)

        result: set[_FileRef] = set()
        for record in self.records:
            if not _looks_like_texture_file(record.relative_path):
                continue
            relative = record.relative_path.casefold()
            for candidate in candidates:
                key = candidate.rstrip("/").casefold()
                if relative == key or relative.startswith(key + "/"):
                    result.add(record)
                    break
        return result


def _common_suffix_length(left: list[str], right: list[str]) -> int:
    count = 0
    for left_part, right_part in zip(reversed(left), reversed(right)):
        if left_part != right_part:
            break
        count += 1
    return count


def _collect_texture_references(
    shader_files: Iterable[_FileRef],
    texture_resolver: _TextureResolver,
    extra_macros: dict[str, set[str]] | None = None,
) -> set[_FileRef]:
    files = set(shader_files)
    macros = _extract_macro_definitions(files)
    for name, values in (extra_macros or {}).items():
        macros.setdefault(name, set()).update(values)

    textures: set[_FileRef] = set()
    for shader in files:
        content = _strip_preprocessor_directives(
            _strip_comments(_read_text(shader.path))
        )
        for declaration in _TEXTURE_DECL_RE.finditer(content):
            for match in _TEXTURE_SOURCE_RE.finditer(declaration.group("annotations")):
                expression = match.group("expression").strip()
                file_candidates: list[str] = []
                resolved = False
                for expanded in _expand_macro_expression(expression, macros):
                    literals = [
                        _decode_c_string(item.group("value"))
                        for item in _STRING_LITERAL_RE.finditer(expanded)
                    ]
                    if not literals:
                        continue
                    source = "".join(literals).replace("\\", "/")
                    masked = _mask_string_literals(expanded)
                    unresolved = {
                        item.group(0)
                        for item in _IDENTIFIER_RE.finditer(masked)
                    }
                    if not unresolved:
                        if _looks_like_texture_file(source):
                            try:
                                textures.add(
                                    texture_resolver.resolve(shader, source)
                                )
                            except ShaderPackError as error:
                                file_candidates.append(str(error))
                            else:
                                resolved = True
                        continue
                    prefix = _texture_source_prefix(expanded)
                    if prefix:
                        matches = texture_resolver.resolve_prefix(shader, prefix)
                        if matches:
                            textures.update(matches)
                            resolved = True
                            continue
                    if _looks_like_texture_file(source):
                        file_candidates.append(source)
                if file_candidates and not resolved:
                    raise ShaderPackError(file_candidates[0])
    return textures


def _file_entry(path: Path, archive_path: str) -> dict[str, object]:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return {
        "path": _safe_archive_path(archive_path),
        "size": path.stat().st_size,
        "sha256": digest.hexdigest(),
    }


def _build_manifest(kind: str, records: Iterable[_FileRef]) -> dict[str, object]:
    files = sorted(
        (_file_entry(record.path, record.archive_path) for record in records),
        key=lambda item: str(item["path"]).casefold(),
    )
    identity = json.dumps(
        {"kind": kind, "files": files},
        sort_keys=True,
        separators=(",", ":"),
    ).encode("utf-8")
    return {
        "schema_version": SCHEMA_VERSION,
        "pack_id": hashlib.sha256(identity).hexdigest(),
        "kind": kind,
        "files": files,
    }


def _write_pack(
    kind: str,
    records: Iterable[_FileRef],
    destination: Path,
) -> PackResult:
    destination = destination.expanduser().resolve()
    destination.parent.mkdir(parents=True, exist_ok=True)
    records_by_path = {
        _safe_archive_path(record.archive_path): record
        for record in records
    }
    if not records_by_path:
        raise ShaderPackError(f"Refusing to create an empty {kind} pack")

    manifest = _build_manifest(kind, records_by_path.values())
    manifest_bytes = json.dumps(
        manifest,
        ensure_ascii=False,
        indent=2,
        sort_keys=True,
    ).encode("utf-8")

    def write_entry(archive: zipfile.ZipFile, name: str, content: bytes) -> None:
        info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
        info.compress_type = zipfile.ZIP_DEFLATED
        info.create_system = 0
        info.external_attr = 0o100644 << 16
        archive.writestr(info, content, compresslevel=9)

    temporary = destination.with_name(f".{destination.name}.{uuid.uuid4().hex}.tmp")
    try:
        with zipfile.ZipFile(
            temporary,
            "w",
            compression=zipfile.ZIP_DEFLATED,
            compresslevel=9,
        ) as archive:
            write_entry(archive, MANIFEST_NAME, manifest_bytes)
            for archive_path, record in sorted(records_by_path.items()):
                write_entry(archive, archive_path, record.path.read_bytes())
        os.replace(temporary, destination)
    finally:
        if temporary.exists():
            temporary.unlink()

    return PackResult(
        kind=kind,
        zip_path=destination,
        manifest=manifest,
        file_count=len(records_by_path),
        zip_size=destination.stat().st_size,
    )


def build_shader_packs(
    source: str | Path,
    out_dir: str | Path,
    *,
    lite_out: str | Path | None = None,
    full_out: str | Path | None = None,
    preset_names: Iterable[str] | None = None,
) -> tuple[PackResult, PackResult]:
    """Build lite and full packs and return (lite, full)."""
    layout = discover_source_layout(source)
    output_root = Path(out_dir).expanduser().resolve()
    lite_path = Path(lite_out).expanduser().resolve() if lite_out else output_root / "lite.zip"
    full_path = Path(full_out).expanduser().resolve() if full_out else output_root / "full.zip"
    if lite_path == full_path:
        raise ShaderPackError("--lite-out and --full-out must be different files")

    if preset_names is not None:
        preset_names = tuple(preset_names)
    preset_paths = _select_preset_paths(layout.preset_dir, preset_names)
    references = extract_active_effect_references(
        layout.preset_dir,
        preset_names=preset_names,
    )
    if not references:
        raise ShaderPackError("No active .fx references found in Techniques")

    shader_resolver = _ShaderResolver(layout)
    texture_resolver = _TextureResolver(layout)
    preprocessor_macros = _extract_preprocessor_definitions(layout, preset_paths)
    lite_shaders = shader_resolver.collect_dependencies(
        references, preprocessor_macros
    )
    lite_textures = _collect_texture_references(
        lite_shaders, texture_resolver, preprocessor_macros
    )

    full_shaders = set(shader_resolver.records.values())
    full_textures = set(texture_resolver.records)

    lite = _write_pack("lite", lite_shaders | lite_textures, lite_path)
    full = _write_pack("full", full_shaders | full_textures, full_path)
    return lite, full


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Build lite and full ReShade shader packs.")
    parser.add_argument("--source", required=True, help="ReShade directory containing Presets")
    parser.add_argument(
        "--out-dir",
        default="build/shader-packs",
        help="Default output directory for lite.zip and full.zip",
    )
    parser.add_argument("--lite-out", help="Explicit lite ZIP output path")
    parser.add_argument("--full-out", help="Explicit full ZIP output path")
    parser.add_argument(
        "--preset",
        action="append",
        dest="preset_names",
        help="Preset filename to include in the lite dependency scan; repeat for multiple presets",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _build_parser().parse_args(argv)
    try:
        lite, full = build_shader_packs(
            args.source,
            args.out_dir,
            lite_out=args.lite_out,
            full_out=args.full_out,
            preset_names=args.preset_names,
        )
    except (OSError, ShaderPackError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1

    for result in (lite, full):
        print(
            f"{result.kind}: {result.zip_path} "
            f"({result.file_count} files, {result.zip_size / (1024 * 1024):.2f} MiB)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
