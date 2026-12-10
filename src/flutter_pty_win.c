#include <stdio.h>
#include <Windows.h>

#include "flutter_pty.h"

#include "include/dart_api.h"
#include "include/dart_api_dl.h"
#include "include/dart_native_api.h"

// Windows' CreateProcessW takes the whole command line as one string, so any
// token containing a space or tab must be quoted or it splits into several
// argv entries for the child (and, worse, can throw off CreateProcessW's own
// search for where the executable name ends when lpApplicationName is NULL -
// e.g. "C:\Program Files\Git\bin\bash.exe" without quotes). Windows filenames
// cannot contain a double quote, so a token that needs quoting here never
// contains one that would itself need escaping.
static int needs_quoting(const char *token)
{
    if (token == NULL || token[0] == 0)
    {
        return 1;
    }

    for (int i = 0; token[i] != 0; i++)
    {
        if (token[i] == ' ' || token[i] == '\t')
        {
            return 1;
        }
    }

    return 0;
}

static int quoted_length(char *token)
{
    int length = (int)strlen(token);
    return needs_quoting(token) ? length + 2 : length;
}

static void append_token(LPWSTR command, int *pos, char *token)
{
    int quote = needs_quoting(token);

    if (quote)
    {
        command[(*pos)++] = L'"';
    }

    for (int j = 0; token[j] != 0; j++)
    {
        command[(*pos)++] = (WCHAR)token[j];
    }

    if (quote)
    {
        command[(*pos)++] = L'"';
    }
}

static LPWSTR build_command(char *executable, char **arguments)
{
    int command_length = 0;

    if (executable != NULL)
    {
        command_length += quoted_length(executable);
    }

    // arguments[0] duplicates executable - flutter_pty's Dart side always
    // prepends it so Unix's execvp() gets a conventional argv[0], but here
    // it would otherwise be written out a second time. Start at index 1.
    if (arguments != NULL && arguments[0] != NULL)
    {
        int i = 1;

        while (arguments[i] != NULL)
        {
            command_length += quoted_length(arguments[i]) + 1;
            i++;
        }
    }

    LPWSTR command = malloc((command_length + 1) * sizeof(WCHAR));

    if (command != NULL)
    {
        int pos = 0;

        if (executable != NULL)
        {
            append_token(command, &pos, executable);
        }

        if (arguments != NULL && arguments[0] != NULL)
        {
            int i = 1;

            while (arguments[i] != NULL)
            {
                command[pos++] = L' ';
                append_token(command, &pos, arguments[i]);
                i++;
            }
        }

        command[pos] = 0;
    }

    return command;
}

static LPWSTR build_environment(char **environment)
{
    LPWSTR environment_block = NULL;
    int environment_block_length = 0;

    if (environment != NULL)
    {
        int i = 0;

        while (environment[i] != NULL)
        {
            environment_block_length += (int)strlen(environment[i]) + 1;
            i++;
        }
    }

    environment_block = malloc((environment_block_length + 1) * sizeof(WCHAR));

    if (environment_block != NULL)
    {
        int i = 0;

        if (environment != NULL)
        {
            int j = 0;

            while (environment[j] != NULL)
            {
                int k = 0;

                while (environment[j][k] != 0)
                {
                    environment_block[i] = (WCHAR)environment[j][k];
                    i++;
                    k++;
                }

                environment_block[i++] = 0;

                j++;
            }
        }

        environment_block[i] = 0;
    }

    return environment_block;
}

static LPWSTR build_working_directory(char *working_directory)
{
    if (working_directory == NULL)
    {
        return NULL;
    }

    int working_directory_length = (int)strlen(working_directory);

    LPWSTR working_directory_block = malloc((working_directory_length + 1) * sizeof(WCHAR));

    if (working_directory_block == NULL)
    {
        return NULL;
    }

    int i = 0;

    while (working_directory[i] != 0)
    {
        working_directory_block[i] = (WCHAR)working_directory[i++];
    }

    working_directory_block[i] = 0;

    return working_directory_block;
}

typedef struct PtyHandle
{
    PHANDLE inputWriteSide;

    PHANDLE outputReadSide;

    // The child's own ends of the same two pipes. CreateProcessW gives the
    // child its own inherited copy regardless of what we do with these, but
    // WE must still close our own copies eventually (pty_discard) -
    // especially outputWriteSide, whose write end staying open in this
    // process would keep the output pipe artificially alive even after the
    // child exits, hiding EOF from whichever process ends up reading it.
    // (Previously neither leaked handle was tracked or closed at all.)
    HANDLE inputReadSide;

    HANDLE outputWriteSide;

    HPCON hPty;

    DWORD dwProcessId;

    BOOL ackRead;

    HANDLE hMutex;

    Dart_Port stdout_port;

    Dart_Port exit_port;

    // True for a handle created by pty_accept() rather than pty_create() -
    // its owning process is never this process's child, so there is no
    // waitpid()-equivalent way to observe its exit. read_loop's own EOF
    // detection is the only signal available, and posts to exit_port
    // itself - mirrors flutter_pty_unix.c's identical design exactly, even
    // though Windows could in principle OpenProcess()+wait on any pid
    // without a parent-child relationship; consistency with POSIX was
    // chosen over that extra capability.
    BOOL adopted;

    // The read thread's own handle, so pty_detach() can CancelSynchronousIo
    // on it to interrupt a blocking ReadFile without closing outputReadSide
    // (closing a handle another thread is blocked reading is not a safe
    // way to wake it, the same reasoning as the POSIX wake-pipe design).
    HANDLE hReadThread;

    // True once the read thread has returned, for any reason (detach
    // request, EOF, or read error). Guarded by stopLock.
    BOOL stopped;

    SRWLOCK stopLock;

    CONDITION_VARIABLE stopCond;

} PtyHandle;

