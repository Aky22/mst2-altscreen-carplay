#!/usr/bin/env python3
"""Upload file(s) to the head unit over FTP.

    tools/unit_put.py <local_file> [...] --to /tmp
Env: UNIT_HOST (192.168.1.4), UNIT_USER, UNIT_PASS
"""
import os, sys, ftplib, argparse, posixpath

def remote_size(f, name):
    """Size via SIZE, or from a LIST line if the server does not do SIZE."""
    try:
        n = f.size(name)
        if n is not None: return n
    except ftplib.all_errors: pass
    lines = []
    try: f.retrlines("LIST " + name, lines.append)
    except ftplib.all_errors as e: return "error: %s" % e
    for l in lines:
        parts = l.split()
        if parts and parts[-1] == name:
            # ls -l layout: perms links owner group SIZE month day time name. Small
            # files (GEM scripts) are below the heuristic's 1000-byte floor.
            if len(parts) >= 9 and parts[4].isdigit(): return int(parts[4])
            for tok in parts[1:]:
                if tok.isdigit() and int(tok) > 1000: return int(tok)
    return "not listed"

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("files", nargs="+")
    ap.add_argument("--to", default="/tmp")
    ap.add_argument("--keep-part", action="store_true",
                    help="stop after the verified <name>.part upload; no rename. "
                         "On some units /tmp spans two filesystems and the FTP "
                         "rename fails with 'Improper link'.")
    a = ap.parse_args()
    host = os.environ.get("UNIT_HOST", "192.168.1.4")
    user = os.environ.get("UNIT_USER", "root")
    pw   = os.environ.get("UNIT_PASS", "root")
    f = ftplib.FTP()
    f.connect(host, 21, timeout=20)
    f.login(user, pw)
    # create the destination directory a component at a time, ignoring failures
    parts = [p for p in a.to.strip("/").split("/") if p]
    f.cwd("/")
    for p in parts:
        try: f.mkd(p)
        except ftplib.error_perm: pass
        f.cwd(p)
    print("FTP %s, cwd %s" % (host, f.pwd()))
    f.voidcmd("TYPE I")
    rc = 0
    # Write to a fresh name, check the size the server reports, then rename into place
    # and check again. A STOR over an existing file once "succeeded" here while the
    # file on the unit stayed the old one, and nothing said so.
    for path in a.files:
        name = posixpath.basename(path)
        part = name + ".part"
        want = os.path.getsize(path)
        try: f.delete(part)
        except ftplib.all_errors: pass
        with open(path, "rb") as fh:
            reply = f.storbinary("STOR " + part, fh, blocksize=32768)
        print("STOR %s: %s" % (part, reply))
        got = remote_size(f, part)
        if got != want:
            print("FAILED: %s/%s is %s on the unit, expected %d" % (a.to, part, got, want))
            rc = 1; continue
        if a.keep_part:
            print("sent %s -> %s/%s (%d B, verified; kept as .part)" % (path, a.to, part, want))
            continue
        try: f.delete(name)
        except ftplib.all_errors as e: print("note: could not delete old %s: %s" % (name, e))
        try: f.rename(part, name)
        except ftplib.all_errors as e:
            print("FAILED: rename %s -> %s: %s" % (part, name, e)); rc = 1; continue
        got = remote_size(f, name)
        if got != want:
            print("FAILED: %s/%s is %s after rename, expected %d" % (a.to, name, got, want))
            rc = 1; continue
        print("sent %s -> %s/%s (%d B, verified)" % (path, a.to, name, want))
    f.quit()
    return rc

if __name__ == "__main__":
    sys.exit(main())
