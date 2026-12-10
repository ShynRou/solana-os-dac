#!/usr/bin/env python3
"""Copy an app folder to a badge over the USB serial console (`lua recv`, docs/LUA_API.md "Console").

    python3 apps/install.py apps/audio-test-lua --port /dev/ttyUSB0 --run
    python3 apps/install.py apps/audio-test-c   --port /dev/ttyUSB0 --run     # builds app.wasm first

A Lua app sends main.lua, app.json and every bundled file. A C app sends app.json,
the bundled files and app.wasm, built with tools/cc/badge-cc; it runs interpreted
until the App Store installs its signed native code. The C toolchain (about 220 MB)
is downloaded by tools/cc/fetch.sh the first time, unless you pass --no-fetch.
Needs pyserial (`pip install pyserial`). Close the app on the badge first (`open home`).

Native code (developer key, custom firmware): `--aot app.aot` also sends the native build, last.
The badge takes it only if a developer key is set (`lua aotdev <hex>`) and the folder's app.json
already carries the matching, signed code.aot (tools/aot-sign.py sign app.aot --key ... --manifest
<folder>/app.json). Without the key or on a mismatch the app keeps running as app.wasm.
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


def toolchain_dir():
    return os.environ.get("SOLANA_CC_TOOLCHAIN") or os.path.join(REPO, "tools", "cc", ".toolchain")


def build_wasm(folder, fetch=True):
    """Builds the C app with badge-cc, fetching the toolchain first if it is missing."""
    cc = os.path.join(REPO, "tools", "cc", "badge-cc")
    fetch_sh = os.path.join(REPO, "tools", "cc", "fetch.sh")
    if not os.access(os.path.join(toolchain_dir(), "wasi-sdk", "bin", "clang"), os.X_OK):
        if not fetch:
            sys.exit(f"install.py: the C toolchain isn't in {toolchain_dir()}: run `sh {fetch_sh}` "
                     "once (it downloads about 220 MB), then try again")
        print(f"the C toolchain isn't in {toolchain_dir()}: running tools/cc/fetch.sh (about 220 MB, once)")
        if subprocess.run(["sh", fetch_sh]).returncode != 0:
            sys.exit(f"install.py: tools/cc/fetch.sh failed (see above; it needs curl, tar and network access to "
                     f"github.com). Run `sh {fetch_sh}` yourself, or pass --wasm with a module built elsewhere")
    out = os.path.join(tempfile.mkdtemp(), "app.wasm")
    if subprocess.run([cc, folder, "-o", out]).returncode != 0:
        sys.exit(f"install.py: building {folder} failed (badge-cc's messages are above)")
    return out


# The badge's console (esp_console REPL, main/core/console.c) takes a command when it sees
# carriage return, as in a terminal's Enter key; a bare "\n" never runs it. sdk/c/bench/run.py
# and tools/badge.py talk to it the same way.
EOL = "\r\n"

HINTS = """
Things to check:
  - the app on the badge is closed (`open home` on the console) and no other program
    (screen, minicom, tools/badge.py, a browser tab) holds {port};
  - {port} is the badge's console port (a CH340/CP210x "USB serial", not the badge's
    native USB, and not another device) at 115200 baud;
  - the badge runs Solana OS 2.2.0 or later with the `lua recv` console command; on older
    firmware, update it first (an old `lua` command has no `recv`);
  - opening the port may reset the badge: wait for its home screen and run this again;
  - for a look at what the badge says, run:  python3 -m serial.tools.miniterm {port} 115200
    and type `lua`, then Enter (it prints a usage line that lists `recv`).
"""


class InstallError(RuntimeError):
    pass


class Console:
    """Line-oriented access to the badge console; `port` has write() and read()."""

    def __init__(self, port, name="the badge", log=print):
        self.port, self.name, self.log, self.buf, self.seen = port, name, log, b"", b""

    def send(self, text):
        self.port.write(text.encode())

    def command(self, text):
        self.send(text + EOL)

    def _read(self):
        d = self.port.read(4096)
        self.buf += d
        self.seen = (self.seen + d)[-600:]
        return d

    def wait_for(self, prefixes, timeout=10):
        """Reads until a line holds one of prefixes (a prompt may come before it); that line."""
        end = time.time() + timeout
        while time.time() < end:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                text = line.decode("utf-8", "replace").strip()
                for p in prefixes:
                    if p in text:
                        return text[text.index(p):]
            if b"sol>" in self.buf and any("sol>" in p for p in prefixes):
                self.buf = b""     # the prompt ends no line: it is what the badge sends last
                return "sol>"
            self._read()
        raise TimeoutError("no answer from the badge: " + "/".join(prefixes) + self.heard())

    def heard(self):
        tail = (self.seen + self.buf).decode("utf-8", "replace").strip()
        if not tail:
            return "\n  the badge sent nothing at all"
        return "\n  the last thing heard from the badge: " + repr(tail[-300:])

    def sync(self, timeout=15):
        """Gets to a console prompt: waits out a reset the port opening caused, then
        sends an empty line until the badge answers `sol>`. Raises InstallError."""
        end = time.time() + timeout
        time.sleep(0.3)
        while time.time() < end:
            self._read()
            if b"ESP-ROM" in self.seen or b"rst:" in self.seen:
                self.log("  the badge restarted when the port opened; waiting for its console")
                self.seen = self.buf = b""
                self.wait_for(["console ready"], 30)
                time.sleep(1.5)
                self.seen = self.buf = b""
                continue
            self.buf = b""
            self.command("")
            try:
                self.wait_for(["sol>"], 1.5)
                return
            except TimeoutError:
                pass
        raise InstallError("the badge doesn't answer on its console (no `sol>` prompt)" + self.heard() +
                           HINTS.format(port=self.name))

    def check_lua_recv(self):
        """Asks `lua` for its usage line and checks the badge has `lua recv`."""
        self.buf = b""
        self.command("lua recv")
        try:
            line = self.wait_for(["usage:", "Unrecognized command", "recv: "], 5)
        except TimeoutError:
            raise InstallError("the badge's console answers, but not to `lua recv`" + self.heard() +
                               HINTS.format(port=self.name))
        if "Unrecognized command" in line:
            raise InstallError("this badge's firmware has no `lua` command: it is not Solana OS 2.2.0 or later "
                               "(or not the Lua-enabled build). Update the badge's firmware first.")
        if line.startswith("usage:") and "recv" not in line:
            raise InstallError("this badge's `lua` command has no `recv` (its usage line: " + line[:120] +
                               "): its firmware is too old. Update the badge to Solana OS 2.2.0 or later.")
        try:
            self.wait_for(["sol>"], 3)
        except TimeoutError:
            pass


def recv_file(con, app_id, name, data, log=print):
    b64 = base64.b64encode(data)
    sha = hashlib.sha256(data).hexdigest()
    con.command(f"lua recv {app_id} {name} {len(data)} {sha}")
    sent = 0
    first = True
    while True:
        try:
            line = con.wait_for(["recv: ready", "recv: more", "recv: ok", "recv: error", "usage:"],
                                10 if first else 30)
        except TimeoutError as e:
            if first:
                raise InstallError(f"{name}: the badge never said `recv: ready` after `lua recv`: {e}" +
                                   HINTS.format(port=con.name)) from None
            raise InstallError(f"{name}: the badge stopped answering after {sent} of {len(b64)} base64 "
                               f"characters: {e}") from None
        first = False
        if line.startswith("recv: error") or line.startswith("usage:"):
            raise InstallError(f"{name}: {line}")
        if line.startswith("recv: ok"):
            log(f"  {name}: {len(data)} bytes")
            return
        n = int(line.split()[-1])
        con.send(b64[sent:sent + n].decode())
        sent += n


def check_aot(manifest, path):
    """Refuses before sending when app.json doesn't name this app.aot (the badge would too)."""
    code = (manifest.get("code") or {}).get("aot")
    data = open(path, "rb").read()
    if not code or not code.get("sig"):
        sys.exit("install.py: app.json has no signed code.aot: run tools/aot-sign.py sign "
                 f"{path} --key <key> --manifest <folder>/app.json")
    if code.get("sha256") != hashlib.sha256(data).hexdigest() or code.get("size") != len(data):
        sys.exit(f"install.py: {path} is not the file app.json's code.aot names: sign it again")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder")
    ap.add_argument("--port", default="/dev/ttyUSB0")
    ap.add_argument("--wasm", help="a C app's module (default: build it with badge-cc)")
    ap.add_argument("--aot", help="a signed native build of the app (developer key; tools/aot-sign.py)")
    ap.add_argument("--run", action="store_true", help="lua run <id> afterwards")
    ap.add_argument("--no-fetch", action="store_true",
                    help="don't download the C toolchain (tools/cc/fetch.sh) if it is missing")
    a = ap.parse_args()
    folder = a.folder.rstrip("/")
    manifest = json.load(open(os.path.join(folder, "app.json")))
    wasm = a.wasm or (build_wasm(folder, not a.no_fetch) if manifest.get("lang") == "c" else None)
    app_id, files = files_of(folder, wasm)
    if a.aot:
        files.append(("app.aot", a.aot))        # last: writing app.json or app.wasm drops the badge's app.aot
        check_aot(manifest, a.aot)
    try:
        import serial
    except ImportError:
        sys.exit("install.py needs pyserial: pip install pyserial")
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = a.port, 115200, 0.2
    s.dtr = s.rts = False
    try:
        s.open()
    except serial.SerialException as e:
        sys.exit(f"install.py: can't open {a.port}: {e}\n(is that the badge's port? is another program using it? "
                 "on Linux, is your user in the dialout group?)")
    con = Console(s, a.port)
    print(f"installing {app_id} on {a.port}")
    try:
        con.sync()
        con.check_lua_recv()
        for name, path in files:
            recv_file(con, app_id, name, open(path, "rb").read())
        if a.aot:
            con.buf = b""
            con.command(f"lua aot {app_id}")
            try:
                print(con.wait_for(["runs:"], 5))   # the badge's verdict
            except TimeoutError:
                pass
        if a.run:
            con.command(f"lua run {app_id}")
    except (InstallError, TimeoutError) as e:
        sys.exit(f"install.py: {e}")
    print("done")


if __name__ == "__main__":
    sys.exit(main())
