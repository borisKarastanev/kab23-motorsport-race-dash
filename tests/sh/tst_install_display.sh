#!/bin/bash
# install.sh's screen selection (DASH_DISPLAY) and rotation (DASH_ROTATION).
#
# Usage: tst_install_display.sh <repo-root>
# Sources only the marked "display helpers" block of install.sh and points its
# paths at a temp dir; sudo and systemctl are stubbed, so nothing privileged runs.

set -u

REPO="${1:?usage: $0 <repo-root>}"
INSTALL_SH="$REPO/install.sh"

failures=0
pass()   { echo "PASS: $1"; }
fail()   { echo "FAIL: $1"; failures=$((failures + 1)); }
check()  { local d="$1"; shift; if "$@"; then pass "$d"; else fail "$d"; fi; }

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

HELPERS="$WORK/helpers.sh"
sed -n '/^# --- display helpers/,/^# --- end display helpers ---$/p' "$INSTALL_SH" > "$HELPERS"
if ! grep -q '^apply_display()' "$HELPERS"; then
    echo "FAIL: could not extract the display helpers block from install.sh"
    exit 1
fi

sudo()      { "$@"; }
systemctl() { :; }
# BSD sed (macOS dev machines) needs an argument to -i.
if ! sed --version > /dev/null 2>&1; then
    sed() { if [ "${1:-}" = -i ]; then shift; command sed -i '' "$@"; else command sed "$@"; fi; }
fi

DASH_SERVICE=bmw-e46-dash.service
# shellcheck source=/dev/null
source "$HELPERS"
DRM_DIR="$WORK/drm"
DROPIN_DIR="$WORK/dropins"
ROT_DROPIN="$DROPIN_DIR/display.conf"
SCREEN_DROPIN="$DROPIN_DIR/screen.conf"
KMS_CONFIG="$WORK/etc/kms-dfr0506.json"
CMDLINE="$WORK/cmdline.txt"

BASE="console=tty3 root=/dev/mmcblk0p2 quiet splash"

connector() { # connector <name> <status> [mode]
    mkdir -p "$DRM_DIR/card1-$1"
    echo "$2" > "$DRM_DIR/card1-$1/status"
    echo "${3:-}" > "$DRM_DIR/card1-$1/modes"
}
reset() {
    rm -rf "$DRM_DIR" "$DROPIN_DIR" "$WORK/etc"
    echo "$BASE" > "$CMDLINE"
    connector DSI-1 disconnected
    connector HDMI-A-1 disconnected
    connector HDMI-A-2 disconnected
}
run() { # run <DASH_DISPLAY> <DASH_ROTATION>, under set -e as in install.sh
    ( set -e; DASH_DISPLAY="$1"; DASH_ROTATION="$2"; apply_display; apply_rotation ) > "$WORK/out" 2>&1
    local rc=$?
    [ "$rc" -eq 0 ] || fail "run '$1' '$2' exited $rc: $(cat "$WORK/out")"
}
cmdline_is()  { [ "$(cat "$CMDLINE")" = "$1" ] || { echo "  got: $(cat "$CMDLINE")"; false; }; }
kms_output()  { grep -q "\"name\": \"$1\", \"mode\": \"1024x600\", \"primary\": true, \"virtualIndex\": 0 }" "$KMS_CONFIG"; }
rotation_is() { grep -qx "Environment=DASH_ROTATION=$1" "$ROT_DROPIN"; }
absent()      { [ ! -e "$1" ]; }

# ── existing DSI devices behave as before ───────────────────────────
reset; connector DSI-1 connected 720x1280
run "" 270
TD2="$BASE video=DSI-1:720x1280@60,panel_orientation=left_side_up"
check "Touch Display 2 rotation written"        rotation_is 270
check "Touch Display 2 splash token unchanged"  cmdline_is "$TD2"
run "" ""
check "update keeps the rotation"               rotation_is 270
check "update keeps the splash token"           cmdline_is "$TD2"
check "update doesn't select a screen"          absent "$SCREEN_DROPIN"
run default ""
check "default on a DSI device keeps rotation"  rotation_is 270
check "default on a DSI device keeps splash"    cmdline_is "$TD2"
run "" 0
check "rotation 0 removes the drop-in"          absent "$ROT_DROPIN"
check "rotation 0 removes the splash token"     cmdline_is "$BASE"