char *error_message = NULL;

static DWORD WINAPI read_loop(LPVOID arg)
{
    PtyHandle *handle = (PtyHandle *)arg;

    char buffer[1024];

    // True only if this loop exits because the pipe itself went away (EOF
    // or a real read error) - not for a deliberate pty_detach() wake.
    BOOL died = FALSE;

    while (1)
    {
        DWORD readlen = 0;

        if (handle->ackRead)
        {
            // if we are in ack mode then we get a semaphore slot here that
            // is released again once the chunk of data has been processed.
            WaitForSingleObject(handle->hMutex, INFINITE);
        }

        BOOL ok = ReadFile(handle->outputReadSide, buffer, sizeof(buffer), &readlen, NULL);

        if (!ok)
        {
            DWORD lastError = GetLastError();

            if (lastError == ERROR_OPERATION_ABORTED)
            {
                // pty_detach() called CancelSynchronousIo() on this thread -
                // a deliberate stop, not a failure.
                break;
            }

            died = TRUE;
            break;
        }

        if (readlen == 0)
        {
            died = TRUE;
            break;
        }

        Dart_CObject result;
        result.type = Dart_CObject_kTypedData;
        result.value.as_typed_data.type = Dart_TypedData_kUint8;
        result.value.as_typed_data.length = readlen;
        result.value.as_typed_data.values = (uint8_t *)buffer;

        Dart_PostCObject_DL(handle->stdout_port, &result);
    }

    if (died && handle->adopted)
    {
        // No real exit status is recoverable here - only "gone". See the
        // `adopted` field's own comment for why.
        Dart_PostInteger_DL(handle->exit_port, 0);
    }

    AcquireSRWLockExclusive(&handle->stopLock);
    handle->stopped = TRUE;
    WakeConditionVariable(&handle->stopCond);
    ReleaseSRWLockExclusive(&handle->stopLock);

    return 0;
}

static void start_read_thread(PtyHandle *handle)
{
    if (handle->hReadThread != NULL)
    {
        // Called again by pty_resume() after a prior detach - the old
        // (already-exited) thread's handle would otherwise be overwritten
        // and leaked forever, since nothing else ever references it again.
        CloseHandle(handle->hReadThread);
    }

    DWORD thread_id;

    handle->hReadThread = CreateThread(NULL, 0, read_loop, handle, 0, &thread_id);
}

typedef struct WaitExitOptions
{
    HANDLE pid;

    Dart_Port port;

    HANDLE hMutex;
} WaitExitOptions;

static DWORD WINAPI wait_exit_thread(LPVOID arg)
{
    WaitExitOptions *options = (WaitExitOptions *)arg;

    DWORD exit_code = 0;

    WaitForSingleObject(options->pid, INFINITE);

    GetExitCodeProcess(options->pid, &exit_code);

    CloseHandle(options->pid);
    CloseHandle(options->hMutex);

    Dart_PostInteger_DL(options->port, exit_code);

    return 0;
}

static void start_wait_exit_thread(HANDLE pid, Dart_Port port, HANDLE mutex)
{
    WaitExitOptions *options = malloc(sizeof(WaitExitOptions));

    options->pid = pid;
    options->port = port;
    options->hMutex = mutex;

    DWORD thread_id;

    HANDLE thread = CreateThread(NULL, 0, wait_exit_thread, options, 0, &thread_id);

    if (thread == NULL)
    {
        free(options);
    }
}

// The pseudo console Windows ships answers a program's device-attributes query
// itself and drops the terminal's replies to OSC queries, so a program cannot
// learn what the hosting terminal supports. Microsoft's redistributable ConPTY
// (conpty.dll plus OpenConsole.exe, bundled beside this plugin) passes both
// through. Use it when both files are present, and Windows' own otherwise.
typedef HRESULT(WINAPI *CreatePseudoConsoleFn)(COORD, HANDLE, HANDLE, DWORD, HPCON *);
typedef HRESULT(WINAPI *ResizePseudoConsoleFn)(HPCON, COORD);

typedef struct ConptyApi
{
    CreatePseudoConsoleFn create;
    ResizePseudoConsoleFn resize;
} ConptyApi;

