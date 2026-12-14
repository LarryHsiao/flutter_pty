#ifndef FLUTTER_PTY_H_
#define FLUTTER_PTY_H_

#if _WIN32
#define FFI_PLUGIN_EXPORT __declspec(dllexport)
#else
#define FFI_PLUGIN_EXPORT
#endif

#if defined(__linux__) || defined(__GLIBC__) || defined(__GNU__)
#define _GNU_SOURCE /* GNU glibc grantpt() prototypes */
#endif

#include "include/dart_api_dl.h"

typedef struct PtyOptions
{
    int rows;

    int cols;

    char *executable;

    char **arguments;

    char **environment;

    char *working_directory;

    Dart_Port stdout_port;

    Dart_Port exit_port;

    bool ackRead;

} PtyOptions;

typedef struct PtyAdoptOptions
{
    Dart_Port stdout_port;

    Dart_Port exit_port;

    // The real pid owning the adopted pty (from the sender's metadata),
    // so Pty.kill() targets the right process - the adopting process
    // never becomes this process's parent, so it isn't discoverable any
    // other way.
    int pid;

} PtyAdoptOptions;

typedef struct PtyHandle PtyHandle;

FFI_PLUGIN_EXPORT PtyHandle *pty_create(PtyOptions *options);

FFI_PLUGIN_EXPORT void pty_write(PtyHandle *handle, char *buffer, int length);

FFI_PLUGIN_EXPORT void pty_ack_read(PtyHandle *handle);

FFI_PLUGIN_EXPORT int pty_resize(PtyHandle *handle, int rows, int cols);

FFI_PLUGIN_EXPORT int pty_getpid(PtyHandle *handle);

FFI_PLUGIN_EXPORT int pty_detach(PtyHandle *handle);

FFI_PLUGIN_EXPORT int pty_resume(PtyHandle *handle);

// Legal only after pty_detach(). If a pty_send() for this same handle is
// still in flight (its reply_port hasn't fired yet), the caller must await
// that reply before calling this - discarding out from under an in-flight
// send is a use-after-free of the native handle, not merely unsafe reading.
FFI_PLUGIN_EXPORT int pty_discard(PtyHandle *handle);

// POSIX only for now. Stops the read thread, closes the master descriptor
// and frees the handle. Closing the last copy of the master hangs up the
// terminal (SIGHUP), which ends shells that ignore SIGTERM. The handle is
// invalid afterwards. Like pty_discard(), must not be called while a
// pty_send() for this handle is still in flight.
FFI_PLUGIN_EXPORT int pty_close(PtyHandle *handle);

// Serves incoming offers at a Unix-socket path (POSIX) / named-pipe name
// (Windows). Posts [offer_id, metadata] (int64, raw bytes) on offer_port
// per arrival. Returns 0 on success, -1 on failure (including a second
// call - one listener per process).
FFI_PLUGIN_EXPORT int pty_listen(char *endpoint, Dart_Port offer_port);

// Takes ownership of the descriptors an offer arrived with. Returns a
// handle in the detached state - nothing is read until pty_resume().
// Returns NULL if offer_id is unknown, or if it was already accepted (each
// offer may be accepted at most once).
FFI_PLUGIN_EXPORT PtyHandle *pty_accept(int64_t offer_id, PtyAdoptOptions *options);

// Answers the sender waiting on the offer and closes the connection - the
// ack. Call after pty_accept() (accepted = true) or on its own to reject
// without ever calling pty_accept() (accepted = false). Calling this after
// already accepting the same offer and rejecting it (or vice versa) is
// unsupported - each offer_id is answered exactly once.
FFI_PLUGIN_EXPORT void pty_offer_reply(int64_t offer_id, bool accepted);

// Connects to endpoint, transfers this pty's descriptor (SCM_RIGHTS on
// POSIX; target_pid + DuplicateHandle on Windows, unused on POSIX) plus
// metadata, then posts 1 (accepted) or 0 (rejected, or the connection
// closed/failed without an ack) on reply_port. handle must already be
// pty_detach()ed - refuses synchronously (posts 0 immediately, no
// connection attempted) otherwise, to avoid two readers of one pty.
FFI_PLUGIN_EXPORT void pty_send(PtyHandle *handle, char *endpoint, int target_pid, char *metadata, int metadata_length, Dart_Port reply_port);

FFI_PLUGIN_EXPORT char *pty_error(void);

#endif