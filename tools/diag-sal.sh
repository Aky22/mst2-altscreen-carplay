#!/usr/bin/env bash
# Evidence for "CarPlay on the head unit freezes after a minute or two and restarts".
# Read-only on the unit, except collect's temporary bundle in /dev/shmem, removed after.
#
#   tools/diag-sal.sh collect          once: persisted logs, system log, SAL's restart
#                                      policy, crash dumps, memory -- run this FIRST.
#                                      Bundled and gzipped on the unit, pulled over FTP.
#   tools/diag-sal.sh watch [min] [s]  sample SAL every [s] seconds (10) for [min]
#                                      minutes (8): pid, threads, heap, fds, free RAM.
#                                      A pid change = SAL was restarted; a snapshot is
#                                      taken automatically right after it.
#   tools/diag-sal.sh snap [tag]       full thread states + system log now. Run this the
#                                      moment the picture freezes, before the restart.
#
# Output: unit-logs/sal-diag-<stamp>/. Each sample is one line on screen too:
#   time  pid  threads  heap(data)  fds  FreeMem
#
# What the answers mean:
#   pid changes, heap/fds climb steadily before it    -> resource growth (memory, fds)
#   pid changes, heap flat, snap shows threads stuck  -> a hang the supervisor killed
#     in MUTEX/CONDVAR/SEND/REPLY
#   pid changes, system log names a signal (SIGSEGV)  -> a crash; check for a dump
#   pid never changes                                 -> SAL is not being restarted;
#                                                        the restart is the phone or HMI
set -e; . "$(dirname "$0")/_common.sh"; need_link
cd "$R"
SAL=tsd.mibstd2.sal.main
OUT="unit-logs/sal-diag-$(date +%Y%m%d-%H%M%S)"
mkdir -p "$OUT"

# System log: QNX 6.5 has sloginfo; newer images slog2info. Filtered, because the link
# is slow and the full log is mostly noise.
SLOG="{ sloginfo 2>/dev/null || slog2info 2>/dev/null; } | grep -i -E 'sal|restart|died|terminat|signal|SIG[A-Z]|memory|nomem|heartbeat|watchdog|slm|core|dump|altscreen|mibr' | tail -120"

snap() {
    local tag="${1:-manual}" f="$OUT/snap-$(date +%H%M%S)-$tag.txt"
    u "echo '== date'; date
echo '== SAL threads (STATE column: who is blocked on what)'
pidin -p $SAL
echo '== SAL memory (first lines)'
pidin -p $SAL mem | head -6
echo '== FreeMem'; pidin info | head -3
echo '== system log, filtered'
$SLOG
echo '== /tmp/altscreen111.log tail'; tail -40 /tmp/altscreen111.log 2>/dev/null
echo '== /tmp/cpvc_111.log tail'; tail -25 /tmp/cpvc_111.log 2>/dev/null" > "$f" 2>&1 || true
    echo "   snapshot -> $f"
}

