#!/bin/sh
# Diagnose whether Ardour/lilv can see the Network Send LV2 bundle.
# Run this on the same machine and account that runs Ardour.
set -eu

bundle_dir="$HOME/.lv2/network-send.lv2"
status=0

printf 'HOME=%s\n' "$HOME"
printf 'LV2_PATH=%s\n' "${LV2_PATH-<unset>}"
printf 'XDG_CONFIG_HOME=%s\n' "${XDG_CONFIG_HOME-<unset>}"
printf 'XDG_DATA_HOME=%s\n' "${XDG_DATA_HOME-<unset>}"
printf 'Ardour commands: '
for cmd in ardour ardour8 ardour9; do
    if path=$(command -v "$cmd" 2>/dev/null); then
        printf '%s=%s ' "$cmd" "$path"
    fi
done
printf '\n'
if [ -n "${LV2_PATH:-}" ]; then
    case ":$LV2_PATH:" in
        *":$HOME/.lv2:"*) ;;
        *)
            printf 'WARNING: LV2_PATH is set and does not include %s\n' "$HOME/.lv2"
            status=1
            ;;
    esac
fi
printf '\n'

printf '== Installed bundle ==\n'
if [ -d "$bundle_dir" ]; then
    ls -l "$bundle_dir"
    for file in manifest.ttl network-send.ttl network-send-ui.ttl \
        network-send.so network-send-ui.so; do
        if [ ! -f "$bundle_dir/$file" ]; then
            printf 'MISSING: %s\n' "$bundle_dir/$file"
            status=1
        fi
    done
else
    printf 'MISSING directory: %s\n' "$bundle_dir"
    status=1
fi
if [ -f "$HOME/.lv2/manifest.ttl" ] || [ -f "$HOME/.lv2/network-send.ttl" ] \
   || [ -f "$HOME/.lv2/network-send.so" ] || [ -f "$HOME/.lv2/network-send-ui.so" ]; then
    printf 'WARNING: Network Send files were copied directly into %s.\n' "$HOME/.lv2"
    printf 'They must instead be inside %s/.lv2/network-send.lv2/.\n' "$HOME"
    status=1
fi
printf '\n'

printf '== Ardour config/scan logs ==\n'
found_config=0
for dir in "$HOME"/.config/ardour*; do
    [ -d "$dir" ] || continue
    found_config=1
    printf '%s\n' "$dir"
done
if [ "$found_config" -eq 0 ]; then
    printf 'No ~/.config/ardour* directories found.\n'
fi
found_log=0
for log in "$HOME"/.config/ardour*/plugin_metadata/scan_log; do
    [ -f "$log" ] || continue
    found_log=1
    printf '\n%s (modified %s):\n' "$log" "$(stat -c '%y' "$log" 2>/dev/null || printf 'unknown')"
    if grep -a -i -C 3 'network-send' "$log"; then
        :
    else
        printf '  no network-send entry\n'
    fi
done
if [ "$found_log" -eq 0 ]; then
    printf 'No Ardour scan log found under ~/.config/ardour*/plugin_metadata/.\n'
fi
printf '\n'

printf '== Plugin status / hidden flags ==\n'
for file in "$HOME"/.config/ardour*/plugin_metadata/plugin_statuses \
            "$HOME"/.config/ardour*/plugin_metadata/plugin_tags; do
    [ -f "$file" ] || continue
    if grep -a -i 'network-send' "$file"; then
        printf '(found in %s)\n' "$file"
    fi
done
printf '\n'

printf '== Running Ardour process ==\n'
pids=$(ps -eo pid=,comm=,args= 2>/dev/null | awk 'tolower($2) ~ /^h?ardour/ || (tolower($2) ~ /^(flatpak|bwrap)$/ && tolower($0) ~ /ardour/) {print $1}')
if [ -z "$pids" ]; then
    printf 'No running Ardour process found. Run while Ardour is open to inspect its environment.\n'
else
    for pid in $pids; do
        printf 'PID %s\n' "$pid"
        ps -p "$pid" -o pid=,comm=,args=
        printf '  exe: %s\n' "$(readlink "/proc/$pid/exe" 2>/dev/null || printf 'unknown')"
        if [ -r "/proc/$pid/environ" ]; then
            printf '  environment:\n'
            tr '\0' '\n' < "/proc/$pid/environ" | grep -E '^(HOME|LV2_PATH|XDG_CONFIG_HOME|XDG_DATA_HOME|FLATPAK_ID|container)=' | sed 's/^/    /'
            proc_lv2=$(tr '\0' '\n' < "/proc/$pid/environ" | sed -n 's/^LV2_PATH=//p' | head -n 1)
            if [ -n "$proc_lv2" ]; then
                case ":$proc_lv2:" in
                    *":$HOME/.lv2:"*) ;;
                    *)
                        printf '  WARNING: this process has LV2_PATH set without %s;\n' "$HOME/.lv2"
                        printf '           lilv ignores the default ~/.lv2 path when LV2_PATH is set.\n'
                        ;;
                esac
            fi
        fi
    done
fi
printf '\n'

printf '== lilv discovery (same environment as this shell) ==\n'
python3 - <<'PY' || status=1
import ctypes

lilv = ctypes.CDLL("liblilv-0.so.0")
vp = ctypes.c_void_p
cp = ctypes.c_char_p

def bind(name, restype, argtypes):
    fn = getattr(lilv, name)
    fn.restype = restype
    fn.argtypes = argtypes
    return fn

world_new = bind("lilv_world_new", vp, [])
load_all = bind("lilv_world_load_all", None, [vp])
get_all = bind("lilv_world_get_all_plugins", vp, [vp])
new_uri = bind("lilv_new_uri", vp, [vp, cp])
get_by_uri = bind("lilv_plugins_get_by_uri", vp, [vp, vp])
get_name = bind("lilv_plugin_get_name", vp, [vp])
node_str = bind("lilv_node_as_string", cp, [vp])
get_class = bind("lilv_plugin_get_class", vp, [vp])
class_label = bind("lilv_plugin_class_get_label", vp, [vp])
num_ports = bind("lilv_plugin_get_num_ports", ctypes.c_uint32, [vp])

world = world_new()
load_all(world)
plugins = get_all(world)
uri = new_uri(world, b"urn:whatamesss:lv2:network-send")
plugin = get_by_uri(plugins, uri)
if not plugin:
    print("NOT FOUND: lilv does not see urn:whatamesss:lv2:network-send")
    raise SystemExit(1)
name = get_name(plugin)
print("FOUND: urn:whatamesss:lv2:network-send")
print("  name:", node_str(name).decode() if name else "<none>")
label = class_label(get_class(plugin))
print("  class:", node_str(label).decode() if label else "<none>")
print("  ports:", num_ports(plugin))
PY

exit "$status"
