#include "Wsl.h"
#include "AppProcess.h"
#include "Icons.h"
#include "../Backend/EndpointNames.h"
#include "../Backend/OuterShellJSON.h"
#include "../Resources/ContainerHelper.h"
#include <bcrypt.h>
#include <shlobj.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WSL_LIMIT (4u * 1024u * 1024u)
#define WSL_BRIDGE "/usr/local/bin/outershell-socket-bridge"
struct OrwvValue;
typedef struct {
    HANDLE process, cancel;
    Connection input, output;
} Child;
typedef enum { RUNTIME_WSL, RUNTIME_WSLC, RUNTIME_DOCKER, RUNTIME_TAR } ContainerRuntime;
typedef struct Endpoint Endpoint;
typedef struct Distribution Distribution;
typedef struct Relay Relay;
struct Endpoint {
    Endpoint *next;
    Distribution *distribution;
    char *socket, *pipe;
    Relay *relay;
    bool enabled, system;
    char *assigned_container;
};
struct Distribution {
    Distribution *next;
    struct Wsl *owner;
    char *id, *name, *user;
    DWORD uid;
    bool present, running, managed, owns_build_context, self_modifying, waking;
    char *build_context;
    Relay *watch;
    volatile LONG watching;
    ContainerRuntime container;
    unsigned cpus, memory_mb;
    char *runtime_id;
    struct OrwvValue *apps;
    StringBuilder endpoint_names;
    Child keepalive;
};
struct Wsl {
    HANDLE stop, refresh, thread, job;
    CRITICAL_SECTION gate, commands;
    CONDITION_VARIABLE ready;
    Distribution *distributions;
    Endpoint *endpoints;
    size_t endpoint_count;
    bool inspect;
    bool containers_available[3];
    volatile LONG watch_changed;
    struct ContainerPlatform *platform;
    SRWLOCK state_lock;
    volatile LONG jobs;
    StringBuilder snapshot;
    uint64_t version;
    ULONGLONG last_read;
};

static void append(StringBuilder *b, const char *text) {
    if (!sb_append(b, text))
        ExitProcess(ERROR_NOT_ENOUGH_MEMORY);
}
static void bytes(StringBuilder *b, const void *text, size_t length) {
    if (!sb_append_n(b, text, length))
        ExitProcess(ERROR_NOT_ENOUGH_MEMORY);
}
#include "../Backend/OffsetArchive.inc"
#include "../ContainerCore/ContainerCore.inc"

static char *win_required(char *text) {
    if (!text) ExitProcess(ERROR_NOT_ENOUGH_MEMORY);
    return text;
}
static void quote_argument(StringBuilder *b, const char *value) {
    if (*value && !strpbrk(value, " \t\r\n\"")) {
        append(b, " ");
        append(b, value);
        return;
    }
    append(b, " \"");
    size_t slashes = 0;
    for (const char *p = value;; p++) {
        if (*p == '\\') {
            slashes++;
            continue;
        }
        size_t n = slashes * ((*p == '"' || !*p) ? 2 : 1);
        while (n--)
            append(b, "\\");
        slashes = 0;
        if (!*p)
            break;
        if (*p == '"')
            append(b, "\\");
        bytes(b, p, 1);
    }
    append(b, "\"");
}
static bool child_pipe(HANDLE *parent, HANDLE *child, bool input) {
    static LONG sequence;
    wchar_t name[160];
    swprintf(name, 160, L"\\\\.\\pipe\\outer-wsl-io-%lu-%ld", GetCurrentProcessId(),
             InterlockedIncrement(&sequence));
    *parent = CreateNamedPipeW(name,
                               (input ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) |
                                   FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                               PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536,
                               65536, 0, NULL);
    if (*parent == INVALID_HANDLE_VALUE) {
        *parent = NULL;
        return false;
    }
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    *child =
        CreateFileW(name, input ? GENERIC_READ : GENERIC_WRITE, 0, &sa, OPEN_EXISTING, 0, NULL);
    if (*child == INVALID_HANDLE_VALUE) {
        *child = NULL;
        CloseHandle(*parent);
        *parent = NULL;
        return false;
    }
    return true;
}
static void child_close(Child *p) {
    if (p->cancel)
        SetEvent(p->cancel);
    if (p->input.pipe)
        CloseHandle(p->input.pipe);
    if (p->output.pipe)
        CloseHandle(p->output.pipe);
    if (p->process) {
        if (WaitForSingleObject(p->process, 1000) != WAIT_OBJECT_0) {
            TerminateProcess(p->process, 1);
            WaitForSingleObject(p->process, 5000);
        }
        CloseHandle(p->process);
    }
    if (p->cancel)
        CloseHandle(p->cancel);
    memset(p, 0, sizeof(*p));
}
static bool child_start_runtime(Wsl *w, const char *const *arguments, Child *p, ContainerRuntime container) {
    wchar_t system[32768];
    UINT n = GetSystemDirectoryW(system, 32768);
    if (!n || n + 20 >= 32768)
        return false;
    BOOL wow64 = FALSE;
    if (IsWow64Process(GetCurrentProcess(), &wow64) && wow64 && sizeof(void *) == 4) {
        n = GetWindowsDirectoryW(system, 32768);
        if (!n || n + 20 >= 32768)
            return false;
        wcscat_s(system, 32768, L"\\Sysnative\\wsl.exe");
    } else
        wcscat_s(system, 32768, L"\\wsl.exe");
    if (container == RUNTIME_WSLC) {
        DWORD length = GetEnvironmentVariableW(L"ProgramW6432", system, 32768);
        if (!length)
            length = GetEnvironmentVariableW(L"ProgramFiles", system, 32768);
        if (!length || length + 32 >= 32768)
            return false;
        wcscat_s(system, 32768, L"\\WSL\\wslc.exe");
    }
    if (container == RUNTIME_DOCKER) {
        wchar_t *local = NULL;
        if (FAILED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &local)))
            return false;
        int written = swprintf_s(system, 32768, L"%s\\Programs\\DockerDesktop\\resources\\bin\\docker.exe", local);
        CoTaskMemFree(local);
        if (written < 0) return false;
        if (GetFileAttributesW(system) == INVALID_FILE_ATTRIBUTES) {
            DWORD length = GetEnvironmentVariableW(L"ProgramW6432", system, 32768);
            if (!length) length = GetEnvironmentVariableW(L"ProgramFiles", system, 32768);
            if (!length || length + 60 >= 32768) return false;
            wcscat_s(system, 32768, L"\\Docker\\Docker\\resources\\bin\\docker.exe");
        }
    }
    if (container == RUNTIME_TAR) {
        UINT length = GetSystemDirectoryW(system, 32768);
        if (!length || length + 10 >= 32768) return false;
        wcscat_s(system, 32768, L"\\tar.exe");
    }
    char *exe = win_utf8(system);
    if (!exe)
        return false;
    StringBuilder command = {0};
    quote_argument(&command, exe);
    free(exe);
    for (size_t i = 0; arguments[i]; i++)
        quote_argument(&command, arguments[i]);
    wchar_t *wide = win_wide(command.data + 1);
    free(command.data);
    HANDLE input = NULL, output = NULL, error = NULL;
    bool ok = wide && child_pipe(&p->input.pipe, &input, true) &&
              child_pipe(&p->output.pipe, &output, false);
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    if (ok)
        error = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                            OPEN_EXISTING, 0, NULL);
    if (ok && container) {
        char *local = win_folder(CSIDL_LOCAL_APPDATA);
        char *root = local ? win_join(local, "OuterShell") : NULL;
        char *path = root ? win_join(root, "container-runtime.log") : NULL;
        wchar_t *log_path = path ? win_wide(path) : NULL;
        HANDLE log = log_path ? CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
        if (log != INVALID_HANDLE_VALUE) {
            if (error && error != INVALID_HANDLE_VALUE)
                CloseHandle(error);
            error = log;
        }
        free(log_path);
        free(path);
        free(root);
        free(local);
    }
    HANDLE inherited_error = NULL;
    HANDLE standard_error = GetStdHandle(STD_ERROR_HANDLE);
    if (standard_error && standard_error != INVALID_HANDLE_VALUE &&
        DuplicateHandle(GetCurrentProcess(), standard_error, GetCurrentProcess(), &inherited_error,
                        0, TRUE, DUPLICATE_SAME_ACCESS)) {
        if (error && error != INVALID_HANDLE_VALUE)
            CloseHandle(error);
        error = inherited_error;
    }
    if (ok && container && !strcmp(arguments[0], "build")) {
        HANDLE build_error = NULL;
        if (DuplicateHandle(GetCurrentProcess(), output, GetCurrentProcess(), &build_error, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
            if (error && error != INVALID_HANDLE_VALUE) CloseHandle(error);
            error = build_error;
        } else ok = false;
    }
    ok = ok && error != INVALID_HANDLE_VALUE && error != NULL;
    p->cancel = CreateEventW(NULL, TRUE, FALSE, NULL);
    ok = ok && p->cancel;
    p->input.stop = p->output.stop = w->stop;
    p->input.cancel = p->output.cancel = p->cancel;
    STARTUPINFOEXW startup = {0};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input;
    startup.StartupInfo.hStdOutput = output;
    startup.StartupInfo.hStdError = error;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    startup.lpAttributeList = win_alloc(size);
    bool initialized = InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) != 0;
    HANDLE inherited[] = {input, output, error};
    ok = ok && initialized &&
         UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited, sizeof(inherited), NULL, NULL);
    PROCESS_INFORMATION process = {0};
    if (ok)
        ok = CreateProcessW(system, wide, NULL, NULL, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                            NULL, NULL, &startup.StartupInfo, &process) != 0;
    if (ok) {
        p->process = process.hProcess;
        ok = AssignProcessToJobObject(w->job, process.hProcess) &&
             ResumeThread(process.hThread) != (DWORD)-1;
        CloseHandle(process.hThread);
    }
    if (initialized)
        DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    free(wide);
    if (input)
        CloseHandle(input);
    if (output)
        CloseHandle(output);
    if (error && error != INVALID_HANDLE_VALUE)
        CloseHandle(error);
    if (!ok) {
        fprintf(stderr, "WSL process start failed: %lu\n", GetLastError());
        child_close(p);
    }
    return ok;
}
static bool child_start(Wsl *w, const char *const *arguments, Child *p) {
    return child_start_runtime(w, arguments, p, false);
}
// Runs a command and collects what it prints. PROGRESS sees the output so far as it grows.
static bool capture_runtime_progress(Wsl *w, const char *const *arguments, StringBuilder *result, ContainerRuntime container,
                                     void (*progress)(void *context, const StringBuilder *output), void *progress_context) {
    Child p = {0};
    if (!child_start_runtime(w, arguments, &p, container))
        return false;
    ULONGLONG deadline = GetTickCount64() +
        ((container == RUNTIME_TAR || (container && (!strcmp(arguments[0], "build") || !strcmp(arguments[0], "run") || !strcmp(arguments[0], "builder")))) ? 600000 : 30000);
    bool ok = true;
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(p.output.pipe, NULL, 0, NULL, &available, NULL))
            break;
        if (available) {
            char buffer[8192];
            size_t count = available > sizeof(buffer) ? sizeof(buffer) : available;
            if (result->length + count > WSL_LIMIT ||
                !connection_read_some(&p.output, buffer, count, &count)) {
                ok = false;
                break;
            }
            bytes(result, buffer, count);
            if (progress) progress(progress_context, result);
        } else if (WaitForSingleObject(w->stop, 10) == WAIT_OBJECT_0 ||
                   GetTickCount64() > deadline) {
            ok = false;
            break;
        } else if (WaitForSingleObject(p.process, 0) == WAIT_OBJECT_0) {
            if (!PeekNamedPipe(p.output.pipe, NULL, 0, NULL, &available, NULL) || !available)
                break;
        }
    }
    DWORD exit_code = 1;
    ok = ok && WaitForSingleObject(p.process, 5000) == WAIT_OBJECT_0 &&
         GetExitCodeProcess(p.process, &exit_code) && exit_code == 0;
    if (!ok)
        fprintf(stderr, "WSL command failed: exit %lu, output %zu bytes\n", exit_code,
                result->length);
    child_close(&p);
    return ok;
}
static bool capture_runtime(Wsl *w, const char *const *arguments, StringBuilder *result, ContainerRuntime container) {
    return capture_runtime_progress(w, arguments, result, container, NULL, NULL);
}
static bool capture(Wsl *w, const char *const *arguments, StringBuilder *result) {
    return capture_runtime(w, arguments, result, false);
}
// Starts a socket bridge to SOCKET in a distribution, or in the container RUNTIME_ID.
static bool bridge_spawn(Distribution *d, const char *socket, bool system, const char *runtime_id, Child *p) {
    if (d->container) {
        const char *arguments[] = {"exec", "--interactive", "--user", "0",
            "--env", "HOME=/root", "--env", "XDG_RUNTIME_DIR=/run/user/0",
            runtime_id, WSL_BRIDGE, "bridge", "--socket", socket, NULL};
        return runtime_id && child_start_runtime(d->owner, arguments, p, d->container);
    }
    const char *arguments[12] = {"--distribution", d->name};
    size_t count = 2;
    if (system) {
        arguments[count++] = "--user";
        arguments[count++] = "root";
    }
    arguments[count++] = "--exec";
    arguments[count++] = WSL_BRIDGE;
    arguments[count++] = "bridge";
    arguments[count++] = "--socket";
    arguments[count++] = socket;
    return child_start(d->owner, arguments, p);
}
// Sends REQUEST over a new socket bridge to SOCKET, and passes what comes back
// to OUTPUT until the other end closes or OUTPUT returns false. A link of the
// link engine speaks the bridge's protocol, driven here with blocking I/O.
static bool bridge_exchange(Distribution *d, const char *socket, bool system, const char *request, size_t length,
                            bool (*output)(void *context, const char *data, size_t length), void *context) {
    char *runtime_id = NULL;
    if (d->container) {
        EnterCriticalSection(&d->owner->gate);
        runtime_id = win_strdup(d->runtime_id);
        LeaveCriticalSection(&d->owner->gate);
    }
    Child p = {0};
    bool ok = bridge_spawn(d, socket, system, runtime_id, &p);
    free(runtime_id);
    if (!ok) return false;
    ContainerLink link;
    container_link_init(&link, false);
    int64_t now = (int64_t)GetTickCount64();
    container_link_bridge_started(&link, now);
    ok = container_link_client_connected(&link, 1, now);
    container_link_client_data(&link, 1, request, length);
    bool done = false;
    while (ok && !done) {
        size_t pending = 0;
        const char *data = container_link_bridge_output(&link, &pending);
        ContainerLinkClient state = {0};
        if (pending) {
            ok = connection_write(&p.input, data, pending);
            container_link_bridge_wrote(&link, pending);
        } else if (!container_link_client_at(&link, 0, &state)) {
            ok = false;
        } else if (state.output_length) {
            done = !output(context, state.output, state.output_length);
            container_link_client_wrote(&link, 1, state.output_length);
        } else if (state.close || state.shutdown) {
            done = true;
        } else if (!container_link_bridge_wanted(&link, now)) {
            ok = false;
        } else {
            char buffer[65536];
            size_t count = 0;
            ok = connection_read_some(&p.output, buffer, sizeof(buffer), &count);
            if (ok) container_link_bridge_data(&link, buffer, count, (int64_t)GetTickCount64());
        }
    }
    container_link_free(&link);
    child_close(&p);
    return ok;
}
static bool bridge_collect(void *context, const char *data, size_t length) {
    StringBuilder *collected = context;
    if (collected->length + length > WSL_LIMIT) return false;
    bytes(collected, data, length);
    return true;
}
static bool guest_http(Distribution *d, const char *method, const char *target,
                       StringBuilder *body) {
    char socket[160];
    snprintf(socket, sizeof(socket),
             d->uid ? "/run/user/%lu/org.outershell.OuterShell" : "/run/org.outershell.OuterShell",
             d->uid);
    StringBuilder request = {0}, response = {0};
    append(&request, method);
    append(&request, " ");
    append(&request, target);
    append(&request, " HTTP/1.1\r\nHost: localhost\r\nConnection: "
                     "close\r\nContent-Length: 0\r\n\r\n");
    bool ok = bridge_exchange(d, socket, d->uid == 0, request.data, request.length, bridge_collect, &response) &&
              response.data && response.length < WSL_LIMIT &&
              (!strncmp(response.data, "HTTP/1.1 200 ", 13) || !strncmp(response.data, "HTTP/1.0 200 ", 13));
    char *start = ok ? strstr(response.data, "\r\n\r\n") : NULL;
    if (start)
        bytes(body, start + 4, response.length - (size_t)(start + 4 - response.data));
    else
        ok = false;
    free(request.data);
    free(response.data);
    return ok;
}
static void serve_guest_backends(Distribution *d, Connection *client);

