import hashlib
import json
from pathlib import Path

from tools.generate_update_manifest import build_manifest


def _write(path: Path, content: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)


def _manifest_fixture(root: Path) -> None:
    _write(root / "translations.json", b'{"language":"zh"}\r\n')
    _write(root / "version.json", b'{"version":3}\n')
    _write(root / "b.jpg", b"\xff\xd8binary")
    _write(root / "icon.ico", b"\x00\x00icon")
    _write(root / "ReShade" / "ReShade64.dll", b"\x00reshade")
    _write(root / "ReShade" / "Addons" / "REST.ini", b"addon\n")
    _write(root / "ReShade" / "Presets" / "Default.ini", b"preset\n")
    _write(
        root / "ReShade" / "reshade_shaders" / "Shaders" / "Nested" / "Effect.fx",
        b"effect\n",
    )
    _write(root / "ReShade" / "sound" / "camera.wav", b"\x00wave")
    _write(root / "README" / "instructions.txt", b"guide\n")


def test_manifest_matches_legacy_v2_format(tmp_path):
    _manifest_fixture(tmp_path)

    manifest = build_manifest(tmp_path)

    assert manifest["schema_version"] == 1
    assert manifest["base"] == (
        "https://raw.githubusercontent.com/v4806/ReShade-Launcher/main/"
    )
    assert [item["path"] for item in manifest["items"]] == [
        "translations.json",
        "version.json",
        "b.jpg",
        "icon.ico",
        "ReShade/ReShade64.dll",
        "ReShade/Addons",
        "ReShade/Presets",
        "ReShade/reshade_shaders",
        "ReShade/sound",
        "README",
    ]

    translations = manifest["items"][0]
    assert translations["sha256"] == hashlib.sha256(b'{"language":"zh"}\n').hexdigest()

    presets = manifest["items"][6]
    shaders = manifest["items"][7]
    assert presets["preserve_existing"] is True
    assert shaders["preserve_existing"] is True
    assert shaders["files"] == [
        {
            "path": "Shaders/Nested/Effect.fx",
            "sha256": hashlib.sha256(b"effect\n").hexdigest(),
        }
    ]


def test_manifest_rejects_missing_required_source(tmp_path):
    _manifest_fixture(tmp_path)
    (tmp_path / "ReShade" / "Addons" / "REST.ini").unlink()
    (tmp_path / "ReShade" / "Addons").rmdir()

    try:
        build_manifest(tmp_path)
    except FileNotFoundError as error:
        assert "ReShade/Addons" in str(error).replace("\\", "/")
    else:
        raise AssertionError("missing manifest directory was accepted")
