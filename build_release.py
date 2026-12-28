import os
import zipfile

ROOT = os.path.dirname(os.path.abspath(__file__))
VERSION = "v1.0.2"
OUT_ZIP = os.path.join(ROOT, "release", f"SkyrimFastStart_{VERSION}.zip")

FILES = [
    (os.path.join(ROOT, "build", "SkyrimFastStart.dll"), "SKSE/Plugins/SkyrimFastStart.dll"),
    (os.path.join(ROOT, "config", "SkyrimFastStart_preload.txt"), "SKSE/Plugins/SkyrimFastStart_preload.txt"),
    (os.path.join(ROOT, "config", "SkyrimFastStart.ini"), "SKSE/Plugins/SkyrimFastStart.ini"),
    (os.path.join(ROOT, "README.md"), "SkyrimFastStart_README.md"),
    (os.path.join(ROOT, "README_zh.md"), "SkyrimFastStart_README_zh.md"),
    (os.path.join(ROOT, "LICENSE"), "SkyrimFastStart_LICENSE.txt"),
]

os.makedirs(os.path.dirname(OUT_ZIP), exist_ok=True)
with zipfile.ZipFile(OUT_ZIP, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
    for src, arcname in FILES:
        if not os.path.isfile(src):
            raise FileNotFoundError(f"Missing release file: {src}")
        zf.write(src, arcname)

print(f"Created release package: {OUT_ZIP} ({os.path.getsize(OUT_ZIP)} bytes)")
with zipfile.ZipFile(OUT_ZIP, "r") as zf:
    for info in zf.infolist():
        print(f"  {info.filename:45s} {info.file_size:>8d} B")
