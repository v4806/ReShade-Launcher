from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path


DEFAULT_BASE_URL = (
    "https://raw.githubusercontent.com/v4806/ReShade-Launcher/main/shader-packs/"
)
DEFAULT_PART_SIZE = 90 * 1024 * 1024


class SourcePackError(RuntimeError):
    pass


def build_source_parts(
    full_zip: Path,
    output_dir: Path,
    *,
    base_url: str = DEFAULT_BASE_URL,
    part_size: int = DEFAULT_PART_SIZE,
) -> dict[str, object]:
    if not full_zip.is_file():
        raise SourcePackError(f"Full shader ZIP does not exist: {full_zip}")
    if part_size <= 0:
        raise SourcePackError("part size must be greater than zero")

    full_data = full_zip.read_bytes()
    if not full_data:
        raise SourcePackError("full shader ZIP is empty")
    full_hash = hashlib.sha256(full_data).hexdigest()
    part_prefix = f"full-{full_hash[:16]}.part"

    output_dir.mkdir(parents=True, exist_ok=True)
    for existing in output_dir.glob("full*.part[0-9][0-9]"):
        if existing.is_file():
            existing.unlink()

    parts = []
    for index, offset in enumerate(range(0, len(full_data), part_size), start=1):
        content = full_data[offset : offset + part_size]
        name = f"{part_prefix}{index:02d}"
        path = output_dir / name
        temporary = path.with_name(path.name + ".tmp")
        temporary.write_bytes(content)
        os.replace(temporary, path)
        parts.append(
            {
                "url": base_url.rstrip("/") + "/" + name,
                "size": len(content),
                "sha256": hashlib.sha256(content).hexdigest(),
            }
        )

    descriptor = {
        "size": len(full_data),
        "sha256": full_hash,
        "parts": parts,
    }
    output = output_dir / "full.json"
    temporary = output.with_name(output.name + ".tmp")
    temporary.write_text(
        json.dumps(descriptor, ensure_ascii=False, indent=4) + "\n",
        encoding="utf-8",
    )
    os.replace(temporary, output)
    return descriptor


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Split the full shader pack into source-hosted raw GitHub parts."
    )
    parser.add_argument("--full-zip", required=True, type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--base-url", default=DEFAULT_BASE_URL)
    parser.add_argument("--part-size", type=int, default=DEFAULT_PART_SIZE)
    arguments = parser.parse_args()

    descriptor = build_source_parts(
        arguments.full_zip.resolve(),
        arguments.output_dir.resolve(),
        base_url=arguments.base_url,
        part_size=arguments.part_size,
    )
    print(
        f"{arguments.output_dir / 'full.json'}: "
        f"{descriptor['size']} bytes, {len(descriptor['parts'])} parts, "
        f"sha256={descriptor['sha256']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