// Writes into `path` the full path of `name` in this library's own folder.
// Returns FALSE when it does not fit or no such file exists.
static BOOL sibling_file(const WCHAR *name, WCHAR *path, DWORD capacity)
{
    HMODULE self = NULL;

    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&sibling_file,
                            &self))
    {
        return FALSE;
    }

    DWORD length = GetModuleFileNameW(self, path, capacity);

    if (length == 0 || length >= capacity)
    {
        return FALSE;
    }

    WCHAR *separator = wcsrchr(path, L'\\');

    if (separator == NULL || (separator - path) + 1 + wcslen(name) >= capacity)
    {
        return FALSE;
    }

    wcscpy_s(separator + 1, capacity - (separator + 1 - path), name);

    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static ConptyApi load_conpty(void)
{
    ConptyApi system_api = {CreatePseudoConsole, ResizePseudoConsole};
    WCHAR path[MAX_PATH];

    // conpty.dll starts OpenConsole.exe; without it every spawn would fail.
    if (!sibling_file(L"OpenConsole.exe", path, MAX_PATH) ||
        !sibling_file(L"conpty.dll", path, MAX_PATH))
    {
        return system_api;
    }

    HMODULE library = LoadLibraryW(path);

    if (library == NULL)
    {
        return system_api;
    }

    ConptyApi bundled = {
        (CreatePseudoConsoleFn)GetProcAddress(library, "ConptyCreatePseudoConsole"),
        (ResizePseudoConsoleFn)GetProcAddress(library, "ConptyResizePseudoConsole"),
    };

    if (bundled.create == NULL || bundled.resize == NULL)
    {
        FreeLibrary(library);
        return system_api;
    }

    return bundled;
}

// Resolved once: a pseudo console must be resized by the implementation that
// created it.
static const ConptyApi *conpty(void)
{
    static ConptyApi api;
    static BOOL loaded = FALSE;

    if (!loaded)
    {
        api = load_conpty();
        loaded = TRUE;
    }

    return &api;
}

FFI_PLUGIN_EXPORT PtyHandle *pty_create(PtyOptions *options)
{
    HANDLE inputReadSide = NULL;
    HANDLE inputWriteSide = NULL;

    HANDLE outputReadSide = NULL;
    HANDLE outputWriteSide = NULL;

    if (!CreatePipe(&inputReadSide, &inputWriteSide, NULL, 0))
    {
        error_message = "Failed to create input pipe";
        return NULL;
    }

    if (!CreatePipe(&outputReadSide, &outputWriteSide, NULL, 0))
    {
        error_message = "Failed to create output pipe";
        return NULL;
    }

    COORD size;

    size.X = options->cols;
    size.Y = options->rows;

    HPCON hPty;

    HRESULT result = conpty()->create(size, inputReadSide, outputWriteSide, 0, &hPty);

    if (FAILED(result))
    {
        error_message = "Failed to create pseudo console";
        return NULL;
    }

    STARTUPINFOEX startupInfo;

    ZeroMemory(&startupInfo, sizeof(startupInfo));
    startupInfo.StartupInfo.cb = sizeof(startupInfo);

    startupInfo.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startupInfo.StartupInfo.hStdInput = NULL;
    startupInfo.StartupInfo.hStdOutput = NULL;
    startupInfo.StartupInfo.hStdError = NULL;

    SIZE_T bytesRequired;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytesRequired);
    startupInfo.lpAttributeList = (PPROC_THREAD_ATTRIBUTE_LIST)malloc(bytesRequired);

    BOOL ok = InitializeProcThreadAttributeList(startupInfo.lpAttributeList, 1, 0, &bytesRequired);

    if (!ok)
    {
        error_message = "Failed to initialize proc thread attribute list";
        return NULL;
    }

    ok = UpdateProcThreadAttribute(startupInfo.lpAttributeList,
                                   0,
                                   PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   hPty,
                                   sizeof(hPty),
                                   NULL,
                                   NULL);

    if (!ok)
    {
        error_message = "Failed to update proc thread attribute list";
        return NULL;
    }

    LPWSTR command = build_command(options->executable, options->arguments);

    LPWSTR environment_block = build_environment(options->environment);

    LPWSTR working_directory = build_working_directory(options->working_directory);

    PROCESS_INFORMATION processInfo;
    ZeroMemory(&processInfo, sizeof(processInfo));

    Sleep(1000);

    ok = CreateProcessW(NULL,
                        command,
                        NULL,
                        NULL,
                        FALSE,
                        EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                        environment_block,
                        working_directory,
                        &startupInfo.StartupInfo,
                        &processInfo);

    if (command != NULL)
    {
        free(command);
    }

    if (environment_block != NULL)
    {
        free(environment_block);
    }

    if (working_directory != NULL)
    {
        free(working_directory);
    }

    if (!ok)
    {
        error_message = "Failed to create process";
        DWORD error = GetLastError();
        printf("error no: %d\n", error);
        return NULL;
    }

    // free(startupInfo.lpAttributeList);

    // CloseHandle(processInfo.hThread);

    HANDLE mutex = CreateSemaphore(
        NULL, // default security attributes
        1,    // initial count
        1,    // maximum count
        NULL);

    PtyHandle *pty = malloc(sizeof(PtyHandle));

    if (pty == NULL)
    {
        error_message = "Failed to allocate pty handle";
        return NULL;
    }

    pty->inputWriteSide = inputWriteSide;
    pty->outputReadSide = outputReadSide;
    pty->inputReadSide = inputReadSide;
    pty->outputWriteSide = outputWriteSide;
    pty->hPty = hPty;
    pty->dwProcessId = processInfo.dwProcessId;
    pty->ackRead = options->ackRead;
    pty->hMutex = mutex;

    pty->stdout_port = options->stdout_port;
    pty->exit_port = options->exit_port;
    pty->adopted = FALSE;

    pty->hReadThread = NULL;
    pty->stopped = FALSE;
    InitializeSRWLock(&pty->stopLock);
    InitializeConditionVariable(&pty->stopCond);

    // Started only once `pty` is fully populated - read_loop now reads its
    // state (stdout_port, ackRead, hMutex, stopLock/stopCond) off the
    // handle itself rather than a separate loose-fields options struct.
    start_read_thread(pty);

    start_wait_exit_thread(processInfo.hProcess, options->exit_port, mutex);

    return pty;
}

