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

typedef struct ReadLoopOptions
{
    HANDLE fd;

    Dart_Port port;

    HANDLE hMutex;

    BOOL ackRead;

} ReadLoopOptions;

static DWORD WINAPI read_loop(LPVOID arg)
{
    ReadLoopOptions *options = (ReadLoopOptions *)arg;

    char buffer[1024];

    while (1)
    {
        DWORD readlen = 0;

        if (options->ackRead)
        {
            WaitForSingleObject(options->hMutex, INFINITE);
        }

        BOOL ok = ReadFile(options->fd, buffer, sizeof(buffer), &readlen, NULL);

        if (!ok)
        {
            break;
        }

        if (readlen <= 0)
        {
            break;
        }

        Dart_CObject result;
        result.type = Dart_CObject_kTypedData;
        result.value.as_typed_data.type = Dart_TypedData_kUint8;
        result.value.as_typed_data.length = readlen;
        result.value.as_typed_data.values = (uint8_t *)buffer;

        Dart_PostCObject_DL(options->port, &result);
    }

    return 0;
}

static void start_read_thread(HANDLE fd, Dart_Port port, HANDLE mutex, BOOL ackRead)
{
    ReadLoopOptions *options = malloc(sizeof(ReadLoopOptions));

    options->fd = fd;
    options->port = port;
    options->hMutex = mutex;
    options->ackRead = ackRead;

    DWORD thread_id;

    HANDLE thread = CreateThread(NULL, 0, read_loop, options, 0, &thread_id);

    if (thread == NULL)
    {
        free(options);
    }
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

typedef struct PtyHandle
{
    PHANDLE inputWriteSide;

    PHANDLE outputReadSide;

    HPCON hPty;

    DWORD dwProcessId;

    BOOL ackRead;

    HANDLE hMutex;

} PtyHandle;

char *error_message = NULL;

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

    start_read_thread(outputReadSide, options->stdout_port, mutex, options->ackRead);

    start_wait_exit_thread(processInfo.hProcess, options->exit_port, mutex);

    PtyHandle *pty = malloc(sizeof(PtyHandle));

    if (pty == NULL)
    {
        error_message = "Failed to allocate pty handle";
        return NULL;
    }

    pty->inputWriteSide = inputWriteSide;
    pty->outputReadSide = outputReadSide;
    pty->hPty = hPty;
    pty->dwProcessId = processInfo.dwProcessId;
    pty->ackRead = options->ackRead;
    pty->hMutex = mutex;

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
    COORD size;

    size.X = cols;
    size.Y = rows;

    return conpty()->resize(handle->hPty, size);
}

FFI_PLUGIN_EXPORT int pty_getpid(PtyHandle *handle)
{
    return (int)handle->dwProcessId;
}

FFI_PLUGIN_EXPORT char *pty_error()
{
    return error_message;
}