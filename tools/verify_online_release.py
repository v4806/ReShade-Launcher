from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import tempfile
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path


KNOWN_MOD_LOADERS = (
    "AzurPromilia.zip",
    "Client-Win64-Shipping.zip",
    "Endfield.zip",
    "ZenlessZoneZero.zip",
)


def request(url: str, token: str = "") -> urllib.request.Request:
    headers = {"User-Agent": "ReShade-Launcher-Online-Verifier"}
    if token:
        headers["Authorization"] = f"Bearer {token}"
        headers["Accept"] = "application/vnd.github+json"
    return urllib.request.Request(url, headers=headers)


def fetch_json(url: str, token: str = "") -> dict:
    with urllib.request.urlopen(request(url, token), timeout=60) as response:
        return json.loads(response.read().decode("utf-8"))


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as file:
        for block in iter(lambda: file.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def download(url: str, destination: Path, token: str = "") -> None:
    with urllib.request.urlopen(request(url, token), timeout=120) as response:
        with destination.open("wb") as file:
            while block := response.read(1024 * 1024):
                file.write(block)


def verify_zip_bytes(content: bytes, required_entries: tuple[str, ...]) -> None:
    with zipfile.ZipFile(io.BytesIO(content)) as archive:
        names = set(archive.namelist())
    missing = [name for name in required_entries if name not in names]
    if missing:
        raise RuntimeError(f"ZIP is missing entries: {', '.join(missing)}")


def verify_mod_loaders(version: dict, token: str) -> None:
    descriptors = {
        item["folder_name"]: item for item in version["builtin_mod_loaders"]
    }
    for name in KNOWN_MOD_LOADERS:
        folder = name.removesuffix(".zip")
        descriptor = descriptors.get(folder)
        if descriptor is None:
            raise RuntimeError(f"version.json has no descriptor for {name}")
        with urllib.request.urlopen(
            request(descriptor["download_url"]), timeout=120
        ) as response:
            content = response.read()
        if len(content) != descriptor["size"]:
            raise RuntimeError(f"Size mismatch for {name}")
        if hashlib.sha256(content).hexdigest() != descriptor["sha256"]:
            raise RuntimeError(f"SHA-256 mismatch for {name}")
        verify_zip_bytes(content, ("d3d11.dll",))
        print(f"Mod loader OK: {name} ({len(content)} bytes)")


def verify_full_shader(descriptor: dict, local_parts: Path, work: Path) -> None:
    parts = descriptor.get("parts")
    if not isinstance(parts, list) or not parts:
        raise RuntimeError("Full shader descriptor has no source parts")
    output = work / "full.zip"
    total_size = 0
    with output.open("wb") as combined:
        for index, part in enumerate(parts, start=1):
            url = part["url"]
            name = Path(urllib.parse.urlsplit(url).path).name
            local = local_parts / name
            download(url, work / name)
            downloaded = work / name
            if downloaded.stat().st_size != part["size"]:
                raise RuntimeError(f"Full shader part size mismatch: {name}")
            if sha256_file(downloaded) != part["sha256"]:
                raise RuntimeError(f"Full shader part SHA-256 mismatch: {name}")
            if (
                not local.is_file()
                or local.stat().st_size != part["size"]
                or sha256_file(local) != part["sha256"]
            ):
                raise RuntimeError(f"Local source shader part mismatch: {name}")
            with downloaded.open("rb") as source:
                while block := source.read(1024 * 1024):
                    combined.write(block)
            total_size += part["size"]
            print(f"Full shader part OK: {index}/{len(parts)} {name}")
    if total_size != descriptor["size"] or output.stat().st_size != descriptor["size"]:
        raise RuntimeError("Combined full shader size mismatch")
    if sha256_file(output) != descriptor["sha256"]:
        raise RuntimeError("Combined full shader SHA-256 mismatch")
    with zipfile.ZipFile(output) as archive:
        names = archive.namelist()
    if "pack.json" not in names or not any(name.startswith("Shaders/") for name in names):
        raise RuntimeError("Full shader ZIP has an invalid payload")
    if not any(name.startswith("Textures/") for name in names):
        raise RuntimeError("Full shader ZIP has no textures")
    print(f"Full shader OK: {output.name} ({output.stat().st_size} bytes)")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Verify all online resources required by ReShade Launcher."
    )
    parser.add_argument("--tag", required=True)
    parser.add_argument("--release-dir", required=True, type=Path)
    parser.add_argument("--payload-version", required=True, type=Path)
    parser.add_argument("--full-descriptor", required=True, type=Path)
    parser.add_argument("--manifest-url", required=True)
    parser.add_argument("--repository", default="v4806/ReShade-Launcher")
    arguments = parser.parse_args()

    token = os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN") or ""
    version = json.loads(arguments.payload_version.read_text(encoding="utf-8"))
    full_descriptor = json.loads(
        arguments.full_descriptor.read_text(encoding="utf-8")
    )
    release = fetch_json(
        f"https://api.github.com/repos/{arguments.repository}/releases/tags/{arguments.tag}",
        token,
    )
    if release["draft"]:
        raise RuntimeError("Release is still a draft")

    tag_version = arguments.tag.removeprefix("v")
    installer_name = f"ReShade-Launcher-installer-v{tag_version}.exe"
    portable_name = f"ReShade-Launcher-portable-v{tag_version}.zip"
    expected_names = {
        installer_name,
        portable_name,
    }
    assets = {asset["name"]: asset for asset in release["assets"]}
    if set(assets) != expected_names:
        raise RuntimeError(
            f"Release asset mismatch: expected {sorted(expected_names)}, "
            f"found {sorted(assets)}"
        )

    for name, asset in assets.items():
        if not str(asset.get("digest", "")).startswith("sha256:"):
            raise RuntimeError(f"Release asset has no digest: {name}")
        local = arguments.release_dir / name
        if not local.is_file():
            local = Path(__file__).resolve().parents[1] / name
        if not local.is_file():
            raise RuntimeError(f"Local verification asset is missing: {name}")
        if local.stat().st_size != asset["size"]:
            raise RuntimeError(f"Release/local size mismatch: {name}")
        if f"sha256:{sha256_file(local)}" != asset["digest"]:
            raise RuntimeError(f"Release/local digest mismatch: {name}")

    latest = fetch_json(
        f"https://api.github.com/repos/{arguments.repository}/releases/latest",
        token,
    )
    if latest["tag_name"] != arguments.tag:
        raise RuntimeError(
            f"Latest release is {latest['tag_name']}, expected {arguments.tag}"
        )
    if installer_asset := next(
        (asset for asset in release["assets"] if asset["name"] == installer_name),
        None,
    ):
        if installer_asset["name"] != installer_name:
            raise RuntimeError("Installer asset name is not supported by the updater")
    else:
        raise RuntimeError("Installer asset is missing")

    manifest_url = f"{arguments.manifest_url}?verify={os.getpid()}"
    manifest = fetch_json(manifest_url)
    if manifest.get("schema_version") != 1:
        raise RuntimeError("Legacy update manifest schema is invalid")
    if len(manifest.get("items", [])) != 10:
        raise RuntimeError("Legacy update manifest item count is invalid")
    print("Legacy v2 update manifest OK")

    verify_mod_loaders(version, token)
    with tempfile.TemporaryDirectory(prefix="ReShadeOnlineVerify-") as directory:
        verify_full_shader(
            full_descriptor, arguments.full_descriptor.parent, Path(directory)
        )

    print(
        f"Verified release {arguments.tag}: "
        f"{len(assets)} assets, legacy updater manifest, mod loaders, full shaders."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