FFI_PLUGIN_EXPORT void pty_write(PtyHandle *handle, char *buffer, int length)
{
    DWORD bytesWritten;

    WriteFile(handle->inputWriteSide, buffer, length, &bytesWritten, NULL);

    FlushFileBuffers(handle->inputWriteSide);

    return;
}

FFI_PLUGIN_EXPORT void pty_ack_read(PtyHandle *handle)
{
    if (handle->ackRead)
    {
        ReleaseSemaphore(handle->hMutex, 1, NULL);
    }
}

FFI_PLUGIN_EXPORT int pty_resize(PtyHandle *handle, int rows, int cols)
{
    if (handle->hPty == NULL)
    {
        // TODO(windows-handoff): VERIFY ON WINDOWS.
        // HPCON is not a kernel handle; DuplicateHandle on it is expected to fail.
        // If it does, reach into the undocumented ConPTY struct
        //   struct PseudoConsole { HANDLE hSignal; HANDLE hPtyReference; HANDLE hConPtyProcess; };
        // and DuplicateHandle hSignal + hPtyReference into the target instead:
        //   * hPtyReference open in the target keeps the pty alive past our exit;
        //   * resize becomes a write of {(USHORT)8, (USHORT)cols, (USHORT)rows} to
        //     hSignal (PTY_SIGNAL_RESIZE_WINDOW) - the same packet ResizePseudoConsole sends.
        // Until verified, pty_resize on an adopted Windows handle is a no-op.
        return 0;
    }

    COORD size;

    size.X = cols;
    size.Y = rows;

    return conpty()->resize(handle->hPty, size);
}

FFI_PLUGIN_EXPORT int pty_getpid(PtyHandle *handle)
{
    return (int)handle->dwProcessId;
}

FFI_PLUGIN_EXPORT int pty_detach(PtyHandle *handle)
{
    if (handle->ackRead)
    {
        // Stopping a thread blocked on the ack semaphore is a harder
        // problem not needed yet - refuse rather than hang.
        return -1;
    }

    // TODO(windows-handoff): VERIFY ON WINDOWS.
    // CancelSynchronousIo only cancels I/O already pending on the target
    // thread - unlike the POSIX wake-pipe byte, which sits in the pipe
    // buffer until read and so cannot be "missed", a cancellation issued in
    // the narrow window between the read thread finishing one ReadFile and
    // starting the next is silently dropped (CancelSynchronousIo returns
    // FALSE / ERROR_NOT_FOUND), and the thread would then block on the next
    // ReadFile with nothing left to wake it - hanging this call forever. The
    // window is small (there's no delay between read_loop's iterations) but
    // real; if this shows up as a rare hang in testing, the fix is polling
    // (retry CancelSynchronousIo on a short timer until `stopped` flips) or
    // switching the read to overlapped I/O so a dedicated event can wake it
    // unambiguously instead.
    AcquireSRWLockExclusive(&handle->stopLock);

    if (!handle->stopped)
    {
        if (handle->hReadThread != NULL)
        {
            CancelSynchronousIo(handle->hReadThread);
        }

        while (!handle->stopped)
        {
            SleepConditionVariableSRW(&handle->stopCond, &handle->stopLock, INFINITE, 0);
        }
    }

    ReleaseSRWLockExclusive(&handle->stopLock);

    // A zero-length chunk is never posted by the normal read path (readlen
    // <= 0 always just breaks), so it's a safe, unambiguous drain sentinel
    // that tells the Dart side the pty has gone fully quiet - mirrors
    // flutter_pty_unix.c's pty_detach exactly.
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
    // start_read_thread() (which writes handle->hReadThread) must happen
    // under the same lock pty_detach() reads hReadThread under - otherwise
    // a pty_detach() racing this call could read a stale handle (from the
    // just-exited previous read thread), CancelSynchronousIo() a dead
    // thread as a no-op, and then wait forever for a real thread that was
    // never told to stop.
    AcquireSRWLockExclusive(&handle->stopLock);
    handle->stopped = FALSE;
    start_read_thread(handle);
    ReleaseSRWLockExclusive(&handle->stopLock);

    return 0;
}

FFI_PLUGIN_EXPORT int pty_discard(PtyHandle *handle)
{
    AcquireSRWLockExclusive(&handle->stopLock);
    BOOL stopped = handle->stopped;
    ReleaseSRWLockExclusive(&handle->stopLock);

    if (!stopped)
    {
        // Closing outputReadSide while the read thread might still be
        // ReadFile()ing it is racy - the caller must pty_detach() first.
        return -1;
    }

    CloseHandle(handle->inputWriteSide);
    CloseHandle(handle->outputReadSide);

    if (handle->inputReadSide != NULL)
    {
        CloseHandle(handle->inputReadSide);
    }

    if (handle->outputWriteSide != NULL)
    {
        CloseHandle(handle->outputWriteSide);
    }

    if (handle->hReadThread != NULL)
    {
        CloseHandle(handle->hReadThread);
    }

    // Deliberately does NOT call ClosePseudoConsole(handle->hPty). HPCON is
    // understood to be a struct private to the process that created it, not
    // a kernel object - tearing it down here could kill the pty out from
    // under whichever process now holds the transferred pipe handles,
    // exactly the "source exits after its last pane leaves" case this
    // feature exists to support. Until the escape hatch (see pty_resize) is
    // implemented and verified, a discarded pty's HPCON is simply leaked in
    // this process rather than risk tearing down a still-live pty.

    // Deliberately does NOT close handle->hMutex (non-adopted handles only -
    // it's always NULL on an adopted one). Ownership of that semaphore
    // belongs to wait_exit_thread (started in pty_create), which closes it
    // itself once the child actually exits (flutter_pty_win.c's own
    // wait_exit_thread) - that thread is still running and still waiting on
    // the real child even after this process gives up the pty, so closing
    // it here would double-close a handle wait_exit_thread closes later.

    free(handle);

    return 0;
}

// ============================================================================
// Cross-process handoff: pty_listen / pty_accept / pty_offer_reply / pty_send
//
// Mirrors flutter_pty_unix.c's two-phase protocol structurally, but the
// transport differs: a Windows named pipe stands in for the AF_UNIX socket,
// and DuplicateHandle() (which needs an OpenProcess() on target_pid) stands
// in for SCM_RIGHTS - Windows has no kernel-mediated "receive a handle"
// primitive symmetric to recvmsg(); the SENDER must actively push handle
// values into the RECEIVER's own process, which is why target_pid (unused
// on POSIX) is essential here. Unlike POSIX's single bidirectional ptm fd, a
// Windows pty is two separate handles (read + write), so both are
// duplicated and sent.
// ============================================================================

static BOOL write_all(HANDLE h, const void *buf, DWORD len)
{
    const char *p = (const char *)buf;
    DWORD remaining = len;

    while (remaining > 0)
    {
        DWORD written = 0;
        BOOL ok = WriteFile(h, p, remaining, &written, NULL);

        if (!ok || written == 0)
        {
            return FALSE;
        }

        p += written;
        remaining -= written;
    }

    return TRUE;
}

static BOOL read_all(HANDLE h, void *buf, DWORD len)
{
    char *p = (char *)buf;
    DWORD remaining = len;

    while (remaining > 0)
    {
        DWORD readBytes = 0;
        BOOL ok = ReadFile(h, p, remaining, &readBytes, NULL);

        if (!ok || readBytes == 0)
        {
            return FALSE;
        }

        p += readBytes;
        remaining -= readBytes;
    }

    return TRUE;
}

typedef struct PendingOffer
{
    int64_t id;

    // The still-open pipe instance connected to the sender, awaiting
    // pty_offer_reply().
    HANDLE connection;

    // The two pipe-end handles received via DuplicateHandle, already valid
    // in this (the receiving) process's own handle table - owned by this
    // offer until either pty_accept() takes them (moves them into a new
    // PtyHandle) or pty_offer_reply(false) closes them.
    HANDLE receivedOutputReadSide;

    HANDLE receivedInputWriteSide;

    // Guards against calling pty_accept() twice for the same offer, which
    // would otherwise hand the same handles to two independent PtyHandles.
    // Set under g_offersLock.
    BOOL accepted;

    struct PendingOffer *next;

} PendingOffer;

// One listener per process - matches this feature's actual usage (a single
// standing endpoint an app listens on for the lifetime of the process) and
// the plan's own signatures, which carry no listener handle.
static BOOL g_listening = FALSE;
static char g_listen_endpoint[256];
static Dart_Port g_offer_port;
static SRWLOCK g_offersLock = SRWLOCK_INIT;
static PendingOffer *g_offers = NULL;
static int64_t g_next_offer_id = 1;

static HANDLE create_offer_pipe(void)
{
    return CreateNamedPipeA(
        g_listen_endpoint,
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        4096,
        4096,
        0,
        NULL);
}

// Metadata is caller-supplied (names, executable, rows/cols - never large in
// practice) but its length arrives over the wire unvalidated; without a
// cap, a corrupt or hostile peer's 32-bit length triggers up to a ~4 GiB
// allocation attempt. 1 MiB is generous headroom over any legitimate use.
#define MAX_OFFER_METADATA_LENGTH (1024 * 1024)

