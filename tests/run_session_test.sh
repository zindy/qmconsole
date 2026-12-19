#!/usr/bin/env bash
# End-to-end session test for qmconsole.
#
# Runs the real binary against tests/stub_qm_vncproxy.py using the null
# display (--display null), which renders into memory, so the whole stack
# (fork/exec of the proxy, RFB handshake, Raw + CopyRect decoding, scaling,
# teardown) is exercised without a Proxmox host, a VM, or a GPU. The null
# display never opens /dev/dri or /dev/input, so this is safe to run on a
# machine whose own keyboard and screen are in use.
#
# Usage: tests/run_session_test.sh
set -u

cd "$(dirname "$0")/.." || exit 1

BIN=./qmconsole
STUB=tests/stub_qm_vncproxy.py
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

fail=0
pass() { printf '  ok   %s\n' "$1"; }
bad()  { printf '  FAIL %s\n' "$1"; fail=1; }

check() { # check <description> <grep-expr>
  if grep -qE "$2" "$WORK/log"; then pass "$1"; else
    bad "$1 (pattern: $2)"; fi
}

if [ ! -x "$BIN" ]; then
  echo "qmconsole not built; run 'make' first" >&2
  exit 1
fi

echo "== session: handshake, Raw + CopyRect, key/pointer, clean teardown =="

# QMSTUB_RECTS bounds the stub so the session ends by itself and we can observe
# EOF-driven teardown instead of killing it.
QMSTUB_RECTS=3 \
QMSTUB_LOG="$WORK/log" \
timeout 25 "$BIN" -v 101 --qm "$STUB" --fullscreen --no-cursor \
  --display null:640x480 --scale native \
  >"$WORK/stdout" 2>"$WORK/stderr"
rc=$?

# 0 = clean exit, 124 = timeout (stub never finished / client hung).
[ "$rc" -eq 0 ] && pass "clean exit (rc=0)" || bad "unexpected exit code $rc"

check "client sent RFB 3.8 version"      "client_version:b'RFB 003.008"
check "ticket passed to proxy (LC_PVE_TICKET)" "ticket_len:8"
check "selected VNC authentication"      "security_selected:2"
check "VNC challenge answered correctly" "auth:ok"
check "negotiated 640x480 framebuffer"  "serverinit:640x480"
check "sent SetPixelFormat"              "setpixelformat"
check "sent SetEncodings"                "encodings:[1-9]"
check "sent FramebufferUpdateRequest"    "fbreq:"
check "received Raw + CopyRect rects"    "sent_rect:2"
check "reached the bounded rect limit"   "rect_limit_reached:3"
check "stub saw EOF, not a hard kill"    "^eof:"
check "stub exited through its own path" "^exit$"

echo "== authentication paths =="
# Wrong password: the stub verifies against a different one, as QEMU would on
# a mismatch. The client must fail cleanly and say why, not hang or paint.
env QMSTUB_WRONG_PASSWORD=1 QMSTUB_LOG="$WORK/log4" \
  timeout 25 "$BIN" 101 --qm "$STUB" --display null:640x480 \
  >/dev/null 2>"$WORK/stderr4"
rc4=$?
[ "$rc4" -eq 1 ] && pass "wrong password: exits 1" || bad "wrong password: exit code $rc4 (want 1)"
grep -q "VNC authentication failed: Authentication failed" "$WORK/stderr4" \
  && pass "wrong password: reason reported" \
  || bad "wrong password: no reason on stderr ($(head -c 200 "$WORK/stderr4" | tr '\n' ' '))"
grep -q "auth:fail" "$WORK/log4" && pass "wrong password: stub saw a bad response" \
  || bad "wrong password: stub did not see auth:fail"

# The None fallback still works if a server ever offers it.
env QMSTUB_AUTH=none QMSTUB_RECTS=1 QMSTUB_LOG="$WORK/log5" \
  timeout 25 "$BIN" 101 --qm "$STUB" --display null:640x480 >/dev/null 2>&1
grep -q "security_selected:1" "$WORK/log5" && grep -q "serverinit:640x480" "$WORK/log5" \
  && pass "security type None still accepted" || bad "None fallback broken"

# A proxy that dies before speaking RFB (the log that prompted this: qm exiting
# with an error). Must give a non-zero exit and a pointer to the cause, and,
# with a real display, never take the screen over.
timeout 25 "$BIN" 101 --qm /bin/false --display null:640x480 >/dev/null 2>"$WORK/stderr6"
rc6=$?
[ "$rc6" -eq 1 ] && pass "proxy dies early: exits 1" || bad "proxy dies early: exit code $rc6 (want 1)"
grep -q "could not attach to vm 101" "$WORK/stderr6" && pass "proxy dies early: says so" \
  || bad "proxy dies early: no explanation ($(head -c 200 "$WORK/stderr6" | tr '\n' ' '))"