// Links to running containers and distributions, driven on the Windows thread
// pool: a relay for each published socket, which serves the socket's pipe and
// carries all its connections over one socket bridge, and a watcher for each
// running container, which long-polls its service manager. The link engine in
// ContainerCore/ContainerLink.inc does the protocol. Each pipe instance and each
// of a bridge's pipes completes its I/O on the thread pool, a wait notices the
// bridge's exit, and a timer wakes the engine. A relay's lock serializes its
// calls into the engine. Each connection, and each watcher, keeps Outer Shell
// running. Lock order: a relay's lock, then gate.
//
// The relays of a stopped container that Outer Shell manages sleep: their
// pipes accept connections, which wait while a wake job starts the container
// and waits for the sockets its service manager serves, and then reach them.
#define RELAY_SNIFF_LIMIT 8192
#define RELAY_WRITE_LIMIT (1024u * 1024u)
#define RELAY_LISTEN_RETRY_MS 15000
typedef struct RelayBridge RelayBridge;
typedef struct RelayClient RelayClient;
struct RelayClient {
    RelayClient *next;
    Relay *relay;
    HANDLE pipe;
    PTP_IO io;
    OVERLAPPED connecting, reading, writing;
    bool connect_pending, read_pending, write_pending, handling, serving;
    bool connected, registered, sniffing, closing;
    StringBuilder sending, sniff;
    unsigned char buffer[65536];
};
struct RelayBridge {
    RelayBridge *next;
    Relay *relay;
    Child child;
    PTP_IO input_io, output_io;
    OVERLAPPED reading, writing;
    bool read_pending, write_pending, handling, closing, draining;
    StringBuilder sending;
    unsigned char buffer[65536];
};
struct Relay {
    Endpoint *endpoint;
    Distribution *distribution;
    const char *socket;
    SRWLOCK lock;
    TP_CALLBACK_ENVIRON environment;
    PTP_CLEANUP_GROUP group;
    PTP_TIMER timer;
    PTP_WAIT exited;
    PTP_CALLBACK_INSTANCE instance;
    HANDLE drained;
    ContainerLink engine;
    RelayClient *clients, *listening;
    RelayBridge *bridges, *bridge;
    size_t objects;
    bool started, stopping, sniffs, system, watching, wake_requested;
    char *runtime_id;
};
static void relays_wanted(Distribution *d);

static void CALLBACK relay_client_io(PTP_CALLBACK_INSTANCE instance, void *context, void *overlapped,
                                     ULONG result, ULONG_PTR transferred, PTP_IO io);
static void CALLBACK relay_serve(PTP_CALLBACK_INSTANCE instance, void *context);
static bool bridge_spawn(Distribution *d, const char *socket, bool system, const char *runtime_id, Child *p);