static DWORD WINAPI listen_loop(LPVOID arg)
{
    // The first instance was already created synchronously by pty_listen()
    // itself, so the endpoint is guaranteed to exist - and a creation
    // failure is guaranteed to be reported - the moment pty_listen()
    // returns, mirroring POSIX's synchronous bind()+listen(). Every
    // instance after this one is this loop's own responsibility.
    HANDLE pipe = (HANDLE)arg;

    while (1)
    {
        // A Windows named-pipe server handles repeated clients by creating
        // a fresh instance per connection (PIPE_UNLIMITED_INSTANCES), not
        // by accept()ing repeatedly on one listening descriptor the way a
        // POSIX socket does. This next instance is only created once the
        // current one has been fully read (below), unlike POSIX's
        // listen(fd, 8) backlog - a second sender arriving mid-read here
        // likely sees ERROR_PIPE_BUSY rather than queuing. This matches
        // the design's own accepted behavior for simultaneous offers
        // (handled one at a time), just enforced by the OS instead of an
        // explicit queue.
        if (pipe == NULL)
        {
            pipe = create_offer_pipe();
        }

        if (pipe == INVALID_HANDLE_VALUE)
        {
            // The endpoint name became invalid, or resources are exhausted
            // - stop serving new offers.
            break;
        }

        BOOL connected = ConnectNamedPipe(pipe, NULL) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);

        if (!connected)
        {
            CloseHandle(pipe);
            pipe = NULL;
            continue;
        }

        uint32_t metadata_length;

        if (!read_all(pipe, &metadata_length, sizeof(metadata_length)) ||
            metadata_length > MAX_OFFER_METADATA_LENGTH)
        {
            CloseHandle(pipe);
            pipe = NULL;
            continue;
        }

        // malloc(0) is permitted to return NULL, which would flow into a
        // Dart_CObject_kTypedData below as a NULL `values` pointer - the
        // same NULL-with-zero-length hazard pty_detach's drain sentinel
        // deliberately avoids above. Always allocate at least 1 byte.
        uint8_t *metadata = malloc(metadata_length > 0 ? metadata_length : 1);

        if (!read_all(pipe, metadata, metadata_length))
        {
            free(metadata);
            CloseHandle(pipe);
            pipe = NULL;
            continue;
        }

        uint64_t receivedOutputReadSideValue;
        uint64_t receivedInputWriteSideValue;

        if (!read_all(pipe, &receivedOutputReadSideValue, sizeof(receivedOutputReadSideValue)))
        {
            free(metadata);
            CloseHandle(pipe);
            pipe = NULL;
            continue;
        }

        if (!read_all(pipe, &receivedInputWriteSideValue, sizeof(receivedInputWriteSideValue)))
        {
            // The first handle value WAS read successfully - it's already a
            // live, valid HANDLE in this process's own table (planted there
            // by the sender's DuplicateHandle), so it must be closed here or
            // it leaks permanently; nothing else will ever reference it.
            CloseHandle((HANDLE)(uintptr_t)receivedOutputReadSideValue);
            free(metadata);
            CloseHandle(pipe);
            pipe = NULL;
            continue;
        }

        PendingOffer *offer = malloc(sizeof(PendingOffer));
        offer->connection = pipe;
        offer->receivedOutputReadSide = (HANDLE)(uintptr_t)receivedOutputReadSideValue;
        offer->receivedInputWriteSide = (HANDLE)(uintptr_t)receivedInputWriteSideValue;
        offer->accepted = FALSE;

        // This pipe instance is now owned by the PendingOffer (until
        // pty_offer_reply() closes it) - the next loop iteration must
        // create a fresh one rather than reuse this variable's value.
        pipe = NULL;

        AcquireSRWLockExclusive(&g_offersLock);
        offer->id = g_next_offer_id++;
        offer->next = g_offers;
        g_offers = offer;
        ReleaseSRWLockExclusive(&g_offersLock);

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

    return 0;
}

FFI_PLUGIN_EXPORT int pty_listen(char *endpoint, Dart_Port offer_port)
{
    if (g_listening)
    {
        // One listener per process.
        return -1;
    }

    size_t endpoint_length = strlen(endpoint);

    if (endpoint_length >= sizeof(g_listen_endpoint))
    {
        error_message = "Endpoint name too long";
        return -1;
    }

    strncpy(g_listen_endpoint, endpoint, sizeof(g_listen_endpoint) - 1);
    g_listen_endpoint[sizeof(g_listen_endpoint) - 1] = 0;
    g_offer_port = offer_port;

    // Created synchronously, here, rather than left to listen_loop - so
    // that (a) the endpoint is guaranteed to already exist for any sender
    // the instant this call returns, and (b) a creation failure is
    // reported to the caller instead of silently killing listen_loop
    // before it ever processes anything, mirroring POSIX's synchronous
    // bind()+listen() guarantee exactly.
    HANDLE firstPipe = create_offer_pipe();

    if (firstPipe == INVALID_HANDLE_VALUE)
    {
        error_message = "Failed to create named pipe";
        return -1;
    }

    DWORD thread_id;
    HANDLE thread = CreateThread(NULL, 0, listen_loop, firstPipe, 0, &thread_id);

    if (thread == NULL)
    {
        // g_listening stays FALSE, so a later retry is not permanently
        // locked out by the "one listener per process" guard above.
        CloseHandle(firstPipe);
        error_message = "Failed to start listen thread";
        return -1;
    }

    CloseHandle(thread);
    g_listening = TRUE;

    return 0;
}

