import 'dart:async';
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

import 'package:flutter_pty/flutter_pty.dart';
import 'package:flutter_test/flutter_test.dart';

String get shell {
  if (Platform.isWindows) {
    return 'cmd.exe';
  }

  if (Platform.isLinux || Platform.isMacOS) {
    return 'bash';
  }

  return 'sh';
}

extension StringToUtf8 on String {
  Uint8List toUtf8() {
    return Uint8List.fromList(utf8.encode(this));
  }
}

final nl = Platform.isWindows ? '\r\n' : '\n';

class OutputCollector {
  final Pty pty;

  OutputCollector(this.pty) {
    subscription = pty.output
        .cast<List<int>>()
        .transform(const Utf8Decoder())
        .listen(buffer.write);
  }

  final StringBuffer buffer = StringBuffer();

  late StreamSubscription subscription;

  String get output => buffer.toString();

  late final done = subscription.asFuture();

  Future<void> waitForFirstChunk() async {
    while (buffer.isEmpty) {
      await Future.delayed(const Duration(milliseconds: 100));
    }
  }

  Future<void> waitForOutput(Pattern pattern) async {
    while (pattern.allMatches(output).isEmpty) {
      await Future.delayed(const Duration(milliseconds: 100));
    }
  }
}

void main() {
  test('Pty works', () async {
    final pty = Pty.start(shell);
    pty.write('random input'.toUtf8());

    expect(await pty.output.first, isNotEmpty);

    pty.kill();
  });

  test('Pty.kill works', () async {
    final pty = Pty.start(shell);
    pty.write('random input'.toUtf8());

    pty.kill();
    expect(await pty.exitCode, isNotNull);
  });

  test('Pty.start can set working directory', () async {
    final tempDir = await Directory.systemTemp.createTemp('flutter_pty_test');

    final pty = Pty.start(shell, workingDirectory: tempDir.path);

    if (Platform.isWindows) {
      pty.write('cd$nl'.toUtf8());
    } else {
      pty.write('pwd$nl'.toUtf8());
    }

    final collector = OutputCollector(pty);
    await collector.waitForOutput(tempDir.path);

    pty.kill();
  });

  test('Pty.start can set environment variables', () async {
    final pty = Pty.start(shell, environment: {'TEST_ENV': 'test'});

    if (Platform.isWindows) {
      pty.write('echo %TEST_ENV%$nl'.toUtf8());
    } else {
      pty.write('echo \$TEST_ENV$nl'.toUtf8());
    }

    final collector = OutputCollector(pty);

    await collector.waitForOutput('test');

    pty.kill();
  });

  test('Pty.start can set multiple environment variables', () async {
    final pty = Pty.start(
      shell,
      environment: {'TEST_ENV1': 'test1', 'TEST_ENV2': 'test2'},
    );

    if (Platform.isWindows) {
      pty.write('echo %TEST_ENV1% %TEST_ENV2%$nl'.toUtf8());
    } else {
      pty.write('echo \$TEST_ENV1 \$TEST_ENV2$nl'.toUtf8());
    }

    final collector = OutputCollector(pty);

    await collector.waitForOutput('test1 test2');

    pty.kill();
  });

  test('Pty.start can set ack read mode', () async {
    final pty = Pty.start(
      shell,
      ackRead: true,
      environment: {'TEST_ENV': 'some random text'},
    );

    final collector = OutputCollector(pty);
    await collector.waitForFirstChunk();
    expect(collector.output, isNotEmpty);

    if (Platform.isWindows) {
      pty.write('echo %TEST_ENV%$nl'.toUtf8());
    } else {
      pty.write('echo \$TEST_ENV$nl'.toUtf8());
    }

    await Future.delayed(const Duration(milliseconds: 100));
    expect(collector.output.contains('some random text'), isFalse);

    pty.ackRead();
    await Future.delayed(const Duration(milliseconds: 100));
    expect(collector.output.contains('some random text'), isTrue);

    pty.kill();
  });

  // pty_detach/pty_resume are implemented for POSIX only so far; the
  // Windows mirror lands in a follow-up step.
  final detachSkip = Platform.isWindows
      ? 'pty_detach/pty_resume land on Windows in a follow-up step'
      : null;

  test('Pty.detach and resume preserve output continuity', () async {
    final pty = Pty.start(shell);
    addTearDown(pty.kill);
    final collector = OutputCollector(pty);

    // A bounded, fast-but-not-unbounded producer: `seq` prints unique
    // increasing numbers, so gaps/duplicates at the detach/resume seam are
    // detectable, and the total volume is capped regardless of timing -
    // unlike raw `yes`, which floods far faster than a Dart isolate can
    // decode and buffer, and will exhaust memory if left unthrottled.
    const totalLines = 20000;
    pty.write('seq 1 $totalLines$nl'.toUtf8());

    // Detach shortly after starting, while `seq` is likely still producing,
    // without waiting for a specific line (its own echoed command text
    // could spuriously match a small number).
    await Future.delayed(const Duration(milliseconds: 20));

    await pty.detach();
    final lengthWhileDetached = collector.output.length;

    await Future.delayed(const Duration(milliseconds: 300));
    expect(
      collector.output.length,
      lengthWhileDetached,
      reason: 'no output should arrive while detached',
    );

    pty.resume();

    // Wait until output stops growing, rather than pattern-matching the
    // final number as text: that text is also a substring of the command
    // itself ('seq 1 20000'), so if the pty's echo of the typed command
    // was captured before detach, matching on it would resolve instantly
    // without ever observing seq's actual (post-resume) output.
    var previousLength = -1;
    while (collector.output.length != previousLength) {
      previousLength = collector.output.length;
      await Future.delayed(const Duration(milliseconds: 200));
    }

    pty.kill();

    final numbers = collector.output
        .split('\n')
        .map(int.tryParse)
        .whereType<int>()
        .toList();

    expect(numbers, isNotEmpty);
    expect(
      numbers.last,
      totalLines,
      reason: 'seq output must have fully drained after resume()',
    );
    for (var i = 1; i < numbers.length; i++) {
      final expectedNext = numbers[i - 1] + 1;
      expect(
        numbers[i],
        expectedNext,
        reason: 'no corrupted/duplicated/dropped bytes at the detach/resume '
            'seam (gap or repeat between ${numbers[i - 1]} and ${numbers[i]})',
      );
    }
  }, skip: detachSkip);

  test('Pty.detach keeps a long-lived process alive across a pause', () async {
    final pty = Pty.start(shell);
    addTearDown(pty.kill);
    final collector = OutputCollector(pty);
    await collector.waitForFirstChunk();

    final childPid = pty.pid;

    await pty.detach();

    await Future.delayed(const Duration(seconds: 10));

    final stillRunning = await Process.run('kill', ['-0', '$childPid']);
    const expectedExitCode = 0;
    expect(
      stillRunning.exitCode,
      expectedExitCode,
      reason:
          'the process must still be running (merely blocked), not killed or restarted',
    );

    pty.resume();
    pty.write('echo STILL_ALIVE$nl'.toUtf8());
    await collector.waitForOutput('STILL_ALIVE');

    expect(
      pty.pid,
      childPid,
      reason: 'resume() must reuse the same process, not spawn a new one',
    );

    pty.kill();
  }, skip: detachSkip);

  test(
    'external SIGKILL still reports exit (EOF/EIO path unaffected by detach changes)',
    () async {
      final pty = Pty.start(shell);

      Process.killPid(pty.pid, ProcessSignal.sigkill);

      const expectedCode = -9;
      expect(await pty.exitCode, expectedCode);
    },
    skip: Platform.isWindows ? 'SIGKILL semantics differ on Windows' : null,
  );
}
