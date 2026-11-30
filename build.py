"""Builds SHFFL and packs SHFFL.zip (Mods/Plugins/SHFFL inside), then prints its SHA-256.

    python build.py                    # build/ then dist/SHFFL.zip
    python build.py --cmake <cmake>    # a CMake that is not on PATH
    python build.py --refusal-tests    # also two test plugins the game must refuse (dist/refusal-*/)

Needs Visual Studio 2022 (x64) and CMake 3.20 or later.
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
FILES = ("mu_media.dll", "MeleeUnlockedMedia.exe", "MeleeUnlockedStream.exe")
NORMAL = 0x08000000   # no console window; normal priority


def run(cmd):
    print(">", " ".join(str(c) for c in cmd), flush=True)
    r = subprocess.run([str(c) for c in cmd], cwd=ROOT, creationflags=NORMAL if sys.platform == "win32" else 0)
    if r.returncode:
        sys.exit(r.returncode)


def build(cmake, out, extra=(), targets=("mu_media", "MeleeUnlockedMedia", "MeleeUnlockedStream", "port_media_sync_test", "port_stream_wire_test")):
    run([cmake, "-S", ROOT, "-B", out, "-G", "Visual Studio 17 2022", "-A", "x64", *extra])
    run([cmake, "--build", out, "--config", "Release", "--target", *targets, "--", "-m:2", "-nologo", "-v:m"])
    return out / "Release"


def pack(rel, zip_path):
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as z:
        for name in FILES + ("LICENSE", "README.md"):
            src = rel / name if name in FILES else ROOT / name
            info = zipfile.ZipInfo("Mods/Plugins/SHFFL/" + name, date_time=(2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            z.writestr(info, src.read_bytes())
    return hashlib.sha256(zip_path.read_bytes()).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmake", default=shutil.which("cmake") or "cmake")
    ap.add_argument("--out", type=Path, default=ROOT / "build")
    ap.add_argument("--refusal-tests", action="store_true")
    a = ap.parse_args()
    rel = build(a.cmake, a.out)
    run([rel / "port_media_sync_test.exe"])
    run([rel / "port_stream_wire_test.exe"])
    zip_path = ROOT / "dist" / "SHFFL.zip"
    sha = pack(rel, zip_path)
    print(f"{zip_path.name}: {zip_path.stat().st_size} bytes, SHA-256 {sha}")
    if a.refusal_tests:
        for name, flag in (("api", "-DMU_MEDIA_TEST_API=2"), ("imgui", "-DMU_MEDIA_TEST_IMGUI=1.0.0")):
            r = build(a.cmake, a.out.parent / f"{a.out.name}-refusal-{name}", [flag], ("mu_media",))
            d = ROOT / "dist" / f"refusal-{name}" / "Mods" / "Plugins" / "SHFFL"
            d.mkdir(parents=True, exist_ok=True)
            shutil.copy2(r / "mu_media.dll", d / "mu_media.dll")
            shutil.copy2(rel / "MeleeUnlockedMedia.exe", d / "MeleeUnlockedMedia.exe")
            shutil.copy2(rel / "MeleeUnlockedStream.exe", d / "MeleeUnlockedStream.exe")
            print(f"refusal test plugin ({name}): {d}")


if __name__ == "__main__":
    main()
