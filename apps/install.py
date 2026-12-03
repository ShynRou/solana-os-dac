#!/usr/bin/env python3
"""Copy an app folder to a badge over the USB serial console (`lua recv`, docs/LUA_API.md "Console").

    python3 apps/install.py apps/audio-test-lua --port /dev/ttyUSB0 --run
    python3 apps/install.py apps/audio-test-c   --port /dev/ttyUSB0 --run     # builds app.wasm first

A Lua app sends main.lua, app.json and every bundled file. A C app sends app.json,
the bundled files and app.wasm, built with tools/cc/badge-cc (run `sh tools/cc/fetch.sh`
once); it runs interpreted until the App Store installs its signed native code.
Needs pyserial (`pip install pyserial`). Close the app on the badge first (`open home`).
"""
import argparse, base64, hashlib, json, os, subprocess, sys, tempfile, time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def files_of(folder, wasm=None):
    """(published name, local path) for everything the badge needs."""
    manifest = json.load(open(os.path.join(folder, "app.json")))
    out = []
    for root, _, names in os.walk(folder):
        for n in sorted(names):
            path = os.path.join(root, n)
            rel = os.path.relpath(path, folder).replace(os.sep, "/")
            if rel in ("app.wasm", "app.aot") or n.startswith("."):
                continue
            if rel == "main.c" or rel.endswith(".c") or rel.endswith(".h") or rel == "README.md":
                continue  # a C app's source and notes stay on the computer
            out.append((rel, path))
    if manifest.get("lang") == "c":
        out.append(("app.wasm", wasm))
    out.sort(key=lambda f: (f[0] != "app.json", f[0]))
    return manifest["id"], out


def build_wasm(folder):
    cc = os.path.join(REPO, "tools", "cc", "badge-cc")
    out = os.path.join(tempfile.mkdtemp(), "app.wasm")
    subprocess.run([cc, folder, "-o", out], check=True)
    return out


class Console:
    """Line-oriented access to the badge console; `port` has write() and read()."""

    def __init__(self, port):
        self.port, self.buf = port, b""

    def send(self, text):
        self.port.write(text.encode())

    def wait_for(self, prefixes, timeout=10):
        """Reads until a line starts with one of prefixes; that line."""
        end = time.time() + timeout
        while time.time() < end:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                text = line.decode("utf-8", "replace").strip()
                if any(text.startswith(p) for p in prefixes):
                    return text
            self.buf += self.port.read(4096)
        raise TimeoutError("no answer from the badge: " + "/".join(prefixes))


def recv_file(con, app_id, name, data, log=print):
    b64 = base64.b64encode(data)
    sha = hashlib.sha256(data).hexdigest()
    con.send(f"lua recv {app_id} {name} {len(data)} {sha}\n")
    sent = 0
    while True:
        line = con.wait_for(["recv: ready", "recv: more", "recv: ok", "recv: error"])
        if line.startswith("recv: error"):
            raise RuntimeError(f"{name}: {line}")
        if line.startswith("recv: ok"):
            log(f"  {name}: {len(data)} bytes")
            return
        n = int(line.split()[-1])
        con.send(b64[sent:sent + n].decode())
        sent += n


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder")
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--wasm", help="a C app's module (default: build it with badge-cc)")
    ap.add_argument("--run", action="store_true", help="lua run <id> afterwards")
    a = ap.parse_args()
    folder = a.folder.rstrip("/")
    manifest = json.load(open(os.path.join(folder, "app.json")))
    wasm = a.wasm or (build_wasm(folder) if manifest.get("lang") == "c" else None)
    app_id, files = files_of(folder, wasm)
    import serial
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = a.port, 115200, 0.2
    s.dtr = s.rts = False
    s.open()
    con = Console(s)
    print(f"installing {app_id} on {a.port}")
    for name, path in files:
        recv_file(con, app_id, name, open(path, "rb").read())
    if a.run:
        con.send(f"lua run {app_id}\n")
    print("done")


if __name__ == "__main__":
    sys.exit(main())