static int64_t relay_now(void) {
    return (int64_t)GetTickCount64();
}
static uint64_t relay_handle(RelayClient *client) {
    return (uint64_t)(uintptr_t)client;
}
// A client or bridge was freed. The last one lets a stopping relay finish, once
// the callback that freed it returns.
static void relay_release(Relay *relay) {
    if (--relay->objects || !relay->stopping) return;
    if (relay->instance) SetEventWhenCallbackReturns(relay->instance, relay->drained);
    else SetEvent(relay->drained);
}
static void relay_client_settle(RelayClient *client) {
    if (!client->closing || client->connect_pending || client->read_pending || client->write_pending ||
        client->handling || client->serving)
        return;
    Relay *relay = client->relay;
    for (RelayClient **link = &relay->clients; *link; link = &(*link)->next)
        if (*link == client) {
            *link = client->next;
            break;
        }
    CloseThreadpoolIo(client->io);
    CloseHandle(client->pipe);
    free(client->sending.data);
    free(client->sniff.data);
    free(client);
    relay_release(relay);
}
// Closes a client, and frees it once its I/O and callbacks are done.
static void relay_client_close(RelayClient *client) {
    if (!client->closing) {
        Relay *relay = client->relay;
        client->closing = true;
        if (relay->listening == client) relay->listening = NULL;
        if (client->registered) container_link_client_closed(&relay->engine, relay_handle(client), relay_now());
        client->registered = false;
        if (client->connected) pipe_servers_hold(false);
        CancelIoEx(client->pipe, NULL);
    }
    relay_client_settle(client);
}
static void relay_client_read(RelayClient *client) {
    DWORD capacity = client->sniffing ? (DWORD)(RELAY_SNIFF_LIMIT - client->sniff.length) : sizeof(client->buffer);
    memset(&client->reading, 0, sizeof(client->reading));
    StartThreadpoolIo(client->io);
    if (!ReadFile(client->pipe, client->buffer, capacity, NULL, &client->reading) && GetLastError() != ERROR_IO_PENDING) {
        CancelThreadpoolIo(client->io);
        relay_client_close(client);
        return;
    }
    client->read_pending = true;
}
// Writes a copy of what the engine has for a client, since the engine's buffer
// may move while the write is pending.
static void relay_client_write(RelayClient *client, const char *data, size_t length) {
    client->sending.length = 0;
    bytes(&client->sending, data, length < RELAY_WRITE_LIMIT ? length : RELAY_WRITE_LIMIT);
    memset(&client->writing, 0, sizeof(client->writing));
    StartThreadpoolIo(client->io);
    if (!WriteFile(client->pipe, client->sending.data, (DWORD)client->sending.length, NULL, &client->writing) &&
        GetLastError() != ERROR_IO_PENDING) {
        CancelThreadpoolIo(client->io);
        relay_client_close(client);
        return;
    }
    client->write_pending = true;
}
static void relay_bridge_settle(RelayBridge *bridge) {
    if (!bridge->closing || bridge->read_pending || bridge->write_pending || bridge->handling) return;
    Relay *relay = bridge->relay;
    for (RelayBridge **link = &relay->bridges; *link; link = &(*link)->next)
        if (*link == bridge) {
            *link = bridge->next;
            break;
        }
    if (bridge->input_io) CloseThreadpoolIo(bridge->input_io);
    if (bridge->output_io) CloseThreadpoolIo(bridge->output_io);
    Child *child = &bridge->child;
    if (child->input.pipe) CloseHandle(child->input.pipe);
    if (child->output.pipe) CloseHandle(child->output.pipe);
    if (child->process) {
        if (WaitForSingleObject(child->process, 0) != WAIT_OBJECT_0) TerminateProcess(child->process, 1);
        CloseHandle(child->process);
    }
    if (child->cancel) CloseHandle(child->cancel);
    free(bridge->sending.data);
    free(bridge);
    relay_release(relay);
}
static void relay_bridge_close_input(RelayBridge *bridge) {
    if (!bridge->child.input.pipe) return;
    CloseHandle(bridge->child.input.pipe);
    bridge->child.input.pipe = NULL;
}
// Ends the bridge. GENTLY closes its input, which it reads as the end, and
// reads its output until it exits; otherwise its I/O is cancelled.
static void relay_bridge_end(RelayBridge *bridge, bool gently) {
    Relay *relay = bridge->relay;
    if (!bridge->closing) {
        bridge->closing = true;
        bridge->draining = gently;
        if (relay->bridge == bridge) {
            relay->bridge = NULL;
            SetThreadpoolWait(relay->exited, NULL, NULL);
            container_link_bridge_stopped(&relay->engine, relay_now());
        }
    }
    if (!gently) bridge->draining = false;
    if (bridge->write_pending && bridge->child.input.pipe) CancelIoEx(bridge->child.input.pipe, NULL);
    else if (bridge->draining) relay_bridge_close_input(bridge);
    if (!bridge->draining && bridge->child.output.pipe) CancelIoEx(bridge->child.output.pipe, NULL);
    relay_bridge_settle(bridge);
}
static void relay_bridge_read(RelayBridge *bridge) {
    memset(&bridge->reading, 0, sizeof(bridge->reading));
    StartThreadpoolIo(bridge->output_io);
    if (!ReadFile(bridge->child.output.pipe, bridge->buffer, sizeof(bridge->buffer), NULL, &bridge->reading) &&
        GetLastError() != ERROR_IO_PENDING) {
        CancelThreadpoolIo(bridge->output_io);
        relay_bridge_end(bridge, false);
        return;
    }
    bridge->read_pending = true;
}
static void relay_bridge_write(RelayBridge *bridge, const char *data, size_t length) {
    bridge->sending.length = 0;
    bytes(&bridge->sending, data, length < RELAY_WRITE_LIMIT ? length : RELAY_WRITE_LIMIT);
    memset(&bridge->writing, 0, sizeof(bridge->writing));
    StartThreadpoolIo(bridge->input_io);
    if (!WriteFile(bridge->child.input.pipe, bridge->sending.data, (DWORD)bridge->sending.length, NULL,
                   &bridge->writing) && GetLastError() != ERROR_IO_PENDING) {
        CancelThreadpoolIo(bridge->input_io);
        relay_bridge_end(bridge, false);
        return;
    }
    bridge->write_pending = true;
}
// A watcher whose container stopped ends until the container runs again.
static void relay_watch_end(Relay *relay) {
    if (!relay->watching) return;
    relay->watching = false;
    container_link_free(&relay->engine);
    container_link_init(&relay->engine, true);
    InterlockedExchange(&relay->distribution->watching, 0);
    pipe_servers_hold(false);
}
static void CALLBACK relay_bridge_io(PTP_CALLBACK_INSTANCE instance, void *context, void *overlapped,
                                     ULONG result, ULONG_PTR transferred, PTP_IO io);
