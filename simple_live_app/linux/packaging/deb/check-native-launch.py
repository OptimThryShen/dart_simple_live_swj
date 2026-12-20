#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Smoke-test the installed menu command on an ephemeral GitHub runner only."""
import configparser
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from Xlib import X, Xatom, display, protocol


def check_taskbar(conn, win, desktop):
    # Check the real pre-map properties emitted by GTK, not just the desktop
    # file. Neither a generic gear nor a second, unmatched taskbar app is OK.
    wm_class = win.get_wm_class()
    assert wm_class and wm_class[1] == desktop['StartupWMClass'] == 'simple-live-native'
    assert desktop['Icon'] == 'simple-live-native'
    prop = win.get_full_property(conn.intern_atom('_NET_WM_ICON'), Xatom.CARDINAL)
    assert prop is not None and prop.format == 32, 'no GTK window icon'
    data = prop.value
    offset, visible = 0, False
    while offset < len(data):
        width, height = data[offset:offset + 2]
        offset += 2
        end = offset + width * height
        assert width > 0 and height > 0 and end <= len(data)
        if width >= 32 and height >= 32:
            visible |= any(pixel >> 24 for pixel in data[offset:end])
        offset = end
    assert visible, 'empty or fully transparent window icon'
    print('PASS: taskbar class, desktop association and nonempty X11 window icon')


def check():
    # The workflow supplies a disposable Xvfb display and no user profile.
    if os.environ.get('GITHUB_ACTIONS') != 'true' or not os.environ.get('DISPLAY'):
        raise SystemExit('This check requires the isolated CI display')
    entry = Path('/usr/share/applications/simple-live-native.desktop')
    config = configparser.ConfigParser(interpolation=None)
    config.read(entry, encoding='utf-8')
    command = config['Desktop Entry']['Exec']
    assert command == '/usr/bin/simple-live-native'
    with tempfile.TemporaryDirectory() as folder:
        env = dict(os.environ, HOME=folder, GDK_BACKEND='x11', LIBGL_ALWAYS_SOFTWARE='1',
                   MESA_SHADER_CACHE_DISABLE='true', XDG_RUNTIME_DIR=folder)
        for key in ('DATA', 'STATE', 'CONFIG', 'CACHE'):
            env[f'XDG_{key}_HOME'] = str(Path(folder) / key.lower())
        for key in ('LD_LIBRARY_PATH', 'LD_PRELOAD', 'WAYLAND_DISPLAY'):
            env.pop(key, None)
        conn = display.Display()
        root = conn.screen().root
        with subprocess.Popen([command], env=env, stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, start_new_session=True) as app:
            try:
                deadline = time.monotonic() + 30
                while time.monotonic() < deadline:
                    if app.poll() is not None:
                        raise RuntimeError(f'Launcher exited early: {app.returncode}')
                    visible = [w for w in root.query_tree().children
                               if w.get_attributes().map_state == X.IsViewable and
                               w.get_geometry().width >= 200 and w.get_geometry().height >= 150]
                    if visible and list(Path(folder, 'data').rglob('localstorage.hive')):
                        break
                    time.sleep(.25)
                else:
                    raise RuntimeError('No mapped app window or isolated Hive database')
                other = subprocess.run([command], env=env, stdin=subprocess.DEVNULL,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=8)
                assert other.returncode == 73 and app.poll() is None
                # Exercise the same close request as the window manager. A
                # forced SIGTERM alone masks GL disposal crashes on shutdown.
                time.sleep(1)
                windows = [w for w in root.query_tree().children
                           if w.get_attributes().map_state == X.IsViewable and
                           w.get_geometry().width >= 200 and w.get_geometry().height >= 150]
                win = max(windows, key=lambda w: w.get_geometry().width)
                check_taskbar(conn, win, config['Desktop Entry'])
                assert (Path(folder, 'data', 'com.xycz.simple_live_app', 'localstorage.hive')).is_file()
                close = protocol.event.ClientMessage(
                    window=win, client_type=conn.intern_atom('WM_PROTOCOLS'),
                    data=(32, [conn.intern_atom('WM_DELETE_WINDOW'), X.CurrentTime, 0, 0, 0]))
                win.send_event(close, event_mask=X.NoEventMask)
                conn.flush()
                rc = app.wait(timeout=15)
                assert rc == 0, ('unclean application shutdown', rc)
                print('PASS: installed desktop command, isolated profile, duplicate guard, clean WM close')
            finally:
                conn.close()
                if app.poll() is None:
                    os.killpg(app.pid, signal.SIGTERM)
                    try:
                        app.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        os.killpg(app.pid, signal.SIGKILL)
                        app.wait(timeout=3)


if __name__ == '__main__':
    check()
