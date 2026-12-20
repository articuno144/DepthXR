#!/usr/bin/env python3
"""Package the portable DepthXR Windows x64 release ZIP."""

import argparse
import sys
import zipfile
from pathlib import Path
from typing import List, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent

ROOT_FILES = ("VERSION", "README.md", "README.zh-CN.md", "LICENSE", "THIRD_PARTY_NOTICES.md", "CHANGELOG.md")
TOOL_FILES = ("depthxr_manager.py", "Start_Host_Admin.bat", "Reset_VR_Runtime.bat", "Switch_OpenXR_to_PICO.bat")
DATA_DIRS = ("presets", "profiles")

# tools/DepthXR.bat finds the manager in both layouts, so it also serves as the launcher at the ZIP root.
LAUNCHER = "tools/DepthXR.bat"

# License texts of the third-party code compiled into DepthXR.addon64 and DepthXRHost.exe.
# Each pair is (file in the repository, file below licenses/ in the ZIP).
THIRD_PARTY_LICENSES = (
    ("third_party/imgui/LICENSE.txt", "imgui/LICENSE.txt"),
    ("third_party/reshade/LICENSE.md", "reshade/LICENSE.md"),
    ("third_party/openxr/LICENSE", "openxr/LICENSE"),
    ("third_party/openxr/LICENSES/MIT.txt", "openxr/LICENSES/MIT.txt"),
    ("third_party/openxr/src/external/jsoncpp/LICENSE", "jsoncpp/LICENSE"),
    ("third_party/nlohmann/LICENSE.MIT", "nlohmann/LICENSE.MIT"),
)
STB_HEADER = "third_party/stb/stb_image_write.h"


def read_version() -> str:
    version_file = REPO_ROOT / "VERSION"
    words = version_file.read_text(encoding="utf-8-sig").split()
    if not words:
        raise ValueError(f"{version_file} is empty.")
    return words[0]


def stb_license_text(header: Path) -> str:
    """stb_image_write.h has no license file. Its license is the last comment block of the header."""
    text = header.read_text(encoding="utf-8", errors="replace")
    marker = text.rfind("This software is available under 2 licenses")
    start = text.rfind("/*", 0, marker) if marker >= 0 else -1
    end = text.find("*/", marker) if marker >= 0 else -1
    if start < 0 or end < 0:
        raise ValueError(f"No license block found at the end of {header}.")
    title = text.splitlines()[0].lstrip("/* ").strip()
    return f"{title}\n\n{text[start + 2:end].strip()}\n"


def with_crlf(data: bytes) -> bytes:
    return data.replace(b"\r\n", b"\n").replace(b"\n", b"\r\n")


def package_release(version: str, out_dir: Path) -> Path:
    build_bin = REPO_ROOT / "build" / "bin"
    stb_header = REPO_ROOT / STB_HEADER

    files: List[Tuple[Path, str]] = [
        (REPO_ROOT / LAUNCHER, "DepthXR.bat"),
        (build_bin / "DepthXR.addon64", "bin/DepthXR.addon64"),
        (build_bin / "DepthXRHost.exe", "bin/DepthXRHost.exe"),
    ]
    files += [(REPO_ROOT / name, name) for name in ROOT_FILES]
    files += [(REPO_ROOT / "tools" / name, f"tools/{name}") for name in TOOL_FILES]
    missing: List[Path] = []
    for name in DATA_DIRS:
        found = sorted((REPO_ROOT / name).glob("*.json"))
        files += [(f, f"{name}/{f.name}") for f in found]
        if not found:
            missing.append(REPO_ROOT / name / "*.json")
    files += [(REPO_ROOT / src, f"licenses/{dst}") for src, dst in THIRD_PARTY_LICENSES]

    missing += [p for p in [stb_header, *(src for src, _ in files)] if not p.is_file()]
    if missing:
        raise FileNotFoundError(
            "Release inputs are missing. Build the binaries with `cmake --build build` "
            "and restore the other files from the repository.\n" + "\n".join(f"  {p}" for p in missing)
        )
    stb_license = stb_license_text(stb_header)

    out_dir.mkdir(parents=True, exist_ok=True)
    root_prefix = f"DepthXR-{version}-win64"
    zip_path = out_dir / f"{root_prefix}.zip"

    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for src, name in files:
            # cmd.exe needs CRLF in batch files, whatever line endings the checkout has.
            if src.suffix.lower() == ".bat":
                zf.writestr(f"{root_prefix}/{name}", with_crlf(src.read_bytes()))
            else:
                zf.write(src, f"{root_prefix}/{name}")
        zf.writestr(f"{root_prefix}/licenses/stb/LICENSE.txt", stb_license)

    print(f"[OK] Packaged {zip_path} ({zip_path.stat().st_size / 1024:.1f} KB)")
    return zip_path


def main() -> int:
    parser = argparse.ArgumentParser(description="Package portable DepthXR Windows x64 release ZIP")
    parser.add_argument("--version", help="Release tag for the archive name. Defaults to v plus the contents of VERSION.")
    parser.add_argument("--out-dir", default="dist", help="Output directory")
    args = parser.parse_args()
    try:
        package_release(args.version or f"v{read_version()}", Path(args.out_dir))
    except (OSError, ValueError) as e:
        print(f"[ERROR] {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