static void relay_bridge_start(Relay *relay) {
    Distribution *d = relay->distribution;
    if (d->container) {
        EnterCriticalSection(&d->owner->gate);
        bool running = d->present && d->running && d->runtime_id && *d->runtime_id;
        if (running && (!relay->runtime_id || strcmp(relay->runtime_id, d->runtime_id))) {
            free(relay->runtime_id);
            relay->runtime_id = win_strdup(d->runtime_id);
        }
        LeaveCriticalSection(&d->owner->gate);
        if (!running) {
            container_link_bridge_stopped(&relay->engine, relay_now());
            if (!relay->endpoint) relay_watch_end(relay);
            return;
        }
    }
    RelayBridge *bridge = win_alloc(sizeof(*bridge));
    bridge->relay = relay;
    bridge->next = relay->bridges;
    relay->bridges = bridge;
    relay->objects++;
    bool ok = bridge_spawn(d, relay->socket, relay->system, relay->runtime_id, &bridge->child);
    if (ok) {
        bridge->output_io = CreateThreadpoolIo(bridge->child.output.pipe, relay_bridge_io, bridge, &relay->environment);
        bridge->input_io = CreateThreadpoolIo(bridge->child.input.pipe, relay_bridge_io, bridge, &relay->environment);
        ok = bridge->output_io && bridge->input_io;
    }
    if (!ok) {
        bridge->closing = true;
        container_link_bridge_stopped(&relay->engine, relay_now());
        relay_bridge_settle(bridge);
        return;
    }
    relay->bridge = bridge;
    SetThreadpoolWait(relay->exited, bridge->child.process, NULL);
    container_link_bridge_started(&relay->engine, relay_now());
    relay_bridge_read(bridge);
}
// Does what the engine asks for: runs or ends the bridge, writes to it and to
// the clients, reads from them, and closes them. Then sets the timer for the
// engine's next deadline.
static void relay_service(Relay *relay) {
    if (relay->stopping) return;
    ContainerLink *engine = &relay->engine;
    int64_t now = relay_now();
    Distribution *d = relay->distribution;
    if (relay->endpoint && d->container) {
        EnterCriticalSection(&d->owner->gate);
        bool sleeping = d->managed && d->present && (!d->running || d->waking);
        LeaveCriticalSection(&d->owner->gate);
        container_link_set_dormant(engine, sleeping, now);
        if (!sleeping) relay->wake_requested = false;
    }
    container_link_tick(engine, now);
    if (!relay->wake_requested && container_link_wants_wake(engine)) {
        relay->wake_requested = true;
        relays_wanted(d);
    }
    bool wanted = (relay->endpoint || relay->watching) && container_link_bridge_wanted(engine, now);
    if (relay->bridge && !wanted) relay_bridge_end(relay->bridge, true);
    else if (!relay->bridge && wanted) relay_bridge_start(relay);
    for (size_t i = container_link_stream_count(engine); i-- > 0;) {
        ContainerLinkClient state;
        if (!container_link_client_at(engine, i, &state)) continue;
        RelayClient *client = (RelayClient *)(uintptr_t)state.client;
        if (state.close || state.shutdown) {
            relay_client_close(client);
            continue;
        }
        if (state.output_length && !client->write_pending) relay_client_write(client, state.output, state.output_length);
        if (!client->closing && state.read && !client->read_pending) relay_client_read(client);
    }
    size_t length;
    const char *output = container_link_bridge_output(engine, &length);
    if (relay->bridge && length && !relay->bridge->write_pending) relay_bridge_write(relay->bridge, output, length);
    if (relay->distribution->container && !relay->endpoint && container_link_take_changed(engine)) {
        Wsl *w = relay->distribution->owner;
        InterlockedExchange(&w->watch_changed, 1);
        SetEvent(w->refresh);
    }
    int64_t wake = relay->endpoint || relay->watching ? container_link_wake_at(engine) : LINK_NEVER;
    if (relay->endpoint && !relay->listening && now + RELAY_LISTEN_RETRY_MS < wake) wake = now + RELAY_LISTEN_RETRY_MS;
    if (wake == LINK_NEVER) {
        SetThreadpoolTimer(relay->timer, NULL, 0, 0);
        return;
    }
    ULARGE_INTEGER due;
    due.QuadPart = (ULONGLONG)(-(wake > now ? (wake - now) * 10000 : 1));
    FILETIME time = {due.LowPart, due.HighPart};
    SetThreadpoolTimer(relay->timer, &time, 0, 0);
}
static void CALLBACK relay_bridge_io(PTP_CALLBACK_INSTANCE instance, void *context, void *overlapped,
                                     ULONG result, ULONG_PTR transferred, PTP_IO io) {
    (void)io;
    RelayBridge *bridge = context;
    Relay *relay = bridge->relay;
    AcquireSRWLockExclusive(&relay->lock);
    relay->instance = instance;
    bridge->handling = true;
    if (overlapped == &bridge->writing) {
        bridge->write_pending = false;
        if (bridge->draining) relay_bridge_close_input(bridge);
        else if (result != NO_ERROR || transferred != bridge->sending.length) relay_bridge_end(bridge, false);
        else if (!bridge->closing) container_link_bridge_wrote(&relay->engine, transferred);
    } else {
        bridge->read_pending = false;
        if (result != NO_ERROR || !transferred) {
            bridge->draining = false;
            relay_bridge_end(bridge, false);
        } else if (bridge->draining) {
            relay_bridge_read(bridge);
        } else if (!bridge->closing) {
            container_link_bridge_data(&relay->engine, (const char *)bridge->buffer, transferred, relay_now());
            relay_bridge_read(bridge);
        }
    }
    bridge->handling = false;
    relay_bridge_settle(bridge);
    relay_service(relay);
    relay->instance = NULL;
    ReleaseSRWLockExclusive(&relay->lock);
}
static void CALLBACK relay_exited(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WAIT wait, TP_WAIT_RESULT result) {
    (void)wait;
    (void)result;
    Relay *relay = context;
    AcquireSRWLockExclusive(&relay->lock);
    relay->instance = instance;
    if (relay->bridge && WaitForSingleObject(relay->bridge->child.process, 0) == WAIT_OBJECT_0)
        relay_bridge_end(relay->bridge, false);
    relay_service(relay);
    relay->instance = NULL;
    ReleaseSRWLockExclusive(&relay->lock);
}
static void CALLBACK relay_tick(PTP_CALLBACK_INSTANCE instance, void *context, PTP_TIMER timer);
// A client connected to the pipe.
static void relay_accepted(RelayClient *client) {
    Relay *relay = client->relay;
    Endpoint *endpoint = relay->endpoint;
    Distribution *d = relay->distribution;
    client->connected = true;
    pipe_servers_hold(true);
    EnterCriticalSection(&d->owner->gate);
    bool enabled = endpoint->enabled && d->present && (!d->container || d->running || d->managed);
    relay->system = endpoint->system;
    LeaveCriticalSection(&d->owner->gate);
    if (!enabled) {
        relay_client_close(client);
    } else if (relay->sniffs) {
        client->sniffing = true;
        relay_client_read(client);
    } else {
        client->registered = container_link_client_connected(&relay->engine, relay_handle(client), relay_now());
        if (!client->registered) relay_client_close(client);
    }
}
// A connection to a distribution's Outer Shell sent its first line. Outer Shell
// answers a request for the distribution's apps itself, and relays the rest.
static void relay_sniffed(RelayClient *client) {
    static const char target[] = "GET /api/backends";
    size_t n = sizeof(target) - 1, length = client->sniff.length;
    const char *data = client->sniff.data;
    if (!memchr(data, '\n', length) && length < RELAY_SNIFF_LIMIT) {
        relay_client_read(client);
        return;
    }
    client->sniffing = false;
    Relay *relay = client->relay;
    if (length > n && !memcmp(data, target, n) && (data[n] == ' ' || data[n] == '?')) {
        client->serving = TrySubmitThreadpoolCallback(relay_serve, client, &relay->environment) != 0;
        if (!client->serving) relay_client_close(client);
        return;
    }
    client->registered = container_link_client_connected(&relay->engine, relay_handle(client), relay_now());
    if (client->registered) container_link_client_data(&relay->engine, relay_handle(client), data, length);
    else relay_client_close(client);
}
// Makes a pipe instance wait for the next connection, unless one already does.
static void relay_listen(Relay *relay) {
    for (int attempt = 0; attempt < 64 && relay->endpoint && !relay->listening && !relay->stopping; attempt++) {
        HANDLE pipe = pipe_instance(relay->endpoint->pipe, !relay->started);
        if (pipe == INVALID_HANDLE_VALUE) return;
        RelayClient *client = win_alloc(sizeof(*client));
        client->relay = relay;
        client->pipe = pipe;
        client->io = CreateThreadpoolIo(pipe, relay_client_io, client, &relay->environment);
        if (!client->io) {
            CloseHandle(pipe);
            free(client);
            return;
        }
        relay->started = true;
        client->next = relay->clients;
        relay->clients = client;
        relay->objects++;
        StartThreadpoolIo(client->io);
        if (ConnectNamedPipe(pipe, &client->connecting) || GetLastError() == ERROR_IO_PENDING) {
            client->connect_pending = true;
            relay->listening = client;
        } else {
            DWORD error = GetLastError();
            CancelThreadpoolIo(client->io);
            if (error == ERROR_PIPE_CONNECTED) relay_accepted(client);
            else relay_client_close(client);
        }
    }
}
static void CALLBACK relay_client_io(PTP_CALLBACK_INSTANCE instance, void *context, void *overlapped,
                                     ULONG result, ULONG_PTR transferred, PTP_IO io) {
    (void)io;
    RelayClient *client = context;
    Relay *relay = client->relay;
    AcquireSRWLockExclusive(&relay->lock);
    relay->instance = instance;
    client->handling = true;
    if (overlapped == &client->connecting) {
        client->connect_pending = false;
        if (relay->listening == client) relay->listening = NULL;
        relay_listen(relay);
        if (result == NO_ERROR && !client->closing) relay_accepted(client);
        else relay_client_close(client);
    } else if (overlapped == &client->writing) {
        client->write_pending = false;
        if (result != NO_ERROR || transferred != client->sending.length) relay_client_close(client);
        else if (client->registered) container_link_client_wrote(&relay->engine, relay_handle(client), transferred);
    } else {
        client->read_pending = false;
        if (result != NO_ERROR || !transferred) {
            relay_client_close(client);
        } else if (client->sniffing) {
            bytes(&client->sniff, client->buffer, transferred);
            relay_sniffed(client);
        } else if (client->registered) {
            container_link_client_data(&relay->engine, relay_handle(client), (const char *)client->buffer, transferred);
        }
    }
    client->handling = false;
    relay_client_settle(client);
    relay_service(relay);
    relay->instance = NULL;
    ReleaseSRWLockExclusive(&relay->lock);
}
// Answers a request for a distribution's apps, which may take a while.
static void CALLBACK relay_serve(PTP_CALLBACK_INSTANCE instance, void *context) {
    RelayClient *client = context;
    Relay *relay = client->relay;
    Distribution *d = relay->distribution;
    Connection connection = {.pipe = client->pipe, .stop = d->owner->stop, .length = client->sniff.length};
    memcpy(connection.buffer, client->sniff.data, client->sniff.length);
    serve_guest_backends(d, &connection);
    AcquireSRWLockExclusive(&relay->lock);
    relay->instance = instance;
    client->serving = false;
    relay_client_close(client);
    relay->instance = NULL;
    ReleaseSRWLockExclusive(&relay->lock);
}
static void CALLBACK relay_tick(PTP_CALLBACK_INSTANCE instance, void *context, PTP_TIMER timer) {
    (void)timer;
    Relay *relay = context;
    AcquireSRWLockExclusive(&relay->lock);
    relay->instance = instance;
    relay_listen(relay);
    relay_service(relay);
    relay->instance = NULL;
    ReleaseSRWLockExclusive(&relay->lock);
}
// Ends a relay or watcher: its clients, its bridges and its callbacks.
static void relay_stop(Relay *relay) {
    if (!relay) return;
    if (relay->timer) {
        SetThreadpoolTimer(relay->timer, NULL, 0, 0);
        WaitForThreadpoolTimerCallbacks(relay->timer, TRUE);
    }
    AcquireSRWLockExclusive(&relay->lock);
    relay->stopping = true;
    for (RelayClient *client = relay->clients, *next; client; client = next) {
        next = client->next;
        relay_client_close(client);
    }
    for (RelayBridge *bridge = relay->bridges, *next; bridge; bridge = next) {
        next = bridge->next;
        relay_bridge_end(bridge, false);
    }
    relay_watch_end(relay);
    bool drained = !relay->objects;
    ReleaseSRWLockExclusive(&relay->lock);
    if (!drained) WaitForSingleObject(relay->drained, INFINITE);
    if (relay->exited) {
        SetThreadpoolWait(relay->exited, NULL, NULL);
        WaitForThreadpoolWaitCallbacks(relay->exited, TRUE);
    }
    if (relay->group) {
        CloseThreadpoolCleanupGroupMembers(relay->group, FALSE, NULL);
        CloseThreadpoolCleanupGroup(relay->group);
    }
    DestroyThreadpoolEnvironment(&relay->environment);
    if (relay->drained) CloseHandle(relay->drained);
    container_link_free(&relay->engine);
    free(relay->runtime_id);
    free(relay);
}
// A relay for ENDPOINT, or, without one, the watcher of a container.
static Relay *relay_create(Distribution *d, Endpoint *endpoint) {
    Relay *relay = win_alloc(sizeof(*relay));
    relay->endpoint = endpoint;
    relay->distribution = d;
    relay->socket = endpoint ? endpoint->socket : container_link_api_socket;
    relay->system = endpoint ? endpoint->system : true;
    container_link_init(&relay->engine, !endpoint);
    InitializeSRWLock(&relay->lock);
    InitializeThreadpoolEnvironment(&relay->environment);
    if (endpoint && !d->container) {
        char shell_socket[160];
        snprintf(shell_socket, sizeof(shell_socket),
                 d->uid ? "/run/user/%lu/org.outershell.OuterShell" : "/run/org.outershell.OuterShell", d->uid);
        relay->sniffs = !strcmp(endpoint->socket, shell_socket);
    }
    relay->drained = CreateEventW(NULL, TRUE, FALSE, NULL);
    relay->group = CreateThreadpoolCleanupGroup();
    if (relay->group) SetThreadpoolCallbackCleanupGroup(&relay->environment, relay->group, NULL);
    if (relay->group && relay->drained) {
        relay->timer = CreateThreadpoolTimer(relay_tick, relay, &relay->environment);
        relay->exited = CreateThreadpoolWait(relay_exited, relay, &relay->environment);
    }
    if (!relay->timer || !relay->exited) {
        relay_stop(relay);
        return NULL;
    }
    return relay;
}
// Starts the relay of ENDPOINT, which serves its pipe.
static Relay *relay_start(Endpoint *endpoint) {
    Relay *relay = relay_create(endpoint->distribution, endpoint);
    if (!relay) return NULL;
    AcquireSRWLockExclusive(&relay->lock);
    relay_listen(relay);
    bool started = relay->started;
    relay_service(relay);
    ReleaseSRWLockExclusive(&relay->lock);
    if (!started) {
        relay_stop(relay);
        return NULL;
    }
    return relay;
}
static Endpoint *publish(Distribution *d, const char *socket, bool system) {
    Wsl *w = d->owner;
    for (Endpoint *e = w->endpoints; e; e = e->next)
        if (e->distribution == d && !strcmp(e->socket, socket)) {
            e->enabled = true;
            e->system = system;
            return e;
        }
    if (w->endpoint_count >= 256 || socket[0] != '/' || strlen(socket) >= 108)
        return NULL;
    char app[80];
    if (!container_relay_pipe_name(d->container == RUNTIME_DOCKER ? "docker" : d->container ? "wslc" : "wsl", d->id,
                                   &d->uid, sizeof(d->uid), socket, app, sizeof(app)))
        return NULL;
    Endpoint *e = win_alloc(sizeof(*e));
    e->distribution = d;
    e->socket = win_strdup(socket);
    e->system = system;
    e->pipe = win_pipe(app);
    const char *paths[] = {e->pipe};
    StringBuilder task = {0};
    char *sid = win_sid();
    append(&task, "\\OuterShell-");
    if (sid) append(&task, sid);
    bool registered = w->inspect || (e->pipe && sid &&
        win_allow_pipes(paths, 1) && win_set_pipe_activation(e->pipe, task.data));
    free(sid);
    free(task.data);
    if (registered && !w->inspect) {
        e->relay = relay_start(e);
        registered = e->relay != NULL;
    }
    if (!e->pipe || !registered) {
        free(e->socket);
        free(e->pipe);
        free(e);
        return NULL;
    }
    e->enabled = true;
    e->next = w->endpoints;
    w->endpoints = e;
    w->endpoint_count++;
    return e;
}
static StringBuilder reference(StringBuilder parent, size_t offset) {
    if (offset > parent.length || parent.length - offset < 8)
        return (StringBuilder){0};
    size_t start = read_uint32_le((unsigned char *)parent.data + offset);
    size_t length = read_uint32_le((unsigned char *)parent.data + offset + 4);
    if (start > parent.length || length > parent.length - start)
        return (StringBuilder){0};
    return (StringBuilder){parent.data + start, length, 0};
}
static char *string_reference(StringBuilder parent, size_t offset) {
    StringBuilder ref = reference(parent, offset);
    if (!ref.data || memchr(ref.data, 0, ref.length))
        return win_strdup("");
    char *text = win_alloc(ref.length + 1);
    memcpy(text, ref.data, ref.length);
    return text;
}
static StringBuilder copy_payload(StringBuilder source) {
    StringBuilder copy = payload(source.length);
    if (source.length)
        memcpy(copy.data, source.data, source.length);
    return copy;
}
static bool publish_external_endpoint(Endpoint *endpoint, const char *service, const char *frontend) {
    if (endpoint->assigned_container && !strcmp(endpoint->assigned_container, endpoint->distribution->runtime_id)) return true;
    Distribution *d = endpoint->distribution;
    const char *command[] = {"/usr/local/bin/outerctl", "app", "upsert", "--backend", service, "--frontend-id", frontend,
                             "--external-socket-path", endpoint->pipe, NULL};
    ContainerArguments args = {0};
    StringBuilder output = {0};
    bool ok = container_exec_arguments(d->runtime_id, command, &args) &&
              capture_runtime(d->owner, (const char *const *)args.values, &output, d->container);
    if (ok) {
        free(endpoint->assigned_container);
        endpoint->assigned_container = win_strdup(d->runtime_id);
    }
    else fprintf(stderr, "Could not publish external endpoint for %s: %.*s\n", service, (int)output.length, output.data ? output.data : "");
    container_arguments_free(&args);
    free(output.data);
    return ok;
}

