#!/bin/sh
# install.sh - turn an mp4 into a boot animation and install it, in one command.
#
#   ./install.sh install VIDEO [--res WxH] [--fps N] [--duration SECONDS]
#                              [--hold SECONDS] [--timeout SECONDS] [--keep-splash] [--now]
#   ./install.sh uninstall
#
# VIDEO can be an mp4/mkv/gif/... (it is converted for you) or an existing .bsp pack.
# Put this file in the repo root, next to player/ and maker/. It will:
#   1. install missing tools (ffmpeg, Pillow, and a compiler if the player isn't built)
#   2. detect this screen's resolution (override with --res)
#   3. build the .bsp pack from your video with the maker
#   4. build and install the player and the pack to /opt/bootmotion
#   5. write and enable the systemd service
#   6. turn Plymouth off on the kernel command line (GRUB), keeping a backup
# Uninstall reverses all of it.

set -eu

INSTALL_DIR=/opt/bootmotion
UNIT=/etc/systemd/system/bootmotion.service
GRUB_FILE=/etc/default/grub
GRUB_BACKUP=/etc/default/grub.bootmotion.bak

REPO=$(cd "$(dirname "$0")" && pwd)
WORK=""

say()  { printf '==> %s\n' "$*"; }
fail() { printf 'error: %s\n' "$*" >&2; exit 1; }
cleanup() { [ -z "$WORK" ] || rm -rf "$WORK"; }
trap cleanup EXIT

# Everything below changes system files, so run as root.
if [ "$(id -u)" -ne 0 ]; then
    command -v sudo >/dev/null 2>&1 || fail "run this as root (sudo is not installed)"
    exec sudo sh "$0" "$@"
fi

command -v systemctl >/dev/null 2>&1 || fail "systemd is required"


# ---------- tools ----------

# Install packages with whichever package manager exists. Args: apt names via $APT_PKGS etc.
install_packages() {   # $1 = apt list, $2 = dnf list, $3 = pacman list
    if command -v apt-get >/dev/null 2>&1; then
        say "installing: $1"
        apt-get update -qq || true
        # shellcheck disable=SC2086
        apt-get install -y $1
    elif command -v dnf >/dev/null 2>&1; then
        say "installing: $2"
        # shellcheck disable=SC2086
        dnf install -y $2
    elif command -v pacman >/dev/null 2>&1; then
        say "installing: $3"
        # shellcheck disable=SC2086
        pacman -S --noconfirm --needed $3
    else
        fail "missing tools and no known package manager. Install: $1"
    fi
}

ensure_tools() {
    need_apt="" need_dnf="" need_pac=""
    if ! command -v python3 >/dev/null 2>&1; then
        need_apt="$need_apt python3"; need_dnf="$need_dnf python3"; need_pac="$need_pac python"
    fi
    if ! python3 -c 'import PIL' >/dev/null 2>&1; then
        need_apt="$need_apt python3-pil"; need_dnf="$need_dnf python3-pillow"; need_pac="$need_pac python-pillow"
    fi
    if ! command -v ffmpeg >/dev/null 2>&1; then
        need_apt="$need_apt ffmpeg"; need_dnf="$need_dnf ffmpeg"; need_pac="$need_pac ffmpeg"
    fi
    if [ ! -x "$REPO/player/player" ]; then
        if ! command -v make >/dev/null 2>&1 || ! command -v cc >/dev/null 2>&1; then
            need_apt="$need_apt build-essential"; need_dnf="$need_dnf make gcc"; need_pac="$need_pac base-devel"
        fi
        if [ ! -e /usr/include/zlib.h ]; then
            need_apt="$need_apt zlib1g-dev"; need_dnf="$need_dnf zlib-devel"; need_pac="$need_pac zlib"
        fi
    fi
    [ -z "$need_apt$need_dnf$need_pac" ] || install_packages "$need_apt" "$need_dnf" "$need_pac"

    command -v python3 >/dev/null 2>&1 || fail "python3 is still missing"
    python3 -c 'import PIL' >/dev/null 2>&1 || fail "Pillow (python3-pil) is still missing"
    command -v ffmpeg >/dev/null 2>&1 || fail "ffmpeg is still missing"
}


# ---------- screen size ----------

# Print the real visible resolution as WIDTHxHEIGHT. The display driver's connector list is
# the most reliable; fb0's virtual_size can include extra rows (e.g. 1920x1800 on a 1920x1200
# panel), so it is the last resort.
detect_resolution() {
    for dir in /sys/class/drm/card*-eDP-* /sys/class/drm/card*-*; do
        [ -r "$dir/status" ] && [ "$(cat "$dir/status")" = connected ] || continue
        mode=$(head -1 "$dir/modes" 2>/dev/null | sed 's/[^0-9x].*//')
        case $mode in [0-9]*x[0-9]*) echo "$mode"; return 0 ;; esac
    done
    if [ -r /sys/class/graphics/fb0/modes ]; then
        mode=$(sed -n 's/^[A-Za-z]*:\([0-9]*x[0-9]*\).*/\1/p' /sys/class/graphics/fb0/modes | head -1)
        case $mode in [0-9]*x[0-9]*) echo "$mode"; return 0 ;; esac
    fi
    if [ -r /sys/class/graphics/fb0/virtual_size ]; then
        mode=$(tr ',' 'x' < /sys/class/graphics/fb0/virtual_size)
        case $mode in [0-9]*x[0-9]*) echo "$mode"; return 0 ;; esac
    fi
    return 1
}


# ---------- GRUB / Plymouth ----------

update_grub() {
    if command -v update-grub >/dev/null 2>&1; then
        update-grub
    elif command -v grub-mkconfig >/dev/null 2>&1; then
        for out in /boot/grub/grub.cfg /boot/grub2/grub.cfg; do
            [ -f "$out" ] && { grub-mkconfig -o "$out"; return; }
        done
        say "could not find grub.cfg; run grub-mkconfig yourself"
    else
        say "no GRUB tools found; update your bootloader config yourself"
    fi
}

# Silence the boot: set the quiet options and plymouth.enable=0 in GRUB_CMDLINE_LINUX_DEFAULT.
disable_plymouth() {
    if [ ! -f "$GRUB_FILE" ]; then
        say "no $GRUB_FILE found; add 'plymouth.enable=0' to your kernel command line manually"
        return
    fi
    if grep -q 'plymouth.enable=0' "$GRUB_FILE" && grep -q 'systemd.show_status=0' "$GRUB_FILE"; then
        say "boot text and Plymouth already disabled in $GRUB_FILE"
        return
    fi

    # Keep the first backup only, so reinstalling never overwrites the original.
    [ -f "$GRUB_BACKUP" ] || cp -p "$GRUB_FILE" "$GRUB_BACKUP"

    current=$(sed -n 's/^GRUB_CMDLINE_LINUX_DEFAULT=["'"'"']\(.*\)["'"'"']$/\1/p' "$GRUB_FILE" | head -1)
    # Drop options we are about to set ourselves, then add them back: no Plymouth, no kernel
    # messages, no systemd status lines, no blinking text cursor.
    new=""
    for word in $current; do
        case $word in
            splash|quiet|plymouth.enable=*|loglevel=*|vt.global_cursor_default=*) ;;
            systemd.show_status=*|rd.systemd.show_status=*|rd.udev.log_level=*|udev.log_level=*) ;;
            *) new="$new $word" ;;
        esac
    done
    new="$new quiet loglevel=0 vt.global_cursor_default=0 systemd.show_status=0"
    new="$new rd.systemd.show_status=0 rd.udev.log_level=0 udev.log_level=0 plymouth.enable=0"
    new="${new# }"

    tmp=$(mktemp)
    if grep -q '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE"; then
        awk -v new="$new" '
            /^GRUB_CMDLINE_LINUX_DEFAULT=/ { print "GRUB_CMDLINE_LINUX_DEFAULT=\"" new "\""; next }
            { print }' "$GRUB_FILE" > "$tmp"
    else
        cat "$GRUB_FILE" > "$tmp"
        printf 'GRUB_CMDLINE_LINUX_DEFAULT="%s"\n' "$new" >> "$tmp"
    fi
    cat "$tmp" > "$GRUB_FILE"
    rm -f "$tmp"
    say "kernel command line is now: $new"
    update_grub
}

restore_grub() {
    if [ -f "$GRUB_BACKUP" ]; then
        cp -p "$GRUB_BACKUP" "$GRUB_FILE"
        rm -f "$GRUB_BACKUP"
        say "restored $GRUB_FILE"
        update_grub
    else
        say "no GRUB backup found; leaving $GRUB_FILE alone"
    fi
}


# ---------- install / uninstall ----------

