#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Add Alpine armhf packages to the cross sysroot on the Mac, without apk.

    python3 -I n72-alpine/toolchain/sysroot-add.py [-n] [--fetch] NAME...
    python3 -I n72-alpine/toolchain/sysroot-add.py --list

An .apk (v2) is three gzip streams: signature, control (.PKGINFO), data.
The data is unpacked into the sysroot (build/alpine/sysroot-armhf, or
N72_SYSROOT). Files that are already there are kept, so the sysroot other
builds use does not change under them; only what is missing arrives.

NAME is a package name (gstreamer-dev). Its dependencies come along when
they are in the cache too (the cache holds what the container builds ever
pulled in; aarch64 packages in it, for host tools, are skipped).

--fetch   a package the cache lacks is downloaded from the Alpine mirror
          (v3.24 main and community, armhf) into the cache first, with its
          dependencies, by the mirror's APKINDEX. Without it nothing is
          downloaded.
-n        say what would be unpacked, change nothing.
--list    the armhf packages in the cache.
"""
import gzip, io, os, re, sys, tarfile, urllib.request

W = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
SYSROOT = os.environ.get("N72_SYSROOT", os.path.join(W, "build", "alpine", "sysroot-armhf"))
CACHE = os.path.join(W, "build", "alpine", "apk-cache")
MIRROR = os.environ.get("N72_APK_MIRROR", "https://dl-cdn.alpinelinux.org/alpine/v3.24")
ARCHES = ("armhf", "noarch")


def streams(path):
    """The tar archives of an .apk, as one tar stream (zero blocks ignored)."""
    with open(path, "rb") as f:
        raw = gzip.GzipFile(fileobj=f).read()      # reads every gzip member
    return tarfile.open(fileobj=io.BytesIO(raw), mode="r:", ignore_zeros=True)


def pkginfo(path):
    info = {"depend": [], "provides": []}
    try:
        with streams(path) as t:
            for m in t:
                if m.name == ".PKGINFO":
                    for line in t.extractfile(m).read().decode().splitlines():
                        if " = " not in line or line.startswith("#"):
                            continue
                        k, v = line.split(" = ", 1)
                        if k in ("depend", "provides"):
                            info[k].append(v)
                        else:
                            info[k] = v
                    break
    except (OSError, tarfile.TarError, EOFError):
        return None
    return info


def bare(dep):
    """so:libfoo.so.1>=2 -> so:libfoo.so.1"""
    return re.split(r"[<>=~]", dep, maxsplit=1)[0]


def cache_index():
    """name -> (path, info) for the armhf packages in the cache, and provides -> name."""
    pkgs, prov = {}, {}
    if not os.path.isdir(CACHE):
        return pkgs, prov
    for fn in sorted(os.listdir(CACHE)):
        if not fn.endswith(".apk"):
            continue
        p = os.path.join(CACHE, fn)
        i = pkginfo(p)
        if not i or i.get("arch") not in ARCHES or "pkgname" not in i:
            continue
        old = pkgs.get(i["pkgname"])
        if old and os.path.getmtime(old[0]) > os.path.getmtime(p):
            continue
        pkgs[i["pkgname"]] = (p, i)
    for name, (_, i) in pkgs.items():
        prov[name] = name
        for pr in i["provides"]:
            prov[bare(pr)] = name
    return pkgs, prov


def mirror_index():
    """name -> dict(repo, version, depends), provides -> name, from the mirror's APKINDEX."""
    pkgs, prov = {}, {}
    for repo in ("main", "community"):
        url = "%s/%s/armhf/APKINDEX.tar.gz" % (MIRROR, repo)
        raw = gzip.GzipFile(fileobj=io.BytesIO(urllib.request.urlopen(url, timeout=60).read())).read()
        with tarfile.open(fileobj=io.BytesIO(raw), mode="r:", ignore_zeros=True) as t:
            text = t.extractfile("APKINDEX").read().decode()
        for block in text.split("\n\n"):
            f = dict(l.split(":", 1) for l in block.splitlines() if ":" in l)
            if "P" not in f or f["P"] in pkgs:
                continue
            pkgs[f["P"]] = {"repo": repo, "version": f["V"], "depends": f.get("D", "").split(),
                            "size": int(f.get("S", 0))}
            prov[f["P"]] = f["P"]
            for pr in f.get("p", "").split():
                prov.setdefault(bare(pr), f["P"])
    return pkgs, prov


