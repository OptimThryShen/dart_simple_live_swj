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
from Xlib.ext import xtest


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


@contextlib.contextmanager
def fixture():
    # The clip has a red top and blue bottom to detect inversion and black video.
    clip = subprocess.check_output([
        'gst-launch-1.0', '-q', 'videotestsrc', 'num-buffers=200',
        'pattern=solid-color', 'foreground-color=0xffff0000', '!',
        'video/x-raw,format=I420,width=320,height=90,framerate=20/1', '!',
        'videobox', 'bottom=-90', 'fill=blue', '!', 'x264enc',
        'speed-preset=ultrafast', 'tune=zerolatency', 'key-int-max=20', '!',
        'h264parse', '!', 'flvmux', 'streamable=true', '!', 'fdsink', 'fd=1'],
        timeout=15)
    assert clip.startswith(b'FLV')

    class Stream(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path != '/sample.flv' or self.headers.get('X-Check') != 'a,b':
                self.send_error(403)
                return
            self.send_response(200)
            self.send_header('Content-Type', 'video/x-flv')
            self.send_header('Content-Length', str(len(clip)))
            self.end_headers()
            self.wfile.write(clip)

        def log_message(self, *args):
            pass

    with http.server.HTTPServer(('127.0.0.1', 0), Stream) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield 'http://127.0.0.1:%d/sample.flv' % server.server_port
        finally:
            server.shutdown()
            thread.join(3)


def send(proc, line):
    proc.stdin.write((line + '\n').encode('ascii'))
    proc.stdin.flush()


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
                       env=env, check=True, timeout=18)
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
