# Plan: steering-wheel zoom for the CarPlay map

Status: **Step 1 tested in the car on 5 Dec 2026: dispatched, status 0, no zoom**
(outcome 2 below). Four markers, each answered by the phone in 2-6 ms with status 0;
the cockpit map did not move -- with Apple Maps and with Waze alike. The
reply dictionary was discarded; it is now dumped (`GEN2 FLIGHT DUMP
command=changeMapZoomLevel path=diag.response ...`). Next: repeat parked with Apple
Maps on the cockpit and read the reply. If that is empty too, the remaining lead is the
alt screen's declaration: it goes out with `features=0` and no input device, where the
stock display declares `features=10`. Changing the declaration is the riskier exercise
this plan stops at. It is now an opt-in switch for a parked test:
`/tsd/var/cpvc/mibr-carplay111-alt-features` holding 0..31 replaces the declared value
(2 = knobs, by Apple's AirPlay numbering as recalled, unverified), logged as
`alt screen declared with features=N` in events.log; remove the file and cycle the
ignition to undo. Step 2 not started. Step 1 notes:
- Builder `command_map_zoom()`, markers handled in `gen2_process_zoom_marker()`
  (`libaltscreen111_gen2.c`).
- Gate getter is `vc111_map_gate()` in `alt111_vc111.c`, declared beside the other
  `vc111_*` entry points in `libaltscreen111_gen2.c`, not in `include/alt111.h`
  (that header is unchanged upstream; see `src/altscreen111-mst2/UPSTREAM.md`). Besides
  the capture check it also requires the sink to be running, not stepped aside, and not
  showing the splash. It returns the reason; a held-back step is logged once per reason,
  so Step 2's wheel turns over the stock map will not flood the log.
- Log lines to look for: `gen2 DIAG marker zoom-in zoomDirection=0`,
  `gen2 DIAG dispatched command=changeMapZoomLevel`,
  `gen2 DIAG completion command=changeMapZoomLevel status=N`, or
  `gen2 DIAG marker zoom-in held back: <reason>`.
- Build warnings unchanged (hook=7, dump=1).

Written 4 Dec 2026 as a hand-off. Read
[../CLUSTER-ZOOM.md](../CLUSTER-ZOOM.md) first; this plan is the implementation of it.

## Goal

The zoom wheel on the steering wheel zooms the CarPlay map on the Virtual Cockpit, as it
already does for the stock map.

## State of the car this plan starts from

- Library deployed (`tools/deploy.sh`) and configuration persisted (`tools/persist.sh`).
  Whether the `LD_PRELOAD` line is in `/tsd/etc/system/cpu.conf` was not verified from
  here; check with
  `tools/unit.py "grep altscreen /tsd/etc/system/cpu.conf; ls -l /tsd/lib/mibr/ /tsd/var/cpvc/"`.
- HMI overlay fix installed and confirmed working: `NavActiveIgnore.jar` carries
  `CarPlayModeHandling` with `getNavigationType` returning 1 instead of 2 for phone
  navigation ([../HMI-OVERLAY.md](../HMI-OVERLAY.md)).
- Stock copy of the jar: `unit-logs/hmi/NavActiveIgnore.unit.jar` (7624 B) and
  `build/backup-20261203-2108/NavActiveIgnore.jar`. The file
  `build/backup-20261203-2108/NavActiveIgnore.stock.jar` is **0 bytes** — not a backup.
- `MIBHMI.jxe` has not been pulled yet.

## Approach

Two steps. Step 2 is only started after Step 1 has zoomed the map in the car.

### Step 1 — zoom command from the library, triggered by a marker file (low risk)

Proves the one unknown that matters: does the phone accept `changeMapZoomLevel` on MST2.
Touches only the C library; nothing runs unless a marker file is created.

1. In `src/altscreen111-mst2/libaltscreen111_gen2.c`, next to `command_force_keyframe()`
   (~line 2490), add a builder:
   ```
   type   = changeMapZoomLevel
   params = { uuid: g_alt_uuid, zoomDirection: 0 (in) | 1 (out) }
   ```
   `zoomDirection` is a **number**, not a string: use `set_i64(params,"zoomDirection",d)`,
   as `command_update_view()` does for `viewAreaIndex` (~line 2567). Not `set_str`.
2. Add two markers beside the existing ones (~line 338):
   `/tmp/mibr-alt111-zoom-in`, `/tmp/mibr-alt111-zoom-out`. Handle them in
   `gen2_process_diag_markers()` (~line 3016) exactly like `keyframe-only`: `unlink`,
   log, `gen2_dispatch_diag_command("changeMapZoomLevel", ...)`.
   - One marker = one step. Multiple touches before the next poll coalesce into one,
     which is acceptable for a test.
   - The diag dispatcher is out-of-band from the serialized controller (see the comment
     at ~line 2937). Fine for zoom: it has no ACK and does not change UI state. Do not
     route it through `alt111_control_*`.
3. Gate: only send when the cockpit is on our picture. The sink's check is
   `v_dpy_counter(&capturing)` in `src/alt111_vc111.c` (~line 1084), static to that
   file — expose a small getter in `include/alt111.h` rather than duplicating the parse.
   Caveat from FINDINGS ("capture buffer is not a reliable sign..."): the buffer can stay
   set while DisplayManager has stopped; acceptable for a gate on a harmless command.
   If the gate blocks, log it once — a silent no-op will read as "phone refused".
4. Build: `./build.sh` (Docker must be running). Warnings count is printed; keep it
   unchanged.
5. Test at the car, CarPlay map on the cockpit, parked:
   ```bash
   tools/deploy.sh            # then cycle the ignition — deploy's reboot leaves the cockpit dark
   tools/unit.py "touch /tmp/mibr-alt111-zoom-in"
   tools/unit.py "touch /tmp/mibr-alt111-zoom-out"
   tools/unit.py "grep -i zoom /tmp/altscreen111.log | tail"
   ```
   Try Apple Maps and Waze/Google Maps. Record: dispatched? completion status? did the
   cluster map zoom? does the radio-display map zoom too (it should not)?
6. Outcome:
   - **Zooms** → document in CLUSTER-ZOOM.md and ROADMAP, go to Step 2.
   - **Dispatched, status 0, no zoom** → the phone ignores it for this display. Check
     whether the alt screen must declare an input device (CLUSTER-ZOOM.md, "The old
     assumption"). Stop and report; that is a different, riskier exercise.
   - **Dispatch fails** → read the completion status in the log before changing anything.

Rollback: redeploy the previous build. Nothing persists from a marker (`/tmp` is RAM).

### Step 2 — detect the wheel in the HMI (medium risk)

1. Pull and convert the HMI image: `tools/pull-jxe.sh`, then jxe2jar (external, not in
   this repo) on `unit-logs/hmi/MIBHMI.jxe`. Extract
   `de/vw/mib/bap/mqbab2/navsd/functions/MapScale.class`.
2. **First a log-only shadow.** It is unknown whether the cluster still sends `MapScale`
   while our window covers the stock map. Shadow class = stock behaviour unchanged +
   append one line (steps, zoom type) to a file in `/tmp`. Install, turn the wheel with
   the CarPlay map up, read the file. No line → the request does not arrive here; stop.
3. Then the real shadow: keep the stock `setMapScaleSteps` call, and additionally create
   `/tmp/mibr-alt111-zoom-in` for `steps == 1` / `-zoom-out` for `steps == -1`.
   - A marker file instead of the UDP socket in CLUSTER-ZOOM.md: the library already
     polls for files, so no listener, port or thread is needed.
   - Step zoom only. Continuous (`127` / `-128` until `ZOOM_TYPE_CONTINUOUS_STOP`) is a
     later item.
   - Swallow every exception in the added code: a throw here must never break the stock
     zoom or the BAP function.
4. Add the class to the override jar the way `tools/set-cluster-fps.sh` adds
   `ChangeDataRateSequence` (download, edit with `zipfile`, write back whole, read back
   and compare). Writing needs `mount -u -o rw /dev/hd0t177 /` first, every boot, and
   only overwrites an existing file.
5. Install parked. Reboot with `util_reboot.sh`, then cycle the ignition.

Risk and recovery: a broken class can stop the HMI from starting. Telnet does not depend
on the HMI — remount and upload `unit-logs/hmi/NavActiveIgnore.unit.jar` **plus the
overlay patch** (the stock jar does not carry the overlay fix), or the patched jar from
before Step 2. Keep a copy of the pre-Step-2 jar before writing.

## Rules (from INSTALL.md / FINDINGS.md)

- Never `slay` SAL; reboot with `util_reboot.sh`.
- After any head-unit-only reboot, cycle the ignition or switch the cockpit map source
  once, or the cockpit stays dark — that is not a regression.
- Test new HMI or library behaviour parked, not on a drive.

## Not in scope

Continuous zoom, zoom on the radio display, any change to the alt screen's input-device
declaration, the frame-rate work.

## Open questions

- Does `changeMapZoomLevel` work on MST2? (Step 1 answers it.)
- Does `MapScale` reach the head unit while the CarPlay picture is up? (Step 2.2.)
- Does jxe2jar convert this firmware's `MIBHMI.jxe` cleanly? Untested here.