FFI_PLUGIN_EXPORT PtyHandle *pty_accept(int64_t offer_id, PtyAdoptOptions *options)
{
    AcquireSRWLockExclusive(&g_offersLock);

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
    // that discovers it - otherwise two callers could both read the
    // received handles below and hand them to two independent PtyHandles.
    HANDLE receivedOutputReadSide = NULL;
    HANDLE receivedInputWriteSide = NULL;

    if (found != NULL && !found->accepted)
    {
        found->accepted = TRUE;
        receivedOutputReadSide = found->receivedOutputReadSide;
        receivedInputWriteSide = found->receivedInputWriteSide;
    }
    else
    {
        found = NULL;
    }

    ReleaseSRWLockExclusive(&g_offersLock);

    if (found == NULL)
    {
        return NULL;
    }

    // The PendingOffer node itself stays registered - pty_offer_reply()
    // still needs found->connection to send the ack, and removes it.

    PtyHandle *handle = malloc(sizeof(PtyHandle));

    if (handle == NULL)
    {
        error_message = "Failed to allocate pty handle";
        return NULL;
    }

    handle->inputWriteSide = receivedInputWriteSide;
    handle->outputReadSide = receivedOutputReadSide;

    // We never held the child's own pipe ends - only the original sender
    // did (and it, not us, is responsible for closing them in its own
    // pty_discard()).
    handle->inputReadSide = NULL;
    handle->outputWriteSide = NULL;

    // HPCON is not a duplicable kernel handle (see the risk note on
    // pty_resize) - an adopted handle simply has none, until the escape
    // hatch there is implemented.
    handle->hPty = NULL;

    handle->dwProcessId = (DWORD)options->pid;
    handle->ackRead = FALSE;
    handle->hMutex = NULL;

    handle->stdout_port = options->stdout_port;
    handle->exit_port = options->exit_port;
    handle->adopted = TRUE;

    handle->hReadThread = NULL;

    // Detached: pty_resume() is the only thing that starts reading.
    handle->stopped = TRUE;
    InitializeSRWLock(&handle->stopLock);
    InitializeConditionVariable(&handle->stopCond);

    return handle;
}

FFI_PLUGIN_EXPORT void pty_offer_reply(int64_t offer_id, bool accepted)
{
    AcquireSRWLockExclusive(&g_offersLock);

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

    ReleaseSRWLockExclusive(&g_offersLock);

    if (found == NULL)
    {
        return;
    }

    char ack = accepted ? 1 : 0;
    write_all(found->connection, &ack, 1);

    // FlushFileBuffers() here is deliberate, not incidental: per Win32 docs,
    // DisconnectNamedPipe() discards any data the client hasn't read yet -
    // without waiting for the client to actually receive the ack byte
    // above, that byte could be silently dropped, and the sender would then
    // see EOF and misreport a genuine accept as a rejection. The tradeoff
    // this accepts: FlushFileBuffers() on a named pipe blocks until the
    // client reads, and this function runs synchronously on the Dart
    // isolate thread - a stalled or hostile sender would freeze the
    // isolate here. Correctness on the intended (well-behaved sender) path
    // was chosen over defending against that case; POSIX's equivalent (a
    // plain socket write()) has no such tradeoff to make.
    FlushFileBuffers(found->connection);
    DisconnectNamedPipe(found->connection);
    CloseHandle(found->connection);

    if (!accepted)
    {
        // pty_accept() was never called for this offer, so nobody else
        // owns these handles yet - close them here or they leak. When
        // accepted, pty_accept() already moved these exact handles into a
        // live PtyHandle; closing them here would pull them out from
        // under it.
        CloseHandle(found->receivedOutputReadSide);
        CloseHandle(found->receivedInputWriteSide);
    }

    free(found);
}

typedef struct SendOptions
{
    PtyHandle *handle;

    char endpoint[256];

    uint8_t *metadata;

    uint32_t metadata_length;

    DWORD target_pid;

    Dart_Port reply_port;

} SendOptions;