static bool rewrite_backends(Distribution *d, StringBuilder *response) {
    if (response->length < 12)
        return false;
    uint32_t count = read_uint32_le((unsigned char *)response->data + 8);
    if (count > 256 || response->length < 12 + (size_t)count * 8)
        return false;
    StringBuilder result = copy_payload(*response);
    EnterCriticalSection(&d->owner->gate);
    for (uint32_t i = 0; i < count; i++) {
        StringBuilder source = reference(*response, 12 + i * 8);
        if (source.length < 84)
            continue;
        StringBuilder backend = copy_payload(source), apps = reference(source, 68);
        uint32_t n = apps.length >= 4 ? read_uint32_le((unsigned char *)apps.data) : 0;
        if (n > 256 || apps.length < 4 + (size_t)n * 8) {
            free(backend.data);
            continue;
        }
        char *scope = string_reference(source, 32);
        bool system = !strcmp(scope, "system");
        free(scope);
        StringBuilder updated = copy_payload(apps);
        for (uint32_t j = 0; j < n; j++) {
            StringBuilder original = reference(apps, 4 + j * 8);
            if (original.length < 64)
                continue;
            char *socket = string_reference(original, 16);
            Endpoint *endpoint = socket[0] == '/' ? publish(d, socket, system) : NULL;
            if (endpoint) {
                StringBuilder app = copy_payload(original);
                char *url = string_reference(original, 8);
                if (!strncmp(url, socket, strlen(socket)))
                    payload_text(&app, 8, url[strlen(socket)] ? url + strlen(socket) : "/");
                payload_text(&app, 16, endpoint->pipe);
                payload_data(&updated, 4 + j * 8, app.data, app.length);
                free(app.data);
                free(url);
            }
            free(socket);
        }
        payload_data(&backend, 68, updated.data, updated.length);
        payload_data(&result, 12 + i * 8, backend.data, backend.length);
        free(updated.data);
        free(backend.data);
    }
    LeaveCriticalSection(&d->owner->gate);
    free(response->data);
    *response = result;
    return true;
}
// Sends a request to the service manager of Outer Shell's support in a container.
// Collects a service manager reply until it is complete.
static bool container_ui_collect(void *context, const char *data, size_t length) {
    StringBuilder *reply = context;
    bytes(reply, data, length);
    size_t expected = container_service_reply_length(reply->data, reply->length);
    return !expected || (expected != SIZE_MAX && reply->length < expected);
}
// Sends a request to the service manager of Outer Shell's support in a container,
// and returns its reply's status and body.
static bool container_ui_request(Distribution *d, uint16_t route, const char *query, const char *form, uint32_t *status,
                                 StringBuilder *body) {
    StringBuilder message = container_service_message(route, query, form), reply = {0};
    const char *value = NULL;
    size_t value_length = 0;
    bool ok = message.data &&
              bridge_exchange(d, container_link_api_socket, true, message.data, message.length, container_ui_collect, &reply) &&
              container_service_reply(reply.data, reply.length, status, &value, &value_length);
    if (ok) bytes(body, value, value_length);
    free(message.data);
    free(reply.data);
    return ok;
}
static bool container_ui(Distribution *d, uint16_t route, const char *form, StringBuilder *body) {
    uint32_t status = 0;
    StringBuilder reply = {0};
    bool ok = container_ui_request(d, route, "", form, &status, &reply) && status == 200;
    if (ok) bytes(body, reply.data, reply.length);
    free(reply.data);
    return ok;
}

// Starts a watcher for each running container that has none. A watcher whose
// container stopped has ended, so it can start again.
static void container_watch_running(Wsl *w) {
    Distribution *starting[256];
    size_t count = 0;
    EnterCriticalSection(&w->gate);
    for (Distribution *d = w->distributions; d && count < 256; d = d->next)
        if (d->container && d->present && d->running && !InterlockedCompareExchange(&d->watching, 0, 0))
            starting[count++] = d;
    LeaveCriticalSection(&w->gate);
    for (size_t i = 0; i < count; i++) {
        Distribution *d = starting[i];
        if (!d->watch) d->watch = relay_create(d, NULL);
        Relay *relay = d->watch;
        if (!relay) continue;
        AcquireSRWLockExclusive(&relay->lock);
        if (!relay->watching) {
            relay->watching = true;
            InterlockedExchange(&d->watching, 1);
            pipe_servers_hold(true);
            relay_service(relay);
        }
        ReleaseSRWLockExclusive(&relay->lock);
    }
}

