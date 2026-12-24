#!/bin/bash
set -e

REPO_DIR="$(cd "$(dirname "$0")" && pwd)"
DASHBOARD_USER="${SUDO_USER:-$(whoami)}"
USER_HOME=$(getent passwd "$DASHBOARD_USER" | cut -d: -f6)
CAN_SERVICE="can0.service"
DASH_SERVICE="bmw-e46-dash.service"

# Per-step timing: measure which "=== ... ===" section actually dominates
# install/update time instead of going on feel. Prints the previous section's
# elapsed time (via bash's builtin $SECONDS, 1s resolution — plenty for
# multi-second apt/plymouth steps) right before announcing the next one.
_step_start=$SECONDS
_step_name=""
step() {
    if [ -n "$_step_name" ]; then
        echo "    (${_step_name}: $((SECONDS - _step_start))s)"
    fi
    _step_name="$1"
    _step_start=$SECONDS
    echo "=== $1 ==="
}

# --- deploy helpers (sourced by tests/sh/tst_install_promote.sh) ---
# Build tree and deployed binary are deliberately separate. install.sh compiles
# in a scratch tree it wipes first (BUILD_DIR); systemd runs DASH_BIN, which only
# promote_binary() writes, and only in the final "Activating new build" step —
# together with the unit it belongs to. A failed or power-interrupted update
# therefore keeps booting the previous binary under its own unit. (Wiping the
# tree the unit ran from is how a failed update once left the dash stuck on the
# Plymouth splash with status=203/EXEC.) build/ is left to manual dev builds.
BUILD_DIR="$REPO_DIR/build-install"
BUILD_BIN="$BUILD_DIR/bmw-e46-dash"
BIN_DIR="$REPO_DIR/bin"
DASH_BIN="$BIN_DIR/bmw-e46-dash"

# Atomically replace $DASH_BIN with $1. The copy is fsynced before the
# rename(2), so a power cut leaves either the old or the new binary, never a
# truncated one. Renaming over a running executable is ETXTBSY-safe: the
# running dashboard keeps its old inode until it exits. The previous binary is
# kept as bmw-e46-dash.prev for manual recovery.
promote_binary() {
    local src="$1" tmp="$BIN_DIR/.bmw-e46-dash.new"
    local group
    group=$(id -gn "$DASHBOARD_USER")
    # Every step returns on failure explicitly rather than relying on the
    # caller's `set -e`, which bash silently disables inside if/&&/|| contexts —
    # a failed copy must never fall through to touching .prev or the live binary.
    [ -f "$src" ] && [ -x "$src" ] || { echo "promote_binary: $src is not an executable file" >&2; return 1; }
    # Re-running the same build must not clobber .prev with an identical copy —
    # but still repair owner/mode, e.g. after a manual copy as root.
    if cmp -s "$src" "$DASH_BIN"; then
        chown "$DASHBOARD_USER:$group" "$DASH_BIN" && chmod 755 "$DASH_BIN" || return 1
        return 0
    fi
    install -d -m 755 -o "$DASHBOARD_USER" -g "$group" "$BIN_DIR" || return 1
    install -m 755 -o "$DASHBOARD_USER" -g "$group" "$src" "$tmp" || return 1
    sync "$tmp" || return 1
    if [ -f "$DASH_BIN" ]; then
        ln -f "$DASH_BIN" "$DASH_BIN.prev" || return 1
    fi
    mv -f "$tmp" "$DASH_BIN" || return 1
    sync "$BIN_DIR" || true  # durability nicety; the rename already happened
}

install_dash_service() {
    sed "s|@INSTALL_DIR@|$REPO_DIR|g; s|@DASHBOARD_USER@|$DASHBOARD_USER|g" \
        "$REPO_DIR/systemd/$DASH_SERVICE" \
        | sudo tee /etc/systemd/system/$DASH_SERVICE > /dev/null
    sudo systemctl daemon-reload
}
# --- end deploy helpers ---

step "Installing dependencies"
# On libqt6sql6-sqlite specifically: the Qt SQL *headers* ship with
# qt6-base-dev, but Debian packages the SQLite driver *plugin* separately. Miss
# it and the build succeeds while the uplink spool fails at runtime with
# "QSQLITE driver not loaded" — on the car, offline, which is precisely when the
# spool is the only thing keeping the session.
# pkg-config is not a nicety: CMakeLists.txt does find_package(PkgConfig REQUIRED)
# to locate libmosquitto, and none of the packages below hard-depend on it. A
# fresh Pi OS Lite image without it fails at `cmake` — during an on-device
# update, i.e. after git checkout has already moved the working tree to the new
# tag. CI never catches this because GitHub's runner image ships it. The same goes
# for cmake and the compiler toolchain (build-essential): a fresh Pi OS image
# has neither, and the build step fails with "cmake: command not found".
sudo apt install -y \
    build-essential \
    cmake \
    pkg-config \
    qt6-base-dev \
    qt6-declarative-dev \
    qt6-serialbus-dev \
    qt6-serialport-dev \
    qt6-connectivity-dev \
    libmosquitto-dev \
    libqt6sql6-sqlite \
    can-utils \
    libsocketcan2 \
    libxkbcommon-dev \
    libegl-mesa0 \
    libgl1-mesa-dri \
    ccache

