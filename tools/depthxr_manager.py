#!/usr/bin/env python3
"""
DepthXR Manager - One-Click Installer, Uninstaller & PICO Space Pro Host Launcher.
Supports both CLI automation and a zero-dependency Tkinter GUI.

Usage (CLI):
  python depthxr_manager.py scan
  python depthxr_manager.py install "C:\\Path\\To\\Game.exe" [--proxy dxgi.dll] [--allow-anticheat]
  python depthxr_manager.py uninstall "C:\\Path\\To\\Game.exe"
  python depthxr_manager.py host [--backend pico_space_pro]
  python depthxr_manager.py gui
"""

import argparse
import filecmp
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from collections import deque
from itertools import islice
from pathlib import Path
from typing import Dict, List, Optional

REPO_ROOT = Path(__file__).resolve().parent.parent
BIN_DIR = REPO_ROOT / "build" / "bin"
PRESETS_DIR = REPO_ROOT / "presets"
CACHE_DIR = Path(os.environ.get("LOCALAPPDATA", str(Path.home()))) / "DepthXR" / "cache"

RESHADE_VERSION = "6.8.0"
RESHADE_SETUP_NAME = f"ReShade_Setup_{RESHADE_VERSION}_Addon.exe"
RESHADE_ADDON_URL = f"https://reshade.me/downloads/{RESHADE_SETUP_NAME}"
MANIFEST_NAME = ".depthxr_manifest.json"
SETTINGS_NAME = "DepthXR.json"
CONFIG_FILES = ("ReShade.ini", SETTINGS_NAME)
BACKUP_SUFFIX = ".depthxr_backup"

STEAM_FALLBACK_ROOTS = [
    Path(r"C:\Program Files (x86)\Steam"),
    Path(r"C:\Program Files\Steam"),
]

ANTICHEAT_MARKERS = [
    "AntiCheatExpert",
    "EasyAntiCheat",
    "start_protected_game",
    "EAAntiCheat",
    "BattlEye",
    "BEService",
    "vgk.sys",
    "FACEIT",
    "mhyprot",
    "HoYoKProtect",
    "GameGuard",
    "XIGNCODE",
    "PunkBuster",
]

# Limits of the anti-cheat scan below a game's root folder.
ANTICHEAT_SCAN_DEPTH = 3
ANTICHEAT_SCAN_ENTRIES = 10000
ANTICHEAT_SCAN_ENTRIES_PER_DIR = 1000
GAME_ROOT_MAX_CLIMB = 3
BINARY_DIR_NAMES = ("binaries", "bin", "bin64", "win64", "x64")


class UninstallError(RuntimeError):
    """Installed files could not be removed. The manifest still lists them."""


def read_version() -> str:
    """DepthXR version from the VERSION file, or an empty string when the file is missing."""
    try:
        words = (REPO_ROOT / "VERSION").read_text(encoding="utf-8-sig").split()
    except (OSError, ValueError):
        return ""
    return words[0] if words else ""


def user_agent() -> str:
    version = read_version()
    return f"DepthXR-Manager/{version}" if version else "DepthXR-Manager"


def gui_heading() -> str:
    version = read_version()
    product = f"DepthXR v{version}" if version else "DepthXR"
    return f"{product}  |  Zero-Copy Stereo 3D -> PICO Space Pro (OpenXR)"


def is_pe_x64(exe_path: Path) -> bool:
    try:
        with open(exe_path, "rb") as f:
            data = f.read(4096)
        if len(data) < 0x40 or data[:2] != b"MZ":
            return False
        pe_off = struct.unpack_from("<I", data, 0x3C)[0]
        if pe_off + 6 > len(data):
            with open(exe_path, "rb") as f:
                f.seek(pe_off)
                hdr = f.read(6)
            if len(hdr) < 6 or hdr[:4] != b"PE\x00\x00":
                return False
            machine = struct.unpack_from("<H", hdr, 4)[0]
        else:
            if data[pe_off:pe_off + 4] != b"PE\x00\x00":
                return False
            machine = struct.unpack_from("<H", data, pe_off + 4)[0]
        return machine == 0x8664
    except OSError:
        return False


