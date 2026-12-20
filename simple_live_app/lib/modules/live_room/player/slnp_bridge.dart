// SPDX-License-Identifier: GPL-3.0-only
import 'dart:async';
import 'dart:convert';
import 'dart:io';

/// A source change is provisional until the renderer confirms a real frame.
class NativeSource {
  const NativeSource(
    this.url,
    this.quality,
    this.line,
    this.lines,
    this.commit,
  );
  final String url;
  final int quality;
  final int line;
  final int lines;
  final void Function() commit;
}

typedef NativeSourceResolver =
    Future<NativeSource?> Function(bool changeQuality, int index);

/// The native companion lives beside the Linux runner. Only its private stdin
/// pipe receives the stream URL, HTTP headers and already-filtered messages.
/// No shell, on-disk queue, localhost RPC listener or separate account store.
class LinuxNativePlayer {
  LinuxNativePlayer({String? executable})
    : _executable = executable ?? _bundledExecutable;

  static String get _bundledExecutable =>
      '${File(Platform.resolvedExecutable).parent.path}/simple_live_native';

  static final bool supported =
      Platform.isLinux &&
      (Platform.environment['DISPLAY'] ?? '').isNotEmpty &&
      File(_bundledExecutable).existsSync();

  // The startup UI and GTK host lookup must agree before the first frame.
  static final bool preferEmbedded =
      supported && Platform.environment['SIMPLE_LIVE_DISABLE_EMBED'] != '1';

  final String _executable;
  Process? _child;
  bool _closed = false;
  bool _taken = false;
  int _inFlight = 0;
  Future<void> _writes = Future<void>.value();
  Future<void>? _closing;
  int _lastRenewal = 0;
  int _choice = 0;
  NativeSource? _pending;
  String _menu = '';
  String _placement = 'HIDE';
  bool _embedded = false;

  // Only layout changes cross the pipe. Never forward a video or a display
  // tick through Flutter's frame scheduler.
  void place(int x, int y, int width, int height, bool fullscreen) {
    if (width <= 0 || height <= 0) return hide();
    _place(
      'PLACE\t${x.clamp(0, 32767)}\t${y.clamp(0, 32767)}\t'
      '${width.clamp(1, 16384)}\t${height.clamp(1, 16384)}\t${fullscreen ? 1 : 0}',
    );
  }

  void hide() => _place('HIDE');

  void _place(String next) {
    if (_closed || !_embedded || _placement == next) return;
    _placement = next;
    if (_taken) _control(next);
  }

  void shortcut(String action) {
    if (const {
      'pause',
      'mute',
      'comments',
      'up',
      'down',
      'stats',
      'retry',
    }.contains(action)) {
      _control('KEY\t$action');
    }
  }

  void _control(String command) {
    final child = _child;
    if (child == null || !_embedded || !_taken || _closed) return;
    unawaited(_write(child, '$command\n').catchError((Object _) => close()));
  }

  Future<void> _select(
    Process p,
    String message,
    NativeSourceResolver resolve,
  ) async {
    final fields = message.split('\t');
    if (_closed || fields.length != 4 || !{'Q', 'L'}.contains(fields[2]))
      return;
    final id = int.tryParse(fields[1]);
    final index = int.tryParse(fields[3]);
    if (id == null ||
        id <= _choice ||
        index == null ||
        index < 0 ||
        index >= 512)
      return;
    _choice = id;
    _pending = null;
    NativeSource? target;
    try {
      target = await resolve(
        fields[2] == 'Q',
        index,
      ).timeout(const Duration(seconds: 12));
    } catch (_) {
      // Keep the working stream on lookup/timeout errors.
    }
    if (_closed || _child != p || id != _choice) return;
    var response = 'UNAVAILABLE\t$id\n';
    if (target != null &&
        _validStream(target.url) &&
        target.quality >= 0 &&
        target.quality < 128 &&
        target.line >= 0 &&
        target.line < target.lines &&
        target.lines <= 512) {
      _pending = target;
      response =
          'SOURCE\t$id\t${target.quality}\t${target.line}\t${target.lines}\t${_encode(target.url)}\n';
    }
    try {
      await _write(p, response);
    } catch (_) {
      unawaited(close());
    }
  }

  static String _encode(String text) => base64Encode(utf8.encode(text));

