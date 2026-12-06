#!/bin/ksh
# GEM button: switch the cockpit alt screen back on (removes alt-off and both kill
# switches). Read once per SAL start, hence the restart.
D=/tsd/var/cpvc
rm -f $D/alt-off $D/off /tmp/cpvc_off
echo "$(date +%s 2>/dev/null) GEM button: cockpit ON (alt-off removed), restarting the unit" >> $D/events.log
sync
if [ -f /tsd/etc/persistence/esd/scripts/util_reboot.sh ]; then
    ksh /tsd/etc/persistence/esd/scripts/util_reboot.sh
else
    echo "$(date +%s 2>/dev/null) GEM button: util_reboot.sh missing; restart the unit by hand" >> $D/events.log
fi