echo "== pixels: what reaches the screen is what the guest drew =="
# Raw frame (gradient) then one CopyRect, shown 1:1. The second copy overlaps
# itself downwards, the way scrolling does; a naive row-by-row copy corrupts it.
pixel_run() { # pixel_run <description> <spec: dx,dy,w,h,sx,sy | block:x,y,w,h>
  blk=""; cpy="0,0,160,120,8,8"
  case "$2" in block:*) blk="${2#block:}" ;; *) cpy="$2" ;; esac
  env QMSTUB_RECTS=2 QMSTUB_COPY="$cpy" ${blk:+QMSTUB_BLOCK="$blk"} QMSTUB_LOG="$WORK/log2" \
  timeout 25 "$BIN" 101 --qm "$STUB" --display null:640x480 --scale native \
    --dump "$WORK/screen.ppm" >/dev/null 2>"$WORK/stderr2"
  rc2=$?
  if [ "$rc2" -ne 0 ]; then bad "$1: exit code $rc2"; return; fi
  if out=$(python3 tests/check_screen.py "$WORK/screen.ppm" "$2" 2>&1); then
    pass "$1"
  else
    bad "$1: $out"
  fi
}
pixel_run "Raw + CopyRect (overlap upwards)"   "0,0,160,120,8,8"
pixel_run "Raw + CopyRect (overlap downwards)" "0,8,160,120,0,0"
pixel_run "Raw + CopyRect (overlap sideways)"  "8,0,160,120,0,0"
pixel_run "partial Raw block at a non-zero origin" "block:200,150,100,60"

echo "== scaling: fit letterboxes, fill stretches =="
# 640x480 guest on a 1280x800 screen: fit -> 1066x800 centred (bars left and
# right), fill -> whole screen. Check the bar is black and the guest is not.
scale_run() { # scale_run <mode> <description> <python expr on at(x,y)> [WxH of the screen]
  QMSTUB_RECTS=1 QMSTUB_LOG="$WORK/log3" \
  timeout 25 "$BIN" 101 --qm "$STUB" --display null:"${4:-1280x800}" --scale "$1" \
    --dump "$WORK/scale.ppm" >/dev/null 2>&1
  if python3 - "$WORK/scale.ppm" "$3" <<'PY'
import sys
data = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = (int(v) for v in data[1].split())
px = data[3]
at = lambda x, y: tuple(px[(y * w + x) * 3:(y * w + x) * 3 + 3])
sys.exit(0 if eval(sys.argv[2]) else 1)
PY
  then pass "$2"; else bad "$2"; fi
}
scale_run fit  "fit: left bar black, centre is guest"  "at(10, 400) == (0,0,0) and at(640, 400) != (0,0,0)"
scale_run fill "fill: guest reaches the left edge"     "at(10, 400) != (0,0,0)"
# 1:1 (a 640x480 guest). On a 1280x800 screen it is centred at (320,160) with a
# black border; the guest's corner pixels are gradient(0,0) = (0,255,255) and
# gradient(639,479) = (254,1,255).
scale_run native "native: smaller guest centred, black border" \
  "at(319,400)==(0,0,0) and at(320,160)==(0,255,255) and at(959,639)==(254,1,255) and at(960,639)==(0,0,0) and at(500,159)==(0,0,0) and at(500,640)==(0,0,0) and at(5,5)==(0,0,0)"
# On a 320x240 screen only the guest's top-left 320x240 is shown (the viewport
# starts there): its pixel (319,239) is gradient(319,239) = (127,129,255).
scale_run native "native: larger guest shows its top-left first" \
  "at(0,0)==(0,255,255) and at(319,239)==(127,129,255)" 320x240

echo "== binary is fully static =="
if ldd "$BIN" 2>&1 | grep -qiE 'not a dynamic|statically linked'; then
  pass "no dynamic dependencies"
else
  bad "qmconsole is dynamically linked: $(ldd "$BIN" 2>&1 | head -3 | tr '\n' ' ')"
fi

echo "== diagnostics: -v says what arrived and whether it was black =="
grep -q "session summary: 3 updates, 3 rects (2 raw = 614400 px, 1 copy)" "$WORK/stderr" \
  && pass "summary counts updates, rects and pixels" \
  || bad "summary counts wrong ($(grep summary "$WORK/stderr" | head -c 200))"
grep -q "guest image 307200 of 307200 pixels non-black" "$WORK/stderr" \
  && pass "summary: a drawn guest is non-black" || bad "summary: drawn guest not reported as drawn"
