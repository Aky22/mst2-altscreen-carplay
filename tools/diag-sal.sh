#!/usr/bin/env bash
# Evidence for "CarPlay on the head unit freezes after a minute or two and restarts".
# Read-only on the unit: nothing here changes a file or a process there.
#
#   tools/diag-sal.sh collect          once: persisted logs, system log, SAL's restart
#                                      policy, crash dumps, memory -- run this FIRST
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
    echo "== persisted event log (survives ignition)"
    tools/unit_get.py /tsd/var/cpvc/events.log "$OUT/events.log" || echo "  none"
    tools/unit_get.py /tsd/var/cpvc/events.log.1 "$OUT/events.log.1" 2>/dev/null || true
    echo "== /tmp logs (survive a SAL restart, not a unit reboot)"
    for f in altscreen111.log cpvc_111.log; do
        tools/unit_get.py "/tmp/$f" "$OUT/$f" || echo "  /tmp/$f is not there"
    done
    echo "== state"
    u "echo '== uptime / date'; date; pidin info | head -3
echo '== SAL'; pidin -p $SAL | head -3
pidin -p $SAL mem | head -4
echo '== hook loaded?'; pidin -p $SAL mem | grep -i altscreen | head -1
echo '== SAL block in cpu.conf (restart policy, LD_PRELOAD)'
grep -n -A25 'service iMX6.SAL' /tsd/etc/system/cpu.conf | head -30
echo '== crash dumps'
ls -l /var/dumps /tsd/var/dumps /tmp/*.core /var/log 2>/dev/null | tail -20
echo '== HMI jar and cluster config'
ls -l /tsd/hmi/HMI/jar/NavActiveIgnore.jar; ls -l /tsd/var/cpvc/ 2>/dev/null
echo '== largest processes by heap would need awk; free memory over time is in watch'
echo '== system log, filtered'
$SLOG" > "$OUT/state.txt" 2>&1 || true
    cat "$OUT/state.txt"
    echo
    echo "== SAL restarts (LOAD = one SAL start), core-lock STUCK/SLOW, teardowns"
    grep -n -i -E 'LOAD libaltscreen|STUCK|SLOW |lockstat|RUNNING:|session torn|SINK DISABLED|tearing|heartbeat' \
        "$OUT/altscreen111.log" "$OUT/cpvc_111.log" "$OUT/events.log" 2>/dev/null | tail -40 || true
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