step "Priming fontconfig cache"
# Qt builds the fontconfig cache on the first launch after a fresh image flash
# — a 1-3s one-time hit that would otherwise land on the dashboard's very
# first boot. The UI is all font.family: "monospace", so this is worth
# priming here instead of paying for it live. Plain fc-cache (not -f) only
# rebuilds caches that are missing or stale, so repeat updates skip it.
fc-cache

step "Migrating legacy user data out of build/"
# The app now stores all persistent user data in a stable per-user directory
# (QStandardPaths AppDataLocation -> ~/.local/share/bmw-e46-dash, see
# src/core/apppaths.h) that no build step ever touches. Earlier versions stored it
# next to the binary — QCoreApplication::applicationDirPath() resolves to
# build/ — so a device updating from such a version still has irreplaceable race
# data sitting inside build/, a dev/build directory nothing guarantees to keep.
# Move it into the stable directory ONCE.
#
# LEGACY_DATA_FILES is a fixed historical list on purpose: only pre-migration
# versions ever wrote to build/, so this set can never grow. Any file added in
# future is written straight to the stable directory and needs no migration.
# This MUST stay in sync with the AppDataLocation path baked into the binary via
# setApplicationName("bmw-e46-dash") in main.cpp.
DATA_DIR="$USER_HOME/.local/share/bmw-e46-dash"
# track-db.json is intentionally NOT in this list: the "Provisioning bundled
# track database" step below is now the single owner of seeding that file and
# always overwrites it with the shipped release, so a legacy build/ copy would
# just be clobbered a moment later.
LEGACY_DATA_FILES=(sessions.json tracks-user.json dashboard.conf dash.log dash.log.1)
if [ -d "$REPO_DIR/build" ]; then
    sudo -u "$DASHBOARD_USER" mkdir -p "$DATA_DIR"
    for f in "${LEGACY_DATA_FILES[@]}"; do
        # Only migrate when the stable copy doesn't already exist, so a stale
        # build/ leftover can never clobber newer data already in the stable dir.
        if [ -f "$REPO_DIR/build/$f" ] && [ ! -e "$DATA_DIR/$f" ]; then
            sudo -u "$DASHBOARD_USER" cp -p "$REPO_DIR/build/$f" "$DATA_DIR/$f"
            echo "    (migrated $f -> $DATA_DIR)"
        fi
    done
fi

step "Provisioning bundled track database"
# Ship this release's track DB (with its confirmed S/F "start" lines) into the
# stable data dir, overwriting any older downloaded copy. loadDatabase() prefers
# this on-disk file over the in-binary :/data/track-db.json resource, so without
# this a device that had once tapped the (now-removed) REFRESH button keeps an
# old track-db.json with no "start" lines and never sees the confirmed finish
# lines. Copying on every update keeps the on-disk DB in lock-step with the
# release. Unconditional overwrite is correct now that REFRESH is disabled —
# there is no user-refreshed copy to preserve, and the shipped DB is the source
# of truth for confirmed lines.
if [ -f "$REPO_DIR/data/track-db.json" ]; then
    sudo -u "$DASHBOARD_USER" mkdir -p "$DATA_DIR"
    sudo -u "$DASHBOARD_USER" cp -p "$REPO_DIR/data/track-db.json" "$DATA_DIR/track-db.json"
    echo "    (provisioned track-db.json -> $DATA_DIR)"
fi

