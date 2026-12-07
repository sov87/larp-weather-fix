"""Fetch third-party build dependencies for larp-weather-fix.addon64:
- ReShade v6.8.0 add-on API headers (BSD-3-Clause)
- Dear ImGui v1.92.5-docking headers (MIT)
- MinHook v1.3.3 sources (BSD-2-Clause)
"""

import json
import os
import urllib.request

BASE = os.path.dirname(os.path.abspath(__file__))
RESHADE_INC = os.path.join(BASE, "include", "reshade")
IMGUI_INC = os.path.join(BASE, "include", "imgui")
MINHOOK_DIR = os.path.join(BASE, "third_party", "minhook")

for d in (
    RESHADE_INC,
    IMGUI_INC,
    os.path.join(MINHOOK_DIR, "include"),
    os.path.join(MINHOOK_DIR, "src", "hde"),
):
    os.makedirs(d, exist_ok=True)


def fetch_json(url: str):
    req = urllib.request.Request(url, headers={"User-Agent": "larp-weather-fix-fetch"})
    with urllib.request.urlopen(req, timeout=30) as r:
        return json.loads(r.read())


def download(url: str, dst: str):
    req = urllib.request.Request(url, headers={"User-Agent": "larp-weather-fix-fetch"})
    with urllib.request.urlopen(req, timeout=30) as r, open(dst, "wb") as f:
        f.write(r.read())


print("1/3 Fetching ReShade v6.8.0 headers...")
for item in fetch_json("https://api.github.com/repos/crosire/reshade/contents/include?ref=v6.8.0"):
    if item["type"] == "file" and item["name"].endswith(".hpp"):
        download(item["download_url"], os.path.join(RESHADE_INC, item["name"]))
        print("  +", item["name"])

print("2/3 Fetching Dear ImGui v1.92.5-docking headers...")
for fname in ("imgui.h", "imconfig.h"):
    url = f"https://raw.githubusercontent.com/ocornut/imgui/v1.92.5-docking/{fname}"
    download(url, os.path.join(IMGUI_INC, fname))
    print("  +", fname)

print("3/3 Fetching MinHook v1.3.3 sources...")
minhook_files = [
    "LICENSE.txt",
    "include/MinHook.h",
    "src/buffer.c",
    "src/buffer.h",
    "src/hook.c",
    "src/trampoline.c",
    "src/trampoline.h",
    "src/hde/hde64.c",
    "src/hde/hde64.h",
    "src/hde/pstdint.h",
    "src/hde/table64.h",
]
for rel in minhook_files:
    url = f"https://raw.githubusercontent.com/TsudaKageyu/minhook/v1.3.3/{rel}"
    download(url, os.path.join(MINHOOK_DIR, *rel.split("/")))
    print("  +", rel)

print("Done. Run build.cmd to compile larp-weather-fix.addon64.")
