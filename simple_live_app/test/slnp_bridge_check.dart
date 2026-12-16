// SPDX-License-Identifier: GPL-3.0-only
import 'dart:async';
import 'dart:io';
import '../lib/modules/live_room/player/slnp_bridge.dart';

Future<void> start(
  LinuxNativePlayer session,
  String url, {
  String header = 'a,b',
  Future<String?> Function(int attempt)? renew,
}) => session.prepare(
  renewStream: renew,
  url: url,
  headers: {'X-Check': header},
  fontPixels: 26,
  fontWeight: 400,
  durationMs: 5000,
  opacityPermille: 600,
  rows: 8,
  areaPermille: 800,
  topPixels: 0,
  bottomPixels: 0,
  volume: 0,
  hardware: false,
  visible: true,
);

Future<void> main(List<String> args) async {
  final session = LinuxNativePlayer(executable: args[0]);
  final url = (await stdin.transform(systemEncoding.decoder).first).trim();
  try {
    await start(session, url, header: 'a,b\r\nno: test');
    throw Exception('multiline header accepted');
  } on FormatException {
    print('PASS invalid header blocked');
  }
  await start(session, url);
  print('PASS native video ready');
  final done = session.takeAndWait();
  bool early = false;
  unawaited(
    done.then((_) {
      early = true;
    }),
  );
  await Future<void>.delayed(const Duration(milliseconds: 300));
  for (int burst = 0; burst < 3; burst++) {
    for (int n = 0; n < 30; n++) {
      session.comment('高刷新率弹幕 $burst-$n', 0xffc040);
    }
    await Future<void>.delayed(const Duration(milliseconds: 200));
  }
  if (early) throw Exception('child quit before the parent closed the pipe');
  await session.close();
  final code = await done;
  if (code != 0) throw Exception('child exit $code');
  print('PASS Dart handoff, comment bursts and orderly shutdown');

  final recovering = LinuxNativePlayer(executable: args[0]);
  final attempts = <int>[];
  final refreshed = Completer<void>();
  await start(
    recovering,
    url.replaceFirst('sample.flv', 'short.flv'),
    renew: (attempt) async {
      attempts.add(attempt);
      if (attempt == 1) throw const SocketException('simulated lookup failure');
      if (!refreshed.isCompleted) refreshed.complete();
      return url;
    },
  );
  final exit = recovering.takeAndWait();
  try {
    await refreshed.future.timeout(const Duration(seconds: 9));
    await Future<void>.delayed(const Duration(milliseconds: 800));
    if (attempts.join(',') != '1,2')
      throw Exception('unexpected retry sequence');
  } finally {
    await recovering.close();
  }
  if (await exit != 0) throw Exception('renewal terminated the native window');
  print('PASS Dart transient failure, fresh URL and exit after handoff');
}
