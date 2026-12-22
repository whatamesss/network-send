#!/bin/sh
# Install Network Send into the per-user LV2 directory scanned by Ardour/lilv.
set -eu

cd "$(dirname "$0")"

if [ ! -f build/network-send.so ]; then
    meson setup build
    meson compile -C build
fi

bundle_dir="$HOME/.lv2/network-send.lv2"
mkdir -p "$bundle_dir"
cp network-send.lv2/manifest.ttl \
   network-send.lv2/network-send.ttl \
   build/network-send.so \
   "$bundle_dir/"

printf 'Installed Network Send to %s\n' "$bundle_dir"
ls -l "$bundle_dir"