  static bool _validStream(String url) {
    final uri = Uri.tryParse(url);
    return uri != null &&
        uri.host.isNotEmpty &&
        const {'http', 'https'}.contains(uri.scheme) &&
        utf8.encode(url).length <= 32768 &&
        !url.contains(RegExp(r'[\x00-\x1f\x7f]'));
  }

  // Resolve through the parent: the player has no account or signing state.
  // Keep the reader responsive to new tickets, shutdown and room changes.
  Future<void> _renew(
    Process process,
    String line,
    Future<String?> Function(int attempt) resolve,
  ) async {
    final parts = line.split('\t');
    if (_closed || parts.length != 3) return;
    final id = int.tryParse(parts[1]);
    final attempt = int.tryParse(parts[2]);
    if (id == null ||
        id <= _lastRenewal ||
        attempt == null ||
        attempt < 1 ||
        attempt > 3)
      return;
    _lastRenewal = id;
    var response = 'MISS\t$id\n';
    try {
      final url = await resolve(attempt).timeout(const Duration(seconds: 12));
      if (url != null && _validStream(url)) {
        response = 'RELOAD\t$id\t${_encode(url)}\n';
      }
    } catch (_) {
      // A failed lookup is retryable. Never log URLs or request headers.
    }
    if (_closed || _lastRenewal != id || _child != process) return;
    try {
      await _write(process, response);
    } catch (_) {
      unawaited(close());
    }
  }

  // IOSink is bound while a flush is pending. Serialize control messages and
  // bounded comment bursts, including shutdown, through a single writer.
  Future<void> _write(Process p, String data) {
    return _writes = _writes.then((_) async {
      if (_closed) return;
      p.stdin.write(data);
      await p.stdin.flush().timeout(const Duration(seconds: 4));
    });
  }

  Future<void> prepare({
    required String url,
    required Map<String, String> headers,
    required int fontPixels,
    required int fontWeight,
    required int durationMs,
    required int opacityPermille,
    required int rows,
    required int areaPermille,
    required int topPixels,
    required int bottomPixels,
    required int volume,
    required bool hardware,
    required bool visible,
    Future<String?> Function(int attempt)? renewStream,
    List<String> qualities = const [],
    int selectedQuality = 0,
    int selectedLine = 0,
    int lineCount = 1,
    double pixelRatio = 1,
    int logicalFontSize = 16,
    NativeSourceResolver? selectSource,
    int? parentWindow,
    void Function(bool fullscreen)? windowMode,
    void Function(int field, int value)? updateStyle,
  }) async {
    if (_closed || _child != null || !_validStream(url)) {
      throw const FormatException('Unsupported native playback request');
    }
    final request = StringBuffer()
      ..writeln(
        [
          'SLNP1',
          fontPixels.clamp(6, 256),
          fontWeight.clamp(100, 900),
          durationMs.clamp(1000, 120000),
          opacityPermille.clamp(0, 1000),
          rows.clamp(0, 40),
          areaPermille.clamp(0, 1000),
          topPixels.clamp(0, 16384),
          bottomPixels.clamp(0, 16384),
          volume.clamp(0, 130),
          hardware ? 1 : 0,
          visible ? 1 : 0,
        ].join('\t'),
      );
    if (parentWindow != null) {
      if (parentWindow <= 0 ||
          parentWindow > 0x7fffffff ||
          windowMode == null) {
        throw const FormatException('Invalid video host');
      }
      _embedded = true;
      request.writeln('EMBED\t$parentWindow');
    }
    for (final entry in headers.entries) {
      if (entry.value.isEmpty) continue;
      if (!RegExp(r'^[a-zA-Z0-9_-]{1,128}$').hasMatch(entry.key) ||
          entry.value.contains(RegExp(r'[\x00-\x1f\x7f]')) ||
          utf8.encode(entry.value).length > 32768) {
        throw const FormatException('Unsupported native playback header');
      }
      request.writeln('H\t${entry.key}\t${_encode(entry.value)}');
    }
    final live = renewStream == null ? '' : '\tLIVE';
    request.writeln('OPEN\t${_encode(url)}$live');
    if (request.length > 131072 || headers.length > 64) {
      throw const FormatException('Native playback request too large');
    }

    final names = qualities.take(128).map((name) {
      final cleaned = name.replaceAll(RegExp(r'[\x00-\x1f\x7f]'), ' ').trim();
      return cleaned.isEmpty
          ? '默认'
          : String.fromCharCodes(cleaned.runes.take(30));
    }).toList();
    if (names.isEmpty) names.add('当前画质');
    final count = lineCount.clamp(1, 512);
    _menu = [
      'MENU',
      selectedQuality.clamp(0, names.length - 1),
      selectedLine.clamp(0, count - 1),
      count,
      (pixelRatio * 1000).round().clamp(250, 8000),
      logicalFontSize.clamp(8, 180),
      _encode(names.join('\n')),
    ].join('\t');

    final process = await Process.start(
      _executable,
      const [],
      runInShell: false,
    );
    _child = process;
    // Drain both pipes even if the user changes room during startup. Do not
    // print decoder/backend diagnostics: they can contain expiring URLs.
    unawaited(process.stderr.drain<void>());
    final ready = Completer<bool>();
    process.stdout
        .transform(utf8.decoder)
        .transform(const LineSplitter())
        .listen(
          (line) {
            if (_closed) return;
            if (line == 'READY' && !ready.isCompleted) ready.complete(true);
            if (_taken &&
                _embedded &&
                (line == 'FULLSCREEN' || line == 'WINDOWED')) {
              windowMode?.call(line == 'FULLSCREEN');
            } else if (renewStream != null && line.startsWith('RENEW\t')) {
              unawaited(_renew(process, line, renewStream));
            } else if (selectSource != null && line.startsWith('SELECT\t')) {
              unawaited(_select(process, line, selectSource));
            } else if (line.startsWith('APPLIED\t') &&
                int.tryParse(line.substring(8)) == _choice) {
              final change = _pending;
              _pending = null;
              change?.commit();
            } else if (updateStyle != null && line.startsWith('STYLE\t')) {
              final fields = line.split('\t');
              if (fields.length != 3) return;
              final field = int.tryParse(fields[1]);
              final value = int.tryParse(fields[2]);
              if (field != null && value != null) updateStyle(field, value);
            }
          },
          onError: (Object _) {
            if (!ready.isCompleted) ready.complete(false);
          },
          onDone: () {
            if (!ready.isCompleted) ready.complete(false);
          },
        );
    unawaited(process.stdin.done.then<void>((_) {}, onError: (Object _) {}));
    if (_closed) {
      process.kill();
      await process.exitCode;
      throw StateError('Cancelled while spawning');
    }
    try {
      await _write(process, request.toString());
      if (!await ready.future.timeout(const Duration(seconds: 12)) || _closed) {
        throw StateError('Native video unavailable');
      }
    } catch (_) {
      await close();
      rethrow;
    }
  }