step "Building application"
# Wipe the build directory (BUILD_DIR — never the tree the running unit uses,
# see the deploy helpers above) rather than reusing it: CMake's Unix Makefiles
# generator regenerates shared per-target bookkeeping on any CMakeLists.txt
# edit, so an incremental build here has previously linked in stale
# generated resource/object files from a prior build-system config (e.g.
# the qt_add_qml_module revert) alongside the current source, producing a
# binary with mismatched/duplicate QML resource paths that crashes at
# startup. ccache (below) makes a full rebuild cheap, so there's no
# incremental-build fragility left to trade for the risk.
rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR"
chown -R "$DASHBOARD_USER:$DASHBOARD_USER" "$BUILD_DIR"
# Size parallelism by free memory, not core count: a Qt Quick translation unit
# takes ~300-500 MB in cc1plus, the dashboard keeps running during an in-app
# update, and swap is disabled (see "Trimming boot-irrelevant units"). On a
# 1 GB Pi 4, -j$(nproc) = 4 compilers thrashed the page cache off the SD card
# and stretched the build past 15 min.
NPROC=$(nproc)
MEM_AVAIL_MB=$(awk '/^MemAvailable:/ { print int($2 / 1024) }' /proc/meminfo)
MEM_AVAIL_MB=${MEM_AVAIL_MB:-0}  # unreadable -> 1 job, never an arithmetic error under set -e
JOBS=$(( MEM_AVAIL_MB / 450 ))
[ "$JOBS" -lt 1 ] && JOBS=1
[ "$JOBS" -gt "$NPROC" ] && JOBS=$NPROC
echo "    (build jobs: $JOBS of $NPROC cores, ${MEM_AVAIL_MB} MB available)"
# Pin ccache's directory explicitly: the build runs via sudo -u from a root
# process, and the wipe above makes every update a full rebuild that is only
# cheap if ccache actually hits. Stats are zeroed here and printed after the
# build so the update log proves whether it did. Diagnostics only — `|| true`
# so a ccache hiccup can never abort the install here, right after the build
# dir was wiped.
CCACHE_DIR="$USER_HOME/.cache/ccache"
if command -v ccache > /dev/null; then
    sudo -u "$DASHBOARD_USER" env CCACHE_DIR="$CCACHE_DIR" ccache -M 1G > /dev/null || true
    sudo -u "$DASHBOARD_USER" env CCACHE_DIR="$CCACHE_DIR" ccache -z > /dev/null || true
fi
# Run cmake and make as the repo owner — Qt cmake macros write into the source
# tree via configure_file, which fails when running as root.
sudo -u "$DASHBOARD_USER" env CCACHE_DIR="$CCACHE_DIR" \
    bash -c "cd '$BUILD_DIR' && cmake .. -DCMAKE_BUILD_TYPE=Release && make -j$JOBS"