grep -q "display: null display 640x480" "$WORK/stderr" && pass "display mode logged" \
  || bad "display mode not logged"
# A blank guest, as from a VM whose emulated display is off (GPU passthrough):
# the session works, nothing crashes, and the log says exactly why the screen
# is black.
env QMSTUB_BLACK=1 QMSTUB_RECTS=2 QMSTUB_LOG="$WORK/log7" \
  timeout 25 "$BIN" -v 101 --qm "$STUB" --display null:640x480 --scale native \
  >/dev/null 2>"$WORK/stderr7"
grep -q "guest image 0 of 307200 pixels non-black" "$WORK/stderr7" \
  && pass "blank guest is reported as 0 non-black pixels" \
  || bad "blank guest not diagnosed ($(grep summary "$WORK/stderr7" | head -c 200))"

echo "== guest pointer type (QEMU pointer-type-change) =="
# The client asks for the pseudo-encoding, and reacts to what the guest says:
# a tablet (absolute) or a plain mouse (relative). Rendering must be unaffected.
grep -q "ptr_type_change:1" "$WORK/log" && pass "client advertises pointer-type-change" \
  || bad "client did not advertise pointer-type-change"
for mode in absolute relative; do
  env QMSTUB_POINTER=$mode QMSTUB_RECTS=2 QMSTUB_LOG="$WORK/log8" \
    timeout 25 "$BIN" -v 101 --qm "$STUB" --display null:640x480 --scale native \
    --dump "$WORK/screen8.ppm" >/dev/null 2>"$WORK/stderr8"
  rc8=$?
  if [ "$rc8" -eq 0 ] && grep -q "guest pointer: $mode" "$WORK/stderr8"; then
    pass "guest pointer reported as $mode"
  else
    bad "guest pointer $mode: rc=$rc8 ($(grep 'guest pointer' "$WORK/stderr8" | head -c 120))"
  fi
  if python3 tests/check_screen.py "$WORK/screen8.ppm" "0,0,160,120,8,8" >/dev/null 2>&1; then
    pass "rendering unaffected by the $mode notice"
  else
    bad "rendering broken by the $mode notice"
  fi
done

echo "== --query: sizes of the local display and of the VM's console =="
q() { # q <display WxH> -> stdout in $WORK/q.out, rc in qrc
  timeout 20 "$BIN" --query --display null:"$1" 101 --qm "$STUB" >"$WORK/q.out" 2>"$WORK/q.err"
  qrc=$?
}
q 1024x768
[ "$qrc" -eq 0 ] && grep -q "local display: null display 1024x768" "$WORK/q.out" \
  && grep -q 'vm 101 console: 640x480  ("stub-vm")' "$WORK/q.out" \
  && pass "reports the display and the VM's console size and name" \
  || bad "query output wrong: $(tr '\n' '|' < "$WORK/q.out")"
grep -q "smaller than the display" "$WORK/q.out" && pass "guest smaller than the display" \
  || bad "no 'smaller' verdict"
q 640x480;  grep -q "the same size as the display" "$WORK/q.out" && pass "guest the same size as the display" \
  || bad "no 'same size' verdict"
q 320x240;  grep -q "larger than the display" "$WORK/q.out" && pass "guest larger than the display" \
  || bad "no 'larger' verdict"
q 800x300;  grep -q "a different shape from the display" "$WORK/q.out" && pass "guest of a different shape" \
  || bad "no 'different shape' verdict"
# It only reports: no frames painted, nothing left running.
[ "$(grep -c . "$WORK/q.out")" -eq 3 ] && pass "prints three lines and exits" || bad "unexpected output length"
timeout 20 "$BIN" --query --display null:1280x800 >"$WORK/q.out" 2>&1
[ $? -eq 0 ] && [ "$(cat "$WORK/q.out")" = "local display: null display 1280x800" ] \
  && pass "--query without a <vmid> reports only the display" \
  || bad "--query alone: $(cat "$WORK/q.out")"
timeout 20 "$BIN" --query --display null:640x480 101 --qm /bin/false >"$WORK/q.out" 2>"$WORK/q.err"
[ $? -eq 1 ] && grep -q "could not attach to vm 101" "$WORK/q.err" \
  && pass "an unreachable VM is an error (exit 1, with the cause)" \
  || bad "unreachable VM not reported"
timeout 20 "$BIN" --query --display null:640x480 abc >/dev/null 2>&1
[ $? -eq 2 ] && pass "a bad <vmid> is still rejected with --query" || bad "bad vmid accepted with --query"
timeout 20 "$BIN" --display null:640x480 >/dev/null 2>&1
[ $? -eq 2 ] && pass "without --query a <vmid> is still required" || bad "missing vmid not rejected"

