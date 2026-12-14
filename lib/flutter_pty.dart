import 'dart:async';
import 'dart:ffi';
import 'dart:io';
import 'dart:isolate';
import 'dart:typed_data';

import 'package:ffi/ffi.dart';
import 'package:flutter_pty/src/flutter_pty_bindings_generated.dart';

const _libName = 'flutter_pty';

final DynamicLibrary _dylib = () {
  if (Platform.isMacOS || Platform.isIOS) {
    return DynamicLibrary.open('$_libName.framework/$_libName');
  }
  if (Platform.isAndroid || Platform.isLinux) {
    return DynamicLibrary.open('lib$_libName.so');
  }
  if (Platform.isWindows) {
    return DynamicLibrary.open('$_libName.dll');
  }
  throw UnsupportedError('Unknown platform: ${Platform.operatingSystem}');
}();

final _bindings = FlutterPtyBindings(_dylib);

final _init = () {
  return _bindings.Dart_InitializeApiDL(NativeApi.initializeApiDLData);
}();

void _ensureInitialized() {
  if (_init != 0) {
    throw StateError('Failed to initialize native bindings');
  }
}

/// One incoming pty being offered by another process via [Pty.listen].
class PtyOffer {
  PtyOffer(this.id, this.metadata);

  /// Identifies this offer to [Pty.accept] and [Pty.offerReply].
  final int id;

  /// Caller-defined bytes describing the incoming pty (names, executable,
  /// rows/cols, ...). flutter_pty treats this as an opaque blob - encoding
  /// it (e.g. as JSON) is the caller's concern.
  final Uint8List metadata;
}

/// Pty represents a process running in a pseudo-terminal.
///
/// To create a Pty, use [Pty.start].
class Pty {
  final String executable;

  final List<String> arguments;

  /// Spawns a process in a pseudo-terminal. The arguments have the same meaning
  /// as in [Process.start].
  /// [ackRead] indicates if the pty should wait for a call to [Pty.ackRead] before sending the next data.
  Pty.start(
    this.executable, {
    this.arguments = const [],
    String? workingDirectory,
    Map<String, String>? environment,
    int rows = 25,
    int columns = 80,
    bool ackRead = false,
  }) : _isAdopted = false {
    _ensureInitialized();

    _stdoutPort = ReceivePort();
    _exitPort = ReceivePort();

    final effectiveEnv = <String, String>{};

    effectiveEnv['TERM'] = 'xterm-256color';
    // Without this, tools like "vi" produce sequences that are not UTF-8 friendly
    effectiveEnv['LANG'] = 'en_US.UTF-8';

    const envValuesToCopy = {
      'LOGNAME',
      'USER',
      'DISPLAY',
      'LC_TYPE',
      'HOME',
      'PATH',
    };

    for (var entry in Platform.environment.entries) {
      if (envValuesToCopy.contains(entry.key)) {
        effectiveEnv[entry.key] = entry.value;
      }
    }

    if (environment != null) {
      for (var entry in environment.entries) {
        effectiveEnv[entry.key] = entry.value;
      }
    }

    // build argv
    final argv = calloc<Pointer<Utf8>>(arguments.length + 2);
    argv.elementAt(0).value = executable.toNativeUtf8();
    for (var i = 0; i < arguments.length; i++) {
      argv.elementAt(i + 1).value = arguments[i].toNativeUtf8();
    }
    argv.elementAt(arguments.length + 1).value = nullptr;

    //build env
    final envp = calloc<Pointer<Utf8>>(effectiveEnv.length + 1);
    for (var i = 0; i < effectiveEnv.length; i++) {
      final entry = effectiveEnv.entries.elementAt(i);
      envp.elementAt(i).value = '${entry.key}=${entry.value}'.toNativeUtf8();
    }
    envp.elementAt(effectiveEnv.length).value = nullptr;

    final options = calloc<PtyOptions>();
    options.ref.rows = rows;
    options.ref.cols = columns;
    options.ref.executable = executable.toNativeUtf8().cast();
    options.ref.arguments = argv.cast();
    options.ref.environment = envp.cast();
    options.ref.stdout_port = _stdoutPort.sendPort.nativePort;
    options.ref.exit_port = _exitPort.sendPort.nativePort;
    options.ref.ackRead = ackRead;

    if (workingDirectory != null) {
      options.ref.working_directory = workingDirectory.toNativeUtf8().cast();
    } else {
      options.ref.working_directory = nullptr;
    }

    _handle = _bindings.pty_create(options);

    calloc.free(options);

    if (_handle == nullptr) {
      throw StateError('Failed to create PTY: ${_getPtyError()}');
    }

    // onError guards against `discard()` closing _exitPort before it ever
    // received data (an expected outcome - the process didn't exit, we
    // just gave up our copy of the pty), which would otherwise surface as
    // an unhandled "Bad state: No element" from Stream.first.
    _exitPort.first.then(_onExitCode, onError: (_) {});
  }

  /// Wraps a pty received via [Pty.accept]. Starts detached - call [resume]
  /// to begin reading. [executable]/[arguments] are unknown on this side
  /// (the sender spawned the process, not us), so they read as empty.
  Pty._adopted(this._handle, this._stdoutPort, this._exitPort)
      : executable = '',
        arguments = const [],
        _isAdopted = true {
    _exitPort.first.then(_onExitCode, onError: (_) {});
  }

  late final ReceivePort _stdoutPort;

  late final ReceivePort _exitPort;

  final _exitCodeCompleter = Completer<int>();

  Completer<void>? _quiescedCompleter;

  late final Pointer<PtyHandle> _handle;

  /// Whether this pty came from [accept] rather than [Pty.start].
  final bool _isAdopted;

  /// The pid remembered when [close] or [discard] freed the native handle.
  /// Non-null means [_handle] must not be touched again.
  int? _releasedPid;

  bool get _isReleased => _releasedPid != null;

  void _checkNotReleased() {
    if (_isReleased) {
      throw StateError('Pty is closed');
    }
  }

  /// The output stream from the pseudo-terminal. Note that pseudo-terminals
  /// do not distinguish between stdout and stderr.
  ///
  /// A zero-length chunk is never real output - it is the drain sentinel
  /// [detach] waits for, so it is filtered out here rather than delivered
  /// to listeners.
  Stream<Uint8List> get output => _stdoutPort.cast<Uint8List>().where((chunk) {
        if (chunk.isEmpty) {
          _quiescedCompleter?.complete();
          _quiescedCompleter = null;
          return false;
        }
        return true;
      });

  /// A `Future` which completes with the exit code of the process
  /// when the process completes.
  ///
  /// The handling of exit codes is platform specific.
  ///
  /// On Linux and OS X a normal exit code will be a positive value in
  /// the range `[0..255]`. If the process was terminated due to a signal
  /// the exit code will be a negative value in the range `[-255..-1]`,
  /// where the absolute value of the exit code is the signal
  /// number. For example, if a process crashes due to a segmentation
  /// violation the exit code will be -11, as the signal SIGSEGV has the
  /// number 11.
  ///
  /// On Windows a process can report any 32-bit value as an exit
  /// code. When returning the exit code this exit code is turned into
  /// a signed value. Some special values are used to report
  /// termination due to some system event. E.g. if a process crashes
  /// due to an access violation the 32-bit exit code is `0xc0000005`,
  /// which will be returned as the negative number `-1073741819`. To
  /// get the original 32-bit value use `(0x100000000 + exitCode) &
  /// 0xffffffff`.
  ///
  /// There is no guarantee that [output] have finished reporting the buffered
  /// output of the process when the returned future completes.
  /// To be sure that all output is captured, wait for the done event on the
  /// streams.
  Future<int> get exitCode => _exitCodeCompleter.future;

  /// The process id of the process running in the pseudo-terminal.
  int get pid => _releasedPid ?? _bindings.pty_getpid(_handle);

  /// Write data to the pseudo-terminal.
  void write(Uint8List data) {
    if (_isReleased) return;

    final buf = malloc<Int8>(data.length);
    buf.asTypedList(data.length).setAll(0, data);
    _bindings.pty_write(_handle, buf.cast(), data.length);
    malloc.free(buf);
  }

  /// Resize the pseudo-terminal.
  void resize(int rows, int cols) {
    if (_isReleased) return;

    _bindings.pty_resize(_handle, rows, cols);
  }

  /// Kill the process running in the pseudo-terminal.
  ///
  /// When possible, [signal] will be sent to the process. This includes
  /// Linux and OS X. The default signal is [ProcessSignal.sigterm]
  /// which will normally terminate the process.
  bool kill([ProcessSignal signal = ProcessSignal.sigterm]) {
    return Process.killPid(pid, signal);
  }

  /// indicates that a data chunk has been processed.
  /// This is needed when ackRead is set to true as the pty will wait for this signal to happen
  /// before any additional data is sent.
  void ackRead() {
    if (_isReleased) return;

    _bindings.pty_ack_read(_handle);
  }

  /// Pauses reading from the pseudo-terminal, within this process, without
  /// killing the underlying process. The process keeps running; it will
  /// simply block on its own output once the pty's kernel buffer fills.
  ///
  /// Throws a [StateError] if the pty was created with `ackRead: true` -
  /// detaching a read loop blocked on an unacknowledged chunk isn't
  /// supported.
  ///
  /// Completes once the native read thread has actually stopped and
  /// [output] has drained. Call [resume] to start reading again.
  ///
  /// Throws a [StateError] if a previous [detach] call is still in
  /// progress - overlapping calls would race for the same completer.
  Future<void> detach() async {
    _checkNotReleased();

    if (_quiescedCompleter != null) {
      throw StateError('Pty.detach() is already in progress');
    }

    final completer = Completer<void>();
    _quiescedCompleter = completer;

    final result = _bindings.pty_detach(_handle);

    if (result != 0) {
      _quiescedCompleter = null;
      throw StateError('Failed to detach PTY: ackRead is enabled');
    }

    await completer.future.timeout(
      const Duration(seconds: 5),
      onTimeout: () {},
    );

    // If output was never drained (e.g. nobody is listening to it), the
    // timeout above fires without the `output` listener ever clearing
    // this field - clear it here so a future detach() isn't locked out.
    if (identical(_quiescedCompleter, completer)) {
      _quiescedCompleter = null;
    }
  }

  /// Resumes reading from the pseudo-terminal after a previous [detach].
  void resume() {
    _checkNotReleased();

    final result = _bindings.pty_resume(_handle);

    if (result != 0) {
      throw StateError('Failed to resume PTY');
    }
  }

  /// Gives up this process's ownership of the pty without killing the
  /// underlying process. The pty's descriptor is expected to already have
  /// been handed off elsewhere (or be about to be) - this only releases
  /// this process's own copy.
  ///
  /// Throws a [StateError] unless the pty was already [detach]ed: closing
  /// the descriptor while a read thread might still be watching it is
  /// unsafe.
  ///
  /// If a [send] for this same pty is still in flight, await its result
  /// first - discarding out from under an in-flight send is a use-after-free
  /// of the native handle on the sending thread, not merely unsafe reading.
  ///
  /// [output] and [exitCode] will never fire again after this call.
  void discard() {
    if (_isReleased) return;

    final releasedPid = pid;
    final result = _bindings.pty_discard(_handle);

    if (result != 0) {
      throw StateError('Failed to discard PTY: call detach() first');
    }

    _releasedPid = releasedPid;
    _stdoutPort.close();
    _exitPort.close();
  }

  /// Closes the pseudo-terminal and frees its native resources. Closing the
  /// last open copy of the terminal hangs it up, which ends the shell and its
  /// jobs - including interactive shells that ignore the SIGTERM sent by
  /// [kill]. A program that ignores the hangup keeps running.
  ///
  /// Call it even after the process has exited, to free the descriptor.
  ///
  /// Afterwards [write], [resize], [ackRead], [discard] and [close] do
  /// nothing, [send] completes with `false`, [detach] and [resume] throw, and
  /// [output] never fires again. For a pty from [Pty.start], [exitCode] still
  /// completes when the process ends; for an accepted pty it never does.
  ///
  /// If a [send] for this pty is still in flight, await its result first, for
  /// the reason given on [discard].
  ///
  /// Throws an [UnsupportedError] on Windows, which has no native support yet.
  void close() {
    if (_isReleased) return;

    if (Platform.isWindows) {
      throw UnsupportedError('Pty.close() is not implemented on Windows');
    }

    final releasedPid = pid;
    _bindings.pty_close(_handle);
    _releasedPid = releasedPid;

    _stdoutPort.close();

    // The drain sentinel a pending detach() waits for can no longer arrive.
    _quiescedCompleter?.complete();
    _quiescedCompleter = null;

    // An accepted pty learns of the exit from the read thread just stopped,
    // so its exit port would otherwise stay open for good.
    if (_isAdopted) {
      _exitPort.close();
    }
  }

  /// Serves incoming offers at [endpoint] (a Unix-socket path on POSIX, a
  /// named-pipe name on Windows). One listener per process - a second call
  /// throws a [StateError].
  ///
  /// Each arriving offer is delivered on the returned stream; answer it
  /// with [accept] + [offerReply], or [offerReply] alone to reject.
  static Stream<PtyOffer> listen(String endpoint) {
    _ensureInitialized();

    final port = ReceivePort();
    final endpointPtr = endpoint.toNativeUtf8();

    final result = _bindings.pty_listen(
      endpointPtr.cast(),
      port.sendPort.nativePort,
    );

    calloc.free(endpointPtr);

    if (result != 0) {
      port.close();
      throw StateError('Failed to listen for pty offers: ${_getPtyError()}');
    }

    return port.cast<List<dynamic>>().map(
          (message) => PtyOffer(message[0] as int, message[1] as Uint8List),
        );
  }

  /// Takes ownership of the descriptors [offer] arrived with. The returned
  /// [Pty] starts detached - call [resume] to begin reading. Throws a
  /// [StateError] if [offer] is unknown (e.g. it was already answered).
  ///
  /// [pid] is the real process owning the adopted pty (from the sender's
  /// own metadata) - this process never becomes its parent, so [kill]
  /// needs it supplied explicitly.
  static Pty accept(PtyOffer offer, {required int pid}) {
    _ensureInitialized();

    final stdoutPort = ReceivePort();
    final exitPort = ReceivePort();

    final options = calloc<PtyAdoptOptions>();
    options.ref.stdout_port = stdoutPort.sendPort.nativePort;
    options.ref.exit_port = exitPort.sendPort.nativePort;
    options.ref.pid = pid;

    final handle = _bindings.pty_accept(offer.id, options);

    calloc.free(options);

    if (handle == nullptr) {
      stdoutPort.close();
      exitPort.close();
      throw StateError('Failed to accept pty offer ${offer.id}');
    }

    return Pty._adopted(handle, stdoutPort, exitPort);
  }

  /// Answers the sender of [offer]: `true` after a matching [accept], or
  /// `false` to reject without ever calling [accept]. Answering the same
  /// offer twice, or after already choosing the other outcome, is
  /// unsupported.
  static void offerReply(PtyOffer offer, bool accepted) {
    _bindings.pty_offer_reply(offer.id, accepted);
  }

  /// Connects to [endpoint], transfers this pty's descriptor plus
  /// [metadata], and completes with whether it was accepted (`false` also
  /// covers a lost connection or the peer closing without acking - see
  /// [Pty.offerReply]). This pty must already be [detach]ed - the native
  /// side refuses otherwise, to avoid two readers of one pty.
  ///
  /// Await the returned future before calling [discard] - see its doc for
  /// why.
  ///
  /// [targetPid] is only meaningful on Windows (`DuplicateHandle` needs an
  /// explicit target process); POSIX ignores it.
  Future<bool> send(
    String endpoint,
    Uint8List metadata, {
    int targetPid = 0,
  }) {
    if (_isReleased) return Future.value(false);

    final completer = Completer<bool>();
    final replyPort = ReceivePort();

    replyPort.first.then((result) {
      replyPort.close();
      completer.complete(result == 1);
    });

    final endpointPtr = endpoint.toNativeUtf8();
    final metadataPtr = malloc<Uint8>(metadata.length);
    metadataPtr.asTypedList(metadata.length).setAll(0, metadata);

    _bindings.pty_send(
      _handle,
      endpointPtr.cast(),
      targetPid,
      metadataPtr.cast(),
      metadata.length,
      replyPort.sendPort.nativePort,
    );

    calloc.free(endpointPtr);
    malloc.free(metadataPtr);

    return completer.future;
  }

  void _onExitCode(dynamic exitCode) {
    _stdoutPort.close();
    _exitPort.close();
    _exitCodeCompleter.complete(exitCode);
  }
}

String? _getPtyError() {
  final error = _bindings.pty_error();

  if (error == nullptr) {
    return null;
  }

  return error.cast<Utf8>().toDartString();
}
