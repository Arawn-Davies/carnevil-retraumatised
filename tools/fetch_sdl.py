#!/usr/bin/env python3
"""Fetch the one pinned SDL2 release and unpack it into third_party/, for `make sdl`.

SDL2 is a vendored dependency built project-local (third_party/ is .gitignore'd, never
committed, never a system install). This downloads exactly one tarball from libsdl.org, checks
its SHA-256 against the constant below, and unpacks it into third_party/SDL2-<version>/. It is
idempotent: an already-unpacked, already-verified tree is left as it is.

The version and hash are pinned here and nowhere else; `make sdl` finds the unpacked tree by
glob, so bumping SDL2 is a change to these three constants plus a fresh hash.
"""
import hashlib
import os
import shutil
import sys
import tarfile
import tempfile
import urllib.request

VERSION = "2.32.10"
SHA256 = "5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165"
URL = "https://www.libsdl.org/release/SDL2-%s.tar.gz" % VERSION

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
THIRD_PARTY = os.path.join(ROOT, "third_party")
TARBALL = os.path.join(THIRD_PARTY, "SDL2-%s.tar.gz" % VERSION)
UNPACKED = os.path.join(THIRD_PARTY, "SDL2-%s" % VERSION)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for piece in iter(lambda: f.read(1 << 20), b""):
            h.update(piece)
    return h.hexdigest()


def download(url, path):
    print("fetch_sdl: downloading %s" % url)
    with urllib.request.urlopen(url, timeout=120) as r:  # noqa: S310 (pinned libsdl.org URL)
        data = r.read()
    tmp = path + ".part"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, path)


def main():
    if os.path.exists(os.path.join(UNPACKED, "configure")):
        print("fetch_sdl: SDL2-%s already unpacked at %s" % (VERSION, UNPACKED))
        return 0
    os.makedirs(THIRD_PARTY, exist_ok=True)
    if not os.path.exists(TARBALL):
        download(URL, TARBALL)
    got = sha256(TARBALL)
    if got != SHA256:
        os.remove(TARBALL)
        print("fetch_sdl: SHA-256 mismatch for %s\n  got      %s\n  expected %s\n"
              "(removed the file; re-run to download again)" % (TARBALL, got, SHA256),
              file=sys.stderr)
        return 1
    print("fetch_sdl: SHA-256 verified (%s)" % SHA256)
    tmp = tempfile.mkdtemp(dir=THIRD_PARTY, prefix="unpack-")
    try:
        with tarfile.open(TARBALL, "r:gz") as tar:
            tops = {m.name.split("/", 1)[0] for m in tar.getmembers() if m.name}
            if tops != {"SDL2-%s" % VERSION}:
                print("fetch_sdl: unexpected top-level entries %r in the tarball" % sorted(tops),
                      file=sys.stderr)
                return 1
            try:
                tar.extractall(tmp, filter="data")  # path-traversal safe (Python 3.12+)
            except TypeError:
                tar.extractall(tmp)  # older Python: the tarball is the verified SDL2 release
        os.replace(os.path.join(tmp, "SDL2-%s" % VERSION), UNPACKED)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("fetch_sdl: unpacked into %s" % UNPACKED)
    return 0


if __name__ == "__main__":
    sys.exit(main())
