#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-only
# Both packages intentionally keep the existing Simple Live application ID.
# Do not let two UI processes open the same user's Hive boxes concurrently.
set -eu
umask 077
app=/opt/simple-live-native/simple_live_app
busy() {
    message='请先退出正在运行的 Simple Live，再打开原生播放器。'
    printf '%s\n' "$message" >&2
    if command -v notify-send >/dev/null 2>&1; then
        notify-send --app-name='Simple Live' 'Simple Live（原生播放器）' "$message" 2>/dev/null || :
    fi
    exit 73
}

if pgrep -u "$(id -u)" -x simple_live_app >/dev/null; then
    busy
fi

# Keep the native player's GL context independent of the GTK preview.
# No system configuration or user data is changed by this launcher.
if [ -n "${XDG_RUNTIME_DIR:-}" ] && [ -d "$XDG_RUNTIME_DIR" ] && [ -O "$XDG_RUNTIME_DIR" ]; then
    # Cooperate with the previous per-user 4K launcher if it is installed.
    result=0
    flock --exclusive --nonblock --conflict-exit-code 73 --close \
        "$XDG_RUNTIME_DIR/simple-live-4k.lock" "$app" "$@" || result=$?
    if [ "$result" -eq 73 ]; then busy; fi
    exit "$result"
fi
exec "$app" "$@"