if command -v ccache > /dev/null; then
    CCACHE_STATS=$(sudo -u "$DASHBOARD_USER" env CCACHE_DIR="$CCACHE_DIR" ccache --print-stats 2> /dev/null \
        | awk -F'\t' '$1 == "direct_cache_hit" || $1 == "preprocessed_cache_hit" { h += $2; seen = 1 }
                      $1 == "cache_miss" { m += $2; seen = 1 }
                      END { if (seen) printf "%d hits, %d misses", h, m }')
    echo "    (ccache: ${CCACHE_STATS:-stats unavailable})"
fi

step "Enabling NetworkManager control for the dashboard user"
# Network Connection settings shell out to nmcli as the dashboard user (no
# sudo). netdev group membership is what nmcli's polkit policy normally
# checks, but the dashboard runs as a systemd service with no active logind
# session, so the stock "active session" polkit rule doesn't apply here —
# without this explicit rule, nmcli calls are silently denied under the
# service even though they work fine when tested from an interactive shell.
sudo usermod -aG netdev "$DASHBOARD_USER"
sudo mkdir -p /etc/polkit-1/rules.d
sudo tee /etc/polkit-1/rules.d/50-race-dash-nm.rules > /dev/null << 'RULES'
polkit.addRule(function(action, subject) {
    if (action.id.indexOf("org.freedesktop.NetworkManager.") === 0 &&
        subject.isInGroup("netdev")) {
        return polkit.Result.YES;
    }
});
RULES

step "Enabling system clock control for the dashboard user"
# Date & Time settings shell out to timedatectl (org.freedesktop.timedate1.*
# polkit actions) as the dashboard user, no sudo — a settings page must not
# prompt for a password in a car (see UpdateModel, which does need one because
# it runs install.sh). Same "no active logind session" gap as the
# NetworkManager rule above, so the stock "active session" polkit rule doesn't
# apply here either; netdev is reused since the dashboard user is already in
# that group.
sudo mkdir -p /etc/polkit-1/rules.d
sudo tee /etc/polkit-1/rules.d/50-race-dash-timedate.rules > /dev/null << 'RULES'
polkit.addRule(function(action, subject) {
    if (action.id.indexOf("org.freedesktop.timedate1.") === 0 &&
        subject.isInGroup("netdev")) {
        return polkit.Result.YES;
    }
});
RULES
# The Pi has no RTC; reading it as local time makes every DST/zone change wrong.
sudo timedatectl set-local-rtc 0 || true

step "Enabling reboot for the dashboard user"
# The update screen's RESTART NOW runs `systemctl reboot` as the dashboard
# user, no sudo (see UpdateModel::requestReboot). It used to pipe the update
# password to `sudo reboot`, but that password is wiped when install.sh
# finishes and sudo's cached credential expires after ~15 min — a long build
# outlived it and RESTART NOW silently did nothing. Same "no active logind
# session" gap as the NetworkManager rule above. Matched on the user rather
# than netdev: rebooting is more privileged than nmcli. Unquoted heredoc so
# $DASHBOARD_USER expands.
sudo mkdir -p /etc/polkit-1/rules.d
sudo tee /etc/polkit-1/rules.d/50-race-dash-reboot.rules > /dev/null << RULES
polkit.addRule(function(action, subject) {
    if ((action.id === "org.freedesktop.login1.reboot" ||
         action.id === "org.freedesktop.login1.reboot-multiple-sessions" ||
         action.id === "org.freedesktop.login1.reboot-ignore-inhibit") &&
        subject.user === "$DASHBOARD_USER") {
        return polkit.Result.YES;
    }
});
RULES

step "Granting backlight brightness control"
# The Display settings page (DisplayModel) writes
# /sys/class/backlight/*/brightness directly. That node is normally
# root-owned; on a desktop session a logind/udev rule usually makes it
# group-writable, but this service has no active logind session (same
# console-boot gap as the NetworkManager rule above), so nothing grants
# access by default. The service already runs with SupplementaryGroups=video
# (see bmw-e46-dash.service) — this rule just makes the node writable by that
# group, so no service-file change is needed. Idempotent: udev rules are
# just files, safe to overwrite on every install/update.
sudo mkdir -p /etc/udev/rules.d
sudo tee /etc/udev/rules.d/99-race-dash-backlight.rules > /dev/null << 'RULES'
SUBSYSTEM=="backlight", ACTION=="add", RUN+="/bin/chgrp video /sys/class/backlight/%k/brightness", RUN+="/bin/chmod g+w /sys/class/backlight/%k/brightness"
RULES
sudo udevadm control --reload
# --action=add is required: the rule matches ACTION=="add", but `udevadm
# trigger` defaults to emitting a "change" event, which would NOT match and so
# would leave the node non-writable until the next real add (i.e. a reboot).
# Forcing an add re-runs the rule now, on the already-present device.
sudo udevadm trigger --action=add --subsystem-match=backlight

step "Naming USB serial adapters"
# Two USB serial devices can be fitted: the USB2CANFD CAN adapter (SLCAN) and
# the Arduino Uno analog bridge (fuel level etc.). A genuine Uno enumerates as
# ttyACM* exactly like the CAN adapter, so "/dev/ttyACM0" could be either, and
# slcand grabbing the Uno means no CAN at all. Give each a stable name instead:
#   /dev/race-dash-analog — genuine Arduino (2341/2a03), or a CH340 Uno clone
#                           (WCH 1a86, ttyUSB only — newer WCH chips such as
#                           the CH343 enumerate as ttyACM and may be anything,
#                           including a CAN adapter). Fit only one CH340 device.
#   /dev/race-dash-can    — any other ttyACM device (the CAN adapter)
# Matched on ENV{ID_VENDOR_ID} (set by 60-serial.rules' usb_id import) because
# a negative match on ATTRS{} is true for any parent lacking the attribute.
sudo mkdir -p /etc/udev/rules.d
sudo tee /etc/udev/rules.d/99-race-dash-serial.rules > /dev/null << 'RULES'
SUBSYSTEM=="tty", ENV{ID_VENDOR_ID}=="2341|2a03", SYMLINK+="race-dash-analog"
SUBSYSTEM=="tty", KERNEL=="ttyUSB*", ENV{ID_VENDOR_ID}=="1a86", SYMLINK+="race-dash-analog"
SUBSYSTEM=="tty", KERNEL=="ttyACM*", ENV{ID_VENDOR_ID}!="2341|2a03", SYMLINK+="race-dash-can"
RULES
sudo udevadm control --reload
# Re-run the rules on adapters already plugged in (USB ttys only — no need to
# replay every console tty).
sudo udevadm trigger --action=add --subsystem-match=tty --property-match=ID_BUS=usb

step "Enabling Bluetooth adapter"
rfkill unblock bluetooth || true
# Drop-in for bluetooth.service: unblock rfkill just before bluetoothd starts.
# More reliable than a standalone service — runs at exactly the right time.
sudo mkdir -p /etc/systemd/system/bluetooth.service.d
sudo tee /etc/systemd/system/bluetooth.service.d/unblock-rfkill.conf > /dev/null << 'DROPIN'
[Service]
ExecStartPre=-/usr/sbin/rfkill unblock bluetooth
DROPIN
# Remove the old standalone service if present from a previous install
sudo systemctl disable bluetooth-unblock.service 2>/dev/null || true
sudo rm -f /etc/systemd/system/bluetooth-unblock.service
sudo systemctl daemon-reload
sudo systemctl restart bluetooth.service || true

step "Enabling persistent journald logging"
# By default Raspberry Pi OS uses volatile storage (/run/log/journal) — logs
# are lost on power-off. Creating /var/log/journal makes journald switch to
# persistent mode (Storage=auto picks it up without editing journald.conf).
sudo mkdir -p /var/log/journal
sudo systemd-tmpfiles --create --prefix /var/log/journal
# Cap total log size so it doesn't fill the SD card over time.
JOURNALD_CONF=/etc/systemd/journald.conf.d/dashboard.conf
sudo mkdir -p /etc/systemd/journald.conf.d
sudo tee "$JOURNALD_CONF" > /dev/null << 'JOURNALD'
[Journal]
SystemMaxUse=100M
MaxRetentionSec=2week
JOURNALD
sudo systemctl restart systemd-journald

step "Installing systemd CAN service"
# Disable first so an upgrade drops the old dev-ttyACM0.device.wants/ link
# from before the unit was bound to /dev/race-dash-can.
sudo systemctl disable "$CAN_SERVICE" 2>/dev/null || true
sudo cp "$REPO_DIR/systemd/$CAN_SERVICE" /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable "$CAN_SERVICE"
# Note: a 'non-existent unit dev-race\x2ddash\x2dcan.device' warning above is
# expected — udev creates that unit only when the USB2CAN adapter is plugged in.

step "Configuring clean console boot (kiosk display)"
# The dashboard drives the panel directly through Qt eglfs (bare KMS), so it
# must be the sole DRM master. Two things otherwise fight it for the screen:
#   1. The graphical desktop (labwc/Wayland). If the Pi boots to desktop, the
#      compositor holds DRM master and every eglfs page flip is denied
#      ("Could not queue DRM page flip ... Permission denied") — a frame-rate
#      log flood that also leaves the dashboard invisible.
#   2. The tty1 framebuffer console + login prompt, visible on the panel from
#      power-on until the service draws its first frame — a raw Linux login
#      prompt is not something dashboard users should ever see.
# Force console boot and hide the console so the panel shows black -> dashboard.
# Every step here is idempotent (this script also runs as the in-app updater).

# Boot to console, never graphical.target.
sudo systemctl set-default multi-user.target

# Disable the tty1 autologin: it both shows a login prompt on the panel and, on
# Pi OS, is what launches the labwc desktop session. Other VTs are left alone so
# Ctrl+Alt+F2 remains an emergency console.
sudo systemctl disable --now getty@tty1 2>/dev/null || true
sudo rm -f /etc/systemd/system/getty@tty1.service.d/autologin.conf

# Kernel cmdline + firmware splash. Bookworm moved these under /boot/firmware.
BOOT_DIR=/boot/firmware
[ -d "$BOOT_DIR" ] || BOOT_DIR=/boot
CMDLINE="$BOOT_DIR/cmdline.txt"
CONFIG="$BOOT_DIR/config.txt"

if [ -f "$CMDLINE" ]; then
    # Move the framebuffer console off the panel (tty1 -> tty3) and quiet the
    # boot so no kernel text is drawn on screen.
    sudo sed -i 's/\bconsole=tty1\b/console=tty3/g' "$CMDLINE"
    # "splash" is what tells Plymouth (installed below) to actually draw its
    # graphical splash instead of running invisibly.
    for tok in quiet splash loglevel=3 logo.nologo vt.global_cursor_default=0; do
        sudo grep -qw -- "$tok" "$CMDLINE" || sudo sed -i "1 s|\$| $tok|" "$CMDLINE"
    done
fi

if [ -f "$CONFIG" ]; then
    # Suppress the rainbow splash the GPU draws before the kernel starts, and
    # skip the firmware's default boot-settling delay. Managed as a marked
    # block under [all] — an unconditional filter appended last, so it
    # overrides any earlier board-specific ([pi4]/[cm4]/…) or pre-existing
    # disable_splash/boot_delay setting regardless of where the file ends.
    # Removed and re-appended each run, so repeated installs/updates stay
    # idempotent instead of accumulating duplicate keys.
    #
    # arm_boost=1 (Pi 4 turbo clock during boot) is intentionally NOT set
    # here yet — it needs confirming this board is actually a Pi 4 (vs. Pi 3)
    # before it's safe to bake in; see boot-time-optimization.md Step 0.
    sudo sed -i '/^# --- race-dash boot (managed) ---$/,/^# --- end race-dash boot ---$/d' "$CONFIG"
    sudo tee -a "$CONFIG" > /dev/null << 'BOOTCFG'
# --- race-dash boot (managed) ---
[all]
disable_splash=1
boot_delay=0
# --- end race-dash boot ---
BOOTCFG
fi

step "Installing Plymouth boot splash"
# This is a separate boot stage from disable_splash above (that's the GPU
# firmware's rainbow test-card, shown before the kernel even starts; Plymouth
# runs from the initramfs right after). Ships our own small theme
# (plymouth/race-dash/ — a "LOADING..." animation matching the dashboard's
# dark HUD look) instead of a stock one, so the panel goes straight from black
# to that to the running dashboard, with no console text or login prompt
# in between (see the console-boot section above for those).
#
# The dashboard's own systemd unit (Type=notify) is what makes the handoff
# race-free: it signals readiness only after its first QML frame is actually
# on screen (see main.cpp / sdnotify.cpp), and only then does
# ExecStartPost=plymouth quit in bmw-e46-dash.service dismiss the splash — so
# it can't be dismissed early and leave a black gap before the dashboard.
# ExecStartPre=plymouth deactivate in that same unit releases the DRM master
# before the app starts (leaving the splash's last frame on screen) so eglfs
# never has to fight Plymouth for it.
#
# Mask the stock quit units so nothing else can dismiss the splash before our
# unit does: plymouth-quit.service normally fires at multi-user.target,
# independent of whether the dashboard has actually painted yet, which would
# defeat the READY-gated handoff above (splash gone, dashboard not there yet
# -> black gap). plymouth-quit-wait.service is masked alongside it since
# nothing legitimately needs to block on the splash quitting (getty@tty1,
# the only such consumer on a stock image, is already disabled above).
sudo systemctl mask plymouth-quit.service plymouth-quit-wait.service
#
# plymouth-set-default-theme -R both selects the theme and regenerates the
# initramfs so it's baked into the next boot; on Raspberry Pi OS this also
# updates config.txt's `initramfs` line automatically via the raspi-firmware
# package hooks. plymouth-themes is a fallback in case this custom theme ever
# fails to install correctly.
#
# -R regenerates initramfs for every kernel flavor under /boot (on this
# image, both rpi-v8 and rpi-2712) — tried scoping that to just the running
# kernel via `-k "$(uname -r)"`, but Raspberry Pi OS's raspi-firmware hooks
# regenerate both regardless (that's by design: it's what lets the same SD
# card boot on Pi 3/4 or Pi 5/CM5), so the split bought nothing and just
# added complexity. Back to plain -R.
sudo apt install -y plymouth plymouth-themes
# Skip the copy + initramfs regen (minutes, for two kernels) when the shipped
# theme is already installed, selected, and was last regenerated successfully
# — the common case on an update. The stamp is written only after a
# successful -R, so a failed regen is retried on the next run.
THEME_SRC="$REPO_DIR/plymouth/race-dash"
THEME_DST=/usr/share/plymouth/themes/race-dash
SPLASH_STAMP=/var/lib/race-dash/splash-initramfs.ok
if [ -f "$SPLASH_STAMP" ] && diff -rq "$THEME_SRC" "$THEME_DST" > /dev/null 2>&1 \
    && [ "$(plymouth-set-default-theme 2> /dev/null)" = "race-dash" ]; then
    echo "    (splash theme unchanged — skipping initramfs regen)"
else
    sudo rm -f "$SPLASH_STAMP"
    sudo rm -rf "$THEME_DST"
    sudo cp -r "$THEME_SRC" "$THEME_DST"
    # Tolerate failure of this step (under `set -e`): -R regenerates the initramfs,
    # which can fail on setups where the update-initramfs / raspi-firmware hook is
    # unhappy. A missing splash is cosmetic — don't abort the rest of provisioning
    # (systemd units, autostart) over it.
    if sudo plymouth-set-default-theme -R race-dash; then
        sudo mkdir -p "$(dirname "$SPLASH_STAMP")"
        sudo touch "$SPLASH_STAMP"
    else
        echo "WARNING: plymouth-set-default-theme failed (initramfs regen?); boot splash may not appear — continuing install."
    fi
fi

step "Trimming boot-irrelevant units"
# This is a dedicated car dashboard, not a general-purpose desktop — these
# units cost boot time for capabilities the device never uses. Each is
# `disable --now`, not `mask`, so it's trivially reversible, and each
# tolerates the unit being absent (varies by image) without aborting the
# rest of provisioning under `set -e`.
#
# NetworkManager-wait-online.service is a boot GATE that blocks
# network-online.target until a connection is confirmed — it does not bring
# up networking itself (that still happens, just asynchronously). The
# dashboard's NetworkModel polls nmcli on its own timer and has no
# network-online.target ordering, so nothing here needs it.
sudo systemctl disable --now NetworkManager-wait-online.service 2>/dev/null || true
sudo systemctl disable --now systemd-networkd-wait-online.service 2>/dev/null || true
# apt/man-db background timers, the cellular modem manager, the triggerhappy
# hotkey daemon, and the SD-card swapfile service are all dead weight on a
# device with no keyboard shortcuts, no modem, and (ideally) no swap thrash
# against the SD card.
sudo systemctl disable --now apt-daily.timer apt-daily-upgrade.timer man-db.timer 2>/dev/null || true
sudo systemctl disable --now ModemManager.service triggerhappy.service 2>/dev/null || true
sudo systemctl disable --now dphys-swapfile.service rpi-eeprom-update.service 2>/dev/null || true

step "Display selection and orientation (optional)"
# See docs/displays.md. Two opt-in variables, both remembered across updates:
# in-app updates run this script without them, which changes nothing.
#
# DASH_DISPLAY=dfr0506 — DFRobot DFR0506 (7" HDMI, native landscape 1024x600).
#   Selects 1024x600 in a Qt KMS config, loaded by its own systemd drop-in. No
#   refresh rate is given on purpose: the panel is specified at 43 Hz, not 60,
#   so its own (EDID) timing must be used. DFRobot's hdmi_cvt/hdmi_mode lines
#   for config.txt are ignored by the KMS driver, so they aren't written.
# DASH_DISPLAY=default — back to an official DSI panel.
#   Switching screens drops the previous screen's rotation; pass DASH_ROTATION
#   as well if the new one needs it.
#
# DASH_ROTATION=90|180|270 (clockwise) — for panels that are natively portrait
# (e.g. the Raspberry Pi Touch Display 2, 720x1280) or mounted upside down, e.g.
# `DASH_ROTATION=270 ./install.sh`. Two things are set from it:
#
#   1. The dashboard: a systemd drop-in passing DASH_ROTATION to the app,
#      which rotates its own Qt Quick scene (QT_QPA_EGLFS_ROTATION would not:
#      it only affects QWidget raster content).
#   2. The boot splash and console: the kernel's panel_orientation hint on the
#      panel's connector in cmdline.txt, which Plymouth and fbcon honour.
#      eglfs ignores it, so it never double-rotates the dashboard.
#
# DASH_ROTATION=0 removes both. The splash change needs a reboot.

# --- display helpers (sourced by tests/sh/tst_install_display.sh) ---
DRM_DIR=/sys/class/drm
DROPIN_DIR=/etc/systemd/system/$DASH_SERVICE.d
ROT_DROPIN="$DROPIN_DIR/display.conf"
SCREEN_DROPIN="$DROPIN_DIR/screen.conf"
KMS_CONFIG=/etc/race-dash/kms-dfr0506.json

# First connected DRM connector of type $1 (DSI, HDMI-A, or * for any), e.g. DSI-1.
connected_connector() {
    local s name
    for s in "$DRM_DIR"/card*-$1-*/status; do
        [ -f "$s" ] && [ "$(cat "$s")" = connected ] || continue
        name=$(basename "$(dirname "$s")")
        echo "${name#card*-}"
        return 0
    done
    return 1
}

# The DRM connector of the screen in use: HDMI once the DFR0506 is selected
# (assuming the Pi's first port if it isn't plugged in), else DSI preferred.
display_connector() {
    if [ -f "$SCREEN_DROPIN" ]; then
        connected_connector HDMI-A || echo HDMI-A-1
    else
        connected_connector DSI || connected_connector '*'
    fi
}

# $1 = panel_orientation value, or empty to remove. Replaces any earlier
# video=<connector>: token (ours or hand-added), so reruns never stack them.
set_splash_orientation() {
    local conn mode tok
    [ -f "$CMDLINE" ] || { echo "WARNING: $CMDLINE not found — splash orientation not set"; return 0; }
    conn=$(display_connector) || { echo "WARNING: no connected display found — splash orientation not set"; return 0; }
    sudo sed -i -E "1 s/[[:space:]]*video=${conn}:[^[:space:]]*//g" "$CMDLINE"
    [ -n "$1" ] || { echo "    (splash orientation removed for $conn)"; return 0; }
    mode=$(head -n1 "$DRM_DIR"/card*-"$conn"/modes 2> /dev/null || true)
    # HDMI panels keep their own refresh rate (the DFR0506 isn't a 60 Hz panel).
    case "$conn" in HDMI-*) ;; *) mode="${mode:+${mode}@60}" ;; esac
    tok="video=${conn}:${mode:+${mode},}panel_orientation=$1"
    sudo sed -i "1 s|\$| $tok|" "$CMDLINE"
    echo "    (splash: $tok)"
}

# Forget the previous screen's rotation. Works on every connector, since that
# screen may already be unplugged; video= tokens without an orientation are
# not ours and stay.
clear_rotation() {
    sudo rm -f "$ROT_DROPIN"
    [ -f "$CMDLINE" ] || return 0
    sudo sed -i -E '1 s/[[:space:]]*video=[^[:space:]]*panel_orientation=[^[:space:]]*//g' "$CMDLINE"
}

apply_display() {
    local conn
    case "${DASH_DISPLAY:-}" in
        dfr0506)
            # Already on this screen (a rerun, or the cable moved to the other
            # port): keep its rotation by having apply_rotation write it again,
            # which also moves the splash hint to the port now in use.
            if [ -f "$SCREEN_DROPIN" ] && [ -f "$ROT_DROPIN" ]; then
                DASH_ROTATION="${DASH_ROTATION:-$(sed -n 's/^Environment=DASH_ROTATION=//p' "$ROT_DROPIN")}"
            fi
            clear_rotation
            conn=$(connected_connector HDMI-A) || {
                conn=HDMI-A-1
                echo "WARNING: no HDMI screen detected — assuming $conn (the port next to USB-C)"
            }
            sudo mkdir -p "$DROPIN_DIR" "$(dirname "$KMS_CONFIG")"
            # Qt names the connector HDMI-A-1 "HDMI1". primary puts the dashboard
            # there, and virtualIndex 0 maps touch there, even if a DSI panel is
            # still attached. That panel isn't turned off: it stays the fallback
            # if HDMI is unplugged.
            printf '{ "outputs": [ { "name": "HDMI%s", "mode": "1024x600", "primary": true, "virtualIndex": 0 } ] }\n' "${conn##*-}" \
                | sudo tee "$KMS_CONFIG" > /dev/null
            printf '[Service]\nEnvironment=QT_QPA_EGLFS_KMS_CONFIG=%s\n' "$KMS_CONFIG" \
                | sudo tee "$SCREEN_DROPIN" > /dev/null
            sudo systemctl daemon-reload
            echo "    (display: DFR0506 on $conn)" ;;
        default)
            # Only when leaving the DFR0506: on a DSI device this must not
            # disturb the rotation already set up.
            if [ -f "$SCREEN_DROPIN" ]; then
                clear_rotation
                sudo rm -f "$SCREEN_DROPIN" "$KMS_CONFIG"
                sudo systemctl daemon-reload
            fi
            echo "    (display: default)" ;;
        "")
            echo "    (DASH_DISPLAY not set — leaving display selection unchanged)" ;;
        *)
            echo "WARNING: DASH_DISPLAY must be dfr0506 or default (got '$DASH_DISPLAY') — ignored." ;;
    esac
}