case "${1:-collect}" in
collect)
    # Telnet output is slow and FTP is not much faster, so the bytes are cut first: one
    # telnet call builds a bundle on the unit -- state written to a file there, logs copied,
    # everything gzipped if the unit has gzip -- then one FTP session pulls it. The bundle
    # goes to /dev/shmem (RAM; /tmp is flash on some units) and is removed afterwards.
    echo "== bundling on the unit"
    STAGE_OUT=$(u --timeout 240 "D=/dev/shmem/mibr-diag
mkdir -p \$D 2>/dev/null && touch \$D/.w 2>/dev/null || D=/tmp/mibr-diag
rm -rf \$D; mkdir -p \$D
{ echo '== uptime / date'; date; pidin info | head -3
echo '== SAL'; pidin -p $SAL | head -3
pidin -p $SAL mem | head -4
echo '== hook loaded?'; pidin -p $SAL mem | grep -i altscreen | head -1
echo '== cockpit helper'; pidin -p cpvc111d 2>/dev/null | head -4; pidin -p cpvc111d mem 2>/dev/null | head -3; ls -l /dev/shmem/mibr-cpvc111 2>/dev/null
echo '== SAL block in cpu.conf (restart policy, LD_PRELOAD)'
grep -n 'service iMX6.SAL' /tsd/etc/system/cpu.conf; grep -n -i 'LD_PRELOAD' /tsd/etc/system/cpu.conf
echo '== crash dumps'
ls -l /var/dumps /tsd/var/dumps /tmp/*.core /var/log 2>/dev/null | tail -20
echo '== HMI jar and cluster config'
ls -l /tsd/hmi/HMI/jar/NavActiveIgnore.jar; ls -l /tsd/var/cpvc/ 2>/dev/null
for f in /tmp/cpvc_pts-lead-ms /tsd/var/cpvc/pts-lead-ms /tsd/var/cpvc/mibr-carplay111-scale /tsd/var/cpvc/blackbox-sal /tsd/var/cpvc/blackbox-helper; do [ -f \$f ] && echo \$f = \`cat \$f\`; done
echo '== /tmp and /dev/shmem files of ours'
ls -l /tmp/altscreen111.log /tmp/cpvc_111.log /tmp/mibr-* /dev/shmem/ 2>/dev/null
echo '== system log, filtered'
$SLOG; } > \$D/state.txt 2>&1
sloginfo > \$D/slog.txt 2>&1
ifconfig -a > \$D/net.txt 2>&1
for f in /tsd/var/cpvc/events.log /tsd/var/cpvc/events.log.1 /tmp/altscreen111.log /tmp/cpvc_111.log /dev/shmem/iap2_carplay.log /dev/shmem/drext.log; do
  [ -f \$f ] && cp \$f \$D/ 2>/dev/null
done
Z=raw; gzip -c \$D/state.txt > \$D/.z 2>/dev/null && [ -s \$D/.z ] && Z=gzip; rm -f \$D/.z \$D/.w
if [ \$Z = gzip ]; then for f in \$D/*; do gzip -f \$f; done; fi
echo STAGE=\$D Z=\$Z
for f in \$D/*; do [ -f \$f ] && echo FILE \${f##*/}; done
ls -l \$D") || { echo "$STAGE_OUT"; echo "ABORT: bundling on the unit failed"; exit 1; }
    STAGE=$(echo "$STAGE_OUT" | tr -d '\r' | sed -n 's/^STAGE=\([^ ]*\).*/\1/p' | tail -1)
    FILES=$(echo "$STAGE_OUT" | tr -d '\r' | sed -n 's/^FILE //p')
    echo "$STAGE_OUT" | tr -d '\r' | grep -v '^FILE ' || true
    [ -n "$STAGE" ] && [ -n "$FILES" ] || { echo "ABORT: no bundle on the unit"; exit 1; }

    echo "== FTP pull from $STAGE"
    # shellcheck disable=SC2086
    tools/unit_get.py --dir "$STAGE" "$OUT" $FILES || echo "  (some files failed, see above)"
    for g in "$OUT"/*.gz; do [ -f "$g" ] && gunzip -f "$g"; done
    u "rm -rf $STAGE" >/dev/null 2>&1 || true

    cat "$OUT/state.txt" 2>/dev/null
    echo
    echo "== SAL restarts (LOAD = one SAL start), core-lock STUCK/SLOW, receiver stalls, teardowns"
    grep -n -i -E 'LOAD libaltscreen|STUCK|SLOW |lockstat|RUNNING:|RX |SOCKETS|IFSTATS|io pid|decoder|keyframe|frame queue reset|session torn|SINK DISABLED|tearing|heartbeat|cockpit:|cpvc111d:|black box' \
        "$OUT/altscreen111.log" "$OUT/cpvc_111.log" "$OUT/events.log" 2>/dev/null | tail -40 || true
    # USB link health: the NCM driver logs a broken transfer header as "NTH16 mismatch";
    # bursts of these came before every link stall seen so far.
    echo; echo "== USB link (NCM) errors per minute, from the system log (UTC)"
    LC_ALL=C grep -a 'NTH16' "$OUT/slog.txt" 2>/dev/null | awk '{print $3}' | cut -c1-5 | uniq -c || true
    echo; echo "Saved in $OUT"
    ;;
watch)
    MIN="${2:-8}"; STEP="${3:-10}"
    END=$(( $(date +%s) + MIN * 60 )); LAST=""
    echo "time      pid        thr  heap      fds  FreeMem" | tee "$OUT/samples.txt"
    while [ "$(date +%s)" -lt "$END" ]; do
        RAW=$(u "pidin -p $SAL | head -2 | tail -1; echo @@; pidin -p $SAL | wc -l
echo @@; pidin -p $SAL mem | head -2 | tail -1; echo @@; pidin -p $SAL fds | wc -l
echo @@; pidin info | grep -o 'FreeMem:[^ ]*'" 2>/dev/null || echo "LINK-ERROR")
        echo "$RAW" >> "$OUT/raw.txt"; echo "----" >> "$OUT/raw.txt"
        LINE=$(echo "$RAW" | awk -v t="$(date +%H:%M:%S)" '
            /^@@/ {i++; next}
            i==0 && NF {pid=$1}
            i==1 && NF {thr=$1-1}
            i==2 && NF {heap=$(NF-1)}
            i==3 && NF {fds=$1}
            i==4 && NF {free=$1}
            END {printf "%s  %-9s  %-3s  %-8s  %-3s  %s", t, pid?pid:"-", thr, heap, fds, free}')
        PID=$(echo "$LINE" | awk '{print $2}')
        if [ -n "$LAST" ] && [ "$PID" != "$LAST" ]; then
            LINE="$LINE   <== SAL PID CHANGED ($LAST -> $PID)"
        fi
        echo "$LINE" | tee -a "$OUT/samples.txt"
        if [ -n "$LAST" ] && [ "$PID" != "$LAST" ]; then snap "after-restart"; fi
        [ "$PID" != "-" ] && LAST="$PID"
        sleep "$STEP"
    done
    echo "Saved in $OUT"
    ;;
snap) snap "${2:-manual}" ;;
*) sed -n 2,14p "$0"; exit 1 ;;
esac
