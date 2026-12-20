#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline integration test. Run with system Python and the compiled companion:
/usr/bin/python3 slnp_smoke.py /path/to/simple_live_native
Requires Xvfb, python3-xlib and GStreamer (videotestsrc, x264enc, flvmux).
No visible display, app profile, real stream keys, audio or GitHub login needed.
"""
import base64
import contextlib
import http.server
import os
import re
import select
import subprocess
import sys
import threading
import time
from pathlib import Path

from Xlib import X, XK, display
from Xlib.ext import composite, xtest


def encoded(s):
    return base64.b64encode(s.encode()).decode('ascii')


@contextlib.contextmanager
def screen():
    r, w = os.pipe()
    xvfb = subprocess.Popen(['Xvfb', '-displayfd', str(w), '-screen', '0',
                             '960x540x24', '-nolisten', 'tcp', '-noreset'],
                            pass_fds=[w], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    os.close(w)
    try:
        assert select.select([r], [], [], 5)[0], 'Xvfb startup timed out'
        n = os.read(r, 40).strip()
        assert n.isdigit(), 'no private virtual display'
        yield ':' + n.decode('ascii')
    finally:
        os.close(r)
        xvfb.terminate()
        xvfb.wait(timeout=5)


def make_clip(frames, color):
    clip = subprocess.check_output([
        'gst-launch-1.0', '-q', 'videotestsrc', f'num-buffers={frames}',
        'pattern=solid-color', f'foreground-color={color}', '!',
        'video/x-raw,format=I420,width=320,height=90,framerate=20/1', '!',
        'videobox', 'bottom=-90', 'fill=blue', '!', 'x264enc',
        'speed-preset=ultrafast', 'tune=zerolatency', 'key-int-max=20', '!',
        'h264parse', '!', 'flvmux', 'streamable=true', '!', 'fdsink', 'fd=1'],
        timeout=15)
    assert clip.startswith(b'FLV')
    return clip


@contextlib.contextmanager
def fixture():
    # A red/blue clip verifies orientation. A short green/blue clip simulates
    # a live CDN sending EOF; the renewed URL has visibly different pixels.
    normal = make_clip(200, '0xffff0000')
    short = make_clip(36, '0xff00ff00')
    stalled = make_clip(360, '0xffff0000')
    clips = {'/sample.flv': normal, '/short.flv': short, '/stalled.flv': stalled,
             '/other.flv': make_clip(200, '0xff00ff00')}
    release = threading.Event()
    stalled_once = threading.Event()

    class Stream(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path not in clips or self.headers.get('X-Check') != 'a,b':
                self.send_error(403)
                return
            self.send_response(200)
            self.send_header('Content-Type', 'video/x-flv')
            clip = clips[self.path]
            self.send_header('Content-Length', str(len(clip)))
            self.end_headers()
            if self.path == '/stalled.flv':
                # Supply enough for libavformat probing, then stop sending
                # bytes without closing. Reconnects to this URL also stall.
                if not stalled_once.is_set():
                    stalled_once.set()
                    self.wfile.write(clip[:35500])
                    self.wfile.flush()
                release.wait(35)
            else:
                self.wfile.write(clip)

        def log_message(self, *args):
            pass

    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), Stream) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield 'http://127.0.0.1:%d/sample.flv' % server.server_port
        finally:
            release.set()
            server.shutdown()
            thread.join(3)


def send(proc, line):
    proc.stdin.write((line + '\n').encode('ascii'))
    proc.stdin.flush()


def check_recovery(exe, private_display, url, env):
    d = display.Display(private_display)
    root = d.screen().root
    with subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, env=env) as proc:
        def expect(line, timeout=7):
            assert select.select([proc.stdout], [], [], timeout)[0], ('timeout', line)
            reply = proc.stdout.readline().decode('ascii').strip()
            assert reply == line, (line, reply, proc.poll())

        def mapped():
            return [w for w in root.query_tree().children
                    if w.get_attributes().map_state == X.IsViewable]

        def wait_color(channel):
            deadline = time.monotonic() + 4
            while time.monotonic() < deadline:
                assert mapped() == [win], 'fullscreen window replaced or unmapped'
                if win.get_image(480, 160, 1, 1, X.ZPixmap, 0xffffff).data[channel] > 180:
                    return
                time.sleep(.04)
            raise AssertionError('new video never appeared')

        def key(name):
            code = d.keysym_to_keycode(XK.string_to_keysym(name))
            xtest.fake_input(d, X.KeyPress, code)
            xtest.fake_input(d, X.KeyRelease, code)
            d.sync()

        try:
            send(proc, 'SLNP1\t26\t400\t4000\t600\t8\t800\t0\t0\t0\t0\t1')
            send(proc, 'H\tX-Check\t' + encoded('a,b'))
            send(proc, 'OPEN\t' + encoded(url.replace('sample.flv', 'short.flv')) + '\tLIVE')
            expect('READY', 12)
            send(proc, 'TAKE')
            deadline = time.monotonic() + 3
            while not mapped() and time.monotonic() < deadline:
                time.sleep(.04)
            win, = mapped()
            win.set_input_focus(X.RevertToParent, X.CurrentTime)
            d.sync()
            wait_color(1)
            expect('RENEW\t1\t1')
            time.sleep(.2)
            wait_color(1)
            send(proc, 'MISS\t1')
            expect('RENEW\t2\t2')
            send(proc, 'RELOAD\t1\t' + encoded(url))  # stale reply
            send(proc, 'RELOAD\t2\t' + encoded(url))
            wait_color(2)
            key('r')
            expect('RENEW\t3\t1')
            send(proc, 'MISS\t3')
            expect('RENEW\t4\t2')
            send(proc, 'MISS\t4')
            expect('RENEW\t5\t3')
            send(proc, 'MISS\t5')
            time.sleep(.35)
            assert mapped() == [win] and proc.poll() is None
            key('r')
            expect('RENEW\t6\t1')
            send(proc, 'RELOAD\t6\t' + encoded(url.replace('sample.flv', 'short.flv')))
            wait_color(1)
            key('r')
            expect('RENEW\t7\t1')
            send(proc, 'RELOAD\t7\t' + encoded(url.replace('sample.flv', 'stalled.flv')))
            wait_color(2)
            expect('RENEW\t8\t2', timeout=26)
            send(proc, 'RELOAD\t8\t' + encoded(url.replace('sample.flv', 'short.flv')))
            wait_color(1)
            key('Escape')
            assert proc.wait(timeout=5) == 0
            print('PASS: EOF, dead connection, same window, stale replies, retry cap, R and Esc')
        finally:
            if proc.poll() is None:
                proc.kill()
            d.close()


def check_embedded(exe, private_display, url, env):
    # The X11 host mimics GTK. No top-level companion and no second load on
    # transitions. Check decoded pixels, not just the existence of a widget.
    d = display.Display(private_display)
    root = d.screen().root
    host = root.create_window(0, 0, 960, 540, 0, X.CopyFromParent,
                              background_pixel=0x205020)
    # On this private Xvfb display, simulate a compositor taking a window
    # thumbnail. A child can be visible even if its host backing is blank.
    assert d.has_extension('Composite')
    d.composite_query_version()
    host.composite_redirect_window(composite.RedirectAutomatic)
    host.map()
    host.set_input_focus(X.RevertToParent, X.CurrentTime)
    d.sync()
    preview = host.composite_name_window_pixmap()

    def wait(test, label):
        until = time.monotonic() + 3
        while time.monotonic() < until:
            if test():
                return
            time.sleep(.04)
        raise AssertionError(label)

    def expect(line):
        assert select.select([p.stdout], [], [], 6)[0], ('timeout', line)
        assert p.stdout.readline().decode().strip() == line, line

    def geometry(x, y, w, h):
        g = child.get_geometry()
        return (g.x, g.y, g.width, g.height) == (x, y, w, h)

    def corner():
        return child.get_image(140, 90, 1, 1, X.ZPixmap, 0xffffff).data[2] > 180

    def preview_has_video():
        g = child.get_geometry()
        x = g.x + g.width // 2
        top = preview.get_image(x, g.y + g.height // 4, 1, 1, X.ZPixmap, 0xffffff)
        bottom = preview.get_image(x, g.y + 3 * g.height // 4, 1, 1, X.ZPixmap, 0xffffff)
        return top.data[2] > 180 and bottom.data[0] > 180

    try:
        with subprocess.Popen([exe], env=env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
            try:
                send(p, 'SLNP1\t26\t400\t4000\t600\t8\t800\t0\t0\t0\t0\t1')
                send(p, f'EMBED\t{host.id}')
                send(p, 'H\tX-Check\t' + encoded('a,b'))
                send(p, 'OPEN\t' + encoded(url))
                expect('READY')
                child, = host.query_tree().children
                assert child.get_attributes().map_state == X.IsUnmapped
                send(p, 'TAKE')
                send(p, 'PLACE\t0\t40\t640\t360\t0')
                wait(lambda: geometry(0, 40, 640, 360) and
                     child.get_attributes().map_state == X.IsViewable, 'no video slot')
                wait(corner, 'missing video in the embedded surface')
                wait(preview_has_video, 'missing video from window thumbnail')
                assert root.get_image(760, 180, 1, 1, X.ZPixmap, 0xffffff).data[1] == 80
                child.warp_pointer(230, 120)
                for _ in range(2):
                    xtest.fake_input(d, X.ButtonPress, 1)
                    xtest.fake_input(d, X.ButtonRelease, 1)
                    d.sync()
                    time.sleep(.08)
                expect('FULLSCREEN')
                send(p, 'PLACE\t0\t0\t960\t540\t1')
                wait(lambda: geometry(0, 0, 960, 540), 'fullscreen size')
                wait(corner, 'fullscreen video lost')
                wait(preview_has_video, 'missing fullscreen thumbnail')
                code = d.keysym_to_keycode(XK.string_to_keysym('Escape'))
                xtest.fake_input(d, X.KeyPress, code)
                xtest.fake_input(d, X.KeyRelease, code)
                d.sync()
                expect('WINDOWED')
                send(p, 'PLACE\t0\t40\t640\t360\t0')
                wait(lambda: geometry(0, 40, 640, 360), 'restore size')
                send(p, 'HIDE')
                wait(lambda: child.get_attributes().map_state == X.IsUnmapped, 'modal not clear')
                send(p, 'PLACE\t0\t40\t920\t480\t0')
                wait(lambda: geometry(0, 40, 920, 480) and
                     child.get_attributes().map_state == X.IsViewable, 'restore after dialog')
                wait(corner, 'video did not recover')
                wait(preview_has_video, 'thumbnail lost after unmap/remap')
                assert host.query_tree().children == [child]
                print('PASS: XComposite preview contains both halves of the video')
                send(p, 'QUIT')
                assert p.wait(timeout=5) == 0
                print('PASS: same X11 child for preview, full, Esc, resize and dialog hide/show')
            finally:
                if p.poll() is None:
                    p.kill()
    finally:
        preview.free()
        host.destroy()
        d.sync()
        d.close()


def check_mouse(exe, private_display, url, env):
    # Only send XTEST events to the private Xvfb server, never the desktop.
    d = display.Display(private_display)
    root = d.screen().root
    xfixes = d.has_extension('XFIXES')
    if xfixes:
        d.xfixes_query_version()

    def click(button=1):
        xtest.fake_input(d, X.ButtonPress, button)
        xtest.fake_input(d, X.ButtonRelease, button)
        d.sync()

    def move(x, y):
        win.warp_pointer(x, y)
        d.sync()
        time.sleep(.12)

    def bar():
        return win.get_image(0, 470, 960, 46, X.ZPixmap, 0xffffff).data

    try:
        for action, result in [('exit', 0), ('double', 0), ('menus', 0), ('right', 0)]:
            with subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, env=env) as proc:
                try:
                    send(proc, 'SLNP1\t26\t400\t4000\t600\t8\t800\t0\t0\t0\t0\t1')
                    send(proc, 'H\tX-Check\t' + encoded('a,b'))
                    send(proc, 'OPEN\t' + encoded(url))
                    assert select.select([proc.stdout], [], [], 10)[0]
                    assert proc.stdout.readline() == b'READY\n'
                    send(proc, 'TAKE')
                    deadline = time.monotonic() + 3
                    while time.monotonic() < deadline:
                        windows = [w for w in root.query_tree().children
                                   if w.get_attributes().map_state == X.IsViewable]
                        if windows:
                            break
                        time.sleep(.04)
                    win, = windows
                    assert win.get_wm_class() == ('simple-live-native', 'simple-live-native')
                    move(460, 240)
                    if action == 'exit':
                        shown = bar()
                        time.sleep(3.05)
                        hidden = bar()
                        assert shown != hidden, 'idle toolbar did not hide'
                        if xfixes:
                            assert not any(d.xfixes_get_cursor_image(win).cursor_image)
                        move(460, 230)
                        assert bar() == shown, 'pointer did not restore controls'
                        if xfixes:
                            assert any(d.xfixes_get_cursor_image(win).cursor_image)
                        for x in (120, 208, 486, 574):  # play/mute/comments/stats
                            move(x, 492)
                            before = bar()
                            click()
                            time.sleep(.16)
                            assert bar() != before, ('control did not toggle', x)
                            click()
                            time.sleep(.12)
                        move(279, 492)
                        xtest.fake_input(d, X.ButtonPress, 1)
                        d.sync()
                        time.sleep(.12)
                        low = bar()
                        move(364, 492)
                        xtest.fake_input(d, X.ButtonRelease, 1)
                        d.sync()
                        time.sleep(.15)
                        assert bar() != low, 'volume drag had no effect'
                        high = bar()
                        click(5)
                        time.sleep(.15)
                        assert bar() != high, 'volume wheel had no effect'
                        move(810, 492)
                        click()
                    elif action == 'double':
                        click()
                        time.sleep(.08)
                        click()
                    elif action == 'menus':
                        # 960x540: the native settings sheet starts at (460,78).
                        def expect(line):
                            assert select.select([proc.stdout], [], [], 5)[0], ('timeout', line)
                            assert proc.stdout.readline().decode().strip() == line, line

                        def same_window(channel):
                            deadline = time.monotonic() + 3
                            while time.monotonic() < deadline:
                                assert win.get_attributes().map_state == X.IsViewable
                                if win.get_image(120, 145, 1, 1, X.ZPixmap, 0xffffff).data[channel] > 180:
                                    return
                                time.sleep(.04)
                            raise AssertionError('selected stream not shown')

                        send(proc, 'MENU\t0\t0\t2\t1000\t26\t' + encoded('原画\n高清'))
                        move(687, 492)
                        click()
                        same_window(2)
                        move(750, 175)
                        click()
                        expect('SELECT\t1\tQ\t1')
                        other = url.replace('sample.flv', 'other.flv')
                        send(proc, 'SOURCE\t1\t1\t0\t2\t' + encoded(other))
                        expect('APPLIED\t1')
                        same_window(1)
                        move(635, 110)
                        click()
                        move(750, 175)
                        click()
                        expect('SELECT\t2\tL\t1')
                        send(proc, 'SOURCE\t2\t1\t1\t2\t' + encoded(url))
                        expect('APPLIED\t2')
                        same_window(2)
                        move(565, 175)
                        click()
                        expect('SELECT\t3\tL\t0')
                        send(proc, 'UNAVAILABLE\t3')
                        time.sleep(.15)
                        same_window(2)
                        # A rejected media URL must roll back, not exit. Use a
                        # new choice to confirm the renderer can still switch.
                        click()
                        expect('SELECT\t4\tL\t0')
                        bad = url.replace('sample.flv', 'rejected.flv')
                        send(proc, 'SOURCE\t4\t1\t0\t2\t' + encoded(bad))
                        time.sleep(.9)
                        same_window(2)
                        click()
                        expect('SELECT\t5\tL\t0')
                        send(proc, 'SOURCE\t5\t1\t0\t2\t' + encoded(other))
                        expect('APPLIED\t5')
                        same_window(1)
                        move(750, 110)
                        click()
                        for row, value in enumerate([500, 25, 3000, 7, 700]):
                            move(685, 169 + row * 44)
                            click()
                            expect(f'STYLE\t{row}\t{value}')
                        move(330, 180)
                        click()
                        same_window(1)
                        move(810, 492)
                        click()
                    else:
                        click(3)
                    assert proc.wait(timeout=4) == result, (action, proc.returncode)
                finally:
                    if proc.poll() is None:
                        proc.kill()
        print('PASS: cursor, volume, double/right-click, in-place quality/line changes and danmaku styles')
    finally:
        d.close()


def exercise(exe, private_display, url):
    env = dict(os.environ, DISPLAY=private_display, LIBGL_ALWAYS_SOFTWARE='1',
               MESA_SHADER_CACHE_DISABLE='true', XAUTHORITY='/dev/null', NO_PROXY='127.0.0.1',
               no_proxy='127.0.0.1')
    env.pop('WAYLAND_DISPLAY', None)
    for k in ('http_proxy', 'HTTP_PROXY', 'https_proxy', 'HTTPS_PROXY', 'ALL_PROXY', 'all_proxy'):
        env.pop(k, None)
    if len(sys.argv) == 3:
        # Optional Dart integration: real child, three bursts of 30 chat lines,
        # and a graceful, non-SIGKILL exit through the production pipe writer.
        subprocess.run(['dart', sys.argv[2], exe], input=(url + '\n').encode(),
                       env=env, check=True, timeout=28)
    check_embedded(exe, private_display, url, env)
    check_mouse(exe, private_display, url, env)
    check_recovery(exe, private_display, url, env)
    d = display.Display(private_display)
    root = d.screen().root
    with subprocess.Popen([exe, '--stats'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, env=env) as proc:
        try:
            send(proc, 'SLNP1\t26\t400\t4000\t600\t8\t800\t0\t0\t0\t0\t1')
            send(proc, 'H\tX-Check\t' + encoded('a,b'))
            send(proc, 'OPEN\t' + encoded(url))
            assert select.select([proc.stdout], [], [], 10)[0], 'no startup response'
            line = proc.stdout.readline()
            if line != b'READY\n':
                raise AssertionError('startup: %r %r' % (line, proc.stderr.read(1024)))
            assert not [w for w in root.query_tree().children if w.get_attributes().map_state == X.IsViewable]
            send(proc, 'TAKE')
            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                wins = [w for w in root.query_tree().children if w.get_attributes().map_state == X.IsViewable]
                if wins:
                    break
                time.sleep(.04)
            assert len(wins) == 1, 'native fullscreen did not map exactly once'
            win = wins[0]
            win.set_input_focus(X.RevertToParent, X.CurrentTime)
            d.sync()

            def key(name):
                code = d.keysym_to_keycode(XK.string_to_keysym(name))
                xtest.fake_input(d, X.KeyPress, code)
                xtest.fake_input(d, X.KeyRelease, code)
                d.sync()

            def pixel(y):
                return tuple(win.get_image(480, y, 1, 1, X.ZPixmap, 0xffffff).data[:3])

            def band():
                return win.get_image(0, 0, 960, 84, X.ZPixmap, 0xffffff).data

            deadline = time.monotonic() + 3
            while time.monotonic() < deadline:
                top, bottom = pixel(160), pixel(430)  # BGRX
                if top[2] > 180 and bottom[0] > 180:
                    break
                time.sleep(.04)
            assert top[2] > 180 and bottom[0] > 180, ('orientation/video', top, bottom)
            before = band()
            send(proc, 'D\t16777215\t' + encoded('弹幕移动 12345'))
            time.sleep(.4)
            first = band()
            time.sleep(.15)
            assert before != first and first != band(), 'missing or static comments'
            key('space')
            time.sleep(.25)
            stopped = band()
            time.sleep(.12)
            assert stopped == band(), 'paused comments drifted'
            key('space')
            time.sleep(.25)
            assert stopped != band(), 'did not resume'
            key('d')
            time.sleep(.2)
            assert before == band(), 'danmaku toggle did not clear the surface'

            def status_band():
                return win.get_image(0, 450, 960, 90, X.ZPixmap, 0xffffff).data

            # The initial mouse toolbar times out before capturing the bare HUD area.
            time.sleep(2.1)
            clean = status_band()
            key('i')
            time.sleep(1.3)
            assert status_band() != clean, 'diagnostic counters not rendered'
            key('i')
            time.sleep(.18)
            assert status_band() == clean, 'diagnostic counters not dismissed'
            key('Escape')
            proc.wait(timeout=5)
            report = proc.stdout.read().decode('ascii')
            assert proc.returncode == 0, proc.returncode
            stats = dict(re.findall(r'(\w+)=(\d+)', report))
            assert int(stats['swaps']) > 10 and int(stats['video']) > 5
            assert int(stats['uploads']) == 1, 'text uploaded more than once'
            assert '/sample.flv' not in report and 'X-Check' not in report
            print('PASS: video, headers, handoff, scrolling, pause/resume, hide, stats and exit')
            print(report.strip())
        finally:
            if proc.poll() is None:
                proc.kill()
            d.close()


if __name__ == '__main__':
    with screen() as screen_name, fixture() as stream:
        exercise(str(Path(sys.argv[1]).resolve(strict=True)), screen_name, stream)