// Starts, stops, or restarts an app of a WSL distribution through systemd.
static bool control_app(Distribution *d, const char *service, const char *verb, bool system) {
    StringBuilder response = {0};
    if (!guest_http(d, "GET", "/api/backends", &response) || response.length < 12) {
        free(response.data);
        return false;
    }
    uint32_t count = read_uint32_le((unsigned char *)response.data + 8);
    char *unit = NULL;
    if (count <= 256 && response.length >= 12 + (size_t)count * 8) {
        for (uint32_t i = 0; i < count; i++) {
            StringBuilder backend = reference(response, 12 + i * 8);
            char *id = string_reference(backend, 0), *scope = string_reference(backend, 32);
            bool match = !strcmp(id, service) && !strcmp(scope, system ? "system" : "user");
            free(id);
            free(scope);
            if (match) {
                unit = string_reference(backend, 16);
                break;
            }
        }
    }
    free(response.data);
    if (!unit)
        return false;
    size_t length = strlen(unit);
    bool valid = length > 8 && length < 256 && !strcmp(unit + length - 8, ".service");
    for (const char *p = unit; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-' && *p != '_')
            valid = false;
    bool ok = false;
    if (valid) {
        char socket[256];
        snprintf(socket, sizeof(socket), "%.*s.socket", (int)(length - 8), unit);
        const char *args[14] = {"--distribution", d->name};
        size_t count = 2;
        if (system) {
            args[count++] = "--user";
            args[count++] = "root";
        }
        args[count++] = "--exec";
        args[count++] = "/usr/bin/systemctl";
        args[count++] = system ? "--system" : "--user";
        args[count++] = verb;
        args[count++] = unit;
        if (!strcmp(verb, "start"))
            args[count] = socket;
        StringBuilder output = {0};
        ok = capture(d->owner, args, &output);
        if (!ok && !strcmp(verb, "start")) {
            args[count] = NULL;
            output.length = 0;
            ok = capture(d->owner, args, &output);
        }
        free(output.data);
    }
    free(unit);
    return ok;
}

// Answers a request for a distribution's apps with their addresses on Windows.
static void serve_guest_backends(Distribution *d, Connection *client) {
    HttpRequest request = {0};
    if (http_read(client, &request) && http_authorize(client, &request)) {
        StringBuilder body = {0};
        if (guest_http(d, "GET", "/api/backends", &body) && rewrite_backends(d, &body))
            http_send(client, &request, 200, "application/octet-stream", body.data, body.length);
        else
            http_text(client, &request, 502, "The WSL app registry is unavailable.");
        free(body.data);
    }
    http_free(&request);
}
#include "ContainerValue.inc"

static OrwvValue *app_list(Distribution *d) {
    StringBuilder response = {0};
    if (!(d->container ? container_ui(d, 1, "", &response) : guest_http(d, "GET", "/api/backends", &response)) || response.length < 12 ||
        reference(response, 0).length) {
        free(response.data);
        return NULL;
    }
    uint32_t count = read_uint32_le((unsigned char *)response.data + 8);
    if (count > 256 || response.length < 12 + (size_t)count * 8) {
        free(response.data);
        return NULL;
    }
    EnterCriticalSection(&d->owner->gate);
    for (Endpoint *e = d->owner->endpoints; e; e = e->next)
        if (e->distribution == d)
            e->enabled = false;
    StringBuilder names = {0};
    OrwvValue *list = orwv_array();
    for (uint32_t i = 0; i < count; i++) {
        StringBuilder backend = reference(response, 12 + i * 8);
        if (backend.length < 84)
            continue;
        char *scope = string_reference(backend, 32);
        bool system = !strcmp(scope, "system");
        free(scope);
        char *status = string_reference(backend, 40);
        bool connectable = !strcmp(status, "running") || !strcmp(status, "available");
        free(status);
        char *service = string_reference(backend, 0);
        StringBuilder apps = reference(backend, 68);
        uint32_t n = apps.length >= 4 ? read_uint32_le((unsigned char *)apps.data) : 0;
        if (n > 256 || apps.length < 4 + (size_t)n * 8)
            n = 0;
        for (uint32_t j = 0; j < n; j++) {
            StringBuilder app = reference(apps, 4 + j * 8);
            if (app.length < 64)
                continue;
            char *socket = string_reference(app, 16), *name = string_reference(app, 0),
                 *url = string_reference(app, 8), *id = string_reference(app, 52);
            Endpoint *endpoint = socket[0] == '/' ? publish(d, socket, system) : NULL;
            if (endpoint) {
                if (d->container) publish_external_endpoint(endpoint, service, id);
                if (connectable)
                    endpoint_name_append(&names, "pipe", endpoint->pipe, 0, d->name,
                                         name);
                uint32_t flags = read_uint32_le((unsigned char *)app.data + 60);
                OrwvValue *value = orwv_dictionary();
                container_set_text(value, "serviceID", service);
                container_set_text(value, "frontendID", id);
                container_set_text(value, "displayName", name);
                container_set_text(value, "socketPath", socket);
                container_set_text(value, "externalSocketPath", endpoint->pipe);
                container_set_text(value, "url", url);
                container_set_text(value, "userName", system ? "root" : d->user);
                container_set_text(value, "serviceScope", system ? "system" : "user");
                StringBuilder icon = reference(app, 32), discovered = {0};
                if (!icon.length && icons_endpoint(endpoint->pipe, NULL, 0, &discovered)) icon = discovered;
                if (icon.length && icon.length <= 512 * 1024 && !(flags & 2))
                    container_set(value, "iconData", orwv_data(icon.data, icon.length));
                free(discovered.data);
                container_set_text(value, "iconPath", "");
                container_set_number(value, "publishedPort", 0);
                container_set_flag(value, "isRunning", flags & 1);
                orwv_array_append(list, value);
            }
            free(socket);
            free(name);
            free(url);
            free(id);
        }
        free(service);
    }
    free(d->endpoint_names.data);
    d->endpoint_names = names;
    LeaveCriticalSection(&d->owner->gate);
    free(response.data);
    return list;
}
static char *registry_string(HKEY key, const wchar_t *name) {
    DWORD bytes_count = 0;
    if (RegGetValueW(key, NULL, name, RRF_RT_REG_SZ, NULL, NULL, &bytes_count) != ERROR_SUCCESS ||
        bytes_count > 65536)
        return NULL;
    wchar_t *wide = win_alloc(bytes_count + sizeof(wchar_t));
    char *value = NULL;
    if (RegGetValueW(key, NULL, name, RRF_RT_REG_SZ, NULL, wide, &bytes_count) == ERROR_SUCCESS)
        value = win_utf8(wide);
    free(wide);
    return value;
}
static bool contains_line(const char *list, const char *name) {
    size_t length = strlen(name);
    for (const char *p = list; p && *p;) {
        const char *end = strpbrk(p, "\r\n");
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == length && !memcmp(p, name, n))
            return true;
        if (!end)
            break;
        p = end + 1;
    }
    return false;
}
#include "WslContainers.inc"
#include "ContainerTransfer.inc"
#include "ContainerStorage.inc"
#include "ContainerPlatform.inc"

// Starts a container for clients of its sleeping relays, waits for at most 15
// seconds until the sockets its service manager serves exist, and then wakes
// the relays, or, if it could not start, closes the clients.
static void wake_container(void *argument) {
    Distribution *d = argument;
    Wsl *w = d->owner;
    ContainerRequest request = {.operation = "start", .has_workspace = true};
    snprintf(request.workspace, sizeof(request.workspace), "%s", d->id);
    OrwvValue *result = orwv_dictionary();
    ContainerError error = {0};
    bool handled = false;
    EnterCriticalSection(&w->commands);
    bool ok = container_operate(w->platform, &request, result, &error, &handled) && handled;
    LeaveCriticalSection(&w->commands);
    if (!ok) fprintf(stderr, "Could not start container %s for a connection: %s\n", d->id, error.text.data ? error.text.data : "");
    orwv_free(result);
    free(error.text.data);
    static const char wait[] = "i=0; while [ $i -lt 60 ]; do ready=1; for socket; do [ -S \"$socket\" ] || ready=0; done; "
                               "[ $ready = 1 ] && exit 0; sleep 0.25; i=$((i + 1)); done";
    const char *command[64] = {"/bin/sh", "-c", wait, "sh"};
    size_t count = 4;
    char *sockets[60] = {0}, *runtime_id = NULL;
    EnterCriticalSection(&w->gate);
    ok = ok && d->present && d->running && d->runtime_id && *d->runtime_id;
    if (ok) runtime_id = win_strdup(d->runtime_id);
    for (Endpoint *e = w->endpoints; ok && e && count < 63; e = e->next)
        if (e->distribution == d && !strncmp(e->socket, "/run/user/0/outershell/", 23)) {
            sockets[count - 4] = win_strdup(e->socket);
            command[count] = sockets[count - 4];
            count++;
        }
    LeaveCriticalSection(&w->gate);
    command[count] = NULL;
    if (ok && count > 4) {
        ContainerArguments args = {0};
        StringBuilder output = {0};
        if (container_exec_arguments(runtime_id, command, &args))
            capture_runtime(w, (const char *const *)args.values, &output, d->container);
        container_arguments_free(&args);
        free(output.data);
    }
    for (size_t i = 0; i < count - 4; i++) free(sockets[i]);
    free(runtime_id);
    Relay *relays[256];
    size_t relay_count = 0;
    EnterCriticalSection(&w->gate);
    d->waking = false;
    for (Endpoint *e = w->endpoints; e && relay_count < 256; e = e->next)
        if (e->distribution == d && e->relay) relays[relay_count++] = e->relay;
    LeaveCriticalSection(&w->gate);
    for (size_t i = 0; i < relay_count; i++) {
        Relay *relay = relays[i];
        AcquireSRWLockExclusive(&relay->lock);
        if (!ok) container_link_wake_failed(&relay->engine);
        relay->wake_requested = false;
        relay_service(relay);
        ReleaseSRWLockExclusive(&relay->lock);
    }
}

static void relays_wanted(Distribution *d) {
    Wsl *w = d->owner;
    EnterCriticalSection(&w->gate);
    bool start = !d->waking && d->managed && d->present;
    if (start) d->waking = true;
    LeaveCriticalSection(&w->gate);
    if (!start || windows_platform_background(w, wake_container, d)) return;
    EnterCriticalSection(&w->gate);
    d->waking = false;
    LeaveCriticalSection(&w->gate);
}

