
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

#include <pthread.h>
#include <unistd.h>
#include <termios.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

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
            break;
        }

        Dart_CObject result;
        result.type = Dart_CObject_kTypedData;
        result.value.as_typed_data.type = Dart_TypedData_kUint8;
        result.value.as_typed_data.length = n;
        result.value.as_typed_data.values = (uint8_t *)buffer;

        Dart_PostCObject_DL(handle->stdout_port, &result);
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

    pthread_mutex_lock(&handle->stop_mutex);

    if (!handle->stopped)
    {
        char wake_byte = 1;
        write(handle->wake_pipe[1], &wake_byte, sizeof(wake_byte));

        while (!handle->stopped)
        {
            pthread_cond_wait(&handle->stop_cond, &handle->stop_mutex);
        }
    }

    pthread_mutex_unlock(&handle->stop_mutex);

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

FFI_PLUGIN_EXPORT char *pty_error(void)
{
    return NULL;
}