def find_game_root(game_dir: Path) -> Path:
    """Top folder of the game that game_dir belongs to.

    In a Steam library that is the folder directly under steamapps/common.
    Elsewhere the walk goes up at most GAME_ROOT_MAX_CLIMB levels: through
    binary folders such as Binaries/Win64, then through an Unreal project
    folder that sits next to Engine/. It never reaches a drive root.
    """
    parts = game_dir.parts
    lowered = [p.lower() for p in parts]
    for i in range(len(parts) - 2):
        if lowered[i] == "steamapps" and lowered[i + 1] == "common":
            return Path(*parts[: i + 3])

    root = game_dir
    left_binary_dir = False
    for _ in range(GAME_ROOT_MAX_CLIMB):
        parent = root.parent
        if parent == root or parent.parent == parent:
            break
        if root.name.lower() in BINARY_DIR_NAMES:
            left_binary_dir = True
        elif not (left_binary_dir and (parent / "Engine").is_dir()):
            break
        root = parent
    return root


def detect_anticheat(game_dir: Path) -> List[str]:
    """Anti-cheat markers in the names of files and folders of the game.

    The folders from game_dir up to the game root are read first and in full.
    The rest of the tree below the root follows breadth-first, limited to
    ANTICHEAT_SCAN_DEPTH levels, ANTICHEAT_SCAN_ENTRIES_PER_DIR entries per
    folder and ANTICHEAT_SCAN_ENTRIES entries in total.
    """
    root = find_game_root(game_dir)
    ancestors = [game_dir, *game_dir.parents]
    if root not in ancestors:
        root = game_dir
    max_depth = 0 if root.parent == root else ANTICHEAT_SCAN_DEPTH
    markers = [(marker, marker.lower()) for marker in ANTICHEAT_MARKERS]
    found: List[str] = []

    queue = deque((directory, True) for directory in ancestors[: ancestors.index(root) + 1])
    seen = set()
    budget = ANTICHEAT_SCAN_ENTRIES

    while queue and budget > 0:
        directory, on_chain = queue.popleft()
        key = os.path.normcase(str(directory))
        if key in seen:
            continue
        seen.add(key)
        depth = len(directory.parts) - len(root.parts)
        allowance = budget if on_chain else min(budget, ANTICHEAT_SCAN_ENTRIES_PER_DIR)
        try:
            with os.scandir(directory) as entries:
                for entry in islice(entries, allowance):
                    budget -= 1
                    lname = entry.name.lower()
                    for marker, needle in markers:
                        if needle in lname and marker not in found:
                            found.append(marker)
                    if depth < max_depth and entry.is_dir(follow_symlinks=False):
                        queue.append((Path(entry.path), False))
        except OSError:
            pass
    return found


def find_built_binary(name: str) -> Path:
    candidates = [
        BIN_DIR / name,
        REPO_ROOT / "bin" / name,
        REPO_ROOT / name,
    ]
    for c in candidates:
        if c.exists():
            return c
    raise FileNotFoundError(
        f"Could not locate {name}. Build DepthXR first via CMake (`cmake --build build`)."
    )


def extract_reshade64_from_setup(setup_exe: Path, out_dll: Path) -> bool:
    """ReShade_Setup_*_Addon.exe is a self-extracting ZIP archive containing ReShade64.dll.

    The DLL is written to a temporary file and renamed, so out_dll is either complete or absent.
    """
    try:
        with zipfile.ZipFile(setup_exe, "r") as zf:
            for member in zf.namelist():
                if Path(member).name.lower() == "reshade64.dll":
                    out_dll.parent.mkdir(parents=True, exist_ok=True)
                    fd, tmp_name = tempfile.mkstemp(dir=out_dll.parent, prefix=out_dll.name + ".", suffix=".tmp")
                    try:
                        with os.fdopen(fd, "wb") as dst, zf.open(member) as src:
                            shutil.copyfileobj(src, dst)
                        os.replace(tmp_name, out_dll)
                    finally:
                        Path(tmp_name).unlink(missing_ok=True)
                    return True
    except (zipfile.BadZipFile, OSError):
        pass
    return False


def reshade_cache_path() -> Path:
    return CACHE_DIR / f"ReShade64_Addon_{RESHADE_VERSION}.dll"


def find_downloaded_reshade_setups() -> List[Path]:
    """Add-on installers of the pinned ReShade version in the user's Downloads folder."""
    downloads = Path.home() / "Downloads"
    if not downloads.is_dir():
        return []
    pinned = re.compile(rf"(?<![0-9.]){re.escape(RESHADE_VERSION)}(?!\.?[0-9])")
    matches = [f for f in downloads.glob("*ReShade*Addon*.exe") if pinned.search(f.name)]
    return sorted(matches, key=lambda f: (f.name != RESHADE_SETUP_NAME, f.name.lower()))


def ensure_reshade64_dll() -> Path:
    cached = reshade_cache_path()
    if cached.is_file():
        return cached

    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    setup_dest = CACHE_DIR / RESHADE_SETUP_NAME

    for setup in [setup_dest, *find_downloaded_reshade_setups()]:
        if setup.is_file() and extract_reshade64_from_setup(setup, cached):
            return cached

    print(f"[DepthXR] Downloading official ReShade {RESHADE_VERSION} Add-on setup to {setup_dest} ...")
    req = urllib.request.Request(RESHADE_ADDON_URL, headers={"User-Agent": user_agent()})
    with urllib.request.urlopen(req, timeout=60) as r, open(setup_dest, "wb") as dst:
        shutil.copyfileobj(r, dst)

    if not extract_reshade64_from_setup(setup_dest, cached):
        raise RuntimeError("Failed to extract ReShade64.dll from downloaded ReShade Add-on setup.")
    return cached


def write_minimal_reshade_ini(game_dir: Path) -> bool:
    ini_path = game_dir / "ReShade.ini"
    if ini_path.exists():
        return False
    ini_content = (
        "[ADDON]\n"
        "DisabledAddons=\n\n"
        "[GENERAL]\n"
        "NoDebugInfo=1\n"
        "PerformanceMode=0\n"
        "SkipLoadingDisabledEffects=1\n\n"
        "[INPUT]\n"
        "KeyOverlay=36,0,0,0\n\n"
        "[OVERLAY]\n"
        "ShowFPS=0\n"
        "TutorialProgress=4\n"
    )
    ini_path.write_text(ini_content, encoding="utf-8")
    return True


def register_host_path_in_registry(host_exe: Path) -> None:
    try:
        import winreg
        with winreg.CreateKey(winreg.HKEY_CURRENT_USER, r"Software\DepthXR") as key:
            winreg.SetValueEx(key, "HostPath", 0, winreg.REG_SZ, str(host_exe.resolve()))
    except Exception:
        pass


def _same_bytes(a: Path, b: Path) -> bool:
    try:
        filecmp.clear_cache()
        return filecmp.cmp(a, b, shallow=False)
    except OSError:
        return False


def _is_cached_reshade(path: Path) -> bool:
    """True when path has the bytes of a ReShade runtime in the cache.

    The cache can also hold runtimes of other versions and the ReShade64_Addon.dll
    without a version in its name that DepthXR stored up to 1.0.2.
    """
    return any(_same_bytes(path, dll) for dll in CACHE_DIR.glob("ReShade64_Addon*.dll"))


