#!/usr/bin/env python3
"""Download file(s) from the head unit over FTP.

    tools/unit_get.py /remote/path [local]                 one file
    tools/unit_get.py --dir /remote/dir LOCALDIR name...   several, one FTP session

Prints the transfer rate of each file: the link to the unit is slow (a few KB/s seen on
the car's Wi-Fi), so it is worth knowing where the time goes.
Env: UNIT_HOST (192.168.1.4), UNIT_USER, UNIT_PASS
"""
import os, sys, time, ftplib, posixpath

def connect():
    f = ftplib.FTP()
    f.connect(os.environ.get("UNIT_HOST", "192.168.1.4"), 21, timeout=60)
    f.login(os.environ.get("UNIT_USER", "root"), os.environ.get("UNIT_PASS", "root"))
    f.voidcmd("TYPE I")
    return f

def fetch(f, rem, loc):
    t0 = time.time()
    with open(loc, "wb") as fh:
        f.retrbinary("RETR " + rem, fh.write, blocksize=65536)
    n, dt = os.path.getsize(loc), max(time.time() - t0, 0.001)
    print("got %s -> %s (%d B, %.1f s, %.1f KB/s)" % (rem, loc, n, dt, n / 1024.0 / dt))

def main():
    a = sys.argv[1:]
    if len(a) >= 3 and a[0] == "--dir":
        rdir, ldir, names = a[1], a[2], a[3:]
        os.makedirs(ldir, exist_ok=True)
        f, rc = connect(), 0
        for name in names:
            try: fetch(f, posixpath.join(rdir, name), os.path.join(ldir, name))
            except ftplib.all_errors as e:
                print("FAILED: %s/%s: %s" % (rdir, name, e)); rc = 1
        f.quit()
        return rc
    if not a or a[0].startswith("-"):
        print(__doc__.strip(), file=sys.stderr); return 2
    rem = a[0]
    loc = a[1] if len(a) > 1 else posixpath.basename(rem)
    f = connect()
    fetch(f, rem, loc)
    f.quit()
    return 0

if __name__ == "__main__": sys.exit(main())
