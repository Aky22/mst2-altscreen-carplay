#!/usr/bin/env bash
# Install the hook library and reboot. The library is only loaded when SAL starts,
# so a reboot is required -- there is no hot reload.
#
# This does NOT add the LD_PRELOAD entry to cpu.conf; see docs/INSTALL.md.
#
# Every step is checked by size, and nothing reboots unless the new file is in place. The
# old script copied straight over the library SAL has mapped, printed nothing when that
# failed, and rebooted anyway -- so a unit kept running the 3 Dec build through several
# "deploys". Now: copy to a .new file, then rename it over the old one. The running SAL
# keeps the old inode until the reboot, which is when the new file is loaded.
set -e; . "$(dirname "$0")/_common.sh"; need_link
LIB="$R/build/mst2/libaltscreen111.so"
SIZE=$(wc -c < "$LIB" | tr -d ' ')
echo "== local build: $LIB ($SIZE bytes, $(date -r "$LIB" '+%d %b %H:%M'))"
# The cockpit helper process (started by the library from inside SAL). Without it on the
# unit the library runs the cockpit inside SAL as before.
HLP="$R/build/mst2/cpvc111d"
HSIZE=$(wc -c < "$HLP" | tr -d ' ')
echo "== local build: $HLP ($HSIZE bytes, $(date -r "$HLP" '+%d %b %H:%M'))"
size_on_unit() { u "ls -l $1 2>/dev/null" | tr -d '\r' | awk -v f="$1" '$NF==f {print $5}' | tail -1; }

# Uploaded as .part and installed from there: on some units /tmp spans two filesystems,
# an FTP STOR over an existing file is not what the shell then reads, and an FTP rename
# fails with "Improper link". Check the size as the shell sees it, since cp reads that.
echo "== upload"; up "$LIB" --to /tmp --keep-part
GOT=$(size_on_unit /tmp/libaltscreen111.so.part)
[ "$GOT" = "$SIZE" ] || { echo "ABORT: the shell sees /tmp/libaltscreen111.so.part as '${GOT:-nothing}' bytes, expected $SIZE. Not rebooting."; exit 1; }
up "$HLP" --to /tmp --keep-part
GOT=$(size_on_unit /tmp/cpvc111d.part)
[ "$GOT" = "$HSIZE" ] || { echo "ABORT: the shell sees /tmp/cpvc111d.part as '${GOT:-nothing}' bytes, expected $HSIZE. Not rebooting."; exit 1; }

echo "== install (remount rw -> copy to .new -> rename over -> remount ro)"
u --timeout 90 ". /tsd/etc/persistence/esd/scripts/util_mount.sh; mkdir -p /tsd/lib/mibr
cp -f /tmp/libaltscreen111.so.part /tsd/lib/mibr/libaltscreen111.so.new || echo 'COPY FAILED'
chmod 755 /tsd/lib/mibr/libaltscreen111.so.new
mv -f /tsd/lib/mibr/libaltscreen111.so.new /tsd/lib/mibr/libaltscreen111.so || echo 'RENAME FAILED'
cp -f /tmp/cpvc111d.part /tsd/lib/mibr/cpvc111d.new || echo 'COPY FAILED'
chmod 755 /tsd/lib/mibr/cpvc111d.new
mv -f /tsd/lib/mibr/cpvc111d.new /tsd/lib/mibr/cpvc111d || echo 'RENAME FAILED'
. /tsd/etc/persistence/esd/scripts/util_mount_ro.sh; ls -l /tsd/lib/mibr/"
GOT=$(size_on_unit /tsd/lib/mibr/libaltscreen111.so)
[ "$GOT" = "$SIZE" ] || { echo "ABORT: installed library is '${GOT:-missing}' bytes, expected $SIZE. Not rebooting."; exit 1; }
GOT=$(size_on_unit /tsd/lib/mibr/cpvc111d)
[ "$GOT" = "$HSIZE" ] || { echo "ABORT: installed helper is '${GOT:-missing}' bytes, expected $HSIZE. Not rebooting."; exit 1; }
echo "INSTALLED and verified (library $SIZE bytes, helper $HSIZE bytes)"

echo "== reboot (NEVER slay SAL -- the watchdog takes the whole unit down)"
u --timeout 30 "ksh /tsd/etc/persistence/esd/scripts/util_reboot.sh >/dev/null 2>&1 & echo REBOOT" || true
sleep 28; for i in $(seq 1 30); do nc -z -w 2 "$UNIT_HOST" 23 2>/dev/null && { echo "unit back"; break; }; sleep 5; done
sleep 8; u "pidin -p tsd.mibstd2.sal.main mem | grep altscreen | head -1"
echo "== cockpit helper (starts once CarPlay feeds the cockpit; nothing here before that is normal)"
u "pidin -p cpvc111d 2>/dev/null | head -3; grep -h 'cockpit:\|cpvc111d:' /tmp/cpvc_111.log 2>/dev/null | tail -5" || true
