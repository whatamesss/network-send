#!/bin/sh
# Install Network Send into the per-user LV2 directory scanned by Ardour/lilv.
set -eu

cd "$(dirname "$0")"

if [ ! -f build/network-send.so ] || [ ! -f build/network-send-ui.so ]; then
    meson setup build
    meson compile -C build
fi

bundle_dir="$HOME/.lv2/network-send.lv2"
mkdir -p "$bundle_dir"
cp network-send.lv2/manifest.ttl \
   network-send.lv2/network-send.ttl \
   network-send.lv2/network-send-ui.ttl \
   build/network-send.so \
   build/network-send-ui.so \
   "$bundle_dir/"

printf 'Installed Network Send to %s\n' "$bundle_dir"
ls -l "$bundle_dir"
