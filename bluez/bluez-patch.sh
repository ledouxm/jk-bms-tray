#!/bin/bash
# Build and run a bluetoothd that tolerates the duplicate ATT request some JK BMS send.
#
#   sudo ./bluez-patch.sh install     build for the installed bluez version, switch to it
#   sudo ./bluez-patch.sh uninstall   back to the stock bluetoothd, remove everything
#        ./bluez-patch.sh status      what is installed and running
#
# The distribution package is never modified: the patched daemon goes to
# /usr/local/libexec/bluetooth/bluetoothd and a systemd drop-in points
# bluetooth.service at it. Removing the drop-in restores the stock daemon.
#
# An apt hook watches the bluez package: when apt upgrades it, the stock daemon
# is used again right away (so a security fix is never shadowed by an old
# binary) and the patched one is rebuilt in the background for the new version.
set -euo pipefail

NAME=jkbms-bluez-patch
SHARE=/usr/local/share/$NAME
SELF_BIN=/usr/local/sbin/$NAME
BIN=/usr/local/libexec/bluetooth/bluetoothd
DROPIN_DIR=/etc/systemd/system/bluetooth.service.d
DROPIN=$DROPIN_DIR/$NAME.conf
APT_HOOK=/etc/apt/apt.conf.d/99$NAME
STAMP=$SHARE/built-for
WORK=/var/cache/$NAME
POOLS=(http://archive.raspberrypi.com/debian/pool/main/b/bluez
       http://deb.debian.org/debian/pool/main/b/bluez)
BUILD_DEPS=(build-essential pkg-config dpkg-dev curl libglib2.0-dev libdbus-1-dev
            libudev-dev libreadline-dev systemd-dev)

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
log() { echo "[$NAME] $*"; }
die() { echo "[$NAME] ERROR: $*" >&2; exit 1; }
need_root() { [ "$(id -u)" = 0 ] || die "run with sudo"; }
installed_version() { dpkg-query -W -f='${Version}' bluez 2>/dev/null; }

patch_file() {
    # prefer the copy next to this script (repo checkout), else the installed one
    for f in "$here/0001-shared-att-ignore-duplicate-request.patch" \
             "$SHARE/0001-shared-att-ignore-duplicate-request.patch"; do
        [ -f "$f" ] && { echo "$f"; return; }
    done
    die "patch file not found"
}

fetch_source() {   # $1 = debian version -> extracted tree path on stdout
    local ver="$1" dsc="bluez_${1#*:}.dsc" pool=""
    mkdir -p "$WORK" && cd "$WORK"
    rm -rf src && mkdir src && cd src
    for p in "${POOLS[@]}"; do
        if curl -fsSO "$p/$dsc"; then pool=$p; break; fi
    done
    [ -n "$pool" ] || die "source package $dsc not found in ${POOLS[*]}"
    # files listed in the .dsc (orig tarball + debian tarball)
    for f in $(awk '/^Files:/{f=1;next} /^[^ ]/{f=0} f{print $3}' "$dsc"); do
        curl -fsSO "$pool/$f" || die "download failed: $f"
    done
    dpkg-source --no-check -x "$dsc" tree >/dev/null    # also applies the distribution patches
    echo "$WORK/src/tree"
}

do_build() {
    local ver tree
    ver="$(installed_version)"
    [ -n "$ver" ] || die "bluez package is not installed"
    log "building patched bluetoothd for bluez $ver (takes 5-20 min on a Pi)"
    log "installing build dependencies"
    DEBIAN_FRONTEND=noninteractive apt-get install -y -q "${BUILD_DEPS[@]}" >/dev/null
    tree="$(fetch_source "$ver")"
    cd "$tree"
    patch -p1 --forward < "$(patch_file)" || die "the patch does not apply to bluez $ver; stock bluetoothd left in place"
    ./configure -q --prefix=/usr --sysconfdir=/etc --localstatedir=/var --libexecdir=/usr/lib \
        --disable-obex --disable-cups --disable-manpages --disable-mesh --disable-midi \
        --disable-datafiles --disable-monitor --disable-client --disable-tools >/dev/null
    make -j"$(nproc)" >/dev/null 2>"$WORK/build.log" || die "build failed, see $WORK/build.log"
    install -D -m755 src/bluetoothd "$BIN.new"
    mv "$BIN.new" "$BIN"
    mkdir -p "$SHARE"
    echo "$ver" > "$STAMP"
    cd / && rm -rf "$WORK/src"
    log "built $BIN"
}

enable_dropin() {
    mkdir -p "$DROPIN_DIR"
    cat > "$DROPIN" <<EOF
# Installed by $NAME: patched bluetoothd that tolerates duplicate ATT requests (JK BMS).
# Remove this file (or run '$NAME uninstall') to go back to the stock daemon.
[Service]
ExecStart=
ExecStart=$BIN
EOF
    systemctl daemon-reload
    systemctl restart bluetooth
    log "bluetooth.service now runs the patched daemon"
}

disable_dropin() {
    if [ -f "$DROPIN" ]; then
        rm -f "$DROPIN"
        systemctl daemon-reload
        systemctl restart bluetooth
        log "bluetooth.service back to the stock daemon"
    fi
}

install_self() {
    mkdir -p "$SHARE"
    cp "$(patch_file)" "$SHARE/" 2>/dev/null || true
    [ "$(readlink -f "$0")" = "$SELF_BIN" ] || install -m755 "$0" "$SELF_BIN"
    cat > "$APT_HOOK" <<EOF
// Installed by $NAME: keep the patched bluetoothd in step with the bluez package.
DPkg::Post-Invoke { "if [ -x $SELF_BIN ]; then $SELF_BIN apt-hook || true; fi"; };
EOF
}

cmd_install() {
    need_root
    install_self
    if [ -x "$BIN" ] && [ -f "$STAMP" ] && [ "$(cat "$STAMP")" = "$(installed_version)" ]; then
        log "patched build for $(cat "$STAMP") already present (use 'rebuild' to force)"
    else
        do_build
    fi
    enable_dropin
}

cmd_uninstall() {
    need_root
    disable_dropin
    rm -f "$APT_HOOK" "$BIN" "$SELF_BIN"
    rm -rf "$SHARE" "$WORK"
    log "removed (build dependencies were left installed)"
}

cmd_apt_hook() {
    # runs after every dpkg run; cheap when nothing changed
    [ -f "$STAMP" ] || exit 0
    local ver; ver="$(installed_version)"
    [ "$ver" = "$(cat "$STAMP")" ] && exit 0
    log "bluez changed ($(cat "$STAMP") -> $ver): stock daemon until the rebuild finishes"
    disable_dropin
    systemd-run --unit="$NAME-rebuild-$(date +%s)" --description="Rebuild patched bluetoothd" \
        "$SELF_BIN" rebuild >/dev/null
    log "rebuild started in the background: journalctl -u '$NAME-rebuild-*' -f"
}

cmd_rebuild() {
    need_root
    do_build
    enable_dropin
}

cmd_status() {
    local ver running
    ver="$(installed_version)"
    running="$(ps -o cmd= -C bluetoothd 2>/dev/null | head -1)"
    echo "bluez package:   ${ver:-not installed}"
    echo "patched build:   $( [ -f "$STAMP" ] && echo "for $(cat "$STAMP")" || echo none)"
    echo "drop-in:         $( [ -f "$DROPIN" ] && echo active || echo none)"
    echo "running daemon:  ${running:-not running}"
    if [ -f "$STAMP" ] && [ "$(cat "$STAMP")" != "$ver" ]; then
        echo "-> build is outdated: run 'sudo $NAME rebuild'"
    fi
}

case "${1:-}" in
    install)   cmd_install ;;
    uninstall) cmd_uninstall ;;
    rebuild)   cmd_rebuild ;;
    apt-hook)  cmd_apt_hook ;;
    status)    cmd_status ;;
    *) sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