apply_rotation() {
    case "${DASH_ROTATION:-}" in
        90|180|270)
            sudo mkdir -p "$DROPIN_DIR"
            printf '[Service]\nEnvironment=DASH_ROTATION=%s\n' "$DASH_ROTATION" \
                | sudo tee "$ROT_DROPIN" > /dev/null
            sudo systemctl daemon-reload
            echo "    (rotation $DASH_ROTATION written to $ROT_DROPIN)"
            case "$DASH_ROTATION" in
                90)  set_splash_orientation right_side_up ;;
                180) set_splash_orientation upside_down ;;
                270) set_splash_orientation left_side_up ;;
            esac ;;
        0)
            sudo rm -f "$ROT_DROPIN"
            sudo systemctl daemon-reload
            echo "    (rotation drop-in removed)"
            set_splash_orientation "" ;;
        "")
            echo "    (DASH_ROTATION not set — no rotation change requested)" ;;
        *)
            echo "WARNING: DASH_ROTATION must be 0, 90, 180 or 270 (got '$DASH_ROTATION') — ignored." ;;
    esac
}
# --- end display helpers ---

# Display first: the rotation's splash hint goes to the selected screen.
apply_display
apply_rotation

step "Installing XDG autostart (desktop/Wayland/X11 mode)"
# NOTE: console boot is enforced above, so this desktop-session autostart is
# inert on a normally-provisioned device. It only takes effect if someone later
# re-enables the desktop (systemctl set-default graphical.target) — in which
# case the eglfs system service MUST be disabled first, or the two will fight
# for DRM master (see the console-boot section above).
AUTOSTART_DIR="$USER_HOME/.config/autostart"
mkdir -p "$AUTOSTART_DIR"
cat > "$AUTOSTART_DIR/bmw-e46-dash.desktop" << EOF
[Desktop Entry]
Type=Application
Name=BMW E46 Race Dashboard
Exec=$DASH_BIN --kiosk
EOF
chown -R "$DASHBOARD_USER:$DASHBOARD_USER" "$AUTOSTART_DIR"
echo "Autostart file: $AUTOSTART_DIR/bmw-e46-dash.desktop"