def fetch(name, m):
    os.makedirs(CACHE, exist_ok=True)
    fn = "%s-%s.apk" % (name, m["version"])
    dst = os.path.join(CACHE, fn)
    if not os.path.exists(dst):
        url = "%s/%s/armhf/%s" % (MIRROR, m["repo"], fn)
        print("fetch %s" % url)
        data = urllib.request.urlopen(url, timeout=120).read()
        if m["size"] and len(data) != m["size"]:
            sys.exit("%s: %d bytes, the index says %d" % (fn, len(data), m["size"]))
        with open(dst + ".part", "wb") as f:
            f.write(data)
        os.rename(dst + ".part", dst)
    return dst


def unpack(path, dry):
    new = kept = 0
    with streams(path) as t:
        for m in t:
            if m.name.startswith(".") and "/" not in m.name:
                continue                      # .PKGINFO, .SIGN.*, install scripts
            rel = os.path.normpath(m.name)
            if rel.startswith("..") or os.path.isabs(rel):
                continue
            dst = os.path.join(SYSROOT, rel)
            if m.isdir():
                if not dry:
                    os.makedirs(dst, exist_ok=True)
                continue
            if os.path.lexists(dst):
                kept += 1
                continue
            new += 1
            if dry:
                continue
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            if m.issym():
                os.symlink(m.linkname, dst)
            elif m.islnk():
                src = os.path.join(SYSROOT, os.path.normpath(m.linkname))
                if os.path.lexists(src):
                    os.link(src, dst)
            elif m.isfile():
                with open(dst, "wb") as f:
                    f.write(t.extractfile(m).read())
                os.chmod(dst, (m.mode & 0o777) | 0o600)
            # device nodes and the like: nothing a compiler reads
    return new, kept


def main():
    args = sys.argv[1:]
    dry = "-n" in args
    do_fetch = "--fetch" in args
    names = [a for a in args if not a.startswith("-")]
    pkgs, prov = cache_index()
    if "--list" in args:
        for n in sorted(pkgs):
            print("%-34s %s" % (n, pkgs[n][1].get("pkgver", "")))
        return
    if not names:
        sys.exit(__doc__)
    if not os.path.isfile(os.path.join(SYSROOT, "usr/include/stdio.h")):
        sys.exit("no sysroot at %s" % SYSROOT)
    mpkgs = mprov = None
    todo, seen, missing = list(names), set(), []
    while todo:
        want = todo.pop(0)
        name = prov.get(bare(want))
        if name is None and do_fetch:
            if mpkgs is None:
                mpkgs, mprov = mirror_index()
            mname = mprov.get(bare(want))
            if mname:
                path = fetch(mname, mpkgs[mname])
                pkgs[mname] = (path, pkginfo(path))
                prov[mname] = mname
                for pr in pkgs[mname][1]["provides"]:
                    prov[bare(pr)] = mname
                name = mname
        if name is None:
            if want in names:
                missing.append(want)
            continue                          # a dependency the cache lacks: the sysroot may have it
        if name in seen:
            continue
        seen.add(name)
        path, info = pkgs[name]
        new, kept = unpack(path, dry)
        print("%-34s %-14s %4d new, %4d kept" % (name, info.get("pkgver", ""), new, kept))
        for d in info["depend"]:
            if not d.startswith("!") and not d.startswith("/"):
                todo.append(d)
    if missing:
        sys.exit("not in the cache: %s (--fetch downloads from %s)" % (" ".join(missing), MIRROR))


if __name__ == "__main__":
    main()
