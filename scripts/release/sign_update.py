"""Sign a ViitorXPCViewer release exe and emit update.json + update.json.sig.

Reuses the ECDSA P-256 publisher key and signing helpers from
scripts/pf360/engine_packs.py. The private key is never stored in the repo.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts" / "pf360"))
import engine_packs  # noqa: E402


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build_update_manifest(
    exe_path: Path,
    version: str,
    channel: str = "prerelease",
    notes: str = "",
    min_version: str = "",
) -> dict:
    manifest = {
        "schema": 1,
        "version": version.lstrip("vV"),
        "channel": channel,
        "asset": exe_path.name,
        "size": exe_path.stat().st_size,
        "sha256": sha256_file(exe_path),
        "notes": notes,
    }
    if min_version:
        manifest["minVersion"] = min_version.lstrip("vV")
    return manifest


def main() -> int:
    ap = argparse.ArgumentParser(description="Sign update.json for a ViitorXPCViewer GitHub Release.")
    ap.add_argument("--exe", required=True, help="Path to ViitorXPCViewer_vNNNNN.exe")
    ap.add_argument("--version", required=True, help="Release version, e.g. 1.0.228")
    ap.add_argument("--key", required=True, help="Path to publisher ECDSA P-256 private key PEM")
    ap.add_argument("--channel", choices=("prerelease", "stable"), default="prerelease")
    ap.add_argument("--notes", default="", help="Short user-facing release notes")
    ap.add_argument("--min-version", default="", help="Optional minimum version required")
    ap.add_argument("--out-dir", default="", help="Output directory (defaults to exe parent dir)")
    ap.add_argument("--no-passphrase", action="store_true", help="Read unencrypted PEM without prompting")
    args = ap.parse_args()

    exe = Path(args.exe).resolve()
    if not exe.is_file():
        raise SystemExit(f"Executable not found: {exe}")

    out_dir = Path(args.out_dir).resolve() if args.out_dir else exe.parent
    out_dir.mkdir(parents=True, exist_ok=True)

    manifest = build_update_manifest(
        exe,
        version=args.version,
        channel=args.channel,
        notes=args.notes,
        min_version=args.min_version,
    )
    manifest_bytes = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")

    priv = engine_packs.load_private(args.key, args.no_passphrase)
    sig_b64 = engine_packs.sign_bytes(priv, manifest_bytes)

    manifest_path = out_dir / "update.json"
    sig_path = out_dir / "update.json.sig"
    manifest_path.write_bytes(manifest_bytes)
    sig_path.write_text(sig_b64 + "\n", encoding="utf-8")

    print(f"Wrote {manifest_path} ({manifest['size']} bytes, sha256={manifest['sha256'][:12]}...)")
    print(f"Wrote {sig_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
