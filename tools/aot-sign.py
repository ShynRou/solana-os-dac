#!/usr/bin/env python3
"""Developer signing for native C apps (app.aot) installed over USB.

The App Store signs the native code it serves; a badge running custom firmware can also
trust a second, developer-held Ed25519 key (`lua aotdev <hex>`, main/lua/lua_aot.h).
This tool makes that key and signs with it. Needs `pip install cryptography`.

    python3 tools/aot-sign.py keygen dev.key           # writes the private key, prints the public hex
    tools/cc/badge-cc myapp -o app.wasm --aot app.aot  # wamrc with the store's flags
    python3 tools/aot-sign.py sign app.aot --key dev.key --manifest app.json
    python3 tools/aot-sign.py verify app.aot --pub <hex> --manifest app.json

`sign` writes code.aot {target, sha256, size, sig} into the manifest, keeping every other field.
The signed message is exactly what lw_aot_sig_ok checks: "sos-aot1|<target>|<sha256 hex>".
The target defaults to AOT_TARGET in sdk/c/toolchain/versions: it must be the label of the
wamrcflags that built app.aot, and of the firmware that runs it.

Keep the private key off the repo and off shared machines: whoever holds it can run native code
on every badge that trusts the public key. `lua aotdev clear` on the badge removes the trust.
"""
import argparse, base64, hashlib, json, os, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PREFIX = "sos-aot1|"


def need_crypto():
    try:
        from cryptography.hazmat.primitives.asymmetric import ed25519
        from cryptography.hazmat.primitives import serialization
        return ed25519, serialization
    except ImportError:
        sys.exit("aot-sign.py: needs the 'cryptography' package: pip install cryptography")


def default_target():
    path = os.path.join(REPO, "sdk", "c", "toolchain", "versions")
    try:
        for line in open(path):
            if line.startswith("AOT_TARGET="):
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return None


def message(target, sha_hex):
    return (PREFIX + target + "|" + sha_hex).encode()


def sha_of(path):
    data = open(path, "rb").read()
    return hashlib.sha256(data).hexdigest(), len(data)


def load_private(path):
    ed25519, _ = need_crypto()
    seed = bytes.fromhex(open(path).read().strip())
    if len(seed) != 32:
        sys.exit(f"aot-sign.py: {path} is not a 32-byte hex seed (made by `keygen`)")
    return ed25519.Ed25519PrivateKey.from_private_bytes(seed)


def public_hex(priv):
    _, ser = need_crypto()
    return priv.public_key().public_bytes(ser.Encoding.Raw, ser.PublicFormat.Raw).hex()


def cmd_keygen(a):
    ed25519, ser = need_crypto()
    if os.path.exists(a.out) and not a.force:
        sys.exit(f"aot-sign.py: {a.out} exists (--force replaces it; the old key's apps stop verifying)")
    priv = ed25519.Ed25519PrivateKey.generate()
    seed = priv.private_bytes(ser.Encoding.Raw, ser.PrivateFormat.Raw, ser.NoEncryption())
    fd = os.open(a.out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(seed.hex() + "\n")
    print(f"private key: {a.out} (keep it secret)")
    print(f"public key:  {public_hex(priv)}")
    print("on the badge console: lua aotdev <public key>")


def cmd_sign(a):
    target = a.target or default_target()
    if not target:
        sys.exit("aot-sign.py: no target: pass --target or run from a solana-os-dac checkout")
    priv = load_private(a.key)
    sha, size = sha_of(a.aot)
    if size <= 0 or size > 1024 * 1024 - 4096:
        sys.exit(f"aot-sign.py: {a.aot} is {size} bytes; a flash slot holds at most {1024 * 1024 - 4096}")
    sig = base64.b64encode(priv.sign(message(target, sha))).decode()
    manifest = json.load(open(a.manifest))
    code = manifest.setdefault("code", {})
    code["aot"] = {"target": target, "sha256": sha, "size": size, "sig": sig}
    with open(a.manifest, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    print(f"signed {a.aot}: {size} bytes, sha256 {sha[:12]}..., target {target}")
    print(f"{a.manifest}: code.aot written; public key {public_hex(priv)}")


def cmd_verify(a):
    ed25519, _ = need_crypto()
    from cryptography.exceptions import InvalidSignature
    code = json.load(open(a.manifest)).get("code", {}).get("aot")
    if not code:
        sys.exit("aot-sign.py: the manifest has no code.aot")
    sha, size = sha_of(a.aot)
    if code["sha256"] != sha or code["size"] != size:
        sys.exit("aot-sign.py: app.aot is not the file the manifest names (sha256/size differ)")
    pub = ed25519.Ed25519PublicKey.from_public_bytes(bytes.fromhex(a.pub))
    try:
        pub.verify(base64.b64decode(code["sig"]), message(code["target"], sha))
    except InvalidSignature:
        sys.exit("aot-sign.py: the signature does NOT verify under this key")
    print("signature verifies")


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    k = sub.add_parser("keygen")
    k.add_argument("out", nargs="?", default="aot-dev.key")
    k.add_argument("--force", action="store_true")
    s = sub.add_parser("sign")
    s.add_argument("aot")
    s.add_argument("--key", required=True)
    s.add_argument("--manifest", required=True, help="the app.json to update (the one install.py sends)")
    s.add_argument("--target")
    v = sub.add_parser("verify")
    v.add_argument("aot")
    v.add_argument("--pub", required=True)
    v.add_argument("--manifest", required=True)
    a = p.parse_args()
    {"keygen": cmd_keygen, "sign": cmd_sign, "verify": cmd_verify}[a.cmd](a)


if __name__ == "__main__":
    main()