do_install() {
    input="" res="" fps=30 duration="" hold=1 timeout=15 keep_splash=0 start_now=0
    while [ $# -gt 0 ]; do
        case $1 in
            --res)         [ $# -ge 2 ] || fail "--res needs a value"; res=$2; shift ;;
            --fps)         [ $# -ge 2 ] || fail "--fps needs a value"; fps=$2; shift ;;
            --duration)    [ $# -ge 2 ] || fail "--duration needs a value"; duration=$2; shift ;;
            --hold)        [ $# -ge 2 ] || fail "--hold needs a value"; hold=$2; shift ;;
            --timeout)     [ $# -ge 2 ] || fail "--timeout needs a value"; timeout=$2; shift ;;
            --keep-splash) keep_splash=1 ;;
            --now)         start_now=1 ;;
            -*)            fail "unknown option: $1" ;;
            *)             [ -z "$input" ] || fail "only one input file allowed"; input=$1 ;;
        esac
        shift
    done

    [ -n "$input" ] || fail "no video given. Usage: $0 install video.mp4"
    [ -f "$input" ] || fail "file not found: $input"
    case $hold    in ''|*[!0-9]*) fail "--hold must be a whole number of seconds" ;; esac
    case $timeout in ''|*[!0-9]*) fail "--timeout must be a whole number of seconds" ;; esac
    case $fps     in ''|*[!0-9]*) fail "--fps must be a whole number" ;; esac
    case $duration in *[!0-9.]*) fail "--duration must be a number of seconds" ;; esac

    ensure_tools

    # Build the player if needed.
    player="$REPO/player/player"
    if [ ! -x "$player" ]; then
        say "building the player"
        make -C "$REPO/player" || fail "player build failed"
    fi
    [ -x "$player" ] || fail "player binary missing after build"

    WORK=$(mktemp -d)

    if [ "$(head -c 4 "$input")" = "BSPK" ]; then
        say "input is already a .bsp pack; skipping conversion"
        pack=$input
    else
        if [ -z "$res" ]; then
            res=$(detect_resolution) || fail "could not detect the screen size; pass --res WIDTHxHEIGHT"
            say "detected screen size: $res"
        fi
        case $res in [0-9]*x[0-9]*) ;; *) fail "--res must look like 1920x1200" ;; esac

        say "converting $input to a boot pack ($res, $fps fps)"
        set -- pack "$input" --name boot --res "$res" --fps "$fps" --out "$WORK"
        if [ -n "$duration" ]; then set -- "$@" --duration "$duration"; fi
        PYTHONPATH="$REPO/maker" python3 -m bspack "$@" || fail "conversion failed"

        pack=$(find "$WORK" -name '*.bsp' -type f | head -1)
        [ -n "$pack" ] || fail "the maker produced no .bsp file"
        PYTHONPATH="$REPO/maker" python3 -m bspack info "$pack" || true
    fi
    [ "$(head -c 4 "$pack")" = "BSPK" ] || fail "$pack is not a valid .bsp file"

    say "installing to $INSTALL_DIR"
    mkdir -p "$INSTALL_DIR"
    install -m 755 "$player" "$INSTALL_DIR/player"
    install -m 644 "$pack" "$INSTALL_DIR/boot.bsp"

    say "writing $UNIT"
    cat > "$UNIT" <<EOF
[Unit]
Description=Boot animation
DefaultDependencies=no
After=local-fs.target systemd-udev-settle.service
Before=display-manager.service getty@tty1.service sysinit.target

[Service]
Type=oneshot
ExecStartPre=/bin/sh -c 'for i in \$(seq 1 50); do [ -e /dev/fb0 ] && exit 0; sleep 0.1; done; exit 0'
ExecStart=$INSTALL_DIR/player --hold $hold --timeout $timeout $INSTALL_DIR/boot.bsp
TimeoutStartSec=$((timeout + 5))
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=sysinit.target
EOF
    systemctl daemon-reload
    systemctl enable bootmotion.service

    if [ "$keep_splash" -eq 1 ]; then
        say "leaving Plymouth alone (--keep-splash); it will likely cover the animation"
    else
        disable_plymouth
    fi

    say "done. Reboot to see it."
    say "logs after boot:  sudo journalctl -b -u bootmotion.service"
    say "to remove:        sudo $0 uninstall"

    if [ "$start_now" -eq 1 ]; then
        say "playing now (best from a text console, Ctrl+Alt+F3)"
        systemctl start bootmotion.service || true
    fi
}

do_uninstall() {
    say "removing the service"
    systemctl disable --now bootmotion.service 2>/dev/null || true
    rm -f "$UNIT"
    systemctl daemon-reload
    say "removing $INSTALL_DIR"
    rm -rf "$INSTALL_DIR"
    restore_grub
    say "done. Reboot to go back to the normal splash."
}

case ${1:-} in
    install)   shift; do_install "$@" ;;
    uninstall) do_uninstall ;;
    *)
        cat >&2 <<EOF
usage:
  $0 install VIDEO [--res WxH] [--fps N] [--duration SECONDS]
                   [--hold SECONDS] [--timeout SECONDS] [--keep-splash] [--now]
  $0 uninstall
EOF
        exit 1
        ;;
esac
