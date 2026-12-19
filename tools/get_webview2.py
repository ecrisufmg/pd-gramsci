#!/usr/bin/env python3
"""Download the WebView2 SDK that gr.webview and the gr.agent window need on Windows.

Fetches the official NuGet package Microsoft.Web.WebView2 and copies into src/third_party/webview2/
  WebView2.h           header (COM interfaces)
  WebView2Loader.dll   x64 loader, shipped next to webview_host.exe and gr_agent_host.exe
  LICENSE.txt          licence of the SDK

Usage: python tools/get_webview2.py [version]     (default: 1.0.2903.40; "latest" asks nuget.org)
"""
import io
import json
import shutil
import sys
import urllib.request
import zipfile
from pathlib import Path

DEFAULT_VERSION = "1.0.2903.40"
ID = "microsoft.web.webview2"
DEST = Path(__file__).resolve().parent.parent / "src" / "third_party" / "webview2"


def get(url):
    with urllib.request.urlopen(url, timeout=120) as r:
        return r.read()


def main():
    version = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_VERSION
    if version == "latest":
        index = json.loads(get(f"https://api.nuget.org/v3-flatcontainer/{ID}/index.json"))
        version = [v for v in index["versions"] if "-" not in v][-1]
    print(f"Microsoft.Web.WebView2 {version}")
    pkg = zipfile.ZipFile(io.BytesIO(get(f"https://api.nuget.org/v3-flatcontainer/{ID}/{version}/{ID}.{version}.nupkg")))
    wanted = {
        "build/native/include/WebView2.h": "WebView2.h",
        "build/native/x64/WebView2Loader.dll": "WebView2Loader.dll",
        "LICENSE.txt": "LICENSE.txt",
    }
    DEST.mkdir(parents=True, exist_ok=True)
    names = {n.lower(): n for n in pkg.namelist()}
    for src, dst in wanted.items():
        real = names.get(src.lower())
        if real is None:
            sys.exit(f"{src} is not in the package")
        with pkg.open(real) as fi, open(DEST / dst, "wb") as fo:
            shutil.copyfileobj(fi, fo)
        print(f"  {DEST / dst}")


if __name__ == "__main__":
    main()
