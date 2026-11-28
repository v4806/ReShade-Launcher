from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path


REPOSITORY = "v4806/ReShade-Launcher"
BRANCH = "main"
MANIFEST_NAME = "update_manifest.json"
BASE_URL = f"https://raw.githubusercontent.com/{REPOSITORY}/{BRANCH}/"

MANIFEST_ITEMS = [
    {"path": "translations.json", "type": "file"},
    {"path": "version.json", "type": "file"},
    {"path": "b.jpg", "type": "file"},
    {"path": "icon.ico", "type": "file"},
    {"path": "ReShade/ReShade64.dll", "type": "file"},
    {"path": "ReShade/Addons", "type": "dir"},
    {"path": "ReShade/Presets", "type": "dir", "preserve_existing": True},
    {
        "path": "ReShade/reshade_shaders",
        "type": "dir",
        "preserve_existing": True,
    },
    {"path": "ReShade/sound", "type": "dir"},
    {"path": "README", "type": "dir"},
]


def file_sha256(path: Path) -> str:
    data = path.read_bytes()
    if b"\0" not in data:
        data = data.replace(b"\r\n", b"\n")
    return hashlib.sha256(data).hexdigest()


def directory_files(root: Path) -> list[dict[str, str]]:
    files = []
    for path in root.rglob("*"):
        if path.is_file():
            files.append(
                {
                    "path": path.relative_to(root).as_posix(),
                    "sha256": file_sha256(path),
                }
            )
    files.sort(key=lambda item: item["path"].casefold())
    return files


def build_manifest(root: Path) -> dict[str, object]:
    items = []
    for specification in MANIFEST_ITEMS:
        relative = str(specification["path"])
        path = root / Path(relative)
        if not path.exists():
            raise FileNotFoundError(f"Manifest source is missing: {path}")
        if specification["type"] == "dir":
            if not path.is_dir():
                raise NotADirectoryError(f"Manifest source is not a directory: {path}")
            item: dict[str, object] = {
                "path": relative,
                "type": "dir",
                "files": directory_files(path),
            }
            if specification.get("preserve_existing"):
                item["preserve_existing"] = True
            items.append(item)
        else:
            if not path.is_file():
                raise FileNotFoundError(f"Manifest source is not a file: {path}")
            items.append(
                {
                    "path": relative,
                    "type": "file",
                    "sha256": file_sha256(path),
                }
            )
    return {"schema_version": 1, "base": BASE_URL, "items": items}


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Generate the legacy v2 update manifest used by the old launcher."
    )
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--out", default=None, type=Path)
    arguments = parser.parse_args()

    source = arguments.source.resolve()
    output = arguments.out.resolve() if arguments.out else source / MANIFEST_NAME
    if not source.is_dir():
        raise NotADirectoryError(f"Source directory does not exist: {source}")

    manifest = build_manifest(source)
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_name(output.name + ".tmp")
    temporary.write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    os.replace(temporary, output)

    item_count = len(manifest["items"])
    file_count = sum(
        len(item.get("files", [])) if item["type"] == "dir" else 1
        for item in manifest["items"]
    )
    print(
        f"{output}: schema 1, {item_count} items, {file_count} files, "
        f"sha256={hashlib.sha256(output.read_bytes()).hexdigest()}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
