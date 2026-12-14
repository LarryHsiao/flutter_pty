// Drives the real native library against real shells, so it runs on macOS
// only: the loader's framework path is built here with the system compiler.
@TestOn('mac-os')
library;

import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter_pty/flutter_pty.dart';
import 'package:flutter_test/flutter_test.dart';

const _patience = Duration(seconds: 10);

/// Waits until [condition] holds, and fails with [reason] if it never does.
Future<void> _until(bool Function() condition, String reason) async {
  final watch = Stopwatch()..start();
  while (!condition()) {
    if (watch.elapsed > _patience) fail(reason);
    await Future<void>.delayed(const Duration(milliseconds: 50));
  }
}

List<int> _childrenOf(int parent) {
  final found = Process.runSync('pgrep', ['-P', '$parent']);
  return LineSplitter.split(found.stdout as String).map(int.parse).toList();
}

/// Whether [process] still runs. A zombie counts as gone.
bool _alive(int process) {
  final state = Process.runSync('ps', ['-o', 'state=', '-p', '$process']);
  final text = (state.stdout as String).trim();
  return text.isNotEmpty && !text.startsWith('Z');
}

/// The pty master descriptors this test process holds.
int _openMasters() {
  final listed = Process.runSync('lsof', ['-p', '$pid', '-Fn']);
  return LineSplitter.split(listed.stdout as String)
      .where((line) => line == 'n/dev/ptmx')
      .length;
}

Pty _interactiveShell({bool ackRead = false}) =>
    Pty.start('/bin/zsh', arguments: ['-f', '-i'], ackRead: ackRead);

/// Starts a shell with one foreground and one background program in it, and
/// returns it with every process id that closing it should end.
Future<(Pty, List<int>)> _busyShell() async {
  final pty = _interactiveShell();
  pty.output.listen((_) {});
  pty.write(Uint8List.fromList(utf8.encode('sleep 300 & sleep 301\n')));
  await _until(() => _childrenOf(pty.pid).length == 2, 'programs not started');
  final processes = [pty.pid, ..._childrenOf(pty.pid)];
  // A failing test must not leave its programs behind.
  addTearDown(() {
    for (final process in processes.where(_alive)) {
      Process.killPid(process, ProcessSignal.sigkill);
    }
  });
  return (pty, processes);
}

Future<void> _expectAllGone(List<int> processes) => _until(
      () => !processes.any(_alive),
      'still running: ${processes.where(_alive).toList()}',
    );

void main() {
  late Directory build;
  late Directory previous;

  setUpAll(() {
    final sources = File('src/flutter_pty.c').absolute.path;
    build = Directory.systemTemp.createTempSync('pty_close_test');
    Directory('${build.path}/flutter_pty.framework').createSync();

    final compiled = Process.runSync('cc', [
      '-dynamiclib',
      '-DDART_SHARED_LIB',
      sources,
      '-o',
      '${build.path}/flutter_pty.framework/flutter_pty',
    ]);
    expect(compiled.exitCode, 0, reason: '${compiled.stderr}');

    previous = Directory.current;
    Directory.current = build;
  });

  tearDownAll(() {
    Directory.current = previous;
    build.deleteSync(recursive: true);
  });

  test('start passes the arguments and environment to the program', () async {
    const expected = 'first second from-env';
    final pty = Pty.start(
      '/bin/sh',
      arguments: ['-c', r'echo "$0 $1 $PTY_PROBE"', 'first', 'second'],
      environment: {'PTY_PROBE': 'from-env'},
    );
    final output = StringBuffer();
    pty.output.listen((chunk) => output.write(utf8.decode(chunk)));
    addTearDown(pty.close);

    await _until(() => output.toString().contains(expected), '$output');
  });

  test('close ends the shell and its programs and frees the master', () async {
    final mastersBefore = _openMasters();
    final (pty, processes) = await _busyShell();
    expect(_openMasters(), mastersBefore + 1);

    pty.close();

    await _expectAllGone(processes);
    await pty.exitCode.timeout(_patience);
    expect(_openMasters(), mastersBefore);
  });

  test('close frees the master of a shell that already exited', () async {
    final mastersBefore = _openMasters();
    final pty = Pty.start('/bin/sh', arguments: ['-c', 'exit 0']);
    pty.output.listen((_) {});
    await pty.exitCode.timeout(_patience);
    expect(_openMasters(), mastersBefore + 1);

    pty.close();

    expect(_openMasters(), mastersBefore);
  });

  test('calls after close are harmless and pid stays readable', () async {
    final (pty, processes) = await _busyShell();
    final expectedPid = pty.pid;

    pty.close();
    pty.close();
    pty.write(Uint8List.fromList([10]));
    pty.resize(10, 10);
    pty.ackRead();
    pty.discard();

    expect(pty.pid, expectedPid);
    expect(pty.resume, throwsStateError);
    await expectLater(pty.detach(), throwsStateError);
    expect(await pty.send('/nonexistent', Uint8List(0)), isFalse);
    await _expectAllGone(processes);
  });

  test('close lets a pending detach finish at once', () async {
    final (pty, processes) = await _busyShell();
    final watch = Stopwatch()..start();
    final detached = pty.detach();

    pty.close();
    await detached;

    expect(watch.elapsed, lessThan(const Duration(seconds: 2)));
    await _expectAllGone(processes);
  });

  test('close works on a detached pty', () async {
    final (pty, processes) = await _busyShell();
    await pty.detach();

    pty.close();

    await _expectAllGone(processes);
  });

  test('close returns while a chunk is still unacknowledged', () async {
    final pty = _interactiveShell(ackRead: true);
    var chunks = 0;
    pty.output.listen((_) => chunks++);
    await _until(() => chunks > 0, 'no output');
    final processes = [pty.pid];

    pty.close();

    await _expectAllGone(processes);
  });

  test('close returns after a chunk was acknowledged', () async {
    final pty = _interactiveShell(ackRead: true);
    var chunks = 0;
    pty.output.listen((_) {
      chunks++;
      pty.ackRead();
    });
    await _until(() => chunks > 0, 'no output');
    final processes = [pty.pid];

    pty.close();

    await _expectAllGone(processes);
  });

  test('close hangs up an accepted pty despite later children', () async {
    // Short on purpose: a Unix socket path has about 100 bytes to live in.
    final endpoint = '/tmp/pty_close_$pid.sock';
    addTearDown(() => File(endpoint).deleteSync());
    final offers = Pty.listen(endpoint);
    final (sender, processes) = await _busyShell();

    Pty? accepted;
    offers.listen((offer) {
      // Started after the descriptor arrived and before it is accepted, so
      // it inherits the master unless that is already close-on-exec.
      final bystander = Pty.start('/bin/sleep', arguments: ['300']);
      bystander.output.listen((_) {});
      addTearDown(() {
        bystander.kill();
        bystander.close();
      });

      accepted = Pty.accept(offer, pid: processes.first);
      Pty.offerReply(offer, true);
    });
    await sender.detach();
    expect(await sender.send(endpoint, Uint8List(0)), isTrue);
    sender.discard();

    accepted!.output.listen((_) {});
    accepted!.resume();
    accepted!.close();

    await _expectAllGone(processes);
  });
}
