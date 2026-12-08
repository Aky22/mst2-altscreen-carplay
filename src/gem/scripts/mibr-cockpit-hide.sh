#!/bin/ksh
# GEM button: take our picture off the cockpit now, until the next restart. The session
# kill switch: the sink tears its context down within seconds and the built-in map comes
# back. The alt screen stays declared, so the phone keeps sending the stream -- for that,
# use "Cockpit OFF".
touch /tmp/cpvc_off
echo "$(date +%s 2>/dev/null) GEM button: cockpit picture hidden until restart (/tmp/cpvc_off)" >> /tsd/var/cpvc/events.log
