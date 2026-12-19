#!/usr/bin/env python3
"""
DepthXR Manager - One-Click Installer, Uninstaller & PICO Space Pro Host Launcher.
Supports both CLI automation and a zero-dependency Tkinter GUI.

Usage (CLI):
  python depthxr_manager.py scan
  python depthxr_manager.py install "C:\\Path\\To\\Game.exe" [--proxy dxgi.dll] [--allow-anticheat]
  python depthxr_manager.py uninstall "C:\\Path\\To\\Game.exe"
  python depthxr_manager.py host [--backend pico_space_pro] [--flat-screen]
  python depthxr_manager.py gui
"""

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import urllib.request
import zipfile
from pathlib import Path
from typing import Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
BIN_DIR = REPO_ROOT / "build" / "bin"
PRESETS_DIR = REPO_ROOT / "presets"
CACHE_DIR = Path(os.environ.get("LOCALAPPDATA", str(Path.home()))) / "DepthXR" / "cache"

RESHADE_ADDON_URL = "https://reshade.me/downloads/ReShade_Setup_6.8.0_Addon.exe"
MANIFEST_NAME = ".depthxr_manifest.json"

ANTICHEAT_MARKERS = [
    "AntiCheatExpert",
    "EasyAntiCheat",
    "BattlEye",
    "BEService",
    "vgk.sys",
    "FACEIT",
    "mhyprot",
    "HoYoKProtect",
]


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


def detect_anticheat(game_dir: Path) -> List[str]:
    found = []
    check_dirs = [game_dir]
    if game_dir.parent.exists():
        check_dirs.append(game_dir.parent)
    if game_dir.parent.parent.exists() and game_dir.name.lower() in ("win64", "bin64", "x64"):
        check_dirs.append(game_dir.parent.parent)

    seen = set()
    for base in check_dirs:
        try:
            for item in base.iterdir():
                lname = item.name.lower()
                for marker in ANTICHEAT_MARKERS:
                    if marker.lower() in lname and marker not in seen:
                        seen.add(marker)
                        found.append(marker)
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
    """ReShade_Setup_*_Addon.exe is a self-extracting ZIP archive containing ReShade64.dll."""
    try:
        with zipfile.ZipFile(setup_exe, "r") as zf:
            for member in zf.namelist():
                if Path(member).name.lower() == "reshade64.dll":
                    out_dll.parent.mkdir(parents=True, exist_ok=True)
                    with zf.open(member) as src, open(out_dll, "wb") as dst:
                        shutil.copyfileobj(src, dst)
                    return True
    except (zipfile.BadZipFile, OSError):
        pass
    return False


def ensure_reshade64_dll() -> Path:
    cached = CACHE_DIR / "ReShade64_Addon.dll"
    if cached.exists() and cached.stat().st_size > 1_000_000:
        return cached

    CACHE_DIR.mkdir(parents=True, exist_ok=True)

    # Check local setup caches first (avoid re-downloading if user already has ReShade Add-on setup)
    local_setups = [
        CACHE_DIR / "ReShade_Setup_6.8.0_Addon.exe",
        Path.home() / "Downloads",
    ]
    for p in local_setups:
        if p.is_file() and extract_reshade64_from_setup(p, cached):
            return cached
        elif p.is_dir():
            for f in sorted(p.glob("*ReShade*Addon*.exe"), reverse=True):
                if extract_reshade64_from_setup(f, cached):
                    return cached

    # Download official ReShade Add-on setup from reshade.me
    setup_dest = CACHE_DIR / "ReShade_Setup_6.8.0_Addon.exe"
    print(f"[DepthXR] Downloading official ReShade 6.8.0 Add-on setup to {setup_dest} ...")
    req = urllib.request.Request(RESHADE_ADDON_URL, headers={"User-Agent": "DepthXR-Manager/1.0"})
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
    if manifest_path.exists():
        # Clean previous install before reinstalling cleanly
        uninstall_from_game(exe_path)

    # 1. Install ReShade64 proxy DLL (backing up existing proxy if present)
    proxy_dst = game_dir / proxy_name
    if proxy_dst.exists():
        bak = game_dir / f"{proxy_name}.depthxr_backup"
        shutil.copy2(proxy_dst, bak)
        manifest["backed_up_files"][proxy_name] = bak.name
    shutil.copy2(reshade_dll, proxy_dst)
    manifest["installed_files"].append(proxy_name)

    # 2. Install DepthXR.addon64
    addon_dst = game_dir / "DepthXR.addon64"
    shutil.copy2(addon_src, addon_dst)
    manifest["installed_files"].append("DepthXR.addon64")

    # 3. Create minimal ReShade.ini if absent
    if write_minimal_reshade_ini(game_dir):
        manifest["installed_files"].append("ReShade.ini")

    # 4. Copy matching game preset -> DepthXR.json if absent, and wire zero-click auto-launch
    host_exe = None
    try:
        host_exe = find_built_binary("DepthXRHost.exe")
        register_host_path_in_registry(host_exe)
    except Exception:
        pass

    cfg_dst = game_dir / "DepthXR.json"
    if not cfg_dst.exists():
        preset_candidates = [
            PRESETS_DIR / f"{exe_path.stem}.json",
            PRESETS_DIR / "default_unity_dx11.json",
        ]
        for pc in preset_candidates:
            if pc.exists():
                shutil.copy2(pc, cfg_dst)
                manifest["installed_files"].append("DepthXR.json")
                break
    if cfg_dst.exists():
        try:
            cfg = json.loads(cfg_dst.read_text(encoding="utf-8"))
            cfg.setdefault("auto_launch_host", True)
            if host_exe is not None:
                cfg["host_exe_path"] = str(host_exe.resolve())
            cfg_dst.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
        except Exception:
            pass

    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    return manifest


