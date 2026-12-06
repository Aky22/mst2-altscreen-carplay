#!/usr/bin/env bash
# Put the "CarPlay cockpit" screen into the Green Engineering Menu (GEM) of the unit:
# buttons to switch the cockpit alt screen off/on (with a restart) and to hide/show the
# picture until the next restart. See src/gem/.
#
#   tools/install-gem-menu.sh          install (or update)
#   tools/install-gem-menu.sh remove   take the screen and its scripts off again
#
# GEM reads its screens when the HMI starts, so the screen appears after the next restart
# of the unit. GEM itself has to be enabled (developer mode in the unit's adaptation),
# which it is wherever the MIB STD2 Toolbox screens already show up.
set -e; . "$(dirname "$0")/_common.sh"; need_link
ESD=/tsd/etc/persistence/esd
G="$R/src/gem"
SCRIPTS="mibr-cockpit-off.sh mibr-cockpit-on.sh mibr-cockpit-hide.sh mibr-cockpit-show.sh"
size_on_unit() { u "ls -l $1 2>/dev/null" | tr -d '\r' | awk -v f="$1" '$NF==f {print $5}' | tail -1; }

if [ "${1:-}" = remove ]; then
    u --timeout 60 ". $ESD/scripts/util_mount.sh
rm -f $ESD/mibr-cockpit.esd $(for s in $SCRIPTS; do printf '%s ' "$ESD/scripts/$s"; done)
. $ESD/scripts/util_mount_ro.sh; ls $ESD | grep -c mibr-cockpit || true"
    echo "REMOVED (the screen disappears after the next restart; alt-off is left as it is)"
    exit 0
fi

echo "== upload"
FILES="$G/mibr-cockpit.esd"
for s in $SCRIPTS; do FILES="$FILES $G/scripts/$s"; done
# shellcheck disable=SC2086
up $FILES --to /tmp --keep-part

echo "== install (remount rw -> copy -> remount ro)"
CMD=". $ESD/scripts/util_mount.sh
cp -f /tmp/mibr-cockpit.esd.part $ESD/mibr-cockpit.esd || echo 'COPY FAILED'"
for s in $SCRIPTS; do
    CMD="$CMD
cp -f /tmp/$s.part $ESD/scripts/$s || echo 'COPY FAILED'
chmod 755 $ESD/scripts/$s"
done
CMD="$CMD
. $ESD/scripts/util_mount_ro.sh
rm -f /tmp/mibr-cockpit*.part"
u --timeout 90 "$CMD"

echo "== verify"
fail=0
check() {
    local want got
    want=$(wc -c < "$1" | tr -d ' ')
    got=$(size_on_unit "$2")
    if [ "$got" = "$want" ]; then echo "ok   $2 ($got B)"; else echo "BAD  $2 is '${got:-missing}' B, expected $want"; fail=1; fi
}
check "$G/mibr-cockpit.esd" "$ESD/mibr-cockpit.esd"
for s in $SCRIPTS; do check "$G/scripts/$s" "$ESD/scripts/$s"; done
u "ls $ESD/scripts/util_reboot.sh >/dev/null 2>&1 && echo 'util_reboot.sh present' || echo 'WARNING: util_reboot.sh missing: the OFF/ON buttons will set the switch but not restart'"
[ "$fail" = 0 ] || { echo "INSTALL INCOMPLETE"; exit 1; }
echo "INSTALLED. Restart the unit once; then GEM (hold MENU ~10 s) -> CarPlay cockpit."