static void discover_impl(Wsl *w) {
    StringBuilder running = {0};
    const char *args[] = {"--list", "--running", "--quiet", NULL};
    if (!capture(w, args, &running)) {
        fprintf(stderr, "WSL list failed: %lu (%zu bytes)\n", GetLastError(), running.length);
        free(running.data);
        running = (StringBuilder){0};
    }
    char *running_names;
    if (running.length >= 2 && running.data[1] == 0) {
        bytes(&running, "\0\0", 2);
        running_names = win_utf8((wchar_t *)running.data);
    } else
        running_names = win_strdup(running.data ? running.data : "");
    free(running.data);
    if (!running_names)
        return;
    HKEY root = NULL;
    LSTATUS registry_status =
        RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", 0,
                      KEY_READ, &root);
    if (registry_status != ERROR_SUCCESS && registry_status != ERROR_FILE_NOT_FOUND) {
        free(running_names);
        return;
    }
    EnterCriticalSection(&w->gate);
    for (Distribution *d = w->distributions; d; d = d->next)
        if (!d->container)
            d->present = false;
    LeaveCriticalSection(&w->gate);
    for (DWORD index = 0; root && index < 64; index++) {
        wchar_t key_name[80];
        DWORD length = 80;
        if (RegEnumKeyExW(root, index, key_name, &length, NULL, NULL, NULL, NULL) != ERROR_SUCCESS)
            break;
        HKEY key;
        if (RegOpenKeyExW(root, key_name, 0, KEY_READ, &key) != ERROR_SUCCESS)
            continue;
        char *name = registry_string(key, L"DistributionName"), *id = win_utf8(key_name);
        DWORD uid = 0, size = sizeof(uid);
        bool valid = name && strncmp(name, "docker-desktop", 14) && id && strlen(id) == 38 && id[0] == '{' && id[37] == '}' &&
                     RegGetValueW(key, NULL, L"DefaultUid", RRF_RT_REG_DWORD, NULL, &uid, &size) ==
                         ERROR_SUCCESS;
        RegCloseKey(key);
        if (!valid) {
            free(name);
            free(id);
            continue;
        }
        id[37] = 0;
        memmove(id, id + 1, 37);
        EnterCriticalSection(&w->gate);
        Distribution *d;
        for (d = w->distributions; d; d = d->next)
            if (!strcmp(d->id, id) && !strcmp(d->name, name) && d->uid == uid)
                break;
        if (!d) {
            d = win_alloc(sizeof(*d));
            d->owner = w;
            d->id = win_strdup(id);
            d->name = win_strdup(name);
            d->user = win_strdup("workspace");
            d->uid = uid;
            d->next = w->distributions;
            w->distributions = d;
        }
        d->present = true;
        d->running = contains_line(running_names, name);
        LeaveCriticalSection(&w->gate);
        if (d->running) {
            StringBuilder user = {0};
            const char *identity[] = {"--distribution", d->name, "--exec",
                                      "/usr/bin/id",    "-un",   NULL};
            if (capture(w, identity, &user) && user.length) {
                user.data[strcspn(user.data, "\r\n")] = 0;
                free(d->user);
                d->user = win_strdup(user.data);
            }
            free(user.data);
            OrwvValue *apps = app_list(d);
            if (apps) {
                EnterCriticalSection(&w->gate);
                orwv_free(d->apps);
                d->apps = apps;
                LeaveCriticalSection(&w->gate);
            }
        }
        free(name);
        free(id);
    }
    if (root)
        RegCloseKey(root);
    free(running_names);
    discover_containers(w, RUNTIME_WSLC);
    discover_containers(w, RUNTIME_DOCKER);
    container_watch_running(w);
    publish_snapshot(w);
}
static OrwvValue *distribution_snapshot(Distribution *d) {
    OrwvValue *snapshot = orwv_dictionary();
    container_set_text(snapshot, "id", d->id);
    container_set_text(snapshot, "name", d->name);
    container_set_text(snapshot, "userName", d->user);
    container_set_text(snapshot, "state", d->running ? "running" : "stopped");
    container_set_text(snapshot, "runtimeKind", "wsl");
    container_set_text(snapshot, "managementKind", "attached");
    container_set_flag(snapshot, "ownsContainer", false);
    container_set_number(snapshot, "cpus", 0);
    container_set_number(snapshot, "memoryInMB", 0);
    container_set_text(snapshot, "shellCommand", "");
    container_set(snapshot, "runtime", container_runtime_description("wsl", "WSL", "wsl"));
    OrwvValue *capabilities = orwv_dictionary();
    container_set_flag(capabilities, "supportsApps", true);
    container_set(snapshot, "capabilities", capabilities);
    container_set(snapshot, "outerShellSupport", container_support(
        d->apps ? "available" : "unknown",
        d->apps ? "" : d->running ? "Outer Shell support is not responding in this distribution."
                                  : "Start this distribution to discover its apps."));
    container_set(snapshot, "apps", d->apps ? container_copy(d->apps) : orwv_array());
    container_set(snapshot, "commands", orwv_array());
    container_set(snapshot, "mounts", orwv_array());
    container_set(snapshot, "persistentData", orwv_array());
    return snapshot;
}
// The names of a stopped container's apps that a connection starts: those whose
// sockets its service manager serves, at pipes that sleep until a connection
// starts the container. Call with gate held.
static void sleeping_endpoint_names(Distribution *d, StringBuilder *names) {
    if (!d->container || !d->managed || d->running) return;
    for (size_t i = 0; i < orwv_count(d->apps); i++) {
        const OrwvValue *app = orwv_array_at(d->apps, i);
        char *socket = container_string(app, "socketPath"), *pipe = container_string(app, "externalSocketPath");
        char *name = container_string(app, "displayName");
        bool served = false;
        for (Endpoint *e = d->owner->endpoints; e && !served; e = e->next)
            served = e->distribution == d && e->enabled && e->relay && pipe && !_stricmp(e->pipe, pipe);
        if (served && socket && !strncmp(socket, "/run/user/0/outershell/", 23) && name && *name)
            endpoint_name_append(names, "pipe", pipe, 0, d->name, name);
        free(socket); free(pipe); free(name);
    }
}
static void publish_snapshot(Wsl *w) {
    StringBuilder encoded = {0}, names = {0};
    append(&names, "outerssh-endpoints-v2\n");
    OrwvValue *snapshot = orwv_dictionary(), *providers = orwv_array(), *workspaces = orwv_array();
    container_set_text(snapshot, "hostPlatform", "windows");
    orwv_array_append(providers, container_provider(w, RUNTIME_WSLC));
    orwv_array_append(providers, container_provider(w, RUNTIME_DOCKER));
    EnterCriticalSection(&w->gate);
    for (Distribution *d = w->distributions; d; d = d->next) {
        if (!d->present)
            continue;
        if (d->running && d->endpoint_names.data) bytes(&names, d->endpoint_names.data, d->endpoint_names.length);
        sleeping_endpoint_names(d, &names);
        orwv_array_append(workspaces, d->container ? container_snapshot(d) : distribution_snapshot(d));
    }
    container_set(snapshot, "providers", providers);
    container_set(snapshot, "workspaces", workspaces);
    if (!container_value_encode(snapshot, &encoded)) {
        fprintf(stderr, "Could not encode the container snapshot.\n");
    } else if (!w->snapshot.data || w->snapshot.length != encoded.length ||
               memcmp(w->snapshot.data, encoded.data, encoded.length)) {
        free(w->snapshot.data);
        w->snapshot = encoded;
        encoded = (StringBuilder){0};
        w->version++;
    }
    WakeAllConditionVariable(&w->ready);
    LeaveCriticalSection(&w->gate);
    orwv_free(snapshot);
    free(encoded.data);
    if (!win_publish_endpoint_names("outershell-containers", &names))
        fprintf(stderr, "Could not publish container endpoint names.\n");
    free(names.data);
}
static void discover(Wsl *w) {
    EnterCriticalSection(&w->commands);
    discover_impl(w);
    LeaveCriticalSection(&w->commands);
}
static DWORD WINAPI discovery_thread(void *context) {
    Wsl *w = context;
    HANDLE events[] = {w->stop, w->refresh};
    while (WaitForSingleObject(w->stop, 0) != WAIT_OBJECT_0) {
        EnterCriticalSection(&w->gate);
        bool active = GetTickCount64() - w->last_read < 60000;
        bool watching = false;
        for (Distribution *d = w->distributions; d; d = d->next) watching = watching || InterlockedCompareExchange(&d->watching, 0, 0);
        LeaveCriticalSection(&w->gate);
        if (active || InterlockedExchange(&w->watch_changed, 0))
            discover(w);
        DWORD wait = active ? 5000 : watching ? 30000 : INFINITE;
        DWORD woke = WaitForMultipleObjects(2, events, FALSE, wait);
        if (woke == WAIT_OBJECT_0)
            break;
        if (woke == WAIT_TIMEOUT && watching) InterlockedExchange(&w->watch_changed, 1);
    }
    return 0;
}
Wsl *wsl_start(HANDLE stop, WslRegistryRequest registry, void *registry_context) {
    g_container_registry = registry;
    g_container_registry_context = registry_context;
    Wsl *w = win_alloc(sizeof(*w));
    w->stop = stop;
    w->version = 1;
    w->last_read = GetTickCount64() - 60000;
    InitializeCriticalSection(&w->gate);
    InitializeCriticalSection(&w->commands);
    InitializeSRWLock(&w->state_lock);
    w->platform = win_alloc(sizeof(*w->platform));
    *w->platform = windows_container_platform(w);
    InitializeConditionVariable(&w->ready);
    w->refresh = CreateEventW(NULL, FALSE, FALSE, NULL);
    w->job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
    if (!w->refresh || !w->job ||
        !SetInformationJobObject(w->job, JobObjectExtendedLimitInformation, &limits,
                                 sizeof(limits))) {
        wsl_stop(w);
        return NULL;
    }
    w->thread = CreateThread(NULL, 0, discovery_thread, w, 0, NULL);
    if (!w->thread) {
        wsl_stop(w);
        return NULL;
    }
    return w;
}
void wsl_stop(Wsl *w) {
    if (!w)
        return;
    if (w->thread) {
        WaitForSingleObject(w->thread, INFINITE);
        CloseHandle(w->thread);
    }
    while (InterlockedCompareExchange(&w->jobs, 0, 0))
        Sleep(50);
    for (Distribution *d = w->distributions; d; d = d->next)
        relay_stop(d->watch);
    while (w->endpoints) {
        Endpoint *e = w->endpoints;
        w->endpoints = e->next;
        relay_stop(e->relay);
        free(e->socket);
        free(e->pipe);
        free(e->assigned_container);
        free(e);
    }
    while (w->distributions) {
        Distribution *d = w->distributions;
        w->distributions = d->next;
        child_close(&d->keepalive);
        free(d->runtime_id);
        free(d->id);
        free(d->name);
        free(d->user);
        free(d->build_context);
        orwv_free(d->apps);
        free(d);
    }
    if (w->job)
        CloseHandle(w->job);
    if (w->refresh)
        CloseHandle(w->refresh);
    DeleteCriticalSection(&w->gate);
    DeleteCriticalSection(&w->commands);
    free(w->snapshot.data);
    free(w->platform);
    free(w);
}
uint64_t wsl_version(Wsl *w) {
    if (!w)
        return 0;
    EnterCriticalSection(&w->gate);
    bool stale = GetTickCount64() - w->last_read >= 60000;
    w->last_read = GetTickCount64();
    uint64_t version = w->version;
    if (stale || !w->snapshot.data)
        SetEvent(w->refresh);
    LeaveCriticalSection(&w->gate);
    return version;
}
static void send_snapshot(Wsl *w, Connection *c, HttpRequest *r) {
    wsl_version(w);
    StringBuilder snapshot = {0};
    if (container_current_snapshot(w, &snapshot))
        http_send(c, r, 200, "application/octet-stream", snapshot.data, snapshot.length);
    else
        http_text(c, r, 503, "Container discovery failed. Retrying…");
    free(snapshot.data);
}
static void container_registry_passthrough(Wsl *w, Connection *c, HttpRequest *r) {
    StringBuilder request = {0}, response = {0};
    bytes(&request, r->body.data, r->body.length);
    uint16_t type = read_uint16_le((const unsigned char *)r->body.data);
    if (!container_registry_exchange(&request, &response)) {
        http_text(c, r, 503, "The Outer Shell registry is unavailable.");
        return;
    }
    if ((type == 31 || type == 32) && response.length >= 22 &&
        read_uint16_le((const unsigned char *)response.data) == 100 && read_uint32_le((const unsigned char *)response.data + 2) == 0)
        SetEvent(w->refresh);
    http_send(c, r, 200, "application/octet-stream", response.data, response.length);
    free(response.data);
}
static bool serve_workspace_output(void *context, const char *data, size_t length) {
    Connection *c = context;
    c->responded = true;
    return connection_write(c, data, length);
}
static void serve_workspace_api(Wsl *w, Connection *c, HttpRequest *r) {
    const char *id = r->path + strlen("/api/wsl/");
    const char *route = strchr(id, '/');
    if (!route || route - id != 36 ||
        (strcmp(route, "/backends") && strcmp(route, "/control") &&
         strcmp(route, "/create") &&
         strcmp(route, "/file-picker") && strcmp(route, "/native-app-projects"))) {
        http_text(c, r, 404, "Unknown Linux API.");
        return;
    }
    bool read = !strcmp(route, "/backends") || !strcmp(route, "/file-picker");
    if (strcmp(r->method, read ? "GET" : "POST")) {
        http_text(c, r, 405, "Unsupported method.");
        return;
    }
    EnterCriticalSection(&w->gate);
    Distribution *d;
    for (d = w->distributions; d; d = d->next)
        if (d->present && !_strnicmp(d->id, id, 36))
            break;
    bool running = d && d->running;
    LeaveCriticalSection(&w->gate);
    if (!d) {
        http_text(c, r, 409, "The Linux distribution is no longer registered.");
        return;
    }
    if (!running) {
        EnterCriticalSection(&w->commands);
        if (d->keepalive.process && WaitForSingleObject(d->keepalive.process, 0) == WAIT_OBJECT_0)
            child_close(&d->keepalive);
        const char *keepalive[] = {"--distribution", d->name, "--exec", "/bin/cat", NULL};
        const char *start[] = {"--distribution", d->name, "--exec", "/bin/true", NULL};
        StringBuilder output = {0};
        bool started = (d->keepalive.process || child_start(w, keepalive, &d->keepalive)) &&
                       capture(w, start, &output);
        free(output.data);
        LeaveCriticalSection(&w->commands);
        if (!started) {
            http_text(c, r, 502, "Could not start the Linux distribution.");
            return;
        }
        SetEvent(w->refresh);
    }
    char socket[160];
    snprintf(socket, sizeof(socket), d->uid ? "/run/user/%lu/org.outershell.OuterShell" : "/run/org.outershell.OuterShell", d->uid);
    StringBuilder request = {0};
    append(&request, r->method);
    append(&request, " /api");
    append(&request, route);
    if (r->query && *r->query) {
        append(&request, "?");
        append(&request, r->query);
    }
    append(&request, " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Type: ");
    append(&request, !strcmp(route, "/native-app-projects")
                         ? "application/vnd.outershell.native-app-project"
                         : "application/x-www-form-urlencoded");
    char length[80];
    snprintf(length, sizeof(length), "\r\nContent-Length: %zu\r\n\r\n", r->body.length);
    append(&request, length);
    bytes(&request, r->body.data, r->body.length);
    if (!bridge_exchange(d, socket, d->uid == 0, request.data, request.length, serve_workspace_output, c) && !c->responded)
        http_text(c, r, 502, "Could not connect to the Linux app manager.");
    free(request.data);
    if (!read)
        SetEvent(w->refresh);
}

