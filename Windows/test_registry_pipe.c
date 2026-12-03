// Serves the registry API on a pipe of its own, from a registry file of its
// own, so that tests can run outerctl against outershell-core without an
// installed Outer Shell.
//
// Usage: OuterShellRegistryPipe PIPE REGISTRY-PATH
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

__declspec(dllimport) int __cdecl OuterShellRegistryRequest(const char *path, const unsigned char *request,
    uint32_t length, unsigned char **bytes, uint32_t *byte_count);
__declspec(dllimport) void __cdecl OuterShellRegistryFree(void *bytes);

static BOOL read_all(HANDLE pipe, void *buffer, DWORD size) {
    for (DWORD done = 0, count = 0; done < size; done += count)
        if (!ReadFile(pipe, (char *)buffer + done, size - done, &count, NULL) || !count) return FALSE;
    return TRUE;
}

static BOOL write_all(HANDLE pipe, const void *buffer, DWORD size) {
    for (DWORD done = 0, count = 0; done < size; done += count)
        if (!WriteFile(pipe, (const char *)buffer + done, size - done, &count, NULL) || !count) return FALSE;
    return TRUE;
}

int wmain(int argc, wchar_t **argv) {
    if (argc != 3) {
        fputs("Usage: OuterShellRegistryPipe PIPE REGISTRY-PATH\n", stderr);
        return 2;
    }
    char registry[MAX_PATH * 4];
    if (!WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, registry, sizeof(registry), NULL, NULL)) return 2;
    for (;;) {
        HANDLE pipe = CreateNamedPipeW(argv[1], PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, NULL);
        if (pipe == INVALID_HANDLE_VALUE) return 1;
        if (ConnectNamedPipe(pipe, NULL) || GetLastError() == ERROR_PIPE_CONNECTED) {
            uint32_t length = 0;
            unsigned char *request = NULL, *response = NULL;
            uint32_t response_length = 0;
            if (read_all(pipe, &length, 4) && length >= 2 && length <= 16 * 1024 * 1024 &&
                (request = malloc(length)) && read_all(pipe, request, length) &&
                OuterShellRegistryRequest(registry, request, length, &response, &response_length)) {
                if (write_all(pipe, &response_length, 4)) write_all(pipe, response, response_length);
                FlushFileBuffers(pipe);
            }
            OuterShellRegistryFree(response);
            free(request);
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
}
