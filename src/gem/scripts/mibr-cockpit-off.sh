#!/bin/ksh
# GEM button: switch the cockpit alt screen off for good. With alt-off present the library
# stays loaded but SAL declares no alt screen, so the phone sees a stock head unit (the
# configuration that drove without drops). Read once per SAL start, hence the restart.
D=/tsd/var/cpvc
mkdir -p $D
touch $D/alt-off
echo "$(date +%s 2>/dev/null) GEM button: cockpit OFF (alt-off set), restarting the unit" >> $D/events.log
sync
if [ -f /tsd/etc/persistence/esd/scripts/util_reboot.sh ]; then
    ksh /tsd/etc/persistence/esd/scripts/util_reboot.sh
else
    echo "$(date +%s 2>/dev/null) GEM button: util_reboot.sh missing; restart the unit by hand" >> $D/events.log
fi