step "Activating new build"
# Deliberately the LAST step (UpdateModel keys its rollback message off this
# stage name): every earlier step has succeeded, so only now do the binary the
# next boot runs and its systemd unit (console/eglfs mode) change — together,
# so a failed update never boots the old binary under the new unit or vice
# versa. On a device still on the old build/ layout, the old unit keeps running
# the untouched build/bmw-e46-dash until install_dash_service repoints it here.
promote_binary "$BUILD_BIN"
install_dash_service
sudo systemctl enable "$DASH_SERVICE"
echo "    (activated $DASH_BIN and its systemd unit)"

echo ""
step "Done"
echo "User: $DASHBOARD_USER  |  Install dir: $REPO_DIR"
echo ""
echo "Provisioned for console boot: the systemd service drives the panel via"
echo "eglfs, and the desktop/console are suppressed so users see only a"
echo "Plymouth \"LOADING...\" splash, then the dashboard — no login prompt,"
echo "no boot text, no unindicated blank screen."
echo ""
echo "*** A REBOOT is required for the boot-display changes to take effect. ***"
echo ""
echo "To start manually now:"
echo "  $DASH_BIN --kiosk"
echo ""
echo "To view dashboard logs (persisted across reboots):"
echo "  journalctl -u bmw-e46-dash"
echo "  journalctl -u bmw-e46-dash --since '2025-06-18 22:00'"
echo ""
echo "    (${_step_name}: $((SECONDS - _step_start))s)"
echo "Total install.sh time: ${SECONDS}s"
