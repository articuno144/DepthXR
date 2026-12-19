#!/usr/bin/env python3
"""Package a clean, ready-to-run DepthXR Windows x64 ZIP archive for end users."""

import argparse
import shutil
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


def package_release(version: str, out_dir: Path) -> Path:
    build_bin = REPO_ROOT / "build" / "bin"
    addon_bin = build_bin / "DepthXR.addon64"
    host_bin = build_bin / "DepthXRHost.exe"

    for req in (addon_bin, host_bin):
        if not req.exists():
            raise FileNotFoundError(f"Missing built binary: {req}. Run `cmake --build build` first.")

    out_dir.mkdir(parents=True, exist_ok=True)
    archive_name = f"DepthXR-{version}-win64.zip"
    zip_path = out_dir / archive_name

    # Root launcher bat so unzipped users can double-click DepthXR.bat directly in the top folder
    root_launcher = (
        "@echo off\r\n"
        "setlocal\r\n"
        "cd /d \"%~dp0\"\r\n"
        "python \"%~dp0tools\\depthxr_manager.py\" gui\r\n"
        "if errorlevel 1 (\r\n"
        "  echo.\r\n"
        "  echo [DepthXR] Python 3 is required to launch the GUI manager.\r\n"
        "  echo Install Python 3 from https://www.python.org/downloads/ and re-run DepthXR.bat.\r\n"
        "  pause\r\n"
        ")\r\n"
    )

    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        root_prefix = f"DepthXR-{version}-win64"

        zf.writestr(f"{root_prefix}/DepthXR.bat", root_launcher)
        zf.write(addon_bin, f"{root_prefix}/bin/DepthXR.addon64")
        zf.write(host_bin, f"{root_prefix}/bin/DepthXRHost.exe")

        for doc in ("README.md", "README.zh-CN.md", "LICENSE", "CHANGELOG.md"):
            p = REPO_ROOT / doc
            if p.exists():
                zf.write(p, f"{root_prefix}/{doc}")

        for tool_name in (
            "depthxr_manager.py",
            "DepthXR.bat",
            "Start_Host_Admin.bat",
            "Reset_VR_Runtime.bat",
            "Switch_OpenXR_to_PICO.bat",
        ):
            p = REPO_ROOT / "tools" / tool_name
            if p.exists():
                zf.write(p, f"{root_prefix}/tools/{tool_name}")

        for folder in ("presets", "profiles"):
            d = REPO_ROOT / folder
            if d.exists():
                for f in sorted(d.glob("*.json")):
                    zf.write(f, f"{root_prefix}/{folder}/{f.name}")

    print(f"[OK] Packaged {zip_path} ({zip_path.stat().st_size / 1024:.1f} KB)")
    return zip_path


def main() -> int:
    parser = argparse.ArgumentParser(description="Package portable DepthXR Windows x64 release ZIP")
    parser.add_argument("--version", default="v1.0.2", help="Release version tag (e.g. v1.0.2)")
    parser.add_argument("--out-dir", default="dist", help="Output directory")
    args = parser.parse_args()
    package_release(args.version, Path(args.out_dir))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