echo "== kiosk: it never leaves, and it reconnects =="
# A kiosk stopped only by the timeout (rc 124) proves it did not quit by itself.
# --retry-max 1 keeps the retry delay at one second so the test stays short.
kiosk_run() { # kiosk_run <seconds> <stub env...>  -> sets krc; log in $WORK/klog
  secs=$1; shift
  rm -f "$WORK/kcnt" "$WORK/klog" "$WORK/kscreen.ppm"
  env QMSTUB_SESSION_FILE="$WORK/kcnt" QMSTUB_APPEND=1 QMSTUB_LOG="$WORK/klog" "$@" \
    timeout -s TERM "$secs" "$BIN" --kiosk --retry-max 1 101 --qm "$STUB" \
    --display null:640x480 --scale native --dump "$WORK/kscreen.ppm" \
    >/dev/null 2>"$WORK/kerr"
  krc=$?
}

# The VM "reboots" under the session: the proxy dies after the first frame.
kiosk_run 7 QMSTUB_DIE_SESSION=0 QMSTUB_DIE_AFTER=1 QMSTUB_HOLD_AFTER=1
[ "$krc" -eq 124 ] && pass "kiosk keeps running after the proxy dies" \
  || bad "kiosk quit by itself after the proxy died (rc=$krc)"
[ "$(grep -c '^session:' "$WORK/klog")" -ge 2 ] && pass "kiosk started a second session" \
  || bad "kiosk did not reconnect ($(grep -c '^session:' "$WORK/klog") session(s))"
grep -q "connection to vm 101 lost; reconnecting" "$WORK/kerr" && pass "kiosk says it is reconnecting" \
  || bad "kiosk did not say it was reconnecting"
python3 tests/check_screen.py "$WORK/kscreen.ppm" "0,0,0,0,0,0" >/dev/null 2>&1 \
  && pass "after reconnecting the picture is back, at full brightness" \
  || bad "picture wrong after reconnecting"

# The VM is not running yet when the kiosk starts: two failed attempts first.
kiosk_run 8 QMSTUB_FAIL_FIRST=2 QMSTUB_HOLD_AFTER=1
[ "$krc" -eq 124 ] && pass "kiosk keeps retrying while the VM is down" \
  || bad "kiosk gave up while the VM was down (rc=$krc)"
[ "$(grep -c simulated_failure "$WORK/klog")" -eq 2 ] && grep -q "sent_rect:1" "$WORK/klog" \
  && python3 tests/check_screen.py "$WORK/kscreen.ppm" "0,0,0,0,0,0" >/dev/null 2>&1 \
  && pass "it connected as soon as the VM came up and showed it" \
  || bad "kiosk did not pick up the VM once it was running"

# Without --kiosk the same proxy death ends qmconsole (the normal behaviour).
rm -f "$WORK/kcnt" "$WORK/klog"
env QMSTUB_SESSION_FILE="$WORK/kcnt" QMSTUB_APPEND=1 QMSTUB_LOG="$WORK/klog" \
  QMSTUB_DIE_SESSION=0 QMSTUB_DIE_AFTER=1 \
  timeout -s TERM 10 "$BIN" 101 --qm "$STUB" --display null:640x480 >/dev/null 2>"$WORK/kerr"
nrc=$?
[ "$nrc" -ne 124 ] && grep -q "proxy exited" "$WORK/kerr" && [ "$(grep -c '^session:' "$WORK/klog")" -eq 1 ] \
  && pass "without --kiosk a dying proxy still ends qmconsole, with a reason" \
  || bad "non-kiosk behaviour changed (rc=$nrc)"

echo "== no VM configuration was touched =="
# The wrapper must only ever exec `qm vncproxy`; it must not shell out to
# anything that rewrites /etc/pve or the VM's .conf.
if grep -nE '/etc/pve|\.conf|pct |qmconfig|qm rescan' src/*.cpp src/*.hpp \
     >/dev/null 2>&1; then
  bad "source references VM config paths"
else
  pass "no VM config paths referenced in sources"
fi
check "proxy invoked with vmid only" "argv:\['vncproxy', '101'\]"

echo "== diagnostics on stderr are non-fatal =="
if [ -s "$WORK/stderr" ]; then
  printf '%s\n' "  (stderr: $(head -c 200 "$WORK/stderr" | tr '\n' ' '))"
fi
pass "stderr captured"

echo
if [ "$fail" -eq 0 ]; then
  echo "PASS"
else
  echo "FAIL"
fi
exit "$fail"