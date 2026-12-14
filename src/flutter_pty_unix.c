
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include <pthread.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>

#include "forkpty.h"
#include "flutter_pty.h"

#include "include/dart_api.h"
#include "include/dart_api_dl.h"
#include "include/dart_native_api.h"

typedef struct PtyHandle
{
    int ptm;

    int pid;

    pthread_mutex_t mutex;

    bool ackRead;

    Dart_Port stdout_port;

    Dart_Port exit_port;

    // True for a handle created by pty_accept() rather than pty_create() -
    // its pid is never this process's child, so waitpid() can never fire
    // for it. The read loop's own EOF/EIO detection is then the only
    // signal available that it died, and posts to exit_port itself.
    bool adopted;

    // A pipe used purely to wake the blocked read thread from pty_detach();
    // writing a byte to wake_pipe[1] makes poll() on wake_pipe[0] return.
    int wake_pipe[2];

    // True once the read thread has returned, for any reason (detach
    // request, EOF, or read error). Guarded by stop_mutex.
    bool stopped;

    pthread_mutex_t stop_mutex;

    pthread_cond_t stop_cond;

} PtyHandle;

char *error_message = NULL;

static void *read_loop(void *arg)
{
    PtyHandle *handle = (PtyHandle *)arg;

    char buffer[1024];

    // True only if this loop exits because the pty itself went away (EOF,
    // EIO, or a read error) - not for a deliberate pty_detach() wake.
    bool died = false;

    while (1)
    {
        if (handle->ackRead)
        {
            // if we are in ack mode then we get a mutex here that is
            // freed again once the chunk of data has been processed.
            // This must happen exactly once per chunk: the poll/read
            // retries below run in their own inner loops so that an
            // EINTR or spurious wakeup never re-enters this lock while
            // it's still held by this same thread (a plain pthread_mutex
            // isn't recursive - locking it twice from one thread hangs).
            pthread_mutex_lock(&handle->mutex);
        }

        bool wake_requested = false;

        while (1)
        {
            struct pollfd fds[2];

            fds[0].fd = handle->ptm;
            fds[0].events = POLLIN;
            fds[0].revents = 0;

            fds[1].fd = handle->wake_pipe[0];
            fds[1].events = POLLIN;
            fds[1].revents = 0;

            int ready = poll(fds, 2, -1);

            if (ready < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }

                // TODO: handle error
                wake_requested = true;
                break;
            }

            if (fds[1].revents & POLLIN)
            {
                // pty_detach() asked us to stop: drain the wake byte and exit.
                char wake_byte;
                read(handle->wake_pipe[0], &wake_byte, sizeof(wake_byte));
                wake_requested = true;
                break;
            }

            if (fds[0].revents & POLLIN)
            {
                break;
            }

            // Spurious wakeup - nothing to read yet, poll again.
        }

        if (wake_requested)
        {
            break;
        }

        ssize_t n;

        while (1)
        {
            n = read(handle->ptm, buffer, sizeof(buffer));

            if (n < 0 && errno == EINTR)
            {
                continue;
            }

            break;
        }

        if (n < 0)
        {
            died = true;

            if (errno == EIO)
            {
                // On macOS a pty master reports EOF (the last slave fd
                // closed) as read() == -1 with errno == EIO, not as a
                // 0-byte read. Treat it the same as EOF.
                break;
            }

            // TODO: handle error
            break;
        }

        if (n == 0)
        {
            died = true;
            break;
        }

        Dart_CObject result;
        result.type = Dart_CObject_kTypedData;
        result.value.as_typed_data.type = Dart_TypedData_kUint8;
        result.value.as_typed_data.length = n;
        result.value.as_typed_data.values = (uint8_t *)buffer;

        Dart_PostCObject_DL(handle->stdout_port, &result);
    }

    if (died && handle->adopted)
    {
        // An adopted pty is never this process's child, so wait_exit_thread
        // (waitpid-based) never runs for it - this is the only exit signal
        // available. There is no real exit status to report, only "gone".
        Dart_PostInteger_DL(handle->exit_port, 0);
    }

    pthread_mutex_lock(&handle->stop_mutex);
    handle->stopped = true;
    pthread_cond_signal(&handle->stop_cond);
    pthread_mutex_unlock(&handle->stop_mutex);

    return NULL;
}

static void start_read_thread(PtyHandle *handle)
{
    pthread_t _thread;

    pthread_create(&_thread, NULL, &read_loop, handle);

    // Never joined: detached so its stack is freed when it returns.
    pthread_detach(_thread);
}

// Unlocks the ack mutex whoever holds it, so a read thread waiting for an
// acknowledgement that will never come can proceed. Unlocking from another
// thread is what pty_ack_read() already does.
static void release_ack_mutex(PtyHandle *handle)
{
    pthread_mutex_trylock(&handle->mutex);
    pthread_mutex_unlock(&handle->mutex);
}

// Wakes the read thread and returns once it has finished with the handle.
static void stop_read_thread(PtyHandle *handle)
{
    pthread_mutex_lock(&handle->stop_mutex);

    if (!handle->stopped)
    {
        char wake_byte = 1;
        write(handle->wake_pipe[1], &wake_byte, sizeof(wake_byte));

        if (handle->ackRead)
        {
            release_ack_mutex(handle);
        }

        while (!handle->stopped)
        {
            pthread_cond_wait(&handle->stop_cond, &handle->stop_mutex);
        }
    }

    pthread_mutex_unlock(&handle->stop_mutex);
}

typedef struct WaitExitOptions
{
    int pid;

    Dart_Port port;

} WaitExitOptions;

static void *wait_exit_thread(void *arg)
{
    WaitExitOptions *options = (WaitExitOptions *)arg;

    int status;

    waitpid(options->pid, &status, 0);

    if (WIFEXITED(status))
    {
        Dart_PostInteger_DL(options->port, WEXITSTATUS(status));
    }
    else if (WIFSIGNALED(status))
    {
        Dart_PostInteger_DL(options->port, -WTERMSIG(status));
    }

    return NULL;
}

static void start_wait_exit_thread(int pid, Dart_Port port)
{
    WaitExitOptions *options = malloc(sizeof(WaitExitOptions));

    options->pid = pid;

    options->port = port;

    pthread_t _thread;

    pthread_create(&_thread, NULL, &wait_exit_thread, options);

    pthread_detach(_thread);
}

static void set_environment(char **environment)
{
    if (environment == NULL)
    {
        return;
    }

    while (*environment != NULL)
    {
        putenv(*environment);
        environment++;
    }
}

FFI_PLUGIN_EXPORT PtyHandle *pty_create(PtyOptions *options)
{
    struct winsize ws;

    ws.ws_row = options->rows;
    ws.ws_col = options->cols;

    int ptm;

    int pid = pty_forkpty(&ptm, NULL, NULL, &ws);

    if (pid < 0)
    {
        error_message = "pty_forkpty failed";
        perror("pty_forkpty");
        return NULL;
    }

    if (pid == 0)
    {
        set_environment(options->environment);

        if (options->working_directory != NULL && strlen(options->working_directory) > 0)
        {
            chdir(options->working_directory);
        }

        int ok = execvp(options->executable, options->arguments);

        if (ok < 0)
        {
            perror("execvp");
        }
    }

    PtyHandle *handle = (PtyHandle *)malloc(sizeof(PtyHandle));

    handle->ptm = ptm;
    handle->pid = pid;
    pthread_mutex_init(&handle->mutex, NULL);
    handle->ackRead = options->ackRead;
    handle->stdout_port = options->stdout_port;
    handle->exit_port = options->exit_port;
    handle->adopted = false;

    if (pipe(handle->wake_pipe) != 0)
    {
        error_message = "Failed to create wake pipe";
        free(handle);
        return NULL;
    }

    handle->stopped = false;
    pthread_mutex_init(&handle->stop_mutex, NULL);
    pthread_cond_init(&handle->stop_cond, NULL);

    start_read_thread(handle);

    start_wait_exit_thread(pid, options->exit_port);

    return handle;
}

FFI_PLUGIN_EXPORT void pty_write(PtyHandle *handle, char *buffer, int length)
{
    write(handle->ptm, buffer, length);
}

FFI_PLUGIN_EXPORT void pty_ack_read(PtyHandle *handle)
{
    if (handle->ackRead)
    {
        // frees the mutex so that the next chunk of data can be read
        pthread_mutex_unlock(&handle->mutex);
    }
}

FFI_PLUGIN_EXPORT int pty_resize(PtyHandle *handle, int rows, int cols)
{
    struct winsize ws;

    ws.ws_row = rows;
    ws.ws_col = cols;

    return ioctl(handle->ptm, TIOCSWINSZ, &ws);
}

FFI_PLUGIN_EXPORT int pty_getpid(PtyHandle *handle)
{
    return handle->pid;
}

FFI_PLUGIN_EXPORT int pty_detach(PtyHandle *handle)
{
    if (handle->ackRead)
    {
        // Stopping a thread blocked on the ack mutex is a harder problem
        // not needed yet - refuse rather than hang.
        return -1;
    }

    stop_read_thread(handle);

    // A zero-length chunk is never posted by the normal read path (n <= 0
    // always just breaks), so it's a safe, unambiguous drain sentinel that
    // tells the Dart side the pty has gone fully quiet. `values` points at
    // a real (if empty) buffer rather than NULL, since a 0-length memcpy
    // from NULL is undefined behavior in C even though it copies nothing.
    static uint8_t empty_chunk;

    Dart_CObject result;
    result.type = Dart_CObject_kTypedData;
    result.value.as_typed_data.type = Dart_TypedData_kUint8;
    result.value.as_typed_data.length = 0;
    result.value.as_typed_data.values = &empty_chunk;

    Dart_PostCObject_DL(handle->stdout_port, &result);

    return 0;
}

FFI_PLUGIN_EXPORT int pty_resume(PtyHandle *handle)
{
    pthread_mutex_lock(&handle->stop_mutex);
    handle->stopped = false;
    pthread_mutex_unlock(&handle->stop_mutex);

    start_read_thread(handle);

    return 0;
}

FFI_PLUGIN_EXPORT int pty_discard(PtyHandle *handle)
{
    pthread_mutex_lock(&handle->stop_mutex);
    bool stopped = handle->stopped;
    pthread_mutex_unlock(&handle->stop_mutex);

    if (!stopped)
    {
        // Closing ptm while the read thread might still be poll()ing it is
        // racy (the fd number could be reused by an unrelated open() call
        // before the read thread notices its own fd vanished) - the caller
        // must pty_detach() first. Does not kill the child: the fd is
        // expected to already be duplicated elsewhere (or about to be) by
        // the time this is legal to call.
        return -1;
    }

    close(handle->ptm);
    close(handle->wake_pipe[0]);
    close(handle->wake_pipe[1]);

    pthread_mutex_destroy(&handle->mutex);
    pthread_mutex_destroy(&handle->stop_mutex);
    pthread_cond_destroy(&handle->stop_cond);

    free(handle);

    return 0;
}

FFI_PLUGIN_EXPORT int pty_close(PtyHandle *handle)
{
    stop_read_thread(handle);

    if (handle->ackRead)
    {
        // The read thread may have exited holding the mutex, which must be
        // unlocked before pty_discard() destroys it.
        release_ack_mutex(handle);
    }

    return pty_discard(handle);
}

// ============================================================================
// Cross-process handoff: pty_listen / pty_accept / pty_offer_reply / pty_send
//
// Two-phase protocol over an AF_UNIX SOCK_STREAM connection:
//   1. Sender connects, writes [metadata_length, metadata, fd via SCM_RIGHTS],
//      then blocks reading a single ack byte.
//   2. Receiver (already pty_listen()ing) accepts the connection, reads the
//      metadata + fd, registers a PendingOffer, and posts [offer_id,
//      metadata] to Dart. The connection is held open, not closed.
//   3. Dart decides: pty_accept() takes ownership of the received fd (handle
//      returned detached - nothing is read until pty_resume()); either way,
//      pty_offer_reply() writes the ack/reject byte back and closes the
//      connection. The sender's blocked read() then returns, and its result
//      is posted on reply_port.
//
// "Closed without an ack byte" (sender's read() returns 0) is the
// unambiguous rejection signal - not a bare timeout - matching SOCK_STREAM's
// own guarantee that a peer closing is observable as EOF.
// ============================================================================

static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t remaining = len;

    while (remaining > 0)
    {
        ssize_t n = write(fd, p, remaining);

        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return -1;
        }

        if (n == 0)
        {
            return -1;
        }

        p += n;
        remaining -= (size_t)n;
    }

    return 0;
}

static int read_all(int fd, void *buf, size_t len)
{
    char *p = (char *)buf;
    size_t remaining = len;

    while (remaining > 0)
    {
        ssize_t n = read(fd, p, remaining);

        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return -1;
        }

        if (n == 0)
        {
            // EOF before all the expected bytes arrived.
            return -1;
        }

        p += n;
        remaining -= (size_t)n;
    }

    return 0;
}

// SCM_RIGHTS requires at least one byte of regular (non-ancillary) payload
// to ride alongside the fd - its content is unused.
static int send_fd(int sock, int fd_to_send)
{
    char dummy = 1;
    struct iovec io;
    io.iov_base = &dummy;
    io.iov_len = 1;

    char control[CMSG_SPACE(sizeof(int))];
    memset(control, 0, sizeof(control));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd_to_send, sizeof(int));

    return sendmsg(sock, &msg, 0) < 0 ? -1 : 0;
}

static int recv_fd(int sock)
{
    char dummy;
    struct iovec io;
    io.iov_base = &dummy;
    io.iov_len = 1;

    char control[CMSG_SPACE(sizeof(int))];
    memset(control, 0, sizeof(control));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);

    if (recvmsg(sock, &msg, 0) <= 0)
    {
        return -1;
    }

    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);

    if (cmsg == NULL || cmsg->cmsg_type != SCM_RIGHTS)
    {
        return -1;
    }

    int received_fd;
    memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(int));

    return received_fd;
}

typedef struct PendingOffer
{
    int64_t id;

    // The still-open connection to the sender, awaiting pty_offer_reply().
    int connection_fd;

    // The pty master fd received via SCM_RIGHTS. Owned by this offer until
    // either pty_accept() takes it (moves it into a new PtyHandle) or
    // pty_offer_reply(false) closes it.
    int received_fd;

    // Guards against calling pty_accept() twice for the same offer, which
    // would otherwise hand the same received_fd to two independent
    // PtyHandles. Set under g_offers_mutex.
    bool accepted;

    struct PendingOffer *next;

} PendingOffer;

// One listener per process - matches this feature's actual usage (a single
// standing endpoint an app listens on for the lifetime of the process) and
// the plan's own signatures, which carry no listener handle.
static int g_listen_fd = -1;
static Dart_Port g_offer_port;
static pthread_mutex_t g_offers_mutex = PTHREAD_MUTEX_INITIALIZER;
static PendingOffer *g_offers = NULL;
static int64_t g_next_offer_id = 1;

static void *listen_loop(void *arg)
{
    (void)arg;

    while (1)
    {
        int connection_fd = accept(g_listen_fd, NULL, NULL);

        if (connection_fd < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            // The listening socket was closed (or a fatal error) - stop.
            break;
        }

        uint32_t metadata_length;

        if (read_all(connection_fd, &metadata_length, sizeof(metadata_length)) != 0)
        {
            close(connection_fd);
            continue;
        }

        // malloc(0) is permitted to return NULL, which would flow into a
        // Dart_CObject_kTypedData below as a NULL `values` pointer - the
        // same NULL-with-zero-length hazard pty_detach's drain sentinel
        // deliberately avoids elsewhere in this file. Always allocate at
        // least 1 byte so `metadata` is never NULL.
        uint8_t *metadata = malloc(metadata_length > 0 ? metadata_length : 1);

        if (read_all(connection_fd, metadata, metadata_length) != 0)
        {
            free(metadata);
            close(connection_fd);
            continue;
        }

        int received_fd = recv_fd(connection_fd);

        if (received_fd < 0)
        {
            free(metadata);
            close(connection_fd);
            continue;
        }

        // A received descriptor is inheritable. A child holding it would keep
        // the pty open after pty_close(), so the hangup would never arrive.
        // Set on arrival: a child may start before the offer is accepted.
        fcntl(received_fd, F_SETFD, FD_CLOEXEC);

        PendingOffer *offer = malloc(sizeof(PendingOffer));
        offer->connection_fd = connection_fd;
        offer->received_fd = received_fd;
        offer->accepted = false;

        pthread_mutex_lock(&g_offers_mutex);
        offer->id = g_next_offer_id++;
        offer->next = g_offers;
        g_offers = offer;
        pthread_mutex_unlock(&g_offers_mutex);

        Dart_CObject id_object;
        id_object.type = Dart_CObject_kInt64;
        id_object.value.as_int64 = offer->id;

        Dart_CObject metadata_object;
        metadata_object.type = Dart_CObject_kTypedData;
        metadata_object.value.as_typed_data.type = Dart_TypedData_kUint8;
        metadata_object.value.as_typed_data.length = metadata_length;
        metadata_object.value.as_typed_data.values = metadata;

        Dart_CObject *elements[2] = {&id_object, &metadata_object};

        Dart_CObject array_object;
        array_object.type = Dart_CObject_kArray;
        array_object.value.as_array.length = 2;
        array_object.value.as_array.values = elements;

        Dart_PostCObject_DL(g_offer_port, &array_object);

        free(metadata);
    }

    return NULL;
}

FFI_PLUGIN_EXPORT int pty_listen(char *endpoint, Dart_Port offer_port)
{
    if (g_listen_fd >= 0)
    {
        // One listener per process.
        return -1;
    }

    // Our own endpoint path - safe to remove a stale file left behind by a
    // previous run of this same process (identity carried in the path,
    // e.g. by pid, is the caller's responsibility).
    unlink(endpoint);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);

    if (listen_fd < 0)
    {
        error_message = "Failed to create listen socket";
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, endpoint, sizeof(addr.sun_path) - 1);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        error_message = "Failed to bind listen socket";
        close(listen_fd);
        return -1;
    }

    if (listen(listen_fd, 8) != 0)
    {
        error_message = "Failed to listen on socket";
        close(listen_fd);
        return -1;
    }

    g_listen_fd = listen_fd;
    g_offer_port = offer_port;

    pthread_t thread;
    pthread_create(&thread, NULL, &listen_loop, NULL);

    return 0;
}

FFI_PLUGIN_EXPORT PtyHandle *pty_accept(int64_t offer_id, PtyAdoptOptions *options)
{
    pthread_mutex_lock(&g_offers_mutex);

    PendingOffer *found = NULL;

    for (PendingOffer *offer = g_offers; offer != NULL; offer = offer->next)
    {
        if (offer->id == offer_id)
        {
            found = offer;
            break;
        }
    }

    // Reject a second pty_accept() for the same offer under the same lock
    // that discovers it - otherwise two callers could both read
    // found->received_fd below and hand the same fd to two independent
    // PtyHandles.
    int received_fd = -1;

    if (found != NULL && !found->accepted)
    {
        found->accepted = true;
        received_fd = found->received_fd;
    }
    else
    {
        found = NULL;
    }

    pthread_mutex_unlock(&g_offers_mutex);

    if (found == NULL)
    {
        return NULL;
    }

    // The PendingOffer node itself stays registered - pty_offer_reply()
    // still needs found->connection_fd to send the ack, and removes it.

    PtyHandle *handle = (PtyHandle *)malloc(sizeof(PtyHandle));

    handle->ptm = received_fd;
    handle->pid = options->pid;
    pthread_mutex_init(&handle->mutex, NULL);
    handle->ackRead = false;
    handle->stdout_port = options->stdout_port;
    handle->exit_port = options->exit_port;
    handle->adopted = true;

    if (pipe(handle->wake_pipe) != 0)
    {
        error_message = "Failed to create wake pipe";
        free(handle);
        return NULL;
    }

    // Detached: pty_resume() is the only thing that starts reading.
    handle->stopped = true;
    pthread_mutex_init(&handle->stop_mutex, NULL);
    pthread_cond_init(&handle->stop_cond, NULL);

    return handle;
}

FFI_PLUGIN_EXPORT void pty_offer_reply(int64_t offer_id, bool accepted)
{
    pthread_mutex_lock(&g_offers_mutex);

    PendingOffer **cursor = &g_offers;
    PendingOffer *found = NULL;

    while (*cursor != NULL)
    {
        if ((*cursor)->id == offer_id)
        {
            found = *cursor;
            *cursor = found->next;
            break;
        }

        cursor = &(*cursor)->next;
    }

    pthread_mutex_unlock(&g_offers_mutex);

    if (found == NULL)
    {
        return;
    }

    char ack = accepted ? 1 : 0;
    write_all(found->connection_fd, &ack, 1);
    close(found->connection_fd);

    if (!accepted)
    {
        // pty_accept() was never called for this offer, so nobody else
        // owns received_fd yet - close it here or it leaks. When accepted,
        // pty_accept() already moved this exact fd into a live PtyHandle;
        // closing it here would pull it out from under that handle.
        close(found->received_fd);
    }

    free(found);
}

typedef struct SendOptions
{
    PtyHandle *handle;

    char *endpoint;

    uint8_t *metadata;

    uint32_t metadata_length;

    Dart_Port reply_port;

} SendOptions;

static void *send_thread(void *arg)
{
    SendOptions *options = (SendOptions *)arg;

    bool accepted = false;

    int sock = socket(AF_UNIX, SOCK_STREAM, 0);

    if (sock >= 0)
    {
        // The primary rollback signal is the connection closing without an
        // ack byte (SOCK_STREAM's own EOF), not this timeout - but if the
        // receiver never answers at all (never calls pty_offer_reply()),
        // nothing would otherwise close the connection and this thread's
        // blocking read() below would wait forever. This is a ceiling
        // under the real signal, not a replacement for it.
        struct timeval socket_timeout;
        socket_timeout.tv_sec = 10;
        socket_timeout.tv_usec = 0;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &socket_timeout, sizeof(socket_timeout));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &socket_timeout, sizeof(socket_timeout));

        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, options->endpoint, sizeof(addr.sun_path) - 1);

        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
            write_all(sock, &options->metadata_length, sizeof(options->metadata_length)) == 0 &&
            write_all(sock, options->metadata, options->metadata_length) == 0 &&
            send_fd(sock, options->handle->ptm) == 0)
        {
            char ack;
            ssize_t n = read(sock, &ack, 1);
            accepted = (n == 1 && ack == 1);
        }

        close(sock);
    }

    Dart_PostInteger_DL(options->reply_port, accepted ? 1 : 0);

    free(options->endpoint);
    free(options->metadata);
    free(options);

    return NULL;
}

FFI_PLUGIN_EXPORT void pty_send(PtyHandle *handle, char *endpoint, int target_pid, char *metadata, int metadata_length, Dart_Port reply_port)
{
    // target_pid is unused on POSIX - SCM_RIGHTS identifies the receiver
    // through the connected socket itself. It exists for the Windows
    // mirror, where DuplicateHandle needs an explicit target process.
    (void)target_pid;

    pthread_mutex_lock(&handle->stop_mutex);
    bool stopped = handle->stopped;
    pthread_mutex_unlock(&handle->stop_mutex);

    if (!stopped)
    {
        // Handing off an fd our own thread might still be reading would
        // produce exactly the double-read this feature exists to prevent
        // - the caller must pty_detach() first.
        Dart_PostInteger_DL(reply_port, 0);
        return;
    }

    SendOptions *options = malloc(sizeof(SendOptions));
    options->handle = handle;

    size_t endpoint_length = strlen(endpoint) + 1;
    options->endpoint = malloc(endpoint_length);
    memcpy(options->endpoint, endpoint, endpoint_length);

    options->metadata_length = (uint32_t)metadata_length;
    options->metadata = malloc(options->metadata_length);
    memcpy(options->metadata, metadata, options->metadata_length);

    options->reply_port = reply_port;

    pthread_t thread;
    pthread_create(&thread, NULL, &send_thread, options);
}

FFI_PLUGIN_EXPORT char *pty_error(void)
{
    return NULL;
}