def install_to_game(
    exe_path: Path,
    proxy_name: str = "dxgi.dll",
    allow_anticheat: bool = False,
) -> Dict:
    exe_path = exe_path.resolve()
    if not exe_path.is_file():
        raise FileNotFoundError(f"Game executable not found: {exe_path}")
    if not is_pe_x64(exe_path):
        raise RuntimeError(f"{exe_path.name} is not a 64-bit (x64) executable. DepthXR requires x64 DX11/DX12 games.")

    game_dir = exe_path.parent
    ac = detect_anticheat(game_dir)
    if ac and not allow_anticheat:
        raise RuntimeError(
            f"Kernel anti-cheat detected ({', '.join(ac)}) for {exe_path.name}! "
            "Refusing to inject DLLs to protect your account. Pass --allow-anticheat ONLY if you understand the risk."
        )

    addon_src = find_built_binary("DepthXR.addon64")
    reshade_dll = ensure_reshade64_dll()

    manifest_path = game_dir / MANIFEST_NAME
    manifest = {
        "game_exe": str(exe_path),
        "proxy_dll": proxy_name,
        "installed_files": [],
        "backed_up_files": {},
    }
    settings_installed_before = False
    if manifest_path.exists():
        previous = json.loads(manifest_path.read_text(encoding="utf-8"))
        settings_installed_before = SETTINGS_NAME in previous.get("installed_files", [])
        uninstall_from_game(exe_path, keep_settings=True)

    # A proxy or backup with the bytes of a cached ReShade runtime is a leftover of an earlier
    # DepthXR install, not a game file. Recording it as the original would make every
    # uninstall put ReShade back.
    proxy_dst = game_dir / proxy_name
    bak = game_dir / f"{proxy_name}{BACKUP_SUFFIX}"
    proxy_is_leftover = proxy_dst.exists() and _is_cached_reshade(proxy_dst)
    if bak.exists() and _is_cached_reshade(bak):
        bak.unlink()
    if proxy_dst.exists() and not proxy_is_leftover:
        shutil.copy2(proxy_dst, bak)
    if bak.exists():
        manifest["backed_up_files"][proxy_name] = bak.name
    if not _same_bytes(proxy_dst, reshade_dll):
        shutil.copy2(reshade_dll, proxy_dst)
    manifest["installed_files"].append(proxy_name)

    addon_dst = game_dir / "DepthXR.addon64"
    shutil.copy2(addon_src, addon_dst)
    manifest["installed_files"].append("DepthXR.addon64")

    if write_minimal_reshade_ini(game_dir):
        manifest["installed_files"].append("ReShade.ini")

    host_exe = None
    try:
        host_exe = find_built_binary("DepthXRHost.exe")
        register_host_path_in_registry(host_exe)
    except Exception:
        pass

    cfg_dst = game_dir / SETTINGS_NAME
    if cfg_dst.exists():
        if settings_installed_before:
            manifest["installed_files"].append(SETTINGS_NAME)
    else:
        preset_candidates = [
            PRESETS_DIR / f"{exe_path.stem}.json",
            PRESETS_DIR / "default_unity_dx11.json",
        ]
        for pc in preset_candidates:
            if pc.exists():
                shutil.copy2(pc, cfg_dst)
                manifest["installed_files"].append(SETTINGS_NAME)
                break
    if cfg_dst.exists():
        try:
            cfg = json.loads(cfg_dst.read_text(encoding="utf-8-sig"))
            if not isinstance(cfg, dict):
                raise ValueError("the file does not hold a JSON object")
            cfg.setdefault("auto_launch_host", True)
            if host_exe is not None:
                cfg["host_exe_path"] = str(host_exe.resolve())
            cfg_dst.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
        except (OSError, ValueError) as e:
            print(f"[DepthXR] Warning. Could not update {cfg_dst} ({e}).", file=sys.stderr)

    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    return manifest