# ── Touch Display 2 -> DFR0506 (old panel already unplugged) ────────
run "" 270
connector DSI-1 disconnected
connector HDMI-A-1 connected 1024x600
run dfr0506 ""
check "DFR0506 selects 1024x600 on HDMI1"       kms_output HDMI1
check "DFR0506 drop-in loads the KMS config"    grep -qx "Environment=QT_QPA_EGLFS_KMS_CONFIG=$KMS_CONFIG" "$SCREEN_DROPIN"
check "old rotation cleared"                    absent "$ROT_DROPIN"
check "old DSI splash token cleared"            cmdline_is "$BASE"
cp "$KMS_CONFIG" "$WORK/kms.before"
run dfr0506 ""
check "rerun is idempotent (config)"            cmp -s "$KMS_CONFIG" "$WORK/kms.before"
check "rerun is idempotent (cmdline)"           cmdline_is "$BASE"
run "" ""
check "update keeps the DFR0506"                test -f "$SCREEN_DROPIN" -a -f "$KMS_CONFIG"

# ── upside-down DFR0506: HDMI targeted even with a DSI panel attached ─
connector DSI-1 connected 720x1280
run dfr0506 180
FLIPPED="$BASE video=HDMI-A-1:1024x600,panel_orientation=upside_down"
check "180 written for the DFR0506"             rotation_is 180
check "splash token on HDMI, no forced 60 Hz"   cmdline_is "$FLIPPED"
run "" 180
check "rotation alone still targets HDMI"       cmdline_is "$FLIPPED"
run dfr0506 ""
check "rerun keeps the 180 rotation"            rotation_is 180
check "rerun keeps the splash token"            cmdline_is "$FLIPPED"
connector HDMI-A-1 disconnected
connector HDMI-A-2 connected 1024x600
run dfr0506 ""
check "moved to the other port: config"         kms_output HDMI2
check "moved to the other port: rotation kept"  rotation_is 180
check "moved to the other port: splash follows" cmdline_is "$BASE video=HDMI-A-2:1024x600,panel_orientation=upside_down"
run dfr0506 0
check "rotation 0 still clears it"              absent "$ROT_DROPIN"
check "rotation 0 clears the splash token"      cmdline_is "$BASE"
connector HDMI-A-2 disconnected

# ── back to Touch Display 2 ─────────────────────────────────────────
connector HDMI-A-1 disconnected
run default 270
check "default removes the DFR0506 drop-in"     absent "$SCREEN_DROPIN"
check "default removes the KMS config"          absent "$KMS_CONFIG"
check "new rotation applied"                    rotation_is 270
check "HDMI token gone, DSI token back"         cmdline_is "$TD2"

# ── port detection, foreign tokens, bad values ──────────────────────
reset; connector HDMI-A-2 connected 1024x600
echo "$BASE video=HDMI-A-2:1024x600D" > "$CMDLINE"
run dfr0506 ""
check "second HDMI port detected"               kms_output HDMI2
check "hand-added video= token kept"            cmdline_is "$BASE video=HDMI-A-2:1024x600D"
reset
run dfr0506 ""
check "no screen plugged in: assumes HDMI1"     kms_output HDMI1
check "no screen plugged in: warns"             grep -q '^WARNING: no HDMI screen' "$WORK/out"
reset
run dfr9999 45
check "unknown values warn"                     test "$(grep -c '^WARNING' "$WORK/out")" -eq 2
check "unknown values change nothing"           test ! -e "$DROPIN_DIR" -a "$(cat "$CMDLINE")" = "$BASE"

echo
if [ "$failures" -gt 0 ]; then
    echo "$failures check(s) failed"
    exit 1
fi
echo "all checks passed"
