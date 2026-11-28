import hashlib
import json

import pytest

from tools.build_full_shader_source import SourcePackError, build_source_parts


def test_build_source_parts_splits_and_describes_content(tmp_path):
    full_zip = tmp_path / "full.zip"
    full_zip.write_bytes(b"abcdefghijklmnopqrstuvwxyz")
    output = tmp_path / "shader-packs"

    descriptor = build_source_parts(
        full_zip,
        output,
        base_url="https://example.invalid/shader-packs/",
        part_size=10,
    )

    assert descriptor["size"] == 26
    assert descriptor["sha256"] == hashlib.sha256(full_zip.read_bytes()).hexdigest()
    assert [part["size"] for part in descriptor["parts"]] == [10, 10, 6]
    hash_prefix = hashlib.sha256(full_zip.read_bytes()).hexdigest()[:16]
    assert [part["url"] for part in descriptor["parts"]] == [
        f"https://example.invalid/shader-packs/full-{hash_prefix}.part01",
        f"https://example.invalid/shader-packs/full-{hash_prefix}.part02",
        f"https://example.invalid/shader-packs/full-{hash_prefix}.part03",
    ]
    joined = b"".join(
        (output / f"full-{hash_prefix}.part{index:02d}").read_bytes()
        for index in range(1, 4)
    )
    assert joined == full_zip.read_bytes()
    assert json.loads((output / "full.json").read_text(encoding="utf-8")) == descriptor


def test_build_source_parts_removes_stale_parts(tmp_path):
    full_zip = tmp_path / "full.zip"
    full_zip.write_bytes(b"new")
    output = tmp_path / "shader-packs"
    output.mkdir()
    (output / "full.zip.part09").write_bytes(b"stale")
    (output / "full-0123456789abcdef.part09").write_bytes(b"stale")

    build_source_parts(full_zip, output, part_size=2)

    assert not (output / "full.zip.part09").exists()
    assert not (output / "full-0123456789abcdef.part09").exists()
    hash_prefix = hashlib.sha256(b"new").hexdigest()[:16]
    assert (output / f"full-{hash_prefix}.part01").read_bytes() == b"ne"
    assert (output / f"full-{hash_prefix}.part02").read_bytes() == b"w"


def test_build_source_parts_rejects_missing_or_empty_source(tmp_path):
    with pytest.raises(SourcePackError):
        build_source_parts(tmp_path / "missing.zip", tmp_path / "out")

    empty = tmp_path / "empty.zip"
    empty.write_bytes(b"")
    with pytest.raises(SourcePackError):
        build_source_parts(empty, tmp_path / "out")