def uninstall_from_game(exe_path: Path) -> bool:
    game_dir = exe_path.resolve().parent if exe_path.is_file() else exe_path.resolve()
    manifest_path = game_dir / MANIFEST_NAME
    if not manifest_path.exists():
        return False

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    backed_up = manifest.get("backed_up_files", {})

    for rel in manifest.get("installed_files", []):
        target = game_dir / rel
        if target.exists():
            try:
                target.unlink()
            except OSError:
                pass
        if rel in backed_up:
            bak = game_dir / backed_up[rel]
            if bak.exists():
                shutil.move(str(bak), str(target))

    # Also clean ReShade runtime logs only if we installed ReShade
    for extra in ("ReShade.log", "ReShade.log1"):
        ep = game_dir / extra
        if ep.exists() and "ReShade.ini" in manifest.get("installed_files", []):
            try:
                ep.unlink()
            except OSError:
                pass

    manifest_path.unlink(missing_ok=True)
    return True


def scan_steam_games() -> List[Dict]:
    results = []
    steam_roots = [
        Path(r"C:\Program Files (x86)\Steam"),
        Path(r"C:\Program Files\Steam"),
    ]
    lib_paths = []
    for sr in steam_roots:
        vdf = sr / "steamapps" / "libraryfolders.vdf"
        if vdf.exists():
            text = vdf.read_text(encoding="utf-8", errors="ignore")
            for m in re.finditer(r'"path"\s+"([^"]+)"', text):
                lp = Path(m.group(1).replace("\\\\", "\\")) / "steamapps" / "common"
                if lp.exists():
                    lib_paths.append(lp)
        elif (sr / "steamapps" / "common").exists():
            lib_paths.append(sr / "steamapps" / "common")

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


def launch_host(backend: str = "pico_space_pro", flat_screen: bool = False):
    host_exe = find_built_binary("DepthXRHost.exe")
    register_host_path_in_registry(host_exe)
    cmd = [str(host_exe), "--backend", backend, "--floating-window"]
    if flat_screen:
        cmd.append("--flat-screen")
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
    ttk.Label(top, text="DepthXR v1.0.2  |  Zero-Copy Stereo 3D -> PICO Space Pro (OpenXR)", font=("Segoe UI", 12, "bold")).pack(anchor=tk.W)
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

    games_cache: List[Dict] = []

    def refresh():
        nonlocal games_cache
        for row in tree.get_children():
            tree.delete(row)
        games_cache = scan_steam_games()
        for g in games_cache:
            st = "Installed" if g["installed"] else "Not Installed"
            safe = f"WARN: {','.join(g['anticheat'])}" if g["anticheat"] else "Clean (Safe)"
            tree.insert("", tk.END, values=(g["name"], st, safe, g["exe"]))
        status_var.set(f"Found {len(games_cache)} 64-bit Steam games.")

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
                "Just launch the game directly — DepthXR automatically starts the PICO Space Pro 3D bridge "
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
        if uninstall_from_game(exe):
            status_var.set(f"Uninstalled DepthXR from {exe.parent}")
            refresh()
            messagebox.showinfo("DepthXR", f"Cleanly uninstalled DepthXR from:\n{exe.parent}")
        else:
            messagebox.showinfo("DepthXR", "DepthXR is not installed in that game folder.")

    def on_start_host():
        try:
            host_exe = find_built_binary("DepthXRHost.exe")
            subprocess.Popen([str(host_exe), "--backend", "pico_space_pro"], creationflags=subprocess.CREATE_NEW_CONSOLE)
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
    p_host.add_argument("--flat-screen", action="store_true")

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
        ok = uninstall_from_game(args.exe)
        print("[OK] Uninstalled DepthXR cleanly." if ok else "[INFO] No DepthXR manifest found.")
    elif args.cmd == "host":
        launch_host(args.backend, args.flat_screen)
    else:
        run_gui()


if __name__ == "__main__":
    main()
