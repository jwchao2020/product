#!/bin/bash
# Ubuntu 22.04, isolated session with a native GTK window. No Xwayland.
set -euo pipefail
tests=$(cd "$(dirname "$0")" && pwd)
if [[ ${1:-} != --inner ]]; then
    export HOST_BIN=$(realpath "${1:-$tests/../build/tailremote}")
    export WEB_DIR=$(realpath "${2:-$tests/../../web}")
    test -x "$HOST_BIN" && test -f "$WEB_DIR/index.html" || exit 1
    tmp=$(mktemp -d)
    trap 'rm -rf -- "$tmp"' EXIT
    export HOME=$tmp XDG_RUNTIME_DIR=$tmp/run XDG_CONFIG_HOME=$tmp/config
    export XDG_DATA_HOME=$tmp/data XDG_CACHE_HOME=$tmp/cache
    mkdir -m700 "$HOME/Desktop" "$XDG_RUNTIME_DIR"
    unset DISPLAY XAUTHORITY DBUS_SESSION_BUS_ADDRESS SESSION_MANAGER XDG_SESSION_ID
    unset HYPRLAND_INSTANCE_SIGNATURE TAILREMOTE_SETTINGS_PATH PIPEWIRE_REMOTE
    export XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=ubuntu:GNOME
    export WAYLAND_DISPLAY=wayland-test GSETTINGS_BACKEND=memory LIBGL_ALWAYS_SOFTWARE=1
    cd "$tmp"
    timeout -k 5 50 dbus-run-session -- bash "$tests/gnome_integration.sh" --inner
    exit
fi
[[ "$PWD" = "$HOME" && "$WAYLAND_DISPLAY" = wayland-test && -z ${DISPLAY:-} ]]
pids=()
cleanup() {
    for pid in "${pids[@]}"; do
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    if [[ -f host.log ]]; then cat host.log; fi
}
trap cleanup EXIT
pipewire >pw.log 2>&1 & pw=$!
pids=("$pw")
sleep .3
pipewire-media-session >ms.log 2>&1 & ms=$!
pids=("$ms" "${pids[@]}")
gnome-shell --wayland --headless --no-x11 --sm-disable --mode=ubuntu \
    --virtual-monitor 1280x720@60 --wayland-display "$WAYLAND_DISPLAY" >shell.log 2>&1 &
shell_pid=$!
pids=("$shell_pid" "${pids[@]}")
for i in {1..80}; do
    [[ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]] && break
    kill -0 "$shell_pid"
    sleep .1
done
sleep 1.5
"$HOST_BIN" --version | grep 'linux/gnome-wayland'
"$HOST_BIN" up --no-serve --allow-local --port 17553 --web-dir "$WEB_DIR" >host.log 2>&1 &
host=$!
pids=("$host" "${pids[@]}")
sleep .7
kill -0 "$host"
for attempt in 1 2; do
    GDK_BACKEND=wayland python3 "$tests/gnome_target.py" >events.log &
    target=$!
    pids=("$target" "${pids[@]}")
    sleep 1.5
    kill -0 "$target"
    node "$tests/gnome_viewer.cjs"
    kill "$target"
    wait "$target" || true
    pids=("${pids[@]:1}")
    sleep 1
done