static DWORD WINAPI send_thread(LPVOID arg)
{
    SendOptions *options = (SendOptions *)arg;

    BOOL accepted = FALSE;

    // A Windows named-pipe client simply opens the name as a file - there
    // is no separate connect() step distinct from the open itself. The
    // pipe must already have a server instance waiting (ConnectNamedPipe
    // in listen_loop); if not, this fails immediately rather than queuing.
    HANDLE pipe = CreateFileA(
        options->endpoint,
        GENERIC_READ | GENERIC_WRITE,
        0,
        NULL,
        OPEN_EXISTING,
        0,
        NULL);

    if (pipe != INVALID_HANDLE_VALUE)
    {
        HANDLE targetProcess = OpenProcess(PROCESS_DUP_HANDLE, FALSE, options->target_pid);

        HANDLE duplicatedOutputReadSide = NULL;
        HANDLE duplicatedInputWriteSide = NULL;

        BOOL duplicatedOutput = targetProcess != NULL &&
            DuplicateHandle(GetCurrentProcess(), options->handle->outputReadSide, targetProcess, &duplicatedOutputReadSide, 0, FALSE, DUPLICATE_SAME_ACCESS);

        BOOL duplicatedInput = duplicatedOutput &&
            DuplicateHandle(GetCurrentProcess(), options->handle->inputWriteSide, targetProcess, &duplicatedInputWriteSide, 0, FALSE, DUPLICATE_SAME_ACCESS);

        if (duplicatedOutput && duplicatedInput)
        {
            uint64_t outputReadSideValue = (uint64_t)(uintptr_t)duplicatedOutputReadSide;
            uint64_t inputWriteSideValue = (uint64_t)(uintptr_t)duplicatedInputWriteSide;

            BOOL sent =
                write_all(pipe, &options->metadata_length, sizeof(options->metadata_length)) &&
                write_all(pipe, options->metadata, options->metadata_length) &&
                write_all(pipe, &outputReadSideValue, sizeof(outputReadSideValue)) &&
                write_all(pipe, &inputWriteSideValue, sizeof(inputWriteSideValue));

            if (sent)
            {
                char ack = 0;
                DWORD readBytes = 0;
                // Unlike the POSIX SO_RCVTIMEO ceiling, a blocking named
                // pipe ReadFile has no per-call timeout knob short of
                // switching the whole pipe to overlapped I/O - left as a
                // TODO(windows-handoff) rather than widening this change's
                // scope further; a receiver that never answers hangs this
                // thread (not the caller - reply_port simply never fires).
                BOOL ok = ReadFile(pipe, &ack, 1, &readBytes, NULL);
                accepted = ok && readBytes == 1 && ack == 1;
            }
            else
            {
                // Both handles are already duplicated INTO the target
                // process's own handle table, but the message describing
                // them never fully arrived - unlike POSIX's SCM_RIGHTS (one
                // atomic sendmsg(), where a failure can never leave a
                // half-transferred fd behind), DuplicateHandle's
                // push-into-another-process model can leave them stranded
                // there. Roll both back with the documented "close a handle
                // in a different process" idiom: pass that process as the
                // source and DUPLICATE_CLOSE_SOURCE with no destination -
                // the target process never needs to know this happened.
                DuplicateHandle(targetProcess, duplicatedOutputReadSide, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
                DuplicateHandle(targetProcess, duplicatedInputWriteSide, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
            }
        }
        else if (duplicatedOutput)
        {
            // Partial duplication: outputReadSide made it into the target
            // process but inputWriteSide didn't - roll back the one that
            // did, for the same reason as above.
            DuplicateHandle(targetProcess, duplicatedOutputReadSide, NULL, NULL, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
        }

        if (targetProcess != NULL)
        {
            CloseHandle(targetProcess);
        }

        CloseHandle(pipe);
    }

    Dart_PostInteger_DL(options->reply_port, accepted ? 1 : 0);

    free(options->metadata);
    free(options);

    return 0;
}

FFI_PLUGIN_EXPORT void pty_send(PtyHandle *handle, char *endpoint, int target_pid, char *metadata, int metadata_length, Dart_Port reply_port)
{
    AcquireSRWLockExclusive(&handle->stopLock);
    BOOL stopped = handle->stopped;
    ReleaseSRWLockExclusive(&handle->stopLock);

    if (!stopped)
    {
        // Handing off handles our own thread might still be reading would
        // produce exactly the double-read this feature exists to prevent
        // - the caller must pty_detach() first.
        Dart_PostInteger_DL(reply_port, 0);
        return;
    }

    SendOptions *options = malloc(sizeof(SendOptions));
    options->handle = handle;

    size_t endpoint_length = strlen(endpoint);

    if (endpoint_length >= sizeof(options->endpoint))
    {
        free(options);
        Dart_PostInteger_DL(reply_port, 0);
        return;
    }

    strncpy(options->endpoint, endpoint, sizeof(options->endpoint) - 1);
    options->endpoint[sizeof(options->endpoint) - 1] = 0;

    options->metadata_length = (uint32_t)metadata_length;
    options->metadata = malloc(options->metadata_length > 0 ? options->metadata_length : 1);
    memcpy(options->metadata, metadata, options->metadata_length);

    options->target_pid = (DWORD)target_pid;
    options->reply_port = reply_port;

    DWORD thread_id;
    HANDLE thread = CreateThread(NULL, 0, send_thread, options, 0, &thread_id);

    if (thread == NULL)
    {
        Dart_PostInteger_DL(reply_port, 0);
        free(options->metadata);
        free(options);
        return;
    }

    CloseHandle(thread);
}

FFI_PLUGIN_EXPORT char *pty_error()
{
    return error_message;
}