// The operations of a WSL distribution: starting and stopping it, and its apps.
static bool distribution_operation(Wsl *w, Distribution *d, const char *operation, const OrwvValue *arguments, ContainerError *error) {
    if (!strcmp(operation, "start") || !strcmp(operation, "stop")) {
        StringBuilder output = {0};
        const char *start[] = {"--distribution", d->name, "--exec", "/bin/true", NULL};
        const char *stop[] = {"--terminate", d->name, NULL};
        bool ok;
        if (!strcmp(operation, "start")) {
            if (d->keepalive.process && WaitForSingleObject(d->keepalive.process, 0) == WAIT_OBJECT_0)
                child_close(&d->keepalive);
            const char *keepalive[] = {"--distribution", d->name, "--exec", "/bin/cat", NULL};
            ok = (d->keepalive.process || child_start(w, keepalive, &d->keepalive)) && capture(w, start, &output);
            if (!ok)
                child_close(&d->keepalive);
        } else {
            child_close(&d->keepalive);
            ok = capture(w, stop, &output);
        }
        free(output.data);
        return ok || container_fail(error, "WSL could not change the distribution state.");
    }
    if (!strcmp(operation, "startApp") || !strcmp(operation, "stopApp") || !strcmp(operation, "restartApp")) {
        char *scope = container_string(arguments, "serviceScope"), *service = container_string(arguments, "serviceID");
        bool ok = container_service_id_valid(service) &&
                  control_app(d, service, !strcmp(operation, "startApp") ? "start" : !strcmp(operation, "stopApp") ? "stop" : "restart",
                              scope && !strcmp(scope, "system"));
        free(scope);
        free(service);
        return ok || container_fail(error, "The Linux app could not complete this operation.");
    }
    return container_fail(error, "This container operation is not supported.");
}

// The operations that only Windows runs: the snapshot, runtime checks, and image storage.
static bool windows_operation(Wsl *w, const ContainerRequest *request, OrwvValue *result, ContainerError *error) {
    const char *operation = request->operation;
    if (!strcmp(operation, "list")) return true;
    if (!strcmp(operation, "checkRuntimes")) {
        SetEvent(w->refresh);
        return true;
    }
    if (!strcmp(operation, "containerStorage") || !strcmp(operation, "cleanContainerStorage") ||
        !strcmp(operation, "cleanContainerBuildCache"))
        return storage_request(w, request->arguments, operation, result) ||
               container_fail(error, "Storage inventory changed or cleanup failed. Refresh storage and check the runtime log before retrying.");
    return container_fail(error, "This container operation is not supported.");
}

static void container_request(Wsl *w, Connection *c, HttpRequest *r) {
    ContainerRequest request;
    ContainerError error = {0};
    OrwvValue *result = orwv_dictionary(), *snapshot = NULL;
    bool ok = container_request_decode((const unsigned char *)r->body.data, r->body.length, &request, &error);
    const char *operation = ok ? request.operation : "";
    Distribution *distribution = NULL;
    if (ok && request.has_workspace) {
        EnterCriticalSection(&w->gate);
        for (Distribution *d = w->distributions; d && !distribution; d = d->next)
            if (!d->container && d->present && !_stricmp(d->id, request.workspace)) distribution = d;
        LeaveCriticalSection(&w->gate);
    }
    bool locked = ok && strcmp(operation, "list") && strcmp(operation, "checkRuntimes");
    if (locked) EnterCriticalSection(&w->commands);
    if (ok && distribution) {
        ok = distribution_operation(w, distribution, operation, request.arguments, &error);
    } else if (ok) {
        bool handled = false;
        ok = container_operate(w->platform, &request, result, &error, &handled);
        if (!handled) ok = windows_operation(w, &request, result, &error);
    }
    if (locked) LeaveCriticalSection(&w->commands);
    bool include_state = strcmp(operation, "publishSocket") && strcmp(operation, "appLogs") && strcmp(operation, "supportImage") &&
                         strcmp(operation, "configure");
    if (ok && !strcmp(operation, "list") && container_flag(request.arguments, "configurationOnly")) {
        snapshot = orwv_dictionary();
        include_state = false;
        ok = container_configuration_workspace(w->platform, request.has_workspace ? request.workspace : NULL, snapshot, &error);
    }
    if (ok && strcmp(operation, "list")) {
        SetEvent(w->refresh);
        wsl_version(w);
    }
    StringBuilder current = {0}, message = {0};
    if (ok && include_state && container_current_snapshot(w, &current)) {
        orwv_free(snapshot);
        snapshot = container_dictionary_decode(&current);
    }
    if (container_response(ok ? NULL : error.text.data ? error.text.data : "The container operation failed.", ok ? result : NULL,
                           snapshot, &message))
        http_send(c, r, 200, "application/octet-stream", message.data, message.length);
    else
        http_text(c, r, 500, "Outer Shell could not encode the container response.");
    orwv_free(request.arguments); orwv_free(result); orwv_free(snapshot);
    free(error.text.data); free(current.data); free(message.data);
}

void wsl_serve(Wsl *w, Connection *c, HttpRequest *r) {
    if (!w) {
        http_text(c, r, 503, "WSL discovery is unavailable.");
        return;
    }
    if (!strncmp(r->path, "/api/container-downloads/", strlen("/api/container-downloads/"))) {
        container_http_download(c, r);
        return;
    }
    if (!strncmp(r->path, "/api/container-transfers/", strlen("/api/container-transfers/"))) {
        container_http_upload(w, c, r);
        return;
    }
    if (!strncmp(r->path, "/api/wsl/", 9)) {
        serve_workspace_api(w, c, r);
        return;
    }
    if (!strcmp(r->path, "/api/container-snapshot")) {
        send_snapshot(w, c, r);
        return;
    }
    if (r->body.length >= 4 && !memcmp(r->body.data, "OSCT", 4) && !strcmp(r->method, "POST")) {
        StringBuilder reply = {0};
        container_transfer_chunk(w->platform, (const unsigned char *)r->body.data, r->body.length, &reply);
        http_send(c, r, 200, "application/vnd.outershell.container-transfer", reply.data, reply.length);
        free(reply.data);
        return;
    }
    if (strcmp(r->method, "POST") || r->body.length < 2) {
        http_text(c, r, 400, "Send a container message.");
        return;
    }
    uint16_t message_type = read_uint16_le((const unsigned char *)r->body.data);
    if (message_type == 31 || message_type == 32 || message_type == 33) {
        container_registry_passthrough(w, c, r);
        return;
    }
    container_request(w, c, r);
}

bool wsl_container_message(Wsl *w, const unsigned char *message, uint32_t length, StringBuilder *reply) {
    if (!w) return false;
    Connection capture = {.capture = reply};
    HttpRequest request = {.method = "POST", .path = "/api/containers"};
    bytes(&request.body, message, length);
    wsl_serve(w, &capture, &request);
    free(request.body.data);
    return reply->length >= 30 && read_uint16_le((const unsigned char *)reply->data) == 109;
}

int wsl_inspect(void) {
    HANDLE stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!stop)
        return 1;
    Wsl *w = wsl_start(stop, NULL, NULL);
    if (!w) {
        CloseHandle(stop);
        return 1;
    }
    w->inspect = true;
    discover(w);
    int result = w->snapshot.data ? 0 : 1;
    if (result) puts("WSL discovery failed.");
    for (Distribution *d = w->distributions; d; d = d->next) {
        if (!d->present) continue;
        printf("%s\t%s\t%s\t%s\t%zu apps\n", d->id, d->name,
               d->container ? container_provider_id(d->container) : "wsl", d->running ? "running" : "stopped",
               orwv_count(d->apps));
    }
    SetEvent(stop);
    wsl_stop(w);
    CloseHandle(stop);
    return result;
}

void wsl_refresh(Wsl *w) { if (w) SetEvent(w->refresh); }

StringBuilder wsl_environments(Wsl *w) {
    if (!w) return (StringBuilder){0};
    wsl_version(w);
    EnterCriticalSection(&w->gate);
    size_t count = 0;
    for (Distribution *d = w->distributions; d; d = d->next)
        if (d->present && d->container) count++;
    StringBuilder result = payload(48 + count * 72);
    memcpy(result.data, "OSED", 4);
    payload_u32(&result, 4, 1);
    payload_u32(&result, 12, (uint32_t)count);
    payload_u32(&result, 16, 72);
    payload_u32(&result, 20, 48);
    payload_u32(&result, 24, (uint32_t)result.length);
    payload_text(&result, 32, "");
    size_t i = 0;
    for (Distribution *d = w->distributions; d; d = d->next) {
        if (!d->present || !d->container) continue;
        const char *runtime = d->container == RUNTIME_DOCKER ? "docker" : "wslc";
        const char *fields[] = {d->id, d->name, runtime, d->runtime_id,
            d->running ? "running" : "stopped", "", "", "", ""};
        for (size_t j = 0; j < 9; j++) payload_text(&result, 48 + i * 72 + j * 8, fields[j]);
        i++;
    }
    payload_u32(&result, 8, (uint32_t)result.length);
    LeaveCriticalSection(&w->gate);
    return result;
}
