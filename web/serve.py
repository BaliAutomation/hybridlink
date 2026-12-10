#!/usr/bin/env python3
"""Local test server for the hybridlink web UI.

Serves the page from this folder and the firmware images from build/ (or
--fw DIR) under /fw/, with /fw/manifest.json describing them, the way the
public site will. WebUSB and Web Serial need a secure context: http on
localhost counts as one, so open the printed URL in Chrome or Edge.

  web/serve.py [--port 8000] [--bind 127.0.0.1] [--fw build]
  web/serve.py --export DIR [--fw build]

--export writes the same site as static files (page, fw/ with the images
and manifest.json) for any web server, e.g. https://stm32world.com/hybridlink/.

Python standard library only.
SPDX-License-Identifier: MIT
"""
import argparse, hashlib, http.server, json, os, shutil, struct, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
IMAGES = ("app.bin", "bootloader.bin", "installer.bin", "hybridlink-full.bin",
          "hybridlink-daplink.bin")
PAGE = ("index.html", "hybridlink.js", "style.css")
HL_MAGIC, MAGIC_OFF, VERSION_OFF = 0x4B4E4C48, 0x1C, 0x34


def image_version(path):
    """hybridlink version of an image (from its vector table), or None"""
    try:
        with open(path, "rb") as f:
            head = f.read(0x40)
    except OSError:
        return None
    if len(head) < 0x38 or struct.unpack_from("<I", head, MAGIC_OFF)[0] != HL_MAGIC:
        return None
    w = struct.unpack_from("<I", head, VERSION_OFF)[0]
    if w >> 24 != 0x56:
        return None
    return f"{(w >> 16) & 0xFF}.{(w >> 8) & 0xFF}.{w & 0xFF}"


def manifest(fw):
    out = {"images": {}}
    for name in IMAGES:
        p = os.path.join(fw, name)
        if os.path.isfile(p):
            out["images"][name] = {"size": os.path.getsize(p), "version": image_version(p)}
    out["version"] = (out["images"].get("app.bin") or {}).get("version")
    return out


def export(fw, out):
    """the site as static files in out"""
    m = manifest(fw)
    if "app.bin" not in m["images"]:
        sys.exit(f"no app.bin in {fw} (run make)")
    os.makedirs(os.path.join(out, "fw"), exist_ok=True)
    for name in PAGE:
        shutil.copyfile(os.path.join(HERE, name), os.path.join(out, name))
    # the server may not say how long to cache: name the script and the
    # stylesheet by their content, so a browser never runs an old copy
    page = os.path.join(out, "index.html")
    with open(page) as f:
        html = f.read()
    for name in ("hybridlink.js", "style.css"):
        with open(os.path.join(HERE, name), "rb") as f:
            tag = hashlib.sha256(f.read()).hexdigest()[:12]
        ref = f'"{name}"'
        if ref not in html:
            sys.exit(f"index.html does not load {name}")
        html = html.replace(ref, f'"{name}?v={tag}"')
    with open(page, "w") as f:
        f.write(html)
    for name in m["images"]:
        shutil.copyfile(os.path.join(fw, name), os.path.join(out, "fw", name))
    with open(os.path.join(out, "fw", "manifest.json"), "w") as f:
        json.dump(m, f, indent=1)
    print(f"site with hybridlink {m['version']} written to {out}")


def handler(fw):
    class H(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **k):
            super().__init__(*a, directory=HERE, **k)

        def end_headers(self):
            self.send_header("Cache-Control", "no-store")
            super().end_headers()

        def send_bytes(self, data, ctype):
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path == "/fw/manifest.json":
                return self.send_bytes(json.dumps(manifest(fw), indent=1).encode(),
                                       "application/json")
            if path.startswith("/fw/"):
                name = path[4:]
                p = os.path.join(fw, name)
                if name not in IMAGES or not os.path.isfile(p):
                    return self.send_error(404)
                with open(p, "rb") as f:
                    return self.send_bytes(f.read(), "application/octet-stream")
            if path.endswith(".py"):
                return self.send_error(404)
            return super().do_GET()

    return H


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--fw", default=os.path.join(ROOT, "build"),
                    help="folder with the firmware images (default build/)")
    ap.add_argument("--export", metavar="DIR", help="write the site as static files")
    a = ap.parse_args()
    fw = os.path.abspath(a.fw)
    if a.export:
        return export(fw, a.export)
    m = manifest(fw)
    if not m["images"]:
        print(f"warning: no firmware images in {fw} (run make)", file=sys.stderr)
    host = "localhost" if a.bind in ("127.0.0.1", "::1") else a.bind
    print(f"hybridlink web UI on http://{host}:{a.port}/  (images from {fw}, "
          f"app {m['version'] or 'none'})", flush=True)
    srv = http.server.ThreadingHTTPServer((a.bind, a.port), handler(fw))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
