#!/bin/sh
# Install Network Send into the per-user LV2 directory scanned by Ardour/lilv.
set -eu

cd "$(dirname "$0")"

ardour_pids() {
    ps -eo pid=,comm=,args= 2>/dev/null | awk '
        tolower($2) ~ /^h?ardour/ ||
        (tolower($2) ~ /^(flatpak|bwrap)$/ && tolower($0) ~ /ardour/) {
            print $1
        }
    '
}

check_ardour_stopped() {
    pids=$(ardour_pids)
    if [ -n "$pids" ]; then
        printf 'Refusing to install: Ardour appears to be running (PID(s): %s).\n' \
            "$(printf '%s' "$pids" | tr '\n' ' ')" >&2
        printf 'Quit Ardour completely, then rerun ./install-user.sh.\n' >&2
        exit 1
    fi
}

check_ardour_stopped

if [ ! -f build/network-send.so ] || [ ! -f build/network-send-ui.so ]; then
    meson setup build
    meson compile -C build
fi

check_ardour_stopped

bundle_dir="$HOME/.lv2/network-send.lv2"
mkdir -p "$bundle_dir"

tmp_dir="$bundle_dir/.install.$$"
cleanup() {
    rm -rf "$tmp_dir"
}
trap cleanup 0 HUP INT TERM
mkdir "$tmp_dir"

cp network-send.lv2/manifest.ttl \
   network-send.lv2/network-send.ttl \
   network-send.lv2/network-send-ui.ttl \
   build/network-send.so \
   build/network-send-ui.so \
   "$tmp_dir/"

for file in manifest.ttl network-send.ttl network-send-ui.ttl \
    network-send.so network-send-ui.so; do
    mv -f "$tmp_dir/$file" "$bundle_dir/$file"
done

cleanup
trap - 0 HUP INT TERM

printf 'Installed Network Send to %s\n' "$bundle_dir"
ls -l "$bundle_dir"
