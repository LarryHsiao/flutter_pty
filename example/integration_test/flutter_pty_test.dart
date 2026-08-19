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

/// Pulls offers off a [Pty.listen] stream one at a time. The stream is a
/// [ReceivePort] under the hood - single-subscription - so it can only be
/// listened to once; this buffers arrivals behind that one subscription
/// rather than calling `.first` repeatedly (which would try to re-listen).
class OfferQueue {
  OfferQueue(Stream<PtyOffer> offers) {
    subscription = offers.listen(_pending.add);
  }

  late final StreamSubscription<PtyOffer> subscription;

  final _pending = <PtyOffer>[];

  Future<PtyOffer> next() async {
    while (_pending.isEmpty) {
      await Future.delayed(const Duration(milliseconds: 50));
    }
    return _pending.removeAt(0);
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

  test(
    'Pty.discard refuses before detach, and frees the last reference '
    '(hanging up the line discipline, as documented)',
    () async {
      final pty = Pty.start(shell);
      final childPid = pty.pid;
      addTearDown(() => Process.killPid(childPid, ProcessSignal.sigkill));

      expect(
        () => pty.discard(),
        throwsA(isA<StateError>()),
        reason: 'discard() must refuse a pty that has not been detach()ed',
      );

      await pty.detach();
      pty.discard();

      // With no other fd holding the pty master open, discarding the only
      // reference hangs up the line discipline and the child gets SIGHUP -
      // this is documented behavior (see the plan's "ordering is
      // safety-critical" note), not a bug. Observing it confirms discard()
      // actually closed the descriptor rather than silently no-op'ing.
      // The "child survives discard" property only holds once a *second*
      // holder exists via the transfer functions - verified there instead.
      var stillAlive = true;
      for (var i = 0; i < 20 && stillAlive; i++) {
        await Future.delayed(const Duration(milliseconds: 100));
        final check = await Process.run('kill', ['-0', '$childPid']);
        stillAlive = check.exitCode == 0;
      }
      expect(
        stillAlive,
        isFalse,
        reason: 'discarding the only reference to the pty master must hang '
            'up the line discipline and end the child (SIGHUP)',
      );
    },
    skip: detachSkip,
  );

  // pty_listen only serves one listener per process (no stop function
  // exists yet - matches real usage: an app listens once, for its whole
  // lifetime), so every offer this file sends must go through this one
  // call. Both the accept and reject flows live in a single test for
  // exactly that reason.
  test(
    'cross-process handoff: reject lets the sender roll back, accept '
    'transfers the fd and survives discard() once a second holder exists',
    () async {
      final endpointDir = Directory.systemTemp.createTempSync(
        'flutter_pty_handoff_',
      );
      addTearDown(() => endpointDir.deleteSync(recursive: true));
      final endpoint = '${endpointDir.path}/offer.sock';

      final offers = OfferQueue(Pty.listen(endpoint));
      addTearDown(offers.subscription.cancel);

      // --- Reject path ---
      final rejectedSource = Pty.start(shell);
      addTearDown(rejectedSource.kill);
      final rejectedCollector = OutputCollector(rejectedSource);

      await rejectedSource.detach();

      final rejectedOfferArrived = offers.next();
      final rejectedSendResult = rejectedSource.send(
        endpoint,
        'reject-me'.toUtf8(),
      );

      final rejectedOffer = await rejectedOfferArrived;
      expect(
        utf8.decode(rejectedOffer.metadata),
        'reject-me',
        reason: 'metadata bytes must round-trip unchanged',
      );

      Pty.offerReply(rejectedOffer, false);

      expect(
        await rejectedSendResult,
        isFalse,
        reason: 'a rejected offer must resolve false',
      );

      // Rollback: resume() picks up exactly where a plain detach()/resume()
      // cycle would - the pane never left.
      rejectedSource.resume();
      rejectedSource.write('echo ROLLBACK_OK$nl'.toUtf8());
      await rejectedCollector.waitForOutput('ROLLBACK_OK');

      // --- Accept path ---
      final source = Pty.start(shell);
      final childPid = source.pid;
      addTearDown(() => Process.killPid(childPid, ProcessSignal.sigkill));

      await source.detach();

      final offerArrived = offers.next();
      final sendResult = source.send(endpoint, 'accept-me'.toUtf8());

      final offer = await offerArrived;
      expect(utf8.decode(offer.metadata), 'accept-me');

      final target = Pty.accept(offer, pid: childPid);
      Pty.offerReply(offer, true);

      expect(
        await sendResult,
        isTrue,
        reason: 'sender must observe the accept ack',
      );

      target.resume();

      final targetCollector = OutputCollector(target);
      source.write('echo HANDOFF_OK$nl'.toUtf8());
      await targetCollector.waitForOutput('HANDOFF_OK');

      // A real second holder (target) now exists, so discarding the
      // source's copy must NOT hang up the line discipline - unlike the
      // isolated discard() test above, where it was the only reference.
      source.discard();

      target.write('echo STILL_ALIVE$nl'.toUtf8());
      await targetCollector.waitForOutput('STILL_ALIVE');

      final stillRunning = await Process.run('kill', ['-0', '$childPid']);
      const expectedExitCode = 0;
      expect(
        stillRunning.exitCode,
        expectedExitCode,
        reason: 'discarding the source copy must not kill the child once '
            'the target holds a real duplicate',
      );

      // An adopted handle is never this process's child, so the usual
      // waitpid()-based exit thread never runs for it - read_loop's own
      // EOF detection is the only signal available, and must still post
      // to exitCode.
      Process.killPid(childPid, ProcessSignal.sigkill);
      const expectedAdoptedExitSignal = 0;
      expect(
        await target.exitCode,
        expectedAdoptedExitSignal,
        reason: 'an adopted handle must report its own EOF as an exit '
            'signal, since waitpid() can never fire for a non-child '
            'process',
      );
    },
    skip: detachSkip,
  );
}