def uninstall_from_game(exe_path: Path, keep_settings: bool = False) -> bool:
    """Remove the files listed in the manifest and restore backed-up game files.

    Raises UninstallError when a file cannot be removed, which is what happens while
    the game is running. The manifest then keeps every file that is still in place.
    With keep_settings the DepthXR.json of the game stays, for an install over an
    existing install.
    """
    game_dir = exe_path.resolve().parent if exe_path.is_file() else exe_path.resolve()
    manifest_path = game_dir / MANIFEST_NAME
    if not manifest_path.exists():
        return False

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    installed = list(manifest.get("installed_files", []))
    backed_up = dict(manifest.get("backed_up_files", {}))
    removed: List[str] = []
    locked: List[str] = []

    def remove(rel: str) -> None:
        target = game_dir / rel
        bak = game_dir / backed_up[rel] if rel in backed_up else None
        try:
            # A backup equal to the file DepthXR installed or to a cached ReShade runtime is
            # ReShade itself, which an older manager recorded as the game's original.
            restore = (
                bak is not None
                and bak.exists()
                and not (_same_bytes(bak, target) or _is_cached_reshade(bak))
            )
            target.unlink(missing_ok=True)
            if restore:
                os.replace(bak, target)
            elif bak is not None:
                bak.unlink(missing_ok=True)
        except OSError:
            locked.append(rel)
        else:
            removed.append(rel)

    # The DLLs come first. A running game keeps them open, and then the config files stay too.
    for rel in installed:
        if rel not in CONFIG_FILES:
            remove(rel)
    if not locked:
        for rel in installed:
            if rel in CONFIG_FILES and not (keep_settings and rel == SETTINGS_NAME):
                remove(rel)

    if locked:
        manifest["installed_files"] = [rel for rel in installed if rel not in removed]
        manifest["backed_up_files"] = {rel: name for rel, name in backed_up.items() if rel not in removed}
        manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
        raise UninstallError(
            f"Could not remove {', '.join(locked)} from {game_dir}. "
            "Close the game and try again."
        )

    if "ReShade.ini" in installed:
        for extra in ("ReShade.log", "ReShade.log1"):
            try:
                (game_dir / extra).unlink(missing_ok=True)
            except OSError:
                pass

    manifest_path.unlink(missing_ok=True)
    return True


def _unique_paths(paths: List[Path]) -> List[Path]:
    """Drop paths that name the same folder with other slashes or letter case."""
    seen = set()
    unique = []
    for p in paths:
        key = os.path.normcase(os.path.normpath(str(p)))
        if key not in seen:
            seen.add(key)
            unique.append(p)
    return unique


def steam_path_from_registry() -> Optional[Path]:
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as key:
            value, _ = winreg.QueryValueEx(key, "SteamPath")
    except (ImportError, OSError):
        return None
    return Path(value) if isinstance(value, str) and value.strip() else None


def steam_roots() -> List[Path]:
    registry_root = steam_path_from_registry()
    roots = [registry_root] if registry_root else []
    return _unique_paths(roots + list(STEAM_FALLBACK_ROOTS))


def scan_steam_games() -> List[Dict]:
    results = []
    lib_paths = []
    for sr in steam_roots():
        vdf = sr / "steamapps" / "libraryfolders.vdf"
        if vdf.exists():
            text = vdf.read_text(encoding="utf-8", errors="ignore")
            for m in re.finditer(r'"path"\s+"([^"]+)"', text):
                lp = Path(m.group(1).replace("\\\\", "\\")) / "steamapps" / "common"
                if lp.exists():
                    lib_paths.append(lp)
        elif (sr / "steamapps" / "common").exists():
            lib_paths.append(sr / "steamapps" / "common")
    lib_paths = _unique_paths(lib_paths)

    seen_exes = set()
    skip_pat = re.compile(r"(crash|unins|setup|redist|webengine|helper|updater|launcher|qt|bug|report|cleanup|activation|touchup|overlay|ffmpeg|vc_redist)", re.I)

    for common_dir in lib_paths:
        for game_folder in sorted(common_dir.iterdir()):
            if not game_folder.is_dir():
                continue
            best_exe: Optional[Path] = None
            best_score = -1
            for root, dirs, files in os.walk(game_folder):
                depth = len(Path(root).relative_to(game_folder).parts)
                if depth > 4:
                    dirs[:] = []
                    continue
                for fn in files:
                    if not fn.lower().endswith(".exe") or skip_pat.search(fn):
                        continue
                    fp = Path(root) / fn
                    if not is_pe_x64(fp):
                        continue
                    score = fp.stat().st_size
                    if game_folder.name.lower().replace(" ", "") in fn.lower().replace(" ", ""):
                        score += 500_000_000
                    if fn.lower().endswith("-win64-shipping.exe"):
                        score += 800_000_000  # Always prefer real UE4/UE5 shipping binary over root bootstrapper
                    if any(tag in fn.lower() for tag in ("_trial", "trial.exe", "benchmark")):
                        score -= 400_000_000
                    if score > best_score:
                        best_score = score
                        best_exe = fp
            if best_exe and str(best_exe) not in seen_exes:
                seen_exes.add(str(best_exe))
                ac = detect_anticheat(best_exe.parent)
                installed = (best_exe.parent / MANIFEST_NAME).exists()
                results.append({
                    "name": game_folder.name,
                    "exe": str(best_exe),
                    "anticheat": ac,
                    "installed": installed,
                })
    return results


