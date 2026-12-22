#!/usr/bin/env python3
"""Make a macdeployqt-produced Qt 6 app bundle independent of @executable_path.

macdeployqt copies Qt frameworks but leaves many loads as
@executable_path/../Frameworks/<...>. For the main executable that points to
Contents/Frameworks, but inside QtWebEngineProcess it points at a directory
that does not exist. Rewrite those loads to @rpath and add a loader-relative
LC_RPATH to Contents/Frameworks for every Mach-O in the bundle.

Usage: python3 fix_bundle_rpaths.py /path/to/flash_tool.app
"""

import os
import re
import subprocess
import sys

MAGICS = {
    b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf",
    b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca",
}
PREFIX = "@executable_path/../Frameworks/"
TOOLS = ("install_name_tool", "otool", "codesign")


def run(args, **kw):
    return subprocess.run(args, check=True, text=True, capture_output=True, **kw)


def machos(contents):
    seen = set()
    out = []
    for dp, _dn, fn in os.walk(contents):
        for f in fn:
            p = os.path.join(dp, f)
            if os.path.islink(p):
                continue
            try:
                with open(p, "rb") as h:
                    magic = h.read(4)
            except OSError:
                continue
            if magic not in MAGICS:
                continue
            st = os.stat(p)
            key = (st.st_dev, st.st_ino)
            if key in seen:
                continue
            seen.add(key)
            out.append(os.path.abspath(p))
    return out


def rpaths(p):
    text = run(["otool", "-l", p]).stdout
    return re.findall(r"cmd LC_RPATH.*?path (.+?) \(offset", text, re.S)


def install_ids(p):
    text = run(["otool", "-D", p]).stdout
    return [x.strip() for x in text.splitlines()[1:] if x.strip()]


def deps(p):
    raw = run(["otool", "-L", p]).stdout
    own = set(install_ids(p))
    out = []
    for line in raw.splitlines()[1:]:
        line = line.strip()
        if " (" not in line:
            continue
        d = line.split(" (", 1)[0].strip()
        if d not in own:              # skip LC_ID_DYLIB
            out.append(d)
    return out


def main(app):
    app = os.path.abspath(app)
    contents = os.path.join(app, "Contents")
    frameworks = os.path.join(contents, "Frameworks")
    if not os.path.isdir(frameworks) or not os.path.isfile(os.path.join(contents, "Info.plist")):
        raise SystemExit(f"not a Qt app bundle: {app}")

    paths = machos(contents)
    dep_changes = 0
    id_changes = 0
    rpath_adds = 0
    rpath_deletes = 0

    for p in paths:
        for ident in install_ids(p):
            if ident.startswith(PREFIX):
                run(["install_name_tool", "-id", "@rpath/" + ident[len(PREFIX):], p])
                id_changes += 1
        for old in list(deps(p)):
            if old.startswith(PREFIX):
                new = "@rpath/" + old[len(PREFIX):]
                run(["install_name_tool", "-change", old, new, p])
                dep_changes += 1

        rel = os.path.relpath(frameworks, os.path.dirname(p))
        want = "@loader_path" if rel == "." else "@loader_path/" + rel
        rps = rpaths(p)
        if want not in rps:
            run(["install_name_tool", "-add_rpath", want, p])
            rpath_adds += 1
            rps.append(want)

        for r in list(rps):
            if r.startswith(("/opt/homebrew/", "/usr/local/")):
                run(["install_name_tool", "-delete_rpath", r, p])
                rpath_deletes += 1

    # Recompute after edits and verify every @rpath dependency resolves inside
    # the bundle through a loader-relative (or executable-relative) rpath.
    contents_real = os.path.realpath(contents)
    exe_dir = os.path.join(contents, "MacOS")
    bad = []
    rpath_deps = 0
    for p in paths:
        rps = rpaths(p)
        for d in deps(p):
            if not d.startswith("@rpath/"):
                if d.startswith("@executable_path/") or d.startswith("@loader_path/"):
                    continue
                continue
            rpath_deps += 1
            rest = d[len("@rpath/"):]
            ok = False
            for r in rps:
                if r.startswith("/"):
                    continue
                base = r.replace("@loader_path", os.path.dirname(p))
                base = base.replace("@executable_path", exe_dir)
                q = os.path.realpath(os.path.normpath(os.path.join(base, rest)))
                if q.startswith(contents_real + os.sep) and os.path.exists(q):
                    ok = True
                    break
            if not ok:
                bad.append((p, d, rps))
    if bad:
        for item in bad[:20]:
            print("UNRESOLVED", *item, sep=" | ")
        raise SystemExit(f"{len(bad)} @rpath dependencies do not resolve inside bundle")

    run(["codesign", "--force", "--deep", "--sign", "-", "--timestamp=none", app])
    run(["codesign", "--verify", "--deep", "--strict", app])
    print(
        f"machos={len(paths)} dep_changes={dep_changes} id_changes={id_changes} "
        f"rpath_adds={rpath_adds} rpath_deletes={rpath_deletes} "
        f"rpath_deps_ok={rpath_deps} codesign=ok"
    )


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: fix_bundle_rpaths.py /path/to/flash_tool.app")
    missing = [x for x in TOOLS if not __import__("shutil").which(x)]
    if missing:
        raise SystemExit("missing tools: " + ", ".join(missing))
    main(sys.argv[1])
