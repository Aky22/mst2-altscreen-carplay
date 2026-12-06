#!/bin/ksh
# GEM button: undo "hide". The picture comes back on the next keyframe.
rm -f /tmp/cpvc_off
echo "$(date +%s 2>/dev/null) GEM button: cockpit picture shown again (/tmp/cpvc_off removed)" >> /tsd/var/cpvc/events.log