def launch_host(backend: str = "pico_space_pro"):
    host_exe = find_built_binary("DepthXRHost.exe")
    register_host_path_in_registry(host_exe)
    cmd = [str(host_exe), "--backend", backend, "--floating-window"]
    print(f"[DepthXR] Launching: {' '.join(cmd)}")
    subprocess.run(cmd)


def run_gui():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    root = tk.Tk()
    root.title("DepthXR Manager - PICO Space Pro 3D Stereo Bridge")
    root.geometry("820x540")

    top = ttk.Frame(root, padding=10)
    top.pack(fill=tk.X)

    status_var = tk.StringVar(value="Ready. Select a 64-bit DX11/DX12 game to install DepthXR.")
    ttk.Label(top, text=gui_heading(), font=("Segoe UI", 12, "bold")).pack(anchor=tk.W)
    ttk.Label(top, textvariable=status_var).pack(anchor=tk.W, pady=(4, 0))

    cols = ("game", "status", "safety", "exe")
    tree = ttk.Treeview(root, columns=cols, show="headings", height=16)
    tree.heading("game", text="Game")
    tree.heading("status", text="DepthXR")
    tree.heading("safety", text="Anti-Cheat Check")
    tree.heading("exe", text="Executable")
    tree.column("game", width=180)
    tree.column("status", width=100)
    tree.column("safety", width=140)
    tree.column("exe", width=360)
    tree.pack(fill=tk.BOTH, expand=True, padx=10, pady=6)

    def refresh():
        for row in tree.get_children():
            tree.delete(row)
        games = scan_steam_games()
        for g in games:
            st = "Installed" if g["installed"] else "Not Installed"
            safe = f"WARN: {','.join(g['anticheat'])}" if g["anticheat"] else "Clean (Safe)"
            tree.insert("", tk.END, values=(g["name"], st, safe, g["exe"]))
        status_var.set(f"Found {len(games)} 64-bit Steam games.")

    def selected_exe() -> Optional[Path]:
        sel = tree.selection()
        if not sel:
            return None
        vals = tree.item(sel[0], "values")
        return Path(vals[3])

    def on_install():
        exe = selected_exe()
        if not exe:
            p = filedialog.askopenfilename(title="Select 64-bit Game Executable", filetypes=[("Executable", "*.exe")])
            if not p:
                return
            exe = Path(p)
        try:
            install_to_game(exe)
            status_var.set(f"Installed DepthXR into {exe.parent}")
            refresh()
            messagebox.showinfo(
                "DepthXR",
                f"Installed successfully into:\n{exe.parent}\n\n"
                "Just launch the game directly. DepthXR automatically starts the PICO Space Pro 3D bridge "
                "(no extra window or UAC click needed)!\n\n"
                "Hotkeys: PageUp/PageDown (Size) | Ctrl+Up/Down (Height) | F11 (Recenter) | Home (Menu)",
            )
        except Exception as e:
            messagebox.showerror("DepthXR Install Error", str(e))

    def on_uninstall():
        exe = selected_exe()
        if not exe:
            p = filedialog.askopenfilename(title="Select Game Executable to Uninstall", filetypes=[("Executable", "*.exe")])
            if not p:
                return
            exe = Path(p)
        try:
            removed = uninstall_from_game(exe)
        except Exception as e:
            status_var.set(f"DepthXR is still installed in {exe.parent}")
            messagebox.showerror("DepthXR Uninstall Error", str(e))
            return
        if removed:
            status_var.set(f"Uninstalled DepthXR from {exe.parent}")
            refresh()
            messagebox.showinfo("DepthXR", f"Cleanly uninstalled DepthXR from:\n{exe.parent}")
        else:
            messagebox.showinfo("DepthXR", "DepthXR is not installed in that game folder.")

    def on_start_host():
        try:
            host_exe = find_built_binary("DepthXRHost.exe")
            register_host_path_in_registry(host_exe)
            subprocess.Popen(
                [str(host_exe), "--backend", "pico_space_pro", "--floating-window"],
                creationflags=subprocess.CREATE_NEW_CONSOLE,
            )
            status_var.set("Launched DepthXRHost.exe (PICO Space Pro OpenXR backend).")
        except Exception as e:
            messagebox.showerror("DepthXR Host Error", str(e))

    btns = ttk.Frame(root, padding=10)
    btns.pack(fill=tk.X)
    ttk.Button(btns, text="Rescan Steam Games", command=refresh).pack(side=tk.LEFT, padx=4)
    ttk.Button(btns, text="Install DepthXR to Selected / Browse...", command=on_install).pack(side=tk.LEFT, padx=4)
    ttk.Button(btns, text="Uninstall Selected", command=on_uninstall).pack(side=tk.LEFT, padx=4)
    ttk.Button(btns, text="Launch PICO Space Pro Host", command=on_start_host).pack(side=tk.RIGHT, padx=4)

    refresh()
    root.mainloop()