  /// Do not open the window or unmute the child before the Flutter player
  /// has stopped. A failed start therefore leaves the original video intact.
  Future<int> takeAndWait() async {
    final p = _child;
    if (_closed || p == null || _taken) throw StateError('No native player');
    _taken = true;
    final bounds = _embedded ? '$_placement\n' : '';
    await _write(p, 'TAKE\n$_menu\n$bounds');
    return p.exitCode;
  }

  void comment(String text, int rgb) {
    final p = _child;
    if (!_taken ||
        _closed ||
        p == null ||
        text.isEmpty ||
        text.length > 4096 ||
        _inFlight >= 128) {
      return;
    }
    final bytes = utf8.encode(text);
    if (bytes.length > 4096) return;
    ++_inFlight;
    unawaited(
      _sendComment(p, 'D\t${rgb & 0xffffff}\t${base64Encode(bytes)}\n'),
    );
  }

  Future<void> _sendComment(Process p, String data) async {
    try {
      await _write(p, data);
    } catch (_) {
      unawaited(close());
    } finally {
      --_inFlight;
    }
  }

  Future<void> close() => _closing ??= _shutdown();

  Future<void> _shutdown() async {
    _closed = true;
    _pending = null;
    final p = _child;
    if (p == null) return;
    try {
      await _writes.timeout(const Duration(milliseconds: 350));
      p.stdin.writeln('QUIT');
      await p.stdin.close().timeout(const Duration(milliseconds: 350));
    } catch (_) {
      // A crash, Esc or WM_DELETE_WINDOW can close the pipe first.
    }
    try {
      await p.exitCode.timeout(const Duration(seconds: 2));
    } on TimeoutException {
      p.kill(ProcessSignal.sigkill);
      await p.exitCode;
    }
  }
}