def main():
    parser = argparse.ArgumentParser(description="DepthXR One-Click Installer & Host Manager")
    sub = parser.add_subparsers(dest="cmd")

    sub.add_parser("scan", help="Scan installed 64-bit Steam games")

    p_inst = sub.add_parser("install", help="Install DepthXR + ReShade Add-on into a game directory")
    p_inst.add_argument("exe", type=Path, help="Path to 64-bit game executable")
    p_inst.add_argument("--proxy", default="dxgi.dll", help="Proxy DLL filename (default: dxgi.dll)")
    p_inst.add_argument("--allow-anticheat", action="store_true", help="Override anti-cheat safety check")

    p_un = sub.add_parser("uninstall", help="Cleanly uninstall DepthXR from a game directory")
    p_un.add_argument("exe", type=Path, help="Path to game executable or directory")

    p_host = sub.add_parser("host", help="Launch DepthXRHost.exe")
    p_host.add_argument("--backend", default="pico_space_pro")

    sub.add_parser("gui", help="Launch graphical manager UI")

    args = parser.parse_args()
    if args.cmd == "scan":
        games = scan_steam_games()
        print(f"Discovered {len(games)} 64-bit Steam games:")
        for g in games:
            tag = "[INSTALLED]" if g["installed"] else "[         ]"
            ac = f" [ANTI-CHEAT: {','.join(g['anticheat'])}]" if g["anticheat"] else ""
            print(f"  {tag} {g['name']:<28} {g['exe']}{ac}")
    elif args.cmd == "install":
        try:
            m = install_to_game(args.exe, proxy_name=args.proxy, allow_anticheat=args.allow_anticheat)
            print(f"[OK] Installed DepthXR ({m['proxy_dll']} + DepthXR.addon64) for {m['game_exe']}")
        except Exception as e:
            print(f"[ERROR] {e}", file=sys.stderr)
            sys.exit(1)
    elif args.cmd == "uninstall":
        try:
            ok = uninstall_from_game(args.exe)
        except Exception as e:
            print(f"[ERROR] {e}", file=sys.stderr)
            sys.exit(1)
        print("[OK] Uninstalled DepthXR cleanly." if ok else "[INFO] No DepthXR manifest found.")
    elif args.cmd == "host":
        launch_host(args.backend)
    else:
        run_gui()


if __name__ == "__main__":
    main()
