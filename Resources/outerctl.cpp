#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sddl.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#else
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <glob.h>
#include <dirent.h>
#endif

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef PATH_MAX
#define PATH_MAX 32768
#endif
#else
#include "OuterShellPaths.h"
#endif
#include "../Backend/OffsetArchive.inc"

namespace {

constexpr uint32_t kOuterctlApiMaxFrameLength = 16u * 1024u * 1024u;
constexpr uint32_t kOpenerCapabilityView = 0x01;
constexpr uint32_t kOpenerCapabilityEdit = 0x02;
constexpr uint32_t kOpenerCapabilityDefault = kOpenerCapabilityView | kOpenerCapabilityEdit;

struct Buffer {
    char *data = nullptr;
    size_t size = 0;
    size_t capacity = 0;
};

void freeBuffer(Buffer &buffer) {
    free(buffer.data);
    buffer.data = nullptr;
    buffer.size = 0;
    buffer.capacity = 0;
}

bool reserveBuffer(Buffer &buffer, size_t capacity) {
    if (capacity <= buffer.capacity) return true;
    size_t newCapacity = buffer.capacity == 0 ? 64 : buffer.capacity;
    while (newCapacity < capacity) {
        if (newCapacity > SIZE_MAX / 2) {
            newCapacity = capacity;
            break;
        }
        newCapacity *= 2;
    }
    char *newData = static_cast<char *>(realloc(buffer.data, newCapacity + 1));
    if (!newData) return false;
    buffer.data = newData;
    buffer.capacity = newCapacity;
    buffer.data[buffer.size] = '\0';
    return true;
}

bool appendBuffer(Buffer &buffer, const void *data, size_t size) {
    if (size == 0) return true;
    if (!reserveBuffer(buffer, buffer.size + size)) return false;
    memcpy(buffer.data + buffer.size, data, size);
    buffer.size += size;
    buffer.data[buffer.size] = '\0';
    return true;
}

bool appendCString(Buffer &buffer, const char *value) {
    return appendBuffer(buffer, value ? value : "", strlen(value ? value : ""));
}

bool appendZeroBytes(Buffer &buffer, size_t size) {
    if (!reserveBuffer(buffer, buffer.size + size)) return false;
    memset(buffer.data + buffer.size, 0, size);
    buffer.size += size;
    buffer.data[buffer.size] = '\0';
    return true;
}

bool assignCString(Buffer &buffer, const char *value) {
    buffer.size = 0;
    if (buffer.data) buffer.data[0] = '\0';
    return appendCString(buffer, value);
}

bool setErrnoError(Buffer &errorMessage, const char *prefix) {
    errorMessage.size = 0;
    if (errorMessage.data) errorMessage.data[0] = '\0';
    return appendCString(errorMessage, prefix) && appendCString(errorMessage, strerror(errno));
}

uint16_t readLittleEndianUInt16(const uint8_t *bytes) {
    return static_cast<uint16_t>(bytes[0]) |
        (static_cast<uint16_t>(bytes[1]) << 8);
}

uint32_t readLittleEndianUInt32(const uint8_t *bytes) {
    return static_cast<uint32_t>(bytes[0]) |
        (static_cast<uint32_t>(bytes[1]) << 8) |
        (static_cast<uint32_t>(bytes[2]) << 16) |
        (static_cast<uint32_t>(bytes[3]) << 24);
}

void writeLittleEndianUInt16(uint8_t *bytes, uint16_t value) {
    bytes[0] = static_cast<uint8_t>(value & 0xff);
    bytes[1] = static_cast<uint8_t>((value >> 8) & 0xff);
}

void writeLittleEndianUInt32(uint8_t *bytes, uint32_t value) {
    bytes[0] = static_cast<uint8_t>(value & 0xff);
    bytes[1] = static_cast<uint8_t>((value >> 8) & 0xff);
    bytes[2] = static_cast<uint8_t>((value >> 16) & 0xff);
    bytes[3] = static_cast<uint8_t>((value >> 24) & 0xff);
}

bool appendLittleEndianUInt16(Buffer &buffer, uint16_t value) {
    uint8_t bytes[2];
    writeLittleEndianUInt16(bytes, value);
    return appendBuffer(buffer, bytes, sizeof(bytes));
}

bool appendLittleEndianUInt32(Buffer &buffer, uint32_t value) {
    uint8_t bytes[4];
    writeLittleEndianUInt32(bytes, value);
    return appendBuffer(buffer, bytes, sizeof(bytes));
}

bool appendLittleEndianUInt64(Buffer &buffer, uint64_t value) {
    uint8_t bytes[8];
    for (size_t index = 0; index < sizeof(bytes); index += 1) {
        bytes[index] = static_cast<uint8_t>((value >> (index * 8)) & 0xffu);
    }
    return appendBuffer(buffer, bytes, sizeof(bytes));
}

bool writeBufferLittleEndianUInt32At(Buffer &buffer, size_t offset, uint32_t value) {
    if (offset + 4 > buffer.size) return false;
    writeLittleEndianUInt32(reinterpret_cast<uint8_t *>(buffer.data + offset), value);
    return true;
}

bool appendOuterctlApiStringRef(Buffer &message, size_t refOffset, const char *value) {
    const char *safeValue = value ? value : "";
    const size_t length = strlen(safeValue);
    if (message.size > UINT32_MAX || length > UINT32_MAX) return false;
    const uint32_t offset = static_cast<uint32_t>(message.size);
    return appendBuffer(message, safeValue, length) &&
        writeBufferLittleEndianUInt32At(message, refOffset, offset) &&
        writeBufferLittleEndianUInt32At(message, refOffset + 4, static_cast<uint32_t>(length));
}

bool appendOuterctlApiStringRefBytes(Buffer &message, size_t refOffset, const char *value, size_t length) {
    if (message.size > UINT32_MAX || length > UINT32_MAX) return false;
    const uint32_t offset = static_cast<uint32_t>(message.size);
    return appendBuffer(message, value ? value : "", length) &&
        writeBufferLittleEndianUInt32At(message, refOffset, offset) &&
        writeBufferLittleEndianUInt32At(message, refOffset + 4, static_cast<uint32_t>(length));
}

bool isAsciiSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool nextCsvToken(const char *&cursor, const char *&data, size_t &size) {
    if (!cursor) return false;
    while (*cursor) {
        while (*cursor == ',' || isAsciiSpace(*cursor)) cursor += 1;
        if (!*cursor) return false;
        const char *start = cursor;
        const char *end = cursor;
        while (*end && *end != ',') end += 1;
        const char *trimEnd = end;
        while (trimEnd > start && isAsciiSpace(trimEnd[-1])) trimEnd -= 1;
        cursor = end;
        if (*cursor == ',') cursor += 1;
        if (trimEnd > start) {
            data = start;
            size = static_cast<size_t>(trimEnd - start);
            return true;
        }
    }
    return false;
}

size_t countCsvTokens(const char *csv) {
    const char *cursor = csv ? csv : "";
    const char *data = "";
    size_t size = 0;
    size_t count = 0;
    while (nextCsvToken(cursor, data, size)) count += 1;
    return count;
}

bool appendOuterctlApiStringListRef(Buffer &message, size_t refOffset, const char *csv) {
    const size_t count = countCsvTokens(csv);
    if (count == 0) {
        return writeBufferLittleEndianUInt32At(message, refOffset, 0) &&
            writeBufferLittleEndianUInt32At(message, refOffset + 4, 0);
    }
    if (count > UINT32_MAX || count > SIZE_MAX / 8 || message.size > UINT32_MAX) return false;
    const size_t listOffset = message.size;
    if (!writeBufferLittleEndianUInt32At(message, refOffset, static_cast<uint32_t>(listOffset)) ||
        !writeBufferLittleEndianUInt32At(message, refOffset + 4, static_cast<uint32_t>(count)) ||
        !appendZeroBytes(message, count * 8)) {
        return false;
    }
    const char *cursor = csv ? csv : "";
    const char *data = "";
    size_t size = 0;
    size_t index = 0;
    while (nextCsvToken(cursor, data, size)) {
        if (!appendOuterctlApiStringRefBytes(message, listOffset + index * 8, data, size)) return false;
        index += 1;
    }
    return index == count;
}

#ifdef _WIN32
using ApiConnection = HANDLE;
const ApiConnection kInvalidApiConnection = INVALID_HANDLE_VALUE;

bool setTransportError(Buffer &errorMessage, const char *prefix) {
    const DWORD error = GetLastError();
    char message[512] = "";
    DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                  nullptr,
                                  error,
                                  0,
                                  message,
                                  sizeof(message),
                                  nullptr);
    while (length > 0 && (message[length - 1] == '\r' || message[length - 1] == '\n' || message[length - 1] == '.')) {
        message[--length] = '\0';
    }
    char code[48];
    snprintf(code, sizeof(code), " (Windows error %lu)", static_cast<unsigned long>(error));
    return assignCString(errorMessage, prefix) &&
        appendCString(errorMessage, message) &&
        appendCString(errorMessage, code);
}

bool readExact(ApiConnection connection, void *data, size_t size) {
    char *bytes = static_cast<char *>(data);
    while (size > 0) {
        DWORD got = 0;
        const DWORD chunk = size > 65536 ? 65536 : static_cast<DWORD>(size);
        if (!ReadFile(connection, bytes, chunk, &got, nullptr) || got == 0) return false;
        bytes += got;
        size -= got;
    }
    return true;
}

bool writeExact(ApiConnection connection, const void *data, size_t size) {
    const char *bytes = static_cast<const char *>(data);
    while (size > 0) {
        DWORD wrote = 0;
        const DWORD chunk = size > 65536 ? 65536 : static_cast<DWORD>(size);
        if (!WriteFile(connection, bytes, chunk, &wrote, nullptr) || wrote == 0) return false;
        bytes += wrote;
        size -= wrote;
    }
    return true;
}

void closeApiConnection(ApiConnection connection) {
    CloseHandle(connection);
}
#else
using ApiConnection = int;
const ApiConnection kInvalidApiConnection = -1;

bool setTransportError(Buffer &errorMessage, const char *prefix) {
    return setErrnoError(errorMessage, prefix);
}

bool readExact(ApiConnection fd, void *data, size_t size) {
    char *bytes = static_cast<char *>(data);
    while (size > 0) {
        ssize_t got = read(fd, bytes, size);
        if (got < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (got == 0) return false;
        bytes += got;
        size -= static_cast<size_t>(got);
    }
    return true;
}

bool writeExact(ApiConnection fd, const void *data, size_t size) {
    const char *bytes = static_cast<const char *>(data);
    while (size > 0) {
        ssize_t wrote = write(fd, bytes, size);
        if (wrote < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        bytes += wrote;
        size -= static_cast<size_t>(wrote);
    }
    return true;
}

void closeApiConnection(ApiConnection fd) {
    close(fd);
}
#endif

bool readOuterctlApiStringRef(const Buffer &message, size_t refOffset, Buffer &out) {
    if (refOffset + 8 > message.size) return false;
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(message.data);
    const uint32_t offset = readLittleEndianUInt32(bytes + refOffset);
    const uint32_t length = readLittleEndianUInt32(bytes + refOffset + 4);
    if (offset > message.size || length > message.size - offset) return false;
    out.size = 0;
    if (out.data) out.data[0] = '\0';
    return appendBuffer(out, message.data + offset, length);
}

bool readOuterctlApiStringRefView(const Buffer &message, size_t refOffset, const char *&data, size_t &size) {
    if (refOffset + 8 > message.size) return false;
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(message.data);
    const uint32_t offset = readLittleEndianUInt32(bytes + refOffset);
    const uint32_t length = readLittleEndianUInt32(bytes + refOffset + 4);
    if (offset > message.size || length > message.size - offset) return false;
    data = message.data + offset;
    size = length;
    return true;
}

bool writeTsvField(const char *data, size_t size) {
    for (size_t i = 0; i < size; i += 1) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == '\t') {
            if (fputs("\\t", stdout) < 0) return false;
        } else if (c == '\n') {
            if (fputs("\\n", stdout) < 0) return false;
        } else if (c == '\r') {
            if (fputs("\\r", stdout) < 0) return false;
        } else if (c == '\\') {
            if (fputs("\\\\", stdout) < 0) return false;
        } else if (fputc(c, stdout) == EOF) {
            return false;
        }
    }
    return true;
}

bool writeTsvString(const char *value) {
    const char *safeValue = value ? value : "";
    return writeTsvField(safeValue, strlen(safeValue));
}

bool writeOpenerCapabilities(uint32_t capabilities) {
    bool wrote = false;
    if (capabilities & kOpenerCapabilityView) {
        if (!writeTsvString("view")) return false;
        wrote = true;
    }
    if (capabilities & kOpenerCapabilityEdit) {
        if (wrote && fputc(',', stdout) == EOF) return false;
        if (!writeTsvString("edit")) return false;
        wrote = true;
    }
    return wrote || writeTsvString("");
}

bool writeTsvHeaders(const char *const *headers, size_t count) {
    for (size_t i = 0; i < count; i += 1) {
        if (i > 0 && fputc('\t', stdout) == EOF) return false;
        if (!writeTsvString(headers[i])) return false;
    }
    return fputc('\n', stdout) != EOF;
}

bool writeTsvRef(const Buffer &message, size_t refOffset) {
    const char *data = "";
    size_t size = 0;
    return readOuterctlApiStringRefView(message, refOffset, data, size) &&
        writeTsvField(data, size);
}

bool writeTsvStringListRef(const Buffer &message, size_t refOffset) {
    if (refOffset + 8 > message.size) return false;
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(message.data);
    const uint32_t listOffset = readLittleEndianUInt32(bytes + refOffset);
    const uint32_t count = readLittleEndianUInt32(bytes + refOffset + 4);
    if (count == 0) return true;
    if (listOffset == 0 || listOffset > message.size) return false;
    if (count > (message.size - listOffset) / 8) return false;
    for (uint32_t i = 0; i < count; i += 1) {
        if (i > 0 && fputc(',', stdout) == EOF) return false;
        if (!writeTsvRef(message, listOffset + static_cast<size_t>(i) * 8)) return false;
    }
    return true;
}

bool writeTsvRefs(const Buffer &message, size_t rowOffset, const size_t *refs, size_t count) {
    for (size_t i = 0; i < count; i += 1) {
        if (i > 0 && fputc('\t', stdout) == EOF) return false;
        if (!writeTsvRef(message, rowOffset + refs[i])) return false;
    }
    return true;
}

bool writeTsvRefRow(const Buffer &message, size_t rowOffset, const size_t *refs, size_t count) {
    return writeTsvRefs(message, rowOffset, refs, count) &&
        fputc('\n', stdout) != EOF;
}

#ifdef _WIN32
bool defaultOuterctlApiPipePath(Buffer &out) {
    const char *environmentPath = getenv("OUTERSHELLD_API_SOCKET");
    if (environmentPath && _strnicmp(environmentPath, "\\\\.\\pipe\\", 9) == 0) {
        return assignCString(out, environmentPath);
    }
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD length = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &length);
    TOKEN_USER *user = length ? static_cast<TOKEN_USER *>(malloc(length)) : nullptr;
    char *sid = nullptr;
    bool ok = user &&
        GetTokenInformation(token, TokenUser, user, length, &length) &&
        ConvertSidToStringSidA(user->User.Sid, &sid) &&
        assignCString(out, "\\\\.\\pipe\\org.outershell.outershelld.") &&
        appendCString(out, sid);
    if (sid) LocalFree(sid);
    free(user);
    CloseHandle(token);
    for (size_t i = 0; ok && i < out.size; i += 1) {
        if (out.data[i] >= 'A' && out.data[i] <= 'Z') out.data[i] = static_cast<char>(out.data[i] - 'A' + 'a');
    }
    return ok;
}

bool openOuterctlApi(ApiConnection &connection, Buffer &errorMessage) {
    Buffer pipePath;
    if (!defaultOuterctlApiPipePath(pipePath)) {
        freeBuffer(pipePath);
        return setTransportError(errorMessage, "Failed to determine the outershelld API pipe: ");
    }
    const int wideLength = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pipePath.data, -1, nullptr, 0);
    wchar_t *widePath = wideLength > 0 ? static_cast<wchar_t *>(malloc(static_cast<size_t>(wideLength) * sizeof(wchar_t))) : nullptr;
    if (!widePath || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, pipePath.data, -1, widePath, wideLength)) {
        free(widePath);
        freeBuffer(pipePath);
        assignCString(errorMessage, "outershelld API pipe path is invalid.");
        return false;
    }
    const ULONGLONG deadline = GetTickCount64() + 10000;
    for (;;) {
        connection = CreateFileW(widePath, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (connection != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        const ULONGLONG now = GetTickCount64();
        if (error != ERROR_PIPE_BUSY || now >= deadline) {
            if (error == ERROR_FILE_NOT_FOUND) {
                assignCString(errorMessage, "Outer Shell is not running (no outershelld API pipe at ");
                appendCString(errorMessage, pipePath.data);
                appendCString(errorMessage, "). Start Outer Shell and try again.");
            } else {
                setTransportError(errorMessage, "Failed to connect to outershelld API pipe: ");
            }
            free(widePath);
            freeBuffer(pipePath);
            return false;
        }
        WaitNamedPipeW(widePath, static_cast<DWORD>(deadline - now));
    }
    free(widePath);
    freeBuffer(pipePath);
    return true;
}
#else
bool openOuterctlApi(ApiConnection &connection, Buffer &errorMessage) {
    char socketPath[PATH_MAX];
    outer_shell_default_api_socket_path(socketPath, sizeof(socketPath));

    connection = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connection < 0) {
        setErrnoError(errorMessage, "Failed to create API socket: ");
        return false;
    }
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (strlen(socketPath) >= sizeof(address.sun_path)) {
        close(connection);
        assignCString(errorMessage, "outershelld API socket path is too long.");
        return false;
    }
    memcpy(address.sun_path, socketPath, strlen(socketPath) + 1);
    int connected = connect(connection, reinterpret_cast<sockaddr *>(&address), sizeof(address));
#ifdef __linux__
    // In a container, root's outershelld is the container's own rather than a system one.
    const char *configured = getenv("OUTERSHELLD_API_SOCKET");
    if (connected != 0 && errno == ENOENT && geteuid() == 0 && !(configured && configured[0])) {
        snprintf(address.sun_path, sizeof(address.sun_path), "/run/user/0/outershelld-api");
        connected = connect(connection, reinterpret_cast<sockaddr *>(&address), sizeof(address));
        if (connected != 0) errno = ENOENT;
    }
#endif
    if (connected != 0) {
        errorMessage.size = 0;
        if (errorMessage.data) errorMessage.data[0] = '\0';
        appendCString(errorMessage, "Failed to connect to outershelld API socket ");
        appendCString(errorMessage, socketPath);
        appendCString(errorMessage, ": ");
        appendCString(errorMessage, strerror(errno));
        close(connection);
        return false;
    }
    return true;
}
#endif

enum : uint16_t {
    kMessageBackendUpsertRequest = 10,
    kMessageBackendRemoveRequest = 11,
    kMessageBackendListRequest = 12,
    kMessageAppUpsertRequest = 13,
    kMessageAppRemoveRequest = 14,
    kMessageAppListRequest = 15,
    kMessageLogAddRequest = 16,
    kMessageLogRemoveRequest = 17,
    kMessageLogListRequest = 18,
    kMessageContentTypeAddRequest = 19,
    kMessageContentTypeRemoveRequest = 20,
    kMessageContentTypeListRequest = 21,
    kMessageOpenerUpsertRequest = 22,
    kMessageOpenerRemoveRequest = 23,
    kMessageOpenerListRequest = 24,
    kMessageFileOpenersQuery = 25,
    kMessageBundledAppControlRequest = 27,
    kMessageResourceGetRequest = 28,
    kMessageResourceSetRequest = 29,
    kMessageResourceRemoveRequest = 30,
    kMessageContainerUpsertRequest = 31,
    kMessageContainerRemoveRequest = 32,
    kMessageContainerListRequest = 33,
    kMessageCommandResponse = 100,
    kMessageBackendListResponse = 101,
    kMessageAppListResponse = 102,
    kMessageLogListResponse = 103,
    kMessageContentTypeListResponse = 104,
    kMessageOpenerListResponse = 105,
    kMessageFileOpenersResponse = 106,
    kMessageContainerListResponse = 108
};

enum : uint32_t {
    kContainerOwnsRuntime = 0x01,
    kContainerOwnsBuildContext = 0x04,
    kContainerSelfModifying = 0x08,
    kContainerSetName = 0x01,
    kContainerSetRuntime = 0x02,
    kContainerSetBuildContext = 0x04,
    kContainerSetOwnsRuntime = 0x08,
    kContainerSetCPUs = 0x10,
    kContainerSetMemory = 0x20,
    kContainerSetCreatedAt = 0x40
};

enum : uint16_t {
    kFlagOwnsServiceManagerEntry = 0x01,
    kFlagOuterServiceEntry = 0x04,
    kFlagWindowsTaskEntry = 0x08
};

enum : uint16_t {
    kFrontendEndpointNone = 0,
    kFrontendEndpointTcp = 1,
    kFrontendEndpointUnix = 2,
    kFrontendEndpointNamedPipe = 3
};

#ifdef _WIN32
constexpr uint16_t kFrontendEndpointLocalSocket = kFrontendEndpointNamedPipe;
#else
constexpr uint16_t kFrontendEndpointLocalSocket = kFrontendEndpointUnix;
#endif

enum : uint16_t {
    kFrontendSchemeDefault = 0,
    kFrontendSchemeHttp = 1,
    kFrontendSchemeHttps = 2
};

struct CommandRequest {
    uint16_t messageType = 0;
    uint16_t flags = 0;
    uint16_t endpointKind = kFrontendEndpointNone;
    uint16_t endpointScheme = kFrontendSchemeHttp;
    uint16_t endpointFlags = 0;
    uint32_t port = 0;
    uint32_t rank = 0;
    uint32_t openerCapabilities = kOpenerCapabilityDefault;
    bool hasServiceManagerPath = false;
    const char *backend = "";
    const char *displayName = "";
    const char *serviceManagerPath = "";
    const char *logPath = "";
    const char *url = "";
    const char *host = "";
    const char *path = "";
    const char *frontendId = "";
    const char *iconPath = "";
    const char *socketPath = "";
    const char *externalSocketPath = "";
    const char *contentType = "";
    const char *conformsTo = "";
    const char *extensions = "";
    const char *mimeTypes = "";
    const char *urlTemplate = "";
    const char *action = "";
    const char *scope = "";
    const char *stageRoot = "";
    const char *sudoPassword = "";
    const char *resourceKey = "";
    const char *resourceData = "";
    size_t resourceDataLength = 0;
    const char *containerIdentifier = "";
    const char *providerId = "";
    const char *runtimeName = "";
    const char *buildContextPath = "";
    char resolvedBuildContextPath[4096] = "";
    const char *filePath = "";
    char resolvedFilePath[4096] = "";
    bool outerShellBuildContext = false;
    int selfModifying = -1;
    uint64_t createdAtMilliseconds = 0;
    uint32_t cpus = 0;
    uint32_t memoryInMB = 0;
    uint32_t containerFlags = 0;
    uint32_t containerSetMask = 0;
    OrwvValue *mounts = nullptr;
    OrwvValue *publishedPorts = nullptr;
    OrwvValue *environment = nullptr;
    bool usedDeprecatedIcons = false;
    bool readSudoPasswordFromStdin = false;
};

bool parseUInt32(const char *raw, uint32_t maxValue, uint32_t &out) {
    if (!raw || !raw[0]) return false;
    char *end = nullptr;
    unsigned long value = strtoul(raw, &end, 10);
    if (!end || *end != '\0' || value > maxValue) return false;
    out = static_cast<uint32_t>(value);
    return true;
}

bool truthy(const char *raw) {
    return raw && (strcmp(raw, "true") == 0 || strcmp(raw, "1") == 0 || strcmp(raw, "yes") == 0);
}

void normalizePath(const char *raw, Buffer &out) {
    out.size = 0;
    if (out.data) out.data[0] = '\0';
    const char *path = raw && raw[0] ? raw : "/";
    if (path[0] == '/') {
        appendCString(out, path);
    } else {
        appendCString(out, "/");
        appendCString(out, path);
    }
}

const char *firstUrlSuffix(const char *authority) {
    const char *slash = strchr(authority, '/');
    const char *query = strchr(authority, '?');
    const char *fragment = strchr(authority, '#');
    const char *suffix = slash;
    if (!suffix || (query && query < suffix)) suffix = query;
    if (!suffix || (fragment && fragment < suffix)) suffix = fragment;
    return suffix;
}

bool parseHostPort(const char *start, size_t length, Buffer &host, uint32_t &port) {
    const char *hostEnd = start + length;
    const char *portStart = nullptr;
    if (length > 0 && start[0] == '[') {
        const char *closing = static_cast<const char *>(memchr(start, ']', length));
        if (closing) {
            hostEnd = closing + 1;
            if (static_cast<size_t>(hostEnd - start) < length && *hostEnd == ':') {
                portStart = hostEnd + 1;
            }
        }
    } else {
        const char *colon = nullptr;
        for (const char *cursor = start; cursor < start + length; cursor += 1) {
            if (*cursor == ':') colon = cursor;
        }
        if (colon) {
            hostEnd = colon;
            portStart = colon + 1;
        }
    }
    host.size = 0;
    if (host.data) host.data[0] = '\0';
    if (hostEnd > start) {
        if (!appendBuffer(host, start, static_cast<size_t>(hostEnd - start))) return false;
    }
    if (portStart && portStart < start + length) {
        char buffer[16];
        size_t portLength = static_cast<size_t>((start + length) - portStart);
        if (portLength >= sizeof(buffer)) portLength = sizeof(buffer) - 1;
        memcpy(buffer, portStart, portLength);
        buffer[portLength] = '\0';
        uint32_t parsed = 0;
        if (parseUInt32(buffer, 65535, parsed) && parsed > 0) port = parsed;
    }
    return true;
}

bool parseAppEndpoint(CommandRequest &request, Buffer &hostBuffer, Buffer &pathBuffer, Buffer &errorMessage) {
    bool hasSocket = request.socketPath && request.socketPath[0];
    bool hasPort = request.port > 0;
    request.endpointKind = kFrontendEndpointNone;
    if (hasSocket) request.endpointKind = kFrontendEndpointLocalSocket;
    else if (hasPort) request.endpointKind = kFrontendEndpointTcp;
    if (request.endpointScheme == kFrontendSchemeDefault) request.endpointScheme = kFrontendSchemeHttp;
    assignCString(hostBuffer, "127.0.0.1");
    normalizePath("/", pathBuffer);

    const char *url = request.url ? request.url : "";
    if (url[0]) {
        const char *authority = url;
        const char *scheme = strstr(url, "://");
        if (scheme) {
            size_t schemeLength = static_cast<size_t>(scheme - url);
            if (schemeLength == 5 && strncmp(url, "https", 5) == 0) request.endpointScheme = kFrontendSchemeHttps;
            else if (schemeLength == 4 && strncmp(url, "http", 4) == 0) request.endpointScheme = kFrontendSchemeHttp;
            else {
                assignCString(errorMessage, "Invalid app endpoint URL scheme.");
                return false;
            }
            authority = scheme + 3;
        }
        if (url[0] == '/' || url[0] == '?' || url[0] == '#') {
            normalizePath(url, pathBuffer);
        } else {
            const char *suffix = firstUrlSuffix(authority);
            const char *authorityEnd = suffix ? suffix : authority + strlen(authority);
            bool looksLikeAuthority = scheme != nullptr ||
                memchr(authority, ':', static_cast<size_t>(authorityEnd - authority)) != nullptr;
            if (looksLikeAuthority) {
                if (!hasSocket && !parseHostPort(authority, static_cast<size_t>(authorityEnd - authority), hostBuffer, request.port)) {
                    assignCString(errorMessage, "Invalid app endpoint host.");
                    return false;
                }
                normalizePath(suffix ? suffix : "/", pathBuffer);
                if (!hasSocket) request.endpointKind = kFrontendEndpointTcp;
            } else {
                normalizePath(url, pathBuffer);
            }
        }
    }
    if (request.host && request.host[0]) {
        if (hasSocket) {
            assignCString(errorMessage, "Specify --host only with TCP endpoints.");
            return false;
        }
        assignCString(hostBuffer, request.host);
        request.endpointKind = kFrontendEndpointTcp;
    }
    if (request.path && request.path[0]) normalizePath(request.path, pathBuffer);
    if (hasPort) request.endpointKind = kFrontendEndpointTcp;
    if (hasSocket) request.endpointKind = kFrontendEndpointLocalSocket;
    request.host = hostBuffer.data ? hostBuffer.data : "";
    request.path = pathBuffer.data ? pathBuffer.data : "/";
    return true;
}

bool parseOpenerCapabilities(const char *raw, uint32_t &out) {
    if (!raw || !raw[0]) return false;
    uint32_t flags = 0;
    const char *cursor = raw;
    while (*cursor) {
        const char *comma = strchr(cursor, ',');
        size_t length = comma ? static_cast<size_t>(comma - cursor) : strlen(cursor);
        if (length == 4 && strncmp(cursor, "view", length) == 0) {
            flags |= kOpenerCapabilityView;
        } else if (length == 6 && strncmp(cursor, "viewer", length) == 0) {
            flags |= kOpenerCapabilityView;
        } else if (length == 4 && strncmp(cursor, "edit", length) == 0) {
            flags |= kOpenerCapabilityEdit;
        } else if (length == 6 && strncmp(cursor, "editor", length) == 0) {
            flags |= kOpenerCapabilityEdit;
        } else {
            return false;
        }
        if (!comma) break;
        cursor = comma + 1;
        if (!*cursor) return false;
    }
    if ((flags & kOpenerCapabilityDefault) == 0) return false;
    out = flags;
    return true;
}

bool stderrIsTerminal() {
#ifdef _WIN32
    DWORD mode = 0;
    return GetConsoleMode(GetStdHandle(STD_ERROR_HANDLE), &mode) != 0;
#else
    return isatty(STDERR_FILENO) != 0;
#endif
}

#ifdef _WIN32
bool isServiceManagerOption(const char *arg) {
    const char *const options[] = {"--plist", "--launchd-plist", "--unit", "--systemd-unit",
                                   "--service-file", "--outerservice", "--windows-task"};
    for (const char *option : options) {
        if (strcmp(arg, option) == 0) return true;
    }
    return false;
}
#endif

bool isEndpointResource(const char *resource) {
    return strcmp(resource, "endpoint") == 0 || strcmp(resource, "app") == 0;
}

bool mapCommand(const char *resource, const char *action, uint16_t &messageType) {
    if (strcmp(resource, "backend") == 0) {
        if (strcmp(action, "upsert") == 0) messageType = kMessageBackendUpsertRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageBackendRemoveRequest;
        else if (strcmp(action, "list") == 0) messageType = kMessageBackendListRequest;
        else return false;
    } else if (isEndpointResource(resource)) {
        if (strcmp(action, "upsert") == 0) messageType = kMessageAppUpsertRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageAppRemoveRequest;
        else if (strcmp(action, "list") == 0) messageType = kMessageAppListRequest;
        else return false;
    } else if (strcmp(resource, "log") == 0) {
        if (strcmp(action, "add") == 0) messageType = kMessageLogAddRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageLogRemoveRequest;
        else if (strcmp(action, "list") == 0) messageType = kMessageLogListRequest;
        else return false;
    } else if (strcmp(resource, "content-type") == 0 || strcmp(resource, "type") == 0) {
        if (strcmp(action, "add") == 0) messageType = kMessageContentTypeAddRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageContentTypeRemoveRequest;
        else if (strcmp(action, "list") == 0) messageType = kMessageContentTypeListRequest;
        else return false;
    } else if (strcmp(resource, "opener") == 0) {
        if (strcmp(action, "upsert") == 0) messageType = kMessageOpenerUpsertRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageOpenerRemoveRequest;
        else if (strcmp(action, "list") == 0) messageType = kMessageOpenerListRequest;
        else if (strcmp(action, "query") == 0) messageType = kMessageFileOpenersQuery;
        else return false;
    } else if (strcmp(resource, "bundled-app") == 0) {
        if (strcmp(action, "install") == 0 || strcmp(action, "uninstall") == 0) {
            messageType = kMessageBundledAppControlRequest;
        } else {
            return false;
        }
    } else if (strcmp(resource, "resource") == 0) {
        if (strcmp(action, "get") == 0) messageType = kMessageResourceGetRequest;
        else if (strcmp(action, "set") == 0) messageType = kMessageResourceSetRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageResourceRemoveRequest;
        else return false;
    } else if (strcmp(resource, "container") == 0) {
        if (strcmp(action, "upsert") == 0) messageType = kMessageContainerUpsertRequest;
        else if (strcmp(action, "remove") == 0) messageType = kMessageContainerRemoveRequest;
        else if (strcmp(action, "list") == 0) messageType = kMessageContainerListRequest;
        else return false;
    } else {
        return false;
    }
    return true;
}

// Starts a list on its first option. An empty list, from a --clear option, can't be added to.
bool startContainerList(OrwvValue *&list, bool clear, const char *clearOption, Buffer &errorMessage) {
    if (list && (clear || orwv_count(list) == 0)) {
        assignCString(errorMessage, clearOption);
        appendCString(errorMessage, " can't be combined with options that add to the same list.");
        return false;
    }
    if (!list) list = orwv_array();
    return list != nullptr;
}

const OrwvValue *containerListItem(const OrwvValue *list, const char *key, const char *text) {
    for (size_t index = 0; index < orwv_count(list); index += 1) {
        const OrwvValue *item = orwv_array_at(list, index);
        char *value = orwv_copy_string(orwv_dictionary_get(item, key));
        const bool match = value && strcmp(value, text) == 0;
        free(value);
        if (match) return item;
    }
    return nullptr;
}

bool validContainerPath(const char *path) {
    if (path[0] != '/' || !path[1]) return false;
    for (const char *component = path; component && *component;) {
        component += 1;
        const char *end = strchr(component, '/');
        const size_t length = end ? static_cast<size_t>(end - component) : strlen(component);
        if (length == 0 || (length == 1 && component[0] == '.') ||
            (length == 2 && strncmp(component, "..", 2) == 0)) return false;
        component = end;
    }
    return true;
}

bool addContainerMount(CommandRequest &request, const char *specification, Buffer &errorMessage) {
    if (!startContainerList(request.mounts, false, "--clear-mounts", errorMessage)) return false;
    char text[8192];
    if (strlen(specification) >= sizeof(text)) {
        assignCString(errorMessage, "The --mount value is too long.");
        return false;
    }
    snprintf(text, sizeof(text), "%s", specification);
    bool readOnly = false;
    char *colon = strrchr(text, ':');
    if (colon && (strcmp(colon, ":ro") == 0 || strcmp(colon, ":rw") == 0)) {
        readOnly = strcmp(colon, ":ro") == 0;
        *colon = '\0';
        colon = strrchr(text, ':');
    }
    char *guest = colon ? colon + 1 : nullptr;
    if (guest) {
        *colon = '\0';
        size_t length = strlen(guest);
        if (length > 1 && guest[length - 1] == '/') guest[length - 1] = '\0';
    }
    if (!guest || !text[0] || !validContainerPath(guest)) {
        assignCString(errorMessage, "Use --mount HOST_FOLDER:/CONTAINER_FOLDER or HOST_FOLDER:/CONTAINER_FOLDER:ro.");
        return false;
    }
    if (strcmp(guest, "/var/lib/outershell/project") == 0) {
        assignCString(errorMessage, "/var/lib/outershell/project is reserved. Use --self-modifying to mount the build context there.");
        return false;
    }
#ifdef _WIN32
    char resolved[32768];
    wchar_t wide[32768], full[32768];
    bool exists = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, 32768) > 0 &&
        GetFullPathNameW(wide, 32768, full, nullptr) > 0 &&
        WideCharToMultiByte(CP_UTF8, 0, full, -1, resolved, sizeof(resolved), nullptr, nullptr) > 0;
    const DWORD attributes = exists ? GetFileAttributesW(full) : INVALID_FILE_ATTRIBUTES;
    exists = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
    const size_t resolvedLength = exists ? strlen(resolved) : 0;
    if (resolvedLength > 3 && resolved[resolvedLength - 1] == '\\') resolved[resolvedLength - 1] = '\0';
#else
    char resolved[PATH_MAX];
    struct stat status;
    const bool exists = realpath(text, resolved) && stat(resolved, &status) == 0 && S_ISDIR(status.st_mode);
#endif
    if (!exists) {
        assignCString(errorMessage, "The folder to mount does not exist: ");
        appendCString(errorMessage, text);
        return false;
    }
    if (strpbrk(resolved, ",\"\r\n") || strpbrk(guest, ",\"\r\n")) {
        assignCString(errorMessage, "Mounted folder paths can't contain commas, quotes, or line breaks.");
        return false;
    }
    if (containerListItem(request.mounts, "guestPath", guest)) {
        assignCString(errorMessage, "More than one --mount uses ");
        appendCString(errorMessage, guest);
        return false;
    }
    OrwvValue *mount = orwv_dictionary();
    orwv_dictionary_set(mount, "hostPath", orwv_string(resolved));
    orwv_dictionary_set(mount, "guestPath", orwv_string(guest));
    orwv_dictionary_set(mount, "isReadOnly", orwv_bool(readOnly));
    return orwv_array_append(request.mounts, mount);
}

bool addContainerPort(CommandRequest &request, const char *specification, Buffer &errorMessage) {
    if (!startContainerList(request.publishedPorts, false, "--clear-ports", errorMessage)) return false;
    const char *colon = strchr(specification, ':');
    char host[8] = "";
    uint32_t hostPort = 0;
    uint32_t containerPort = 0;
    if (colon && colon - specification < static_cast<ptrdiff_t>(sizeof(host))) {
        memcpy(host, specification, static_cast<size_t>(colon - specification));
    }
    if (strspn(specification, "0123456789:") != strlen(specification) ||
        !parseUInt32(host, 65535, hostPort) || !hostPort ||
        !parseUInt32(colon + 1, 65535, containerPort) || !containerPort) {
        assignCString(errorMessage, "Use --publish HOST_PORT:CONTAINER_PORT.");
        return false;
    }
    for (size_t index = 0; index < orwv_count(request.publishedPorts); index += 1) {
        int64_t other = 0;
        if (orwv_get_int(orwv_dictionary_get(orwv_array_at(request.publishedPorts, index), "hostPort"), &other) &&
            other == hostPort) {
            assignCString(errorMessage, "More than one --publish uses host port ");
            appendCString(errorMessage, host);
            return false;
        }
    }
    OrwvValue *port = orwv_dictionary();
    orwv_dictionary_set(port, "hostPort", orwv_int(hostPort));
    orwv_dictionary_set(port, "containerPort", orwv_int(containerPort));
    return orwv_array_append(request.publishedPorts, port);
}

// NAME=VALUE, or NAME to copy the value from outerctl's own environment.
bool addContainerEnvironment(CommandRequest &request, const char *specification, Buffer &errorMessage) {
    if (!startContainerList(request.environment, false, "--clear-env", errorMessage)) return false;
    const char *equals = strchr(specification, '=');
    const size_t length = equals ? static_cast<size_t>(equals - specification) : strlen(specification);
    char name[256] = "";
    bool valid = length > 0 && length < sizeof(name) && !isdigit(static_cast<unsigned char>(specification[0]));
    for (size_t index = 0; valid && index < length; index += 1) {
        const char character = specification[index];
        valid = character == '_' || (character >= '0' && character <= '9') ||
            (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
    }
    if (!valid) {
        assignCString(errorMessage, "Use --env NAME=VALUE, or --env NAME to copy the variable from this environment.");
        return false;
    }
    memcpy(name, specification, length);
    const char *value = equals ? equals + 1 : nullptr;
#ifdef _WIN32
    static char copied[65536];
    static wchar_t wideValue[32768];
    if (!value) {
        wchar_t wideName[256];
        MultiByteToWideChar(CP_UTF8, 0, name, -1, wideName, 256);
        SetLastError(ERROR_SUCCESS);
        const DWORD count = GetEnvironmentVariableW(wideName, wideValue, 32768);
        if (count < 32768 && (count || GetLastError() != ERROR_ENVVAR_NOT_FOUND) &&
            WideCharToMultiByte(CP_UTF8, 0, count ? wideValue : L"", -1, copied, sizeof(copied), nullptr, nullptr)) {
            value = copied;
        }
    }
#else
    if (!value) value = getenv(name);
#endif
    if (!value) {
        assignCString(errorMessage, "This environment variable isn't set: ");
        appendCString(errorMessage, name);
        return false;
    }
    if (containerListItem(request.environment, "name", name)) {
        assignCString(errorMessage, "More than one --env sets ");
        appendCString(errorMessage, name);
        return false;
    }
    OrwvValue *variable = orwv_dictionary();
    orwv_dictionary_set(variable, "name", orwv_string(name));
    orwv_dictionary_set(variable, "value", orwv_string(value));
    if (!orwv_dictionary_get(variable, "value")) {
        orwv_free(variable);
        assignCString(errorMessage, "Environment variable values must be UTF-8.");
        return false;
    }
    return orwv_array_append(request.environment, variable);
}

bool configuresContainer(const CommandRequest &request) {
    return request.messageType == kMessageContainerUpsertRequest &&
        (request.mounts || request.publishedPorts || request.environment);
}

bool prepareContainerRegistration(CommandRequest &request, Buffer &errorMessage) {
    if (request.displayName[0]) request.containerSetMask |= kContainerSetName;
    if (request.providerId[0] || request.runtimeName[0]) {
        if (!request.providerId[0]) {
            assignCString(errorMessage, "Use --provider together with --runtime-name.");
            return false;
        }
        request.containerSetMask |= kContainerSetRuntime;
    }
    const bool external = request.buildContextPath[0] != '\0';
    if (external && request.outerShellBuildContext) {
        assignCString(errorMessage, "Use either --build-context or --outershell-build-context, not both.");
        return false;
    }
    if (request.selfModifying >= 0 && !external && !request.outerShellBuildContext) {
        assignCString(errorMessage, "--self-modifying and --sealed need --build-context or --outershell-build-context.");
        return false;
    }
    if (request.outerShellBuildContext) {
        request.containerSetMask |= kContainerSetBuildContext;
        request.containerFlags |= kContainerOwnsBuildContext;
        if (request.selfModifying != 0) request.containerFlags |= kContainerSelfModifying;
    } else if (external) {
#ifdef _WIN32
        if (!_fullpath(request.resolvedBuildContextPath,
                       request.buildContextPath,
                       sizeof(request.resolvedBuildContextPath))) {
#else
        if (!realpath(request.buildContextPath, request.resolvedBuildContextPath)) {
#endif
            assignCString(errorMessage, "The build context folder does not exist: ");
            appendCString(errorMessage, request.buildContextPath);
            return false;
        }
        request.buildContextPath = request.resolvedBuildContextPath;
        request.containerSetMask |= kContainerSetBuildContext;
        if (request.selfModifying == 1) {
            request.containerFlags |= kContainerSelfModifying;
        }
    }
    if (request.containerSetMask == 0 && !configuresContainer(request)) {
        assignCString(errorMessage, "Nothing to register; pass --name, --provider, --build-context, or another container field.");
        return false;
    }
    return true;
}

// An absolute path for PATH, which need not exist: ~ and ~/... are the home
// folder, and a relative path is relative to the current folder. Opener
// queries infer a file's type from its contents as well as its name, and
// outershelld reads the file from its own current folder.
bool absoluteFilePath(const char *path, char *resolved, size_t size) {
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
#else
    const char *home = getenv("HOME");
#endif
    char expanded[4096];
    if (path[0] == '~' && (path[1] == '\0' || path[1] == '/' || path[1] == '\\')) {
        if (!home || !home[0]) return false;
        if (snprintf(expanded, sizeof(expanded), "%s%s", home, path + 1) >= static_cast<int>(sizeof(expanded))) return false;
        path = expanded;
    }
#ifdef _WIN32
    wchar_t wide[4096], full[4096];
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 4096) > 0 && _wfullpath(full, wide, 4096) &&
        WideCharToMultiByte(CP_UTF8, 0, full, -1, resolved, static_cast<int>(size), nullptr, nullptr) > 0;
#else
    if (path[0] == '/') return snprintf(resolved, size, "%s", path) < static_cast<int>(size);
    char current[4096];
    if (!getcwd(current, sizeof(current))) return false;
    if (path[0] == '.' && path[1] == '/') path += 2;
    if (strcmp(path, ".") == 0) return snprintf(resolved, size, "%s", current) < static_cast<int>(size);
    return snprintf(resolved, size, "%s/%s", strcmp(current, "/") ? current : "", path) < static_cast<int>(size);
#endif
}

bool parseCommandRequest(int argc, char *argv[], CommandRequest &request, Buffer &errorMessage) {
    if (argc < 3) {
        assignCString(errorMessage, "Usage: outerctl <resource> <action> [options]");
        return false;
    }
    if (!mapCommand(argv[1], argv[2], request.messageType)) {
        assignCString(errorMessage, "Unknown outerctl command.");
        return false;
    }
    request.action = argv[2];
    if (strcmp(argv[1], "app") == 0 && stderrIsTerminal()) {
        fprintf(stderr, "note: 'outerctl app' is deprecated; use 'outerctl endpoint %s'.\n", argv[2]);
    }

    for (int i = 3; i < argc; i += 1) {
        const char *arg = argv[i];
#define REQUIRE_VALUE(name, target) do { \
            if (i + 1 >= argc) { \
                assignCString(errorMessage, "Missing value for " name); \
                return false; \
            } \
            target = argv[++i]; \
        } while (0)
#ifdef _WIN32
        if (isServiceManagerOption(arg) && strcmp(arg, "--windows-task") != 0) {
            assignCString(errorMessage, arg);
            appendCString(errorMessage, " is not supported on Windows. Use --windows-task.");
            return false;
        }
#else
        if (strcmp(arg, "--windows-task") == 0) {
            assignCString(errorMessage, "--windows-task is only supported on Windows.");
            return false;
        }
#endif
        if (strcmp(arg, "--backend") == 0) {
            REQUIRE_VALUE("--backend", request.backend);
        } else if (strcmp(arg, "--name") == 0) {
            REQUIRE_VALUE("--name", request.displayName);
        } else if (strcmp(arg, "--windows-task") == 0) {
            if (request.hasServiceManagerPath) {
                assignCString(errorMessage, "Specify only one service-manager value.");
                return false;
            }
            REQUIRE_VALUE("--windows-task", request.serviceManagerPath);
            request.hasServiceManagerPath = true;
            request.flags |= kFlagWindowsTaskEntry;
        } else if (strcmp(arg, "--plist") == 0 || strcmp(arg, "--launchd-plist") == 0) {
            if (request.hasServiceManagerPath) {
                assignCString(errorMessage, "Specify only one service-manager value.");
                return false;
            }
            REQUIRE_VALUE("--plist", request.serviceManagerPath);
            request.hasServiceManagerPath = true;
        } else if (strcmp(arg, "--unit") == 0 || strcmp(arg, "--systemd-unit") == 0) {
            if (request.hasServiceManagerPath) {
                assignCString(errorMessage, "Specify only one service-manager value.");
                return false;
            }
            REQUIRE_VALUE("--unit", request.serviceManagerPath);
            request.hasServiceManagerPath = true;
        } else if (strcmp(arg, "--service-file") == 0 || strcmp(arg, "--outerservice") == 0) {
            if (request.hasServiceManagerPath) {
                assignCString(errorMessage, "Specify only one service-manager value.");
                return false;
            }
            REQUIRE_VALUE("--service-file", request.serviceManagerPath);
            request.hasServiceManagerPath = true;
            request.flags |= kFlagOuterServiceEntry;
        } else if (strcmp(arg, "--path") == 0) {
            if (isEndpointResource(argv[1])) {
                REQUIRE_VALUE("--path", request.path);
            } else {
                REQUIRE_VALUE("--path", request.logPath);
            }
        } else if (strcmp(arg, "--url") == 0) {
            REQUIRE_VALUE("--url", request.url);
        } else if (strcmp(arg, "--host") == 0) {
            REQUIRE_VALUE("--host", request.host);
        } else if (strcmp(arg, "--scheme") == 0) {
            const char *rawScheme = nullptr;
            REQUIRE_VALUE("--scheme", rawScheme);
            if (strcmp(rawScheme, "https") == 0) request.endpointScheme = kFrontendSchemeHttps;
            else if (strcmp(rawScheme, "http") == 0) request.endpointScheme = kFrontendSchemeHttp;
            else {
                assignCString(errorMessage, "Invalid app endpoint scheme.");
                return false;
            }
        } else if (strcmp(arg, "--endpoint-id") == 0 || strcmp(arg, "--frontend-id") == 0 || strcmp(arg, "--id") == 0) {
            REQUIRE_VALUE("--endpoint-id", request.frontendId);
        } else if (strcmp(arg, "--icon-path") == 0 || strcmp(arg, "--icon-file") == 0) {
            REQUIRE_VALUE("--icon-path", request.iconPath);
        } else if (strcmp(arg, "--socket-path") == 0) {
            REQUIRE_VALUE("--socket-path", request.socketPath);
        } else if (strcmp(arg, "--external-socket-path") == 0) {
            REQUIRE_VALUE("--external-socket-path", request.externalSocketPath);
        } else if (strcmp(arg, "--file") == 0 && request.messageType == kMessageFileOpenersQuery) {
            REQUIRE_VALUE("--file", request.filePath);
        } else if (strcmp(arg, "--content-type") == 0 || strcmp(arg, "--type") == 0) {
            REQUIRE_VALUE("--content-type", request.contentType);
        } else if (strcmp(arg, "--conforms-to") == 0) {
            REQUIRE_VALUE("--conforms-to", request.conformsTo);
        } else if (strcmp(arg, "--extensions") == 0) {
            REQUIRE_VALUE("--extensions", request.extensions);
        } else if (strcmp(arg, "--mime-types") == 0) {
            REQUIRE_VALUE("--mime-types", request.mimeTypes);
        } else if (strcmp(arg, "--url-template") == 0) {
            REQUIRE_VALUE("--url-template", request.urlTemplate);
        } else if (strcmp(arg, "--capabilities") == 0) {
            const char *rawCapabilities = nullptr;
            REQUIRE_VALUE("--capabilities", rawCapabilities);
            if (!parseOpenerCapabilities(rawCapabilities, request.openerCapabilities)) {
                assignCString(errorMessage, "Invalid opener capabilities.");
                return false;
            }
        } else if (strcmp(arg, "--port") == 0) {
            const char *rawPort = nullptr;
            REQUIRE_VALUE("--port", rawPort);
            uint32_t port = 0;
            if (!parseUInt32(rawPort, 65535, port) || port == 0) {
                assignCString(errorMessage, "Invalid port.");
                return false;
            }
            request.port = port;
        } else if (strcmp(arg, "--rank") == 0) {
            const char *rawRank = nullptr;
            REQUIRE_VALUE("--rank", rawRank);
            uint32_t rank = 0;
            if (!parseUInt32(rawRank, INT32_MAX, rank)) {
                assignCString(errorMessage, "Invalid rank.");
                return false;
            }
            request.rank = rank;
        } else if (strcmp(arg, "--outershell-owns") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--outershell-owns", raw);
            if (truthy(raw)) request.flags |= kFlagOwnsServiceManagerEntry;
        } else if (strcmp(arg, "--icons") == 0) {
            request.usedDeprecatedIcons = true;
        } else if (strcmp(arg, "--scope") == 0) {
            REQUIRE_VALUE("--scope", request.scope);
            if (strcmp(request.scope, "user") != 0 && strcmp(request.scope, "system") != 0) {
                assignCString(errorMessage, "Invalid bundled-app scope; use user or system.");
                return false;
            }
        } else if (strcmp(arg, "--stage-root") == 0) {
            REQUIRE_VALUE("--stage-root", request.stageRoot);
        } else if (strcmp(arg, "--sudo-password-stdin") == 0) {
            request.readSudoPasswordFromStdin = true;
        } else if (strcmp(arg, "--key") == 0) {
            REQUIRE_VALUE("--key", request.resourceKey);
        } else if (strcmp(arg, "--container") == 0) {
            REQUIRE_VALUE("--container", request.containerIdentifier);
        } else if (strcmp(arg, "--provider") == 0) {
            REQUIRE_VALUE("--provider", request.providerId);
        } else if (strcmp(arg, "--runtime-name") == 0) {
            REQUIRE_VALUE("--runtime-name", request.runtimeName);
        } else if (strcmp(arg, "--build-context") == 0) {
            REQUIRE_VALUE("--build-context", request.buildContextPath);
        } else if (strcmp(arg, "--outershell-build-context") == 0) {
            request.outerShellBuildContext = true;
        } else if (strcmp(arg, "--self-modifying") == 0) {
            request.selfModifying = 1;
        } else if (strcmp(arg, "--sealed") == 0) {
            request.selfModifying = 0;
        } else if (strcmp(arg, "--outershell-owns-runtime") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--outershell-owns-runtime", raw);
            if (truthy(raw)) request.containerFlags |= kContainerOwnsRuntime;
            request.containerSetMask |= kContainerSetOwnsRuntime;
        } else if (strcmp(arg, "--cpus") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--cpus", raw);
            if (!parseUInt32(raw, 1024, request.cpus) || request.cpus == 0) {
                assignCString(errorMessage, "Invalid --cpus value.");
                return false;
            }
            request.containerSetMask |= kContainerSetCPUs;
        } else if (strcmp(arg, "--memory-mb") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--memory-mb", raw);
            if (!parseUInt32(raw, 1073741824, request.memoryInMB) || request.memoryInMB == 0) {
                assignCString(errorMessage, "Invalid --memory-mb value.");
                return false;
            }
            request.containerSetMask |= kContainerSetMemory;
        } else if (strcmp(arg, "--mount") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--mount", raw);
            if (!addContainerMount(request, raw, errorMessage)) return false;
        } else if (strcmp(arg, "--publish") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--publish", raw);
            if (!addContainerPort(request, raw, errorMessage)) return false;
        } else if (strcmp(arg, "--env") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--env", raw);
            if (!addContainerEnvironment(request, raw, errorMessage)) return false;
        } else if (strcmp(arg, "--clear-mounts") == 0) {
            if (!startContainerList(request.mounts, true, arg, errorMessage)) return false;
        } else if (strcmp(arg, "--clear-ports") == 0) {
            if (!startContainerList(request.publishedPorts, true, arg, errorMessage)) return false;
        } else if (strcmp(arg, "--clear-env") == 0) {
            if (!startContainerList(request.environment, true, arg, errorMessage)) return false;
        } else if (strcmp(arg, "--created-at-milliseconds") == 0) {
            const char *raw = nullptr;
            REQUIRE_VALUE("--created-at-milliseconds", raw);
            char *end = nullptr;
            unsigned long long value = strtoull(raw, &end, 10);
            if (!end || *end != '\0') {
                assignCString(errorMessage, "Invalid --created-at-milliseconds value.");
                return false;
            }
            request.createdAtMilliseconds = static_cast<uint64_t>(value);
            request.containerSetMask |= kContainerSetCreatedAt;
        } else {
            errorMessage.size = 0;
            if (errorMessage.data) errorMessage.data[0] = '\0';
            appendCString(errorMessage, "Unknown argument: ");
            appendCString(errorMessage, arg);
            return false;
        }
#undef REQUIRE_VALUE
    }
    if (request.messageType == kMessageBundledAppControlRequest) {
        if (!request.backend[0]) {
            assignCString(errorMessage, "Missing bundled-app backend identifier.");
            return false;
        }
        if (!request.scope[0]) request.scope = "user";
        if (strcmp(request.action, "install") == 0 && !request.stageRoot[0]) {
            assignCString(errorMessage, "Missing --stage-root for bundled-app install.");
            return false;
        }
    }
    if ((request.messageType == kMessageResourceGetRequest ||
         request.messageType == kMessageResourceSetRequest ||
         request.messageType == kMessageResourceRemoveRequest) &&
        !request.resourceKey[0]) {
        assignCString(errorMessage, "Missing resource key.");
        return false;
    }
    if ((request.messageType == kMessageContainerUpsertRequest ||
         request.messageType == kMessageContainerRemoveRequest) &&
        !request.containerIdentifier[0]) {
        assignCString(errorMessage, "Missing container identifier.");
        return false;
    }
    if (request.messageType == kMessageContainerUpsertRequest &&
        !prepareContainerRegistration(request, errorMessage)) {
        return false;
    }
    if (request.messageType == kMessageFileOpenersQuery) {
        if (!request.filePath[0] && !request.contentType[0]) {
            assignCString(errorMessage, "Usage: outerctl opener query --file PATH [--content-type TYPE]\n"
                                        "       outerctl opener query --content-type TYPE");
            return false;
        }
        if (request.filePath[0] && !absoluteFilePath(request.filePath, request.resolvedFilePath,
                                                     sizeof(request.resolvedFilePath))) {
            assignCString(errorMessage, "Could not resolve the path: ");
            appendCString(errorMessage, request.filePath);
            return false;
        }
        if (request.filePath[0]) request.filePath = request.resolvedFilePath;
    }
    return true;
}

bool appendStringRefs(Buffer &message, const char *const *values, size_t count) {
    const size_t refsOffset = message.size;
    if (!appendZeroBytes(message, count * 8)) return false;
    for (size_t i = 0; i < count; i += 1) {
        if (!appendOuterctlApiStringRef(message, refsOffset + i * 8, values[i])) return false;
    }
    return true;
}

bool appendCommandRequestMessage(Buffer &message, const CommandRequest &request) {
    bool ok = appendLittleEndianUInt16(message, request.messageType);
    switch (request.messageType) {
    case kMessageBackendUpsertRequest: {
        const char *values[] = {request.backend, request.displayName, request.serviceManagerPath};
        ok = ok && appendLittleEndianUInt16(message, request.flags) && appendStringRefs(message, values, 3);
        break;
    }
    case kMessageBackendRemoveRequest:
    case kMessageBackendListRequest:
    case kMessageAppListRequest:
    case kMessageLogListRequest: {
        const char *values[] = {request.backend};
        ok = ok && appendStringRefs(message, values, 1);
        break;
    }
    case kMessageAppUpsertRequest: {
        const char *values[] = {request.backend, request.frontendId, request.displayName, request.path, request.host, request.socketPath, request.iconPath, "", request.externalSocketPath};
        ok = ok &&
            appendLittleEndianUInt16(message, request.endpointKind) &&
            appendLittleEndianUInt16(message, request.endpointScheme) &&
            appendLittleEndianUInt16(message, request.endpointFlags) &&
            appendLittleEndianUInt16(message, static_cast<uint16_t>(request.port)) &&
            appendStringRefs(message, values, 9);
        break;
    }
    case kMessageAppRemoveRequest: {
        const char *values[] = {request.backend, request.frontendId, request.socketPath};
        ok = ok && appendLittleEndianUInt32(message, request.port) && appendStringRefs(message, values, 3);
        break;
    }
    case kMessageLogAddRequest:
    case kMessageLogRemoveRequest: {
        const char *values[] = {request.backend, request.logPath};
        ok = ok && appendStringRefs(message, values, 2);
        break;
    }
    case kMessageContentTypeAddRequest: {
        const size_t fieldsOffset = message.size;
        ok = ok &&
            appendZeroBytes(message, 48) &&
            appendOuterctlApiStringRef(message, fieldsOffset, request.backend) &&
            appendOuterctlApiStringRef(message, fieldsOffset + 8, request.contentType) &&
            appendOuterctlApiStringRef(message, fieldsOffset + 16, request.displayName) &&
            appendOuterctlApiStringListRef(message, fieldsOffset + 24, request.conformsTo) &&
            appendOuterctlApiStringListRef(message, fieldsOffset + 32, request.extensions) &&
            appendOuterctlApiStringListRef(message, fieldsOffset + 40, request.mimeTypes);
        break;
    }
    case kMessageContentTypeRemoveRequest:
    case kMessageContentTypeListRequest: {
        const char *values[] = {request.backend, request.contentType};
        ok = ok && appendStringRefs(message, values, 2);
        break;
    }
    case kMessageOpenerUpsertRequest: {
        const char *values[] = {request.backend, request.frontendId, request.contentType, request.urlTemplate};
        ok = ok &&
            appendLittleEndianUInt32(message, request.rank) &&
            appendLittleEndianUInt32(message, request.openerCapabilities) &&
            appendStringRefs(message, values, 4);
        break;
    }
    case kMessageFileOpenersQuery: {
        const char *values[] = {request.filePath, request.contentType, ""};
        ok = ok && appendStringRefs(message, values, 3);
        break;
    }
    case kMessageOpenerRemoveRequest:
    case kMessageOpenerListRequest: {
        const char *values[] = {request.backend, request.frontendId, request.contentType};
        ok = ok && appendStringRefs(message, values, 3);
        break;
    }
    case kMessageBundledAppControlRequest: {
        const char *values[] = {request.action, request.backend, request.scope, request.stageRoot, request.sudoPassword};
        ok = ok && appendStringRefs(message, values, 5);
        break;
    }
    case kMessageResourceGetRequest:
    case kMessageResourceRemoveRequest: {
        const char *values[] = {request.resourceKey};
        ok = ok && appendStringRefs(message, values, 1);
        break;
    }
    case kMessageResourceSetRequest: {
        const size_t refsOffset = message.size;
        ok = ok &&
            appendZeroBytes(message, 16) &&
            appendOuterctlApiStringRef(message, refsOffset, request.resourceKey) &&
            appendOuterctlApiStringRefBytes(message,
                                            refsOffset + 8,
                                            request.resourceData,
                                            request.resourceDataLength);
        break;
    }
    case kMessageContainerUpsertRequest: {
        const char *values[] = {
            request.containerIdentifier,
            request.displayName,
            request.providerId,
            request.runtimeName,
            request.buildContextPath
        };
        ok = ok &&
            appendLittleEndianUInt16(message, 0) &&
            appendLittleEndianUInt32(message, request.containerFlags) &&
            appendLittleEndianUInt32(message, request.containerSetMask) &&
            appendLittleEndianUInt32(message, request.cpus) &&
            appendLittleEndianUInt32(message, request.memoryInMB) &&
            appendLittleEndianUInt64(message, request.createdAtMilliseconds) &&
            appendStringRefs(message, values, 5);
        break;
    }
    case kMessageContainerRemoveRequest:
    case kMessageContainerListRequest: {
        const char *values[] = {request.containerIdentifier};
        ok = ok && appendStringRefs(message, values, 1);
        break;
    }
    default:
        ok = false;
        break;
    }
    return ok;
}

uint16_t listResponseTypeForRequest(uint16_t messageType) {
    switch (messageType) {
    case kMessageBackendListRequest:
        return kMessageBackendListResponse;
    case kMessageAppListRequest:
        return kMessageAppListResponse;
    case kMessageLogListRequest:
        return kMessageLogListResponse;
    case kMessageContentTypeListRequest:
        return kMessageContentTypeListResponse;
    case kMessageOpenerListRequest:
        return kMessageOpenerListResponse;
    case kMessageContainerListRequest:
        return kMessageContainerListResponse;
    default:
        return 0;
    }
}

// The openers of a file or content type, from a fileOpenersQuery response.
bool writeFileOpenersResponse(const Buffer &response, int &exitStatus, Buffer &errorMessage) {
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(response.data);
    Buffer errorBuffer;
    bool ok = response.size >= 18 && readOuterctlApiStringRef(response, 6, errorBuffer);
    if (!ok) {
        freeBuffer(errorBuffer);
        assignCString(errorMessage, "outershelld API opener query response is invalid.");
        return false;
    }
    exitStatus = static_cast<int>(readLittleEndianUInt32(bytes + 2));
    if (exitStatus != 0) {
        if (errorBuffer.size > 0) fwrite(errorBuffer.data, 1, errorBuffer.size, stderr);
        if (errorBuffer.size == 0 || errorBuffer.data[errorBuffer.size - 1] != '\n') fputc('\n', stderr);
        freeBuffer(errorBuffer);
        return true;
    }
    freeBuffer(errorBuffer);
    const char *headers[] = {"content_type", "service_id", "display_name", "socket_path", "url", "capabilities"};
    const uint32_t rowCount = readLittleEndianUInt32(bytes + 14);
    ok = writeTsvHeaders(headers, sizeof(headers) / sizeof(headers[0]));
    for (uint32_t row = 0; ok && row < rowCount; row += 1) {
        const size_t offset = 18 + static_cast<size_t>(row) * 44;
        if (offset + 44 > response.size) {
            ok = false;
            break;
        }
        const size_t refs[] = {0, 8, 16, 24, 32};
        ok = writeTsvRefs(response, offset, refs, sizeof(refs) / sizeof(refs[0])) &&
            fputc('\t', stdout) != EOF &&
            writeOpenerCapabilities(readLittleEndianUInt32(bytes + offset + 40)) &&
            fputc('\n', stdout) != EOF;
    }
    if (!ok) assignCString(errorMessage, "outershelld API opener query response is invalid.");
    return ok;
}

bool writeRegistryListResponse(const CommandRequest &request, const Buffer &response, int &exitStatus, Buffer &errorMessage) {
    if (response.size < 22) {
        assignCString(errorMessage, "outershelld API list response frame is invalid.");
        return false;
    }
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(response.data);
    const uint16_t responseType = readLittleEndianUInt16(bytes);
    const uint16_t expectedResponseType = listResponseTypeForRequest(request.messageType);
    if (responseType != expectedResponseType) {
        assignCString(errorMessage, "outershelld API list response type is invalid.");
        return false;
    }

    exitStatus = static_cast<int>(readLittleEndianUInt32(bytes + 2));
    Buffer errorBuffer;
    bool ok = readOuterctlApiStringRef(response, 6, errorBuffer);
    const uint32_t rowCount = readLittleEndianUInt32(bytes + 14);
    const uint32_t responseRowSize = readLittleEndianUInt32(bytes + 18);
    if (!ok) {
        freeBuffer(errorBuffer);
        assignCString(errorMessage, "outershelld API list response payload is invalid.");
        return false;
    }
    if (exitStatus != 0) {
        if (errorBuffer.size > 0) fwrite(errorBuffer.data, 1, errorBuffer.size, stderr);
        if (errorBuffer.size == 0 || errorBuffer.data[errorBuffer.size - 1] != '\n') fputc('\n', stderr);
        freeBuffer(errorBuffer);
        return true;
    }
    freeBuffer(errorBuffer);

    const char *backendHeaders[] = {"service_id", "display_name", "unit_name", "unit_path", "owns_unit"};
    const char *appHeaders[] = {"frontend_id", "service_id", "display_name", "endpoint_kind", "scheme", "host", "port", "socket_path", "external_socket_path", "path", "url", "icon_path"};
    const char *logHeaders[] = {"path", "service_id"};
    const char *contentTypeHeaders[] = {"service_id", "identifier", "display_name", "conforms_to", "extensions", "mime_types"};
    const char *openerHeaders[] = {"content_type", "frontend_id", "url_template", "rank", "capabilities"};
    const char *containerHeaders[] = {
        "container_id", "display_name", "provider", "runtime_name", "build_context",
        "owns_runtime", "owns_build_context", "self_modifying", "cpus", "memory_mb", "created_at_milliseconds"
    };

    size_t minimumRowSize = 0;
    size_t rowBase = 22;
    switch (responseType) {
    case kMessageBackendListResponse:
        minimumRowSize = 36;
        if (responseRowSize < minimumRowSize) {
            ok = false;
            break;
        }
        ok = writeTsvHeaders(backendHeaders, sizeof(backendHeaders) / sizeof(backendHeaders[0]));
        for (uint32_t row = 0; ok && row < rowCount; row += 1) {
            const size_t offset = rowBase + static_cast<size_t>(row) * responseRowSize;
            if (offset + minimumRowSize > response.size) {
                ok = false;
                break;
            }
            const size_t refs[] = {4, 12, 20, 28};
            ok = writeTsvRefs(response, offset, refs, sizeof(refs) / sizeof(refs[0])) &&
                fputc('\t', stdout) != EOF &&
                writeTsvString(readLittleEndianUInt32(bytes + offset) ? "1" : "0") &&
                fputc('\n', stdout) != EOF;
        }
        break;
    case kMessageAppListResponse:
        minimumRowSize = 88;
        if (responseRowSize < minimumRowSize) {
            ok = false;
            break;
        }
        ok = writeTsvHeaders(appHeaders, sizeof(appHeaders) / sizeof(appHeaders[0]));
        for (uint32_t row = 0; ok && row < rowCount; row += 1) {
            const size_t offset = rowBase + static_cast<size_t>(row) * responseRowSize;
            if (offset + minimumRowSize > response.size) {
                ok = false;
                break;
            }
            char kindBuffer[16];
            char schemeBuffer[16];
            char portBuffer[32];
            snprintf(kindBuffer, sizeof(kindBuffer), "%u", readLittleEndianUInt16(bytes + offset));
            snprintf(schemeBuffer, sizeof(schemeBuffer), "%u", readLittleEndianUInt16(bytes + offset + 2));
            snprintf(portBuffer, sizeof(portBuffer), "%u", readLittleEndianUInt16(bytes + offset + 6));
            const size_t firstRefs[] = {8, 16, 24};
            const size_t lastRefs[] = {40, 48, 56, 64, 72};
            ok = writeTsvRefs(response, offset, firstRefs, sizeof(firstRefs) / sizeof(firstRefs[0])) &&
                fputc('\t', stdout) != EOF &&
                writeTsvString(kindBuffer) &&
                fputc('\t', stdout) != EOF &&
                writeTsvString(schemeBuffer) &&
                fputc('\t', stdout) != EOF &&
                writeTsvRef(response, offset + 32) &&
                fputc('\t', stdout) != EOF &&
                writeTsvString(portBuffer);
            for (size_t i = 0; ok && i < sizeof(lastRefs) / sizeof(lastRefs[0]); i += 1) {
                ok = fputc('\t', stdout) != EOF && writeTsvRef(response, offset + lastRefs[i]);
            }
            if (ok) ok = fputc('\n', stdout) != EOF;
        }
        break;
    case kMessageLogListResponse:
        minimumRowSize = 16;
        if (responseRowSize < minimumRowSize) {
            ok = false;
            break;
        }
        ok = writeTsvHeaders(logHeaders, sizeof(logHeaders) / sizeof(logHeaders[0]));
        for (uint32_t row = 0; ok && row < rowCount; row += 1) {
            const size_t offset = rowBase + static_cast<size_t>(row) * responseRowSize;
            if (offset + minimumRowSize > response.size) {
                ok = false;
                break;
            }
            const size_t refs[] = {0, 8};
            ok = writeTsvRefRow(response, offset, refs, sizeof(refs) / sizeof(refs[0]));
        }
        break;
    case kMessageContentTypeListResponse:
        minimumRowSize = 48;
        if (responseRowSize < minimumRowSize) {
            ok = false;
            break;
        }
        ok = writeTsvHeaders(contentTypeHeaders, sizeof(contentTypeHeaders) / sizeof(contentTypeHeaders[0]));
        for (uint32_t row = 0; ok && row < rowCount; row += 1) {
            const size_t offset = rowBase + static_cast<size_t>(row) * responseRowSize;
            if (offset + minimumRowSize > response.size) {
                ok = false;
                break;
            }
            const size_t refs[] = {0, 8, 16};
            const size_t lists[] = {24, 32, 40};
            ok = writeTsvRefs(response, offset, refs, sizeof(refs) / sizeof(refs[0]));
            for (size_t i = 0; ok && i < sizeof(lists) / sizeof(lists[0]); i += 1) {
                ok = fputc('\t', stdout) != EOF && writeTsvStringListRef(response, offset + lists[i]);
            }
            if (ok) ok = fputc('\n', stdout) != EOF;
        }
        break;
    case kMessageOpenerListResponse:
        minimumRowSize = 32;
        if (responseRowSize < minimumRowSize) {
            ok = false;
            break;
        }
        ok = writeTsvHeaders(openerHeaders, sizeof(openerHeaders) / sizeof(openerHeaders[0]));
        for (uint32_t row = 0; ok && row < rowCount; row += 1) {
            const size_t offset = rowBase + static_cast<size_t>(row) * responseRowSize;
            if (offset + minimumRowSize > response.size) {
                ok = false;
                break;
            }
            char rankBuffer[32];
            snprintf(rankBuffer, sizeof(rankBuffer), "%u", readLittleEndianUInt32(bytes + offset));
            const size_t refs[] = {4, 12, 20};
            ok = writeTsvRefs(response, offset, refs, sizeof(refs) / sizeof(refs[0])) &&
                fputc('\t', stdout) != EOF &&
                writeTsvString(rankBuffer) &&
                fputc('\t', stdout) != EOF &&
                writeOpenerCapabilities(readLittleEndianUInt32(bytes + offset + 28)) &&
                fputc('\n', stdout) != EOF;
        }
        break;
    case kMessageContainerListResponse:
        minimumRowSize = 64;
        if (responseRowSize < minimumRowSize) {
            ok = false;
            break;
        }
        ok = writeTsvHeaders(containerHeaders, sizeof(containerHeaders) / sizeof(containerHeaders[0]));
        for (uint32_t row = 0; ok && row < rowCount; row += 1) {
            const size_t offset = rowBase + static_cast<size_t>(row) * responseRowSize;
            if (offset + minimumRowSize > response.size) {
                ok = false;
                break;
            }
            const uint32_t flags = readLittleEndianUInt32(bytes + offset);
            char cpusBuffer[16];
            char memoryBuffer[16];
            char createdBuffer[32];
            snprintf(cpusBuffer, sizeof(cpusBuffer), "%u", readLittleEndianUInt32(bytes + offset + 4));
            snprintf(memoryBuffer, sizeof(memoryBuffer), "%u", readLittleEndianUInt32(bytes + offset + 8));
            snprintf(createdBuffer, sizeof(createdBuffer), "%llu",
                     static_cast<unsigned long long>(readLittleEndianUInt32(bytes + offset + 16)) |
                     (static_cast<unsigned long long>(readLittleEndianUInt32(bytes + offset + 20)) << 32));
            const char *fields[] = {
                flags & kContainerOwnsRuntime ? "1" : "0",
                flags & kContainerOwnsBuildContext ? "1" : "0",
                flags & kContainerSelfModifying ? "1" : "0",
                cpusBuffer,
                memoryBuffer,
                createdBuffer
            };
            const size_t refs[] = {24, 32, 40, 48, 56};
            ok = writeTsvRefs(response, offset, refs, sizeof(refs) / sizeof(refs[0]));
            for (size_t field = 0; ok && field < sizeof(fields) / sizeof(fields[0]); field += 1) {
                ok = fputc('\t', stdout) != EOF && writeTsvString(fields[field]);
            }
            if (ok) ok = fputc('\n', stdout) != EOF;
        }
        break;
    default:
        ok = false;
        break;
    }
    if (!ok) assignCString(errorMessage, "outershelld API list response payload is invalid.");
    return ok;
}

bool tryOuterctlApi(const CommandRequest &request, int &exitStatus, Buffer &errorMessage) {
    ApiConnection fd = kInvalidApiConnection;
    if (!openOuterctlApi(fd, errorMessage)) return false;

    Buffer message;
    bool ok = appendCommandRequestMessage(message, request);
    if (!ok || message.size > UINT32_MAX) {
        freeBuffer(message);
        closeApiConnection(fd);
        assignCString(errorMessage, "Failed to encode outershelld API request.");
        return false;
    }

    uint8_t lengthPrefix[4];
    writeLittleEndianUInt32(lengthPrefix, static_cast<uint32_t>(message.size));
    ok = writeExact(fd, lengthPrefix, sizeof(lengthPrefix)) &&
        writeExact(fd, message.data, message.size);
    freeBuffer(message);
    if (!ok) {
        closeApiConnection(fd);
        setTransportError(errorMessage, "Failed to write outershelld API request: ");
        return false;
    }

    uint8_t responseLengthBytes[4];
    if (!readExact(fd, responseLengthBytes, sizeof(responseLengthBytes))) {
        closeApiConnection(fd);
        setTransportError(errorMessage, "Failed to read outershelld API response header: ");
        return false;
    }
    const uint32_t responseLength = readLittleEndianUInt32(responseLengthBytes);
    if (responseLength < 18 || responseLength > kOuterctlApiMaxFrameLength) {
        closeApiConnection(fd);
        assignCString(errorMessage, "outershelld API response frame is invalid.");
        return false;
    }

    Buffer response;
    ok = reserveBuffer(response, responseLength) && readExact(fd, response.data, responseLength);
    closeApiConnection(fd);
    if (!ok) {
        freeBuffer(response);
        setTransportError(errorMessage, "Failed to read outershelld API response: ");
        return false;
    }
    response.size = responseLength;
    response.data[response.size] = '\0';

    const uint8_t *responseBytes = reinterpret_cast<const uint8_t *>(response.data);
    const uint16_t responseType = readLittleEndianUInt16(responseBytes);
    if (request.messageType == kMessageFileOpenersQuery && responseType == kMessageFileOpenersResponse) {
        ok = writeFileOpenersResponse(response, exitStatus, errorMessage);
        freeBuffer(response);
        return ok;
    }
    const uint16_t expectedListResponseType = listResponseTypeForRequest(request.messageType);
    if (expectedListResponseType != 0) {
        ok = writeRegistryListResponse(request, response, exitStatus, errorMessage);
        freeBuffer(response);
        return ok;
    }
    if (responseType != kMessageCommandResponse) {
        freeBuffer(response);
        assignCString(errorMessage, "outershelld API response type is invalid.");
        return false;
    }
    exitStatus = static_cast<int>(readLittleEndianUInt32(responseBytes + 2));
    Buffer stdoutBuffer;
    Buffer stderrBuffer;
    ok = readOuterctlApiStringRef(response, 6, stdoutBuffer) &&
        readOuterctlApiStringRef(response, 14, stderrBuffer);
    if (ok && stdoutBuffer.size > 0) fwrite(stdoutBuffer.data, 1, stdoutBuffer.size, stdout);
    if (ok && stderrBuffer.size > 0) fwrite(stderrBuffer.data, 1, stderrBuffer.size, stderr);
    freeBuffer(stdoutBuffer);
    freeBuffer(stderrBuffer);
    freeBuffer(response);
    if (!ok) assignCString(errorMessage, "outershelld API response payload is invalid.");
    return ok;
}

#ifndef _WIN32
struct ImageAppRequest {
    const char *startMode = "manual";
    bool needsAddress = false;
    const char *id = "";
    const char *displayName = "";
    const char *url = "/";
    const char *workingDirectory = "/root";
    const char *socketArgument = "";
    const char *iconPath = "";
    const char *root = "/";
    const char *ready = "http";
    uint32_t tcpPort = 0;
    int commandIndex = 0;
};

void printImageAddEndpointUsage(FILE *stream) {
    fputs(
        "Usage: outerctl image add-endpoint --id ID --name NAME (--port PORT | --socket-argument OPTION) [options]\n"
        "                                   -- EXECUTABLE [ARGUMENTS...]\n"
        "Older shorthand for outerctl image backend upsert + outerctl image endpoint upsert:\n"
        "the backend org.outershell.image.ID with its server, and its endpoint\n"
        "org.outershell.image.ID:main.\n"
        "Options:\n"
        "  --port PORT                The server listens on 127.0.0.1:PORT; Outer Shell serves it\n"
        "                             at the endpoint's Unix socket (alias: --tcp-port)\n"
        "  --socket-argument OPTION   Append OPTION=<unix socket path> to the command; the server\n"
        "                             listens on that socket itself\n"
        "  --ready http|connect       When the server is ready: it answers an HTTP request with any\n"
        "                             status (default), or it accepts a connection\n"
        "  --url PATH                 Initial endpoint URL (default: /)\n"
        "  --working-directory PATH   Server working directory (default: /root)\n"
        "  --start manual|eager       Start when opened or at container boot (default: manual)\n"
        "  --needs-address            Don't start until OUTERSHELL_APP_ORIGINS is known\n"
        "  --icon-path PATH           Icon path inside the image\n"
        "outerctl image add-app is another name for it.\n",
        stream
    );
}

bool parseImageOption(int &index,
                      int argc,
                      char *argv[],
                      const char *name,
                      const char *&value) {
    const char *argument = argv[index];
    const size_t nameLength = strlen(name);
    if (strcmp(argument, name) == 0) {
        if (index + 1 >= argc) return false;
        value = argv[++index];
        return true;
    }
    if (strncmp(argument, name, nameLength) == 0 && argument[nameLength] == '=') {
        value = argument + nameLength + 1;
        return true;
    }
    return false;
}

bool isImageAppIdentifier(const char *value) {
    if (!value || !value[0] || strlen(value) > 48 || strcmp(value, ".") == 0 ||
        strcmp(value, "..") == 0) {
        return false;
    }
    for (const char *cursor = value; *cursor; cursor += 1) {
        const char character = *cursor;
        if (!((character >= 'a' && character <= 'z') ||
              (character >= 'A' && character <= 'Z') ||
              (character >= '0' && character <= '9') ||
              character == '.' || character == '_' || character == '-')) {
            return false;
        }
    }
    return true;
}

bool isSingleLine(const char *value) {
    return value && !strchr(value, '\n') && !strchr(value, '\r');
}

bool parseImageAddAppRequest(int argc,
                             char *argv[],
                             ImageAppRequest &request,
                             Buffer &errorMessage) {
    const char *environmentRoot = getenv("OUTERCTL_IMAGE_ROOT");
    if (environmentRoot && environmentRoot[0]) request.root = environmentRoot;
    for (int index = 3; index < argc; index += 1) {
        const char *argument = argv[index];
        if (strcmp(argument, "--") == 0) {
            request.commandIndex = index + 1;
            break;
        }
        const char *value = nullptr;
        if (strcmp(argument, "--needs-address") == 0) {
            request.needsAddress = true;
        } else if (parseImageOption(index, argc, argv, "--id", value)) {
            request.id = value;
        } else if (parseImageOption(index, argc, argv, "--name", value)) {
            request.displayName = value;
        } else if (parseImageOption(index, argc, argv, "--url", value)) {
            request.url = value;
        } else if (parseImageOption(index, argc, argv, "--working-directory", value)) {
            request.workingDirectory = value;
        } else if (parseImageOption(index, argc, argv, "--socket-argument", value)) {
            request.socketArgument = value;
        } else if (parseImageOption(index, argc, argv, "--icon-path", value)) {
            request.iconPath = value;
        } else if (parseImageOption(index, argc, argv, "--root", value)) {
            request.root = value;
        } else if (parseImageOption(index, argc, argv, "--start", value)) {
            if (strcmp(value, "manual") != 0 && strcmp(value, "eager") != 0) {
                assignCString(errorMessage, "--start must be manual or eager.");
                return false;
            }
            request.startMode = value;
        } else if (parseImageOption(index, argc, argv, "--port", value) ||
                   parseImageOption(index, argc, argv, "--tcp-port", value)) {
            if (request.tcpPort || !parseUInt32(value, 65535, request.tcpPort) || request.tcpPort == 0) {
                assignCString(errorMessage, "Invalid --port value.");
                return false;
            }
        } else if (parseImageOption(index, argc, argv, "--ready", value)) {
            if (strcmp(value, "http") != 0 && strcmp(value, "connect") != 0) {
                assignCString(errorMessage, "--ready must be http or connect.");
                return false;
            }
            request.ready = value;
        } else {
            assignCString(errorMessage, "Unknown image add-endpoint argument: ");
            appendCString(errorMessage, argument);
            return false;
        }
    }
    if (!isImageAppIdentifier(request.id)) {
        assignCString(errorMessage, "--id must contain 1-48 letters, digits, periods, underscores, or hyphens.");
        return false;
    }
    if (!request.displayName[0] || !isSingleLine(request.displayName)) {
        assignCString(errorMessage, "--name must be a non-empty single line.");
        return false;
    }
    if (!request.url[0] || !isSingleLine(request.url) || request.url[0] != '/') {
        assignCString(errorMessage, "--url must be an absolute path.");
        return false;
    }
    if (!request.workingDirectory[0] || request.workingDirectory[0] != '/' ||
        !isSingleLine(request.workingDirectory)) {
        assignCString(errorMessage, "--working-directory must be an absolute path.");
        return false;
    }
    if (!request.root[0] || request.root[0] != '/') {
        assignCString(errorMessage, "--root must be an absolute path.");
        return false;
    }
    if (request.commandIndex == 0 || request.commandIndex >= argc ||
        argv[request.commandIndex][0] != '/') {
        assignCString(errorMessage, "Specify an absolute executable path after --.");
        return false;
    }
    for (int index = request.commandIndex; index < argc; index += 1) {
        if (!isSingleLine(argv[index])) {
            assignCString(errorMessage, "Command arguments must not contain newlines.");
            return false;
        }
    }
    if ((request.socketArgument[0] != '\0') == (request.tcpPort != 0)) {
        assignCString(errorMessage, "Specify exactly one of --port or --socket-argument.");
        return false;
    }
    if (!isSingleLine(request.socketArgument) || !isSingleLine(request.iconPath)) {
        assignCString(errorMessage, "Endpoint options must not contain newlines.");
        return false;
    }
    return true;
}

bool imagePath(const char *root, const char *path, char *output, size_t outputSize) {
    if (!root || root[0] != '/' || !path || path[0] != '/') return false;
    const size_t rootLength = strlen(root);
    const bool rootHasSlash = rootLength > 0 && root[rootLength - 1] == '/';
    const char *suffix = rootHasSlash ? path + 1 : path;
    const int length = snprintf(output, outputSize, "%s%s", root, suffix);
    return length >= 0 && static_cast<size_t>(length) < outputSize;
}

bool makeDirectories(const char *path, mode_t mode) {
    if (!path || path[0] != '/') return false;
    char current[PATH_MAX];
    const size_t length = strlen(path);
    if (length >= sizeof(current)) return false;
    memcpy(current, path, length + 1);
    for (char *cursor = current + 1; *cursor; cursor += 1) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (mkdir(current, mode) != 0 && errno != EEXIST) return false;
        *cursor = '/';
    }
    return mkdir(current, mode) == 0 || errno == EEXIST;
}

bool makeParentDirectories(const char *path, mode_t mode) {
    char parent[PATH_MAX];
    const size_t length = strlen(path);
    if (length >= sizeof(parent)) return false;
    memcpy(parent, path, length + 1);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return true;
    *slash = '\0';
    return makeDirectories(parent, mode);
}

bool finishImageFile(FILE *file, const char *path, mode_t mode) {
    const bool flushed = fflush(file) == 0;
    const bool closed = fclose(file) == 0;
    return flushed && closed && chmod(path, mode) == 0;
}

// Registrations recorded in an image. `outerctl image backend|endpoint|log`
// take the same options as the commands that register with outershelld, check
// them the same way, and record them in /etc/outershell/registrations.d, one
// file per backend. When the container starts, `outerctl image apply` sends
// each recorded command to the container's outershelld.

int runResourceCommand(int argc, char *argv[]);

const char kImageRegistrationsDirectory[] = "/etc/outershell/registrations.d";
const char kImageServicesDirectory[] = "/var/lib/outershell/services";
const char kImageAppsDirectory[] = "/var/lib/outershell/apps";

// One recorded command: its arguments after `outerctl`.
struct RecordedCommand {
    char **arguments = nullptr;
    int count = 0;
};

void clearRecordedCommand(RecordedCommand &record) {
    for (int argument = 0; argument < record.count; argument += 1) free(record.arguments[argument]);
    free(record.arguments);
    record = RecordedCommand();
}

void freeRecordedCommands(RecordedCommand *records, size_t count) {
    for (size_t index = 0; index < count; index += 1) clearRecordedCommand(records[index]);
    free(records);
}

bool appendRecordedArgument(RecordedCommand &record, const char *value) {
    char **grown = static_cast<char **>(realloc(record.arguments, (record.count + 2) * sizeof(char *)));
    if (!grown) return false;
    record.arguments = grown;
    record.arguments[record.count] = strdup(value);
    if (!record.arguments[record.count]) return false;
    record.count += 1;
    record.arguments[record.count] = nullptr;
    return true;
}

bool appendRecordedCommand(RecordedCommand *&records, size_t &count, RecordedCommand &record) {
    RecordedCommand *grown = static_cast<RecordedCommand *>(realloc(records, (count + 1) * sizeof(RecordedCommand)));
    if (!grown) return false;
    records = grown;
    records[count++] = record;
    record = RecordedCommand();
    return true;
}

// A recorded registration file: [Command] sections of Argument= lines.
bool readRecordedCommands(const char *path, RecordedCommand *&records, size_t &count) {
    records = nullptr;
    count = 0;
    FILE *file = fopen(path, "r");
    if (!file) return errno == ENOENT;
    char line[8192];
    RecordedCommand current;
    bool inCommand = false, ok = true;
    while (ok && fgets(line, sizeof(line), file)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!line[0] || line[0] == '#') continue;
        if (strcmp(line, "[Command]") == 0) {
            if (inCommand && current.count) ok = appendRecordedCommand(records, count, current);
            inCommand = true;
        } else if (inCommand && strncmp(line, "Argument=", 9) == 0) {
            ok = appendRecordedArgument(current, line + 9);
        } else {
            ok = false;
        }
    }
    if (ok && inCommand && current.count) ok = appendRecordedCommand(records, count, current);
    clearRecordedCommand(current);
    fclose(file);
    if (!ok) {
        freeRecordedCommands(records, count);
        records = nullptr;
        count = 0;
    }
    return ok;
}

bool writeRecordedCommands(const char *path, const RecordedCommand *records, size_t count) {
    if (!makeParentDirectories(path, 0755)) return false;
    char temporary[PATH_MAX];
    snprintf(temporary, sizeof(temporary), "%s.new", path);
    FILE *file = fopen(temporary, "w");
    if (!file) return false;
    bool ok = fputs("# Recorded by outerctl image. Outer Shell applies these registrations when the container starts.\n",
                    file) != EOF;
    for (size_t index = 0; ok && index < count; index += 1) {
        ok = fputs("\n[Command]\n", file) != EOF;
        for (int argument = 0; ok && argument < records[index].count; argument += 1) {
            ok = fprintf(file, "Argument=%s\n", records[index].arguments[argument]) >= 0;
        }
    }
    ok = finishImageFile(file, temporary, 0644) && ok;
    if (ok) ok = rename(temporary, path) == 0;
    else unlink(temporary);
    return ok;
}

const char *recordedOption(const RecordedCommand &record, const char *const *names) {
    for (int argument = 2; argument + 1 < record.count; argument += 1) {
        for (const char *const *name = names; *name; name += 1) {
            if (strcmp(record.arguments[argument], *name) == 0) return record.arguments[argument + 1];
        }
    }
    return "";
}

bool isServiceRegistration(const RecordedCommand &record) {
    static const char *const names[] = {"--service-file", "--outerservice", nullptr};
    return strcmp(record.arguments[0], "backend") == 0 && recordedOption(record, names)[0];
}

// What a recorded command registers: a later command for the same thing replaces it.
void recordKey(const RecordedCommand &record, Buffer &key) {
    static const char *const endpointNames[] = {"--endpoint-id", "--frontend-id", "--id", nullptr};
    static const char *const pathNames[] = {"--path", nullptr};
    static const char *const backendNames[] = {"--backend", nullptr};
    const char *resource = strcmp(record.arguments[0], "app") == 0 ? "endpoint" : record.arguments[0];
    assignCString(key, resource);
    appendCString(key, isServiceRegistration(record) ? " service" : " ");
    appendCString(key, record.arguments[1]);
    appendCString(key, "\n");
    appendCString(key, recordedOption(record, backendNames));
    appendCString(key, "\n");
    if (strcmp(resource, "endpoint") == 0) appendCString(key, recordedOption(record, endpointNames));
    if (strcmp(resource, "log") == 0) appendCString(key, recordedOption(record, pathNames));
}

// Records a command in its backend's registration file, replacing an earlier
// command for the same thing.
bool recordImageCommand(const char *root, const char *backend, const RecordedCommand &record) {
    char name[PATH_MAX], path[PATH_MAX];
    snprintf(name, sizeof(name), "%s/%s.outerregistration", kImageRegistrationsDirectory, backend);
    if (!imagePath(root, name, path, sizeof(path))) return false;
    RecordedCommand *records = nullptr;
    size_t count = 0;
    if (!readRecordedCommands(path, records, count)) {
        fprintf(stderr, "Could not read %s.\n", path);
        return false;
    }
    RecordedCommand copy;
    bool ok = true;
    for (int argument = 0; ok && argument < record.count; argument += 1) ok = appendRecordedArgument(copy, record.arguments[argument]);
    Buffer key, other;
    recordKey(record, key);
    bool replaced = false;
    for (size_t index = 0; ok && index < count && !replaced; index += 1) {
        recordKey(records[index], other);
        if (strcmp(key.data, other.data) == 0) {
            bool same = records[index].count == copy.count;
            for (int argument = 0; same && argument < copy.count; argument += 1)
                same = strcmp(records[index].arguments[argument], copy.arguments[argument]) == 0;
            static const char *const endpointNames[] = {"--endpoint-id", "--frontend-id", "--id", nullptr};
            if (!same && strcmp(copy.arguments[0], "endpoint") == 0) {
                fprintf(stderr, "Note: this replaces the endpoint %s declared earlier. Give another endpoint its own --endpoint-id.\n",
                        recordedOption(copy, endpointNames));
            }
            clearRecordedCommand(records[index]);
            records[index] = copy;
            copy = RecordedCommand();
            replaced = true;
        }
    }
    if (ok && !replaced) ok = appendRecordedCommand(records, count, copy);
    ok = ok && writeRecordedCommands(path, records, count);
    clearRecordedCommand(copy);
    freeRecordedCommands(records, count);
    freeBuffer(key);
    freeBuffer(other);
    return ok;
}

bool validImageBackend(const char *backend) {
    if (!backend || !backend[0] || strlen(backend) > 90 || strcmp(backend, ".") == 0 || strcmp(backend, "..") == 0) return false;
    for (const char *cursor = backend; *cursor; cursor += 1) {
        const char character = *cursor;
        if (!((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
              (character >= '0' && character <= '9') || character == '.' || character == '_' || character == '-'))
            return false;
    }
    return true;
}

// The options of a command after `outerctl image`, without the image's own
// options (--root, and for backend upsert, those of its server), checked as
// the command itself would check them.
struct ImageCommand {
    const char *root = "/";
    const char *startMode = "manual";
    const char *workingDirectory = "/root";
    const char *ready = "http";
    bool needsAddress = false;
    bool sawServerOption = false;
    int commandIndex = 0;
    char backend[96] = {};
    RecordedCommand record;
    CommandRequest request;
};

bool parseImageCommand(int argc, char *argv[], ImageCommand &command, Buffer &errorMessage) {
    const char *environmentRoot = getenv("OUTERCTL_IMAGE_ROOT");
    if (environmentRoot && environmentRoot[0]) command.root = environmentRoot;
    const bool backend = strcmp(argv[2], "backend") == 0;
    bool ok = appendRecordedArgument(command.record, argv[2]) && appendRecordedArgument(command.record, argv[3]);
    for (int index = 4; ok && index < argc; index += 1) {
        const char *value = nullptr;
        if (strcmp(argv[index], "--") == 0 && backend) {
            command.commandIndex = index + 1;
            break;
        } else if (parseImageOption(index, argc, argv, "--root", value)) {
            command.root = value;
        } else if (backend && parseImageOption(index, argc, argv, "--start", value)) {
            command.startMode = value;
            command.sawServerOption = true;
        } else if (backend && parseImageOption(index, argc, argv, "--working-directory", value)) {
            command.workingDirectory = value;
            command.sawServerOption = true;
        } else if (backend && parseImageOption(index, argc, argv, "--ready", value)) {
            command.ready = value;
            command.sawServerOption = true;
        } else if (backend && strcmp(argv[index], "--needs-address") == 0) {
            command.needsAddress = true;
            command.sawServerOption = true;
        } else if (!isSingleLine(argv[index])) {
            assignCString(errorMessage, "Arguments must not contain line breaks.");
            return false;
        } else {
            ok = appendRecordedArgument(command.record, argv[index]);
        }
    }
    if (!ok) {
        assignCString(errorMessage, "Out of memory.");
        return false;
    }
    char *checked[256];
    if (command.record.count + 1 > 256) {
        assignCString(errorMessage, "Too many arguments.");
        return false;
    }
    checked[0] = argv[0];
    for (int index = 0; index < command.record.count; index += 1) checked[index + 1] = command.record.arguments[index];
    if (!parseCommandRequest(command.record.count + 1, checked, command.request, errorMessage)) return false;
    if (!validImageBackend(command.request.backend)) {
        assignCString(errorMessage, "--backend must contain 1-90 letters, digits, periods, underscores, or hyphens.");
        return false;
    }
    snprintf(command.backend, sizeof(command.backend), "%s", command.request.backend);
    if (strcmp(argv[2], "log") == 0 && !command.request.logPath[0] && !command.request.path[0]) {
        assignCString(errorMessage, "log add needs --path.");
        return false;
    }
    if (strcmp(command.startMode, "manual") != 0 && strcmp(command.startMode, "eager") != 0) {
        assignCString(errorMessage, "--start must be manual or eager.");
        return false;
    }
    if (strcmp(command.ready, "http") != 0 && strcmp(command.ready, "connect") != 0) {
        assignCString(errorMessage, "--ready must be http or connect.");
        return false;
    }
    if (command.workingDirectory[0] != '/' || !isSingleLine(command.workingDirectory) || command.root[0] != '/') {
        assignCString(errorMessage, "--working-directory and --root must be absolute paths.");
        return false;
    }
    if (backend && command.commandIndex && (command.commandIndex >= argc || argv[command.commandIndex][0] != '/')) {
        assignCString(errorMessage, "Specify the server's absolute executable path after --.");
        return false;
    }
    for (int index = command.commandIndex; command.commandIndex && index < argc; index += 1) {
        if (!isSingleLine(argv[index])) {
            assignCString(errorMessage, "Server arguments must not contain line breaks.");
            return false;
        }
    }
    if (backend && command.sawServerOption && !command.commandIndex) {
        assignCString(errorMessage, "--start, --working-directory, --ready, and --needs-address describe a server: add -- COMMAND.");
        return false;
    }
    if (backend && command.commandIndex && command.request.hasServiceManagerPath) {
        assignCString(errorMessage, "Use either --service-file or -- COMMAND, not both.");
        return false;
    }
    return true;
}

void imageServiceName(const char *backend, char path[PATH_MAX]) {
    snprintf(path, PATH_MAX, "%s/%s.outerservice", kImageServicesDirectory, backend);
}

// The socket that outershelld serves for a backend's endpoint: it starts the
// server on the first connection, and joins connections to it once it's ready.
bool imageForwardSocket(const char *backend, char path[108]) {
    return snprintf(path, 108, "/run/user/0/outershell/%s", backend) < 108;
}

// The socket that add-endpoint tells a server to listen on.
void imageServerSocket(const char *backend, char path[108]) {
    snprintf(path, 108, "/run/user/0/%s", backend);
}

// Records an endpoint at the backend's forwarded socket, in place of its --port or --socket-path.
bool recordForwardedEndpoint(RecordedCommand &recorded, const char *option, const char *forward) {
    RecordedCommand record;
    const size_t optionLength = strlen(option);
    bool ok = true;
    for (int index = 0; ok && index < recorded.count; index += 1) {
        const char *argument = recorded.arguments[index];
        if (strcmp(argument, option) == 0 && index + 1 < recorded.count) {
            ok = appendRecordedArgument(record, "--socket-path") && appendRecordedArgument(record, forward);
            index += 1;
        } else if (strncmp(argument, option, optionLength) == 0 && argument[optionLength] == '=') {
            ok = appendRecordedArgument(record, "--socket-path") && appendRecordedArgument(record, forward);
        } else {
            ok = appendRecordedArgument(record, argument);
        }
    }
    clearRecordedCommand(recorded);
    recorded = record;
    return ok;
}

// The lines of a service file that its endpoints added: kept when the server is declared again.
void endpointServiceLines(const char *path, Buffer &lines) {
    FILE *file = fopen(path, "r");
    char line[8192];
    while (file && fgets(line, sizeof(line), file)) {
        if (strncmp(line, "TcpPort=", 8) == 0 || strncmp(line, "ForwardSocket=", 14) == 0 ||
            strncmp(line, "ReadySocket=", 12) == 0)
            appendCString(lines, line);
    }
    if (file) fclose(file);
}

// Describes a backend's server for outershelld's service manager. The server
// inherits the container's environment, so the image's ENV applies to it, as
// it does to the container's own command.
bool writeImageService(int argc, char *argv[], const ImageCommand &command, const char *hostServicePath,
                       const char *logPath) {
    Buffer kept;
    endpointServiceLines(hostServicePath, kept);
    if (!makeParentDirectories(hostServicePath, 0755)) return false;
    FILE *file = fopen(hostServicePath, "w");
    if (!file) return false;
    bool ok = fprintf(file, "[Service]\nFormat=1\nName=%s\nExecutable=%s\n",
                      command.request.displayName[0] ? command.request.displayName : command.request.backend,
                      argv[command.commandIndex]) >= 0;
    for (int index = command.commandIndex + 1; ok && index < argc; index += 1) {
        ok = fprintf(file, "Argument=%s\n", argv[index]) >= 0;
    }
    if (ok) {
        ok = fprintf(file,
                     "WorkingDirectory=%s\n"
                     "Environment=HOME=/root\n"
                     "Environment=USER=root\n"
                     "Environment=LOGNAME=root\n"
                     "Environment=XDG_RUNTIME_DIR=/run/user/0\n"
                     "EnvironmentPolicy=inherit\n"
                     "Start=%s\n"
                     "Restart=on-failure\n"
                     "RestartDelayMilliseconds=1000\n"
                     "StopTimeoutMilliseconds=10000\n"
                     "LogPath=%s\n"
                     "Ready=%s\n",
                     command.workingDirectory, command.startMode, logPath, command.ready) >= 0;
    }
    if (ok && command.needsAddress) ok = fputs("NeedsAddress=true\n", file) != EOF;
    if (ok && kept.data) ok = fputs(kept.data, file) != EOF;
    freeBuffer(kept);
    return finishImageFile(file, hostServicePath, 0644) && ok;
}

// Adds keys to a backend's service file, replacing earlier values of the same keys.
bool setServiceKeys(const char *hostServicePath, const char *const *keys, const char *const *values, size_t count) {
    FILE *file = fopen(hostServicePath, "r");
    if (!file) return false;
    Buffer contents;
    char line[8192];
    while (fgets(line, sizeof(line), file)) {
        bool replaced = false;
        for (size_t index = 0; index < count; index += 1) {
            const size_t length = strlen(keys[index]);
            replaced = replaced || (strncmp(line, keys[index], length) == 0 && line[length] == '=');
        }
        if (!replaced) appendCString(contents, line);
    }
    fclose(file);
    for (size_t index = 0; index < count; index += 1) {
        appendCString(contents, keys[index]);
        appendCString(contents, "=");
        appendCString(contents, values[index]);
        appendCString(contents, "\n");
    }
    file = fopen(hostServicePath, "w");
    bool ok = file && fputs(contents.data ? contents.data : "", file) != EOF;
    if (file) ok = finishImageFile(file, hostServicePath, 0644) && ok;
    freeBuffer(contents);
    return ok;
}

bool readServiceKey(const char *hostServicePath, const char *key, char *value, size_t size) {
    FILE *file = fopen(hostServicePath, "r");
    char line[8192];
    bool found = false;
    const size_t length = strlen(key);
    while (file && !found && fgets(line, sizeof(line), file)) {
        if (strncmp(line, key, length) == 0 && line[length] == '=') {
            line[strcspn(line, "\r\n")] = '\0';
            snprintf(value, size, "%s", line + length + 1);
            found = true;
        }
    }
    if (file) fclose(file);
    return found;
}

int handleImageBackendUpsert(int argc, char *argv[], ImageCommand &command) {
    const char *backend = command.backend;
    char servicePath[PATH_MAX], logDirectory[PATH_MAX], logPath[PATH_MAX];
    char hostServicePath[PATH_MAX], hostLogDirectory[PATH_MAX], hostLogPath[PATH_MAX], hostWorkingDirectory[PATH_MAX];
    imageServiceName(backend, servicePath);
    if (snprintf(logDirectory, sizeof(logDirectory), "%s/%s", kImageAppsDirectory, backend) >= static_cast<int>(sizeof(logDirectory)) ||
        snprintf(logPath, sizeof(logPath), "%s/backend.log", logDirectory) >= static_cast<int>(sizeof(logPath))) {
        fputs("The backend's log path is too long.\n", stderr);
        return 1;
    }
    bool ok = recordImageCommand(command.root, backend, command.record);
    if (ok && command.commandIndex) {
        ok = imagePath(command.root, servicePath, hostServicePath, sizeof(hostServicePath)) &&
             imagePath(command.root, logDirectory, hostLogDirectory, sizeof(hostLogDirectory)) &&
             imagePath(command.root, logPath, hostLogPath, sizeof(hostLogPath)) &&
             imagePath(command.root, command.workingDirectory, hostWorkingDirectory, sizeof(hostWorkingDirectory)) &&
             makeDirectories(hostLogDirectory, 0755) && makeDirectories(hostWorkingDirectory, 0755);
        if (ok) {
            FILE *log = fopen(hostLogPath, "a");
            ok = log && fclose(log) == 0 && chmod(hostLogPath, 0644) == 0;
        }
        ok = ok && writeImageService(argc, argv, command, hostServicePath, logPath);
        RecordedCommand service, log;
        const char *serviceArguments[] = {"backend", "upsert", "--backend", backend, "--service-file", servicePath,
                                          "--outershell-owns", "true"};
        const char *logArguments[] = {"log", "add", "--backend", backend, "--path", logPath};
        for (const char *argument : serviceArguments) ok = ok && appendRecordedArgument(service, argument);
        for (const char *argument : logArguments) ok = ok && appendRecordedArgument(log, argument);
        ok = ok && recordImageCommand(command.root, backend, log) && recordImageCommand(command.root, backend, service);
        clearRecordedCommand(service);
        clearRecordedCommand(log);
    }
    if (!ok) {
        fprintf(stderr, "Could not record the backend in the image: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

// The --name recorded for a backend, or "" when it has none or isn't recorded.
// Returns false when the backend isn't recorded.
bool recordedBackendName(const char *root, const char *backend, char *name, size_t size) {
    char relative[PATH_MAX], path[PATH_MAX];
    snprintf(relative, sizeof(relative), "%s/%s.outerregistration", kImageRegistrationsDirectory, backend);
    name[0] = '\0';
    RecordedCommand *records = nullptr;
    size_t count = 0;
    if (!imagePath(root, relative, path, sizeof(path)) || !readRecordedCommands(path, records, count)) return false;
    static const char *const nameOptions[] = {"--name", nullptr};
    bool found = false;
    for (size_t index = 0; index < count; index += 1) {
        if (strcmp(records[index].arguments[0], "backend") != 0 || isServiceRegistration(records[index])) continue;
        snprintf(name, size, "%s", recordedOption(records[index], nameOptions));
        found = true;
    }
    freeRecordedCommands(records, count);
    return found;
}

int handleImageEndpointUpsert(ImageCommand &command) {
    const char *backend = command.backend;
    char servicePath[PATH_MAX], hostServicePath[PATH_MAX], forward[108], existing[64], endpoint[112], backendName[256];
    if (!command.request.frontendId[0]) {
        snprintf(endpoint, sizeof(endpoint), "%s:main", backend);
        if (!appendRecordedArgument(command.record, "--endpoint-id") || !appendRecordedArgument(command.record, endpoint)) {
            fputs("Out of memory.\n", stderr);
            return 1;
        }
    }
    if (!command.request.displayName[0] && recordedBackendName(command.root, backend, backendName, sizeof(backendName)) &&
        !backendName[0]) {
        fprintf(stderr, "Give the endpoint a --name, or the backend %s a --name.\n", backend);
        return 1;
    }
    imageServiceName(backend, servicePath);
    bool hasService = imagePath(command.root, servicePath, hostServicePath, sizeof(hostServicePath)) &&
                      access(hostServicePath, F_OK) == 0;
    bool ok = true;
    if (command.request.port && !command.request.host[0]) {
        if (!hasService) {
            fprintf(stderr, "Declare the server of %s first: outerctl image backend upsert --backend %s -- COMMAND\n", backend, backend);
            return 1;
        }
        char port[16];
        snprintf(port, sizeof(port), "%u", command.request.port);
        if (readServiceKey(hostServicePath, "TcpPort", existing, sizeof(existing)) && strcmp(existing, port) != 0) {
            fprintf(stderr, "The server of %s already provides port %s. A backend's server provides one port.\n", backend, existing);
            return 1;
        }
        if (!imageForwardSocket(backend, forward)) {
            fprintf(stderr, "The backend ID %s is too long for an endpoint socket path.\n", backend);
            return 1;
        }
        const char *keys[] = {"TcpPort", "ForwardSocket"};
        const char *values[] = {port, forward};
        ok = setServiceKeys(hostServicePath, keys, values, 2) && recordForwardedEndpoint(command.record, "--port", forward);
    } else if (hasService && command.request.socketPath[0] &&
               !readServiceKey(hostServicePath, "TcpPort", existing, sizeof(existing))) {
        if (!imageForwardSocket(backend, forward)) {
            fprintf(stderr, "The backend ID %s is too long for an endpoint socket path.\n", backend);
            return 1;
        }
        if (strcmp(command.request.socketPath, forward) == 0) {
            fprintf(stderr, "%s is where Outer Shell serves the endpoint. Have the server listen on another socket.\n", forward);
            return 1;
        }
        const char *keys[] = {"ReadySocket", "ForwardSocket"};
        const char *values[] = {command.request.socketPath, forward};
        ok = setServiceKeys(hostServicePath, keys, values, 2) &&
             recordForwardedEndpoint(command.record, "--socket-path", forward);
    }
    ok = ok && recordImageCommand(command.root, backend, command.record);
    if (!ok) {
        fprintf(stderr, "Could not record the endpoint in the image: %s\n", strerror(errno));
        return 1;
    }
    return 0;
}

void printImageCommandUsage(FILE *stream) {
    fputs("Usage: outerctl image backend upsert --backend ID [--name NAME] [server options] [-- EXECUTABLE [ARGUMENTS...]]\n"
          "       outerctl image endpoint upsert --backend ID [endpoint options]\n"
          "       outerctl image log add --backend ID --path PATH\n"
          "These take the options of outerctl backend upsert, endpoint upsert, and log add,\n"
          "and record the registration in the image. Outer Shell applies it when the\n"
          "container starts.\n"
          "Server options, with -- EXECUTABLE:\n"
          "  --working-directory PATH   Server working directory (default: /root)\n"
          "  --start manual|eager       Start when an endpoint is opened, or with the container (default: manual)\n"
          "  --ready http|connect       When the server is ready (default: http)\n"
          "  --needs-address            Don't start until OUTERSHELL_APP_ORIGINS is known\n"
          "endpoint upsert --port PORT or --socket-path PATH records the endpoint at\n"
          "/run/user/0/outershell/BACKEND, which Outer Shell serves from the time the\n"
          "container starts: a connection starts the server and reaches its port or\n"
          "socket once it is ready. --endpoint-id defaults to BACKEND:main, and the\n"
          "endpoint's --name to its backend's.\n",
          stream);
}

int handleImageRegistration(int argc, char *argv[]) {
    ImageCommand command;
    Buffer errorMessage;
    const bool known = argc >= 4 &&
        ((strcmp(argv[2], "backend") == 0 && strcmp(argv[3], "upsert") == 0) ||
         ((strcmp(argv[2], "endpoint") == 0 || strcmp(argv[2], "app") == 0) && strcmp(argv[3], "upsert") == 0) ||
         (strcmp(argv[2], "log") == 0 && strcmp(argv[3], "add") == 0));
    if (!known || !parseImageCommand(argc, argv, command, errorMessage)) {
        fprintf(stderr, "%s\n", known && errorMessage.data ? errorMessage.data : "Unknown outerctl image command.");
        printImageCommandUsage(stderr);
        freeBuffer(errorMessage);
        clearRecordedCommand(command.record);
        return 1;
    }
    int status;
    if (strcmp(argv[2], "backend") == 0) status = handleImageBackendUpsert(argc, argv, command);
    else if (strcmp(argv[2], "log") == 0) status = recordImageCommand(command.root, command.backend, command.record) ? 0 : 1;
    else status = handleImageEndpointUpsert(command);
    clearRecordedCommand(command.record);
    freeBuffer(errorMessage);
    return status;
}

int compareNames(const void *left, const void *right) {
    return strcmp(*static_cast<char *const *>(left), *static_cast<char *const *>(right));
}

// Sends the image's recorded registrations to outershelld: the backends, then
// their endpoints and logs, then their services.
int handleImageApply(int argc, char *argv[]) {
    const char *root = getenv("OUTERCTL_IMAGE_ROOT");
    if (argc == 5 && strcmp(argv[3], "--root") == 0) root = argv[4];
    else if (argc != 3) {
        fputs("Usage: outerctl image apply [--root PATH]\n", stderr);
        return 1;
    }
    char directory[PATH_MAX];
    if (!imagePath(root && root[0] ? root : "/", kImageRegistrationsDirectory, directory, sizeof(directory))) return 1;
    DIR *listing = opendir(directory);
    if (!listing) return errno == ENOENT ? 0 : 1;
    char **names = nullptr;
    size_t count = 0;
    for (struct dirent *entry; (entry = readdir(listing));) {
        const size_t length = strlen(entry->d_name);
        if (length <= 18 || strcmp(entry->d_name + length - 18, ".outerregistration") != 0) continue;
        char **grown = static_cast<char **>(realloc(names, (count + 1) * sizeof(char *)));
        if (!grown) break;
        names = grown;
        names[count++] = strdup(entry->d_name);
    }
    closedir(listing);
    qsort(names, count, sizeof(char *), compareNames);
    int status = 0;
    for (int pass = 0; pass < 3; pass += 1) {
        for (size_t index = 0; index < count; index += 1) {
            char path[PATH_MAX];
            if (snprintf(path, sizeof(path), "%s/%s", directory, names[index]) >= static_cast<int>(sizeof(path))) {
                status = 1;
                continue;
            }
            RecordedCommand *records = nullptr;
            size_t recordCount = 0;
            if (!readRecordedCommands(path, records, recordCount)) {
                if (pass == 0) fprintf(stderr, "Could not read %s.\n", path);
                status = 1;
                continue;
            }
            for (size_t record = 0; record < recordCount; record += 1) {
                const int recordPass = isServiceRegistration(records[record]) ? 2
                    : strcmp(records[record].arguments[0], "backend") == 0 ? 0 : 1;
                if (recordPass != pass) continue;
                char *arguments[260];
                const int argumentCount = records[record].count < 256 ? records[record].count : 256;
                arguments[0] = argv[0];
                for (int argument = 0; argument < argumentCount; argument += 1) arguments[argument + 1] = records[record].arguments[argument];
                arguments[argumentCount + 1] = nullptr;
                if (runResourceCommand(argumentCount + 1, arguments) != 0) {
                    fprintf(stderr, "Registration failed: %s, %s %s\n", names[index], records[record].arguments[0],
                            records[record].arguments[1]);
                    status = 1;
                }
            }
            freeRecordedCommands(records, recordCount);
        }
    }
    for (size_t index = 0; index < count; index += 1) free(names[index]);
    free(names);
    return status;
}

// add-endpoint: a backend with a server, and its one endpoint, in one line.
int handleImageAddApp(int argc, char *argv[]) {
    ImageAppRequest request;
    Buffer errorMessage;
    if (!parseImageAddAppRequest(argc, argv, request, errorMessage)) {
        fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "Invalid endpoint definition.");
        printImageAddEndpointUsage(stderr);
        freeBuffer(errorMessage);
        return 1;
    }
    freeBuffer(errorMessage);
    char backend[96], endpoint[112], socketPath[108], socketArgument[256], port[16];
    snprintf(backend, sizeof(backend), "org.outershell.image.%s", request.id);
    snprintf(endpoint, sizeof(endpoint), "%s:main", backend);
    imageServerSocket(backend, socketPath);
    snprintf(socketArgument, sizeof(socketArgument), "%s=%s", request.socketArgument, socketPath);
    snprintf(port, sizeof(port), "%u", request.tcpPort);
    const char *backendArguments[300] = {argv[0], "image", "backend", "upsert", "--backend", backend, "--name",
                                         request.displayName, "--root", request.root, "--start", request.startMode,
                                         "--working-directory", request.workingDirectory, "--ready", request.ready};
    int backendCount = 16;
    if (request.needsAddress) backendArguments[backendCount++] = "--needs-address";
    backendArguments[backendCount++] = "--";
    for (int index = request.commandIndex; index < argc && backendCount < 298; index += 1) backendArguments[backendCount++] = argv[index];
    if (!request.tcpPort) backendArguments[backendCount++] = socketArgument;
    backendArguments[backendCount] = nullptr;
    const char *endpointArguments[24] = {argv[0], "image", "endpoint", "upsert", "--backend", backend, "--endpoint-id",
                                         endpoint, "--name", request.displayName, "--url", request.url, "--root", request.root};
    int endpointCount = 14;
    if (request.iconPath[0]) {
        endpointArguments[endpointCount++] = "--icon-path";
        endpointArguments[endpointCount++] = request.iconPath;
    }
    endpointArguments[endpointCount++] = request.tcpPort ? "--port" : "--socket-path";
    endpointArguments[endpointCount++] = request.tcpPort ? port : socketPath;
    endpointArguments[endpointCount] = nullptr;
    if (handleImageRegistration(backendCount, const_cast<char **>(backendArguments)) != 0 ||
        handleImageRegistration(endpointCount, const_cast<char **>(endpointArguments)) != 0)
        return 1;
    printf("Added %s to the image.\n", request.displayName);
    return 0;
}

struct ImageCommandRequest {
    const char *id = "";
    const char *displayName = "";
    const char *workingDirectory = "/root";
    const char *user = "root";
    const char *iconPath = "";
    const char *root = "/";
    int commandIndex = 0;
};

void printImageAddCommandUsage(FILE *stream) {
    fputs(
        "Usage: outerctl image add-command --id ID --name NAME [options] -- EXECUTABLE [ARGUMENTS...]\n"
        "Options:\n"
        "  --working-directory PATH   Initial command directory (default: /root)\n"
        "  --user USER                 Container user (default: root)\n"
        "  --icon-path PATH            Absolute path to an icon inside the image\n",
        stream
    );
}

bool parseImageAddCommandRequest(int argc,
                                 char *argv[],
                                 ImageCommandRequest &request,
                                 Buffer &errorMessage) {
    const char *environmentRoot = getenv("OUTERCTL_IMAGE_ROOT");
    if (environmentRoot && environmentRoot[0]) request.root = environmentRoot;
    for (int index = 3; index < argc; index += 1) {
        const char *argument = argv[index];
        if (strcmp(argument, "--") == 0) {
            request.commandIndex = index + 1;
            break;
        }
        const char *value = nullptr;
        if (parseImageOption(index, argc, argv, "--id", value)) {
            request.id = value;
        } else if (parseImageOption(index, argc, argv, "--name", value)) {
            request.displayName = value;
        } else if (parseImageOption(index, argc, argv, "--working-directory", value)) {
            request.workingDirectory = value;
        } else if (parseImageOption(index, argc, argv, "--user", value)) {
            request.user = value;
        } else if (parseImageOption(index, argc, argv, "--icon-path", value)) {
            request.iconPath = value;
        } else if (parseImageOption(index, argc, argv, "--root", value)) {
            request.root = value;
        } else {
            assignCString(errorMessage, "Unknown image add-command argument: ");
            appendCString(errorMessage, argument);
            return false;
        }
    }
    if (!isImageAppIdentifier(request.id)) {
        assignCString(errorMessage, "--id must contain 1-48 letters, digits, periods, underscores, or hyphens.");
        return false;
    }
    if (!request.displayName[0] || !isSingleLine(request.displayName)) {
        assignCString(errorMessage, "--name must be a non-empty single line.");
        return false;
    }
    if (!request.workingDirectory[0] || request.workingDirectory[0] != '/' ||
        !isSingleLine(request.workingDirectory)) {
        assignCString(errorMessage, "--working-directory must be an absolute path.");
        return false;
    }
    if (!request.user[0] || !isSingleLine(request.user)) {
        assignCString(errorMessage, "--user must be a non-empty single line.");
        return false;
    }
    if (request.iconPath[0] &&
        (request.iconPath[0] != '/' || !isSingleLine(request.iconPath))) {
        assignCString(errorMessage, "--icon-path must be an absolute single-line path.");
        return false;
    }
    if (!request.root[0] || request.root[0] != '/') {
        assignCString(errorMessage, "--root must be an absolute path.");
        return false;
    }
    if (request.commandIndex == 0 || request.commandIndex >= argc ||
        argv[request.commandIndex][0] != '/') {
        assignCString(errorMessage, "Specify an absolute executable path after --.");
        return false;
    }
    for (int index = request.commandIndex; index < argc; index += 1) {
        if (!isSingleLine(argv[index])) {
            assignCString(errorMessage, "Command arguments must not contain newlines.");
            return false;
        }
    }
    return true;
}

bool writeImageCommand(int argc,
                       char *argv[],
                       const ImageCommandRequest &request,
                       const char *destination) {
    if (!makeParentDirectories(destination, 0755)) return false;
    FILE *file = fopen(destination, "w");
    if (!file) return false;
    bool ok = fprintf(file,
                      "[Command]\nFormat=1\nID=%s\nName=%s\nWorkingDirectory=%s\nUser=%s\nIconPath=%s\nExecutable=%s\n",
                      request.id,
                      request.displayName,
                      request.workingDirectory,
                      request.user,
                      request.iconPath,
                      argv[request.commandIndex]) >= 0;
    for (int index = request.commandIndex + 1; ok && index < argc; index += 1) {
        ok = fprintf(file, "Argument=%s\n", argv[index]) >= 0;
    }
    return ok && finishImageFile(file, destination, 0644);
}

int handleImageAddCommand(int argc, char *argv[]) {
    ImageCommandRequest request;
    Buffer errorMessage;
    if (!parseImageAddCommandRequest(argc, argv, request, errorMessage)) {
        fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "Invalid image command definition.");
        printImageAddCommandUsage(stderr);
        freeBuffer(errorMessage);
        return 1;
    }
    char commandPath[PATH_MAX];
    char hostCommandPath[PATH_MAX];
    char hostWorkingDirectory[PATH_MAX];
    char hostIconPath[PATH_MAX];
    snprintf(commandPath, sizeof(commandPath), "/etc/outershell/commands.d/%s.outercommand", request.id);
    if (request.iconPath[0]) {
        struct stat iconStatus = {};
        if (!imagePath(request.root,
                       request.iconPath,
                       hostIconPath,
                       sizeof(hostIconPath)) ||
            stat(hostIconPath, &iconStatus) != 0 ||
            !S_ISREG(iconStatus.st_mode) ||
            iconStatus.st_size <= 0 || iconStatus.st_size > 512 * 1024) {
            fprintf(stderr,
                    "--icon-path must identify an image file no larger than 512 KB.\n");
            freeBuffer(errorMessage);
            return 1;
        }
    }
    bool ok = imagePath(request.root, commandPath, hostCommandPath, sizeof(hostCommandPath)) &&
        imagePath(request.root,
                  request.workingDirectory,
                  hostWorkingDirectory,
                  sizeof(hostWorkingDirectory)) &&
        makeDirectories(hostWorkingDirectory, 0755) &&
        writeImageCommand(argc, argv, request, hostCommandPath);
    if (!ok) {
        fprintf(stderr, "Could not write the image command definition: %s\n", strerror(errno));
        freeBuffer(errorMessage);
        return 1;
    }
    printf("Added %s command to the image.\n", request.displayName);
    freeBuffer(errorMessage);
    return 0;
}

struct ImageCommandDefinition {
    char id[49] = "";
    char displayName[256] = "";
    char workingDirectory[PATH_MAX] = "";
    char user[128] = "";
    char iconPath[PATH_MAX] = "";
    char executable[PATH_MAX] = "";
    Buffer arguments;
};

bool copyImageCommandValue(char *destination, size_t capacity, const char *value) {
    const size_t length = strlen(value);
    if (length >= capacity) return false;
    memcpy(destination, value, length + 1);
    return true;
}

bool parseImageCommandFile(const char *path, ImageCommandDefinition &definition) {
    FILE *file = fopen(path, "r");
    if (!file) return false;
    char *line = nullptr;
    size_t lineCapacity = 0;
    bool hasHeader = false;
    bool hasFormat = false;
    bool ok = true;
    while (ok && getline(&line, &lineCapacity, file) >= 0) {
        line[strcspn(line, "\r\n")] = '\0';
        if (!hasHeader) {
            hasHeader = strcmp(line, "[Command]") == 0;
            if (!hasHeader) ok = false;
            continue;
        }
        char *separator = strchr(line, '=');
        if (!separator) continue;
        *separator = '\0';
        const char *value = separator + 1;
        if (strcmp(line, "Format") == 0) hasFormat = strcmp(value, "1") == 0;
        else if (strcmp(line, "ID") == 0) {
            ok = copyImageCommandValue(definition.id, sizeof(definition.id), value);
        } else if (strcmp(line, "Name") == 0) {
            ok = copyImageCommandValue(definition.displayName,
                                       sizeof(definition.displayName),
                                       value);
        } else if (strcmp(line, "WorkingDirectory") == 0) {
            ok = copyImageCommandValue(definition.workingDirectory,
                                       sizeof(definition.workingDirectory),
                                       value);
        } else if (strcmp(line, "User") == 0) {
            ok = copyImageCommandValue(definition.user, sizeof(definition.user), value);
        } else if (strcmp(line, "IconPath") == 0) {
            ok = copyImageCommandValue(definition.iconPath,
                                       sizeof(definition.iconPath),
                                       value);
        } else if (strcmp(line, "Executable") == 0) {
            ok = copyImageCommandValue(definition.executable,
                                       sizeof(definition.executable),
                                       value);
        } else if (strcmp(line, "Argument") == 0) {
            ok = appendCString(definition.arguments, value) &&
                appendZeroBytes(definition.arguments, 1);
        }
    }
    free(line);
    fclose(file);
    return ok && hasFormat && isImageAppIdentifier(definition.id) &&
        definition.displayName[0] && definition.workingDirectory[0] == '/' &&
        definition.user[0] && definition.executable[0] == '/';
}

void printEncodedImageCommandField(const char *value) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *cursor = reinterpret_cast<const unsigned char *>(value);
         *cursor;
         cursor += 1) {
        const unsigned char character = *cursor;
        if ((character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') ||
            (character >= '0' && character <= '9') ||
            character == '-' || character == '_' || character == '.' || character == '/' ||
            character == ':' || character == ' ') {
            fputc(character, stdout);
        } else {
            fputc('%', stdout);
            fputc(hex[character >> 4], stdout);
            fputc(hex[character & 15], stdout);
        }
    }
}

int handleImageListCommands(int argc, char *argv[]) {
    const char *root = "/";
    const char *environmentRoot = getenv("OUTERCTL_IMAGE_ROOT");
    if (environmentRoot && environmentRoot[0]) root = environmentRoot;
    for (int index = 3; index < argc; index += 1) {
        const char *value = nullptr;
        if (parseImageOption(index, argc, argv, "--root", value)) {
            root = value;
        } else {
            fprintf(stderr, "Unknown image list-commands argument: %s\n", argv[index]);
            return 1;
        }
    }
    char pattern[PATH_MAX];
    if (!imagePath(root,
                   "/etc/outershell/commands.d/*.outercommand",
                   pattern,
                   sizeof(pattern))) {
        fprintf(stderr, "Command definition path is too long.\n");
        return 1;
    }
    glob_t matches = {};
    const int globStatus = glob(pattern, 0, nullptr, &matches);
    if (globStatus == GLOB_NOMATCH) {
        globfree(&matches);
        return 0;
    }
    if (globStatus != 0) {
        globfree(&matches);
        fprintf(stderr, "Could not list image command definitions.\n");
        return 1;
    }
    for (size_t index = 0; index < matches.gl_pathc; index += 1) {
        ImageCommandDefinition definition;
        if (!parseImageCommandFile(matches.gl_pathv[index], definition)) {
            freeBuffer(definition.arguments);
            continue;
        }
        const char *fields[] = {
            definition.id,
            definition.displayName,
            definition.workingDirectory,
            definition.user,
            definition.iconPath,
            definition.executable
        };
        fputs("1", stdout);
        for (const char *field : fields) {
            fputc('\t', stdout);
            printEncodedImageCommandField(field);
        }
        size_t argumentOffset = 0;
        while (argumentOffset < definition.arguments.size) {
            const char *argument = definition.arguments.data + argumentOffset;
            fputc('\t', stdout);
            printEncodedImageCommandField(argument);
            argumentOffset += strlen(argument) + 1;
        }
        fputc('\n', stdout);
        freeBuffer(definition.arguments);
    }
    globfree(&matches);
    return 0;
}

#endif

constexpr size_t kRelayMaxRequestHead = 64 * 1024;

struct RelayOptions {
    const char *listenPath = "";
    const char *host = "";
    const char *port = "";
    const char *header = "";
};

void printRelayUsage(FILE *stream) {
    fputs(
        "Usage: outerctl relay --listen PATH --to HOST:PORT [--header-from-env VARIABLE]\n"
        "\n"
        "Accepts connections on a Unix socket (or a Windows named pipe such as\n"
        "\\\\.\\pipe\\NAME) that only the current user can open, and forwards them to an\n"
        "HTTP server on the loopback interface. When --header-from-env is given, the\n"
        "variable holds one \"Name: value\" header that is added to every request,\n"
        "replacing any header of the same name sent by the client.\n",
        stream);
}

bool headerNameMatches(const char *line, size_t length, const char *name, size_t nameLength) {
    if (length <= nameLength || line[nameLength] != ':') return false;
    for (size_t i = 0; i < nameLength; i += 1) {
        char a = line[i], b = name[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool relayFailure(Buffer &errorMessage, const char *message) {
    assignCString(errorMessage, message);
    return false;
}

bool parseRelayOptions(int argc, char *argv[], RelayOptions &options, Buffer &errorMessage) {
    const char *target = "";
    const char *headerVariable = "";
    for (int i = 2; i < argc; i += 1) {
        if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
            options.listenPath = argv[++i];
        } else if (strcmp(argv[i], "--to") == 0 && i + 1 < argc) {
            target = argv[++i];
        } else if (strcmp(argv[i], "--header-from-env") == 0 && i + 1 < argc) {
            headerVariable = argv[++i];
        } else {
            assignCString(errorMessage, "Unknown relay argument: ");
            appendCString(errorMessage, argv[i]);
            return false;
        }
    }
    if (!options.listenPath[0] || !target[0]) return relayFailure(errorMessage, "--listen and --to are required.");
#ifdef _WIN32
    if (_strnicmp(options.listenPath, "\\\\.\\pipe\\", 9) != 0 || !options.listenPath[9]) {
        return relayFailure(errorMessage, "--listen must be a named pipe path such as \\\\.\\pipe\\NAME.");
    }
#else
    if (options.listenPath[0] != '/' || strlen(options.listenPath) >= sizeof(sockaddr_un::sun_path)) {
        return relayFailure(errorMessage, "--listen must be an absolute Unix socket path.");
    }
#endif
    const char *colon = strrchr(target, ':');
    if (!colon || !colon[1]) return relayFailure(errorMessage, "--to must be HOST:PORT.");
    static char host[64];
    const size_t hostLength = static_cast<size_t>(colon - target);
    if (hostLength == 0 || hostLength >= sizeof(host)) return relayFailure(errorMessage, "--to must be HOST:PORT.");
    memcpy(host, target, hostLength);
    host[hostLength] = '\0';
    if (strcmp(host, "127.0.0.1") != 0 && strcmp(host, "localhost") != 0 && strcmp(host, "[::1]") != 0) {
        return relayFailure(errorMessage, "--to must name a loopback address: 127.0.0.1, localhost, or [::1].");
    }
    if (strcmp(host, "[::1]") == 0) strcpy(host, "::1");
    options.host = host;
    options.port = colon + 1;
    for (const char *p = options.port; *p; p += 1) {
        if (*p < '0' || *p > '9') return relayFailure(errorMessage, "--to must be HOST:PORT.");
    }
    if (headerVariable[0]) {
        const char *value = getenv(headerVariable);
        if (!value || !strchr(value, ':') || strchr(value, '\r') || strchr(value, '\n') || value[0] == ':') {
            return relayFailure(errorMessage, "The --header-from-env variable must hold one \"Name: value\" header.");
        }
        options.header = value;
    }
    return true;
}

const char *findRequestHeadEnd(const char *data, size_t length) {
    for (size_t i = 3; i < length; i += 1) {
        if (data[i] == '\n' && data[i - 1] == '\r' && data[i - 2] == '\n' && data[i - 3] == '\r') return data + i + 1;
    }
    return nullptr;
}

enum class RelayRequestState {
    Head,
    Body,
    ChunkSize,
    ChunkData,
    Trailers,
    Raw,
};

struct RelayRequestStream {
    RelayRequestState state = RelayRequestState::Head;
    Buffer pending;
    uint64_t remaining = 0;
};

bool headerValueContains(const char *line, size_t length, size_t nameLength, const char *token) {
    const size_t tokenLength = strlen(token);
    for (size_t i = nameLength + 1; i + tokenLength <= length; i += 1) {
        size_t matched = 0;
        while (matched < tokenLength) {
            char c = line[i + matched];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != token[matched]) break;
            matched += 1;
        }
        if (matched == tokenLength) return true;
    }
    return false;
}

bool forwardRelayRequestHead(RelayRequestStream &stream, const char *head, size_t length, const RelayOptions &options, Buffer &out) {
    const char *end = head + length;
    const char *lineEnd = static_cast<const char *>(memchr(head, '\n', length));
    if (!lineEnd) return false;
    const size_t headerNameLength = options.header[0] ? static_cast<size_t>(strchr(options.header, ':') - options.header) : 0;
    if (!appendBuffer(out, head, static_cast<size_t>(lineEnd + 1 - head))) return false;
    if (options.header[0] && !(appendCString(out, options.header) && appendCString(out, "\r\n"))) return false;
    bool upgrade = false;
    bool chunked = false;
    uint64_t contentLength = 0;
    for (const char *line = lineEnd + 1; line < end;) {
        const char *next = static_cast<const char *>(memchr(line, '\n', static_cast<size_t>(end - line)));
        if (!next) return false;
        const size_t lineLength = static_cast<size_t>(next - line);
        if (headerNameMatches(line, lineLength, "upgrade", 7)) upgrade = true;
        if (headerNameMatches(line, lineLength, "transfer-encoding", 17) && headerValueContains(line, lineLength, 17, "chunked")) chunked = true;
        if (headerNameMatches(line, lineLength, "content-length", 14)) {
            contentLength = 0;
            for (const char *p = line + 15; p < next; p += 1) {
                if (*p >= '0' && *p <= '9') contentLength = contentLength * 10 + static_cast<uint64_t>(*p - '0');
            }
        }
        if (!(headerNameLength && headerNameMatches(line, lineLength, options.header, headerNameLength)) &&
            !appendBuffer(out, line, lineLength + 1)) {
            return false;
        }
        line = next + 1;
    }
    if (upgrade) {
        stream.state = RelayRequestState::Raw;
    } else if (chunked) {
        stream.state = RelayRequestState::ChunkSize;
    } else if (contentLength > 0) {
        stream.state = RelayRequestState::Body;
        stream.remaining = contentLength;
    } else {
        stream.state = RelayRequestState::Head;
    }
    return true;
}

bool relayClientData(RelayRequestStream &stream, const RelayOptions &options, const char *data, size_t size, Buffer &out) {
    while (size > 0) {
        switch (stream.state) {
        case RelayRequestState::Raw:
            return appendBuffer(out, data, size);
        case RelayRequestState::Body:
        case RelayRequestState::ChunkData: {
            const size_t take = stream.remaining < size ? static_cast<size_t>(stream.remaining) : size;
            if (!appendBuffer(out, data, take)) return false;
            data += take;
            size -= take;
            stream.remaining -= take;
            if (stream.remaining == 0) {
                stream.state = stream.state == RelayRequestState::Body ? RelayRequestState::Head : RelayRequestState::ChunkSize;
            }
            break;
        }
        case RelayRequestState::Head: {
            const size_t previous = stream.pending.size;
            if (!appendBuffer(stream.pending, data, size)) return false;
            const char *headEnd = findRequestHeadEnd(stream.pending.data, stream.pending.size);
            if (!headEnd) {
                if (stream.pending.size > kRelayMaxRequestHead) return false;
                return true;
            }
            const size_t headLength = static_cast<size_t>(headEnd - stream.pending.data);
            const size_t consumed = headLength - previous;
            Buffer head;
            const bool ok = appendBuffer(head, stream.pending.data, headLength) &&
                forwardRelayRequestHead(stream, head.data, head.size, options, out);
            freeBuffer(head);
            freeBuffer(stream.pending);
            if (!ok) return false;
            data += consumed;
            size -= consumed;
            break;
        }
        case RelayRequestState::ChunkSize:
        case RelayRequestState::Trailers: {
            const char *newline = static_cast<const char *>(memchr(data, '\n', size));
            const size_t take = newline ? static_cast<size_t>(newline - data) + 1 : size;
            if (!appendBuffer(stream.pending, data, take) || !appendBuffer(out, data, take)) return false;
            data += take;
            size -= take;
            if (!newline) {
                if (stream.pending.size > kRelayMaxRequestHead) return false;
                break;
            }
            const bool blank = stream.pending.size <= 2;
            if (stream.state == RelayRequestState::ChunkSize) {
                uint64_t chunkSize = 0;
                bool digits = false;
                for (size_t i = 0; i < stream.pending.size; i += 1) {
                    const char c = stream.pending.data[i];
                    const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                    if (value < 0) break;
                    chunkSize = chunkSize * 16 + static_cast<uint64_t>(value);
                    digits = true;
                }
                if (!digits) return false;
                stream.state = chunkSize == 0 ? RelayRequestState::Trailers : RelayRequestState::ChunkData;
                stream.remaining = chunkSize + 2;
            } else if (blank) {
                stream.state = RelayRequestState::Head;
            }
            freeBuffer(stream.pending);
            break;
        }
        }
    }
    return true;
}

#ifdef _WIN32
using RelaySocket = SOCKET;
const RelaySocket kInvalidRelaySocket = INVALID_SOCKET;
void closeRelaySocket(RelaySocket socket) { closesocket(socket); }
#else
using RelaySocket = int;
const RelaySocket kInvalidRelaySocket = -1;
void closeRelaySocket(RelaySocket socket) { close(socket); }
#endif

RelaySocket connectRelayTarget(const RelayOptions &options) {
    addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *addresses = nullptr;
    if (getaddrinfo(options.host, options.port, &hints, &addresses) != 0) return kInvalidRelaySocket;
    RelaySocket result = kInvalidRelaySocket;
    for (addrinfo *address = addresses; address && result == kInvalidRelaySocket; address = address->ai_next) {
        RelaySocket candidate = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (candidate == kInvalidRelaySocket) continue;
        if (connect(candidate, address->ai_addr, static_cast<int>(address->ai_addrlen)) == 0) {
            result = candidate;
        } else {
            closeRelaySocket(candidate);
        }
    }
    freeaddrinfo(addresses);
    return result;
}

bool sendAllToRelaySocket(RelaySocket socket, const char *data, size_t size) {
    while (size > 0) {
        const int chunk = size > 65536 ? 65536 : static_cast<int>(size);
        const int sent = static_cast<int>(send(socket, data, chunk, 0));
        if (sent <= 0) return false;
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

#ifdef _WIN32
bool relayPipeIo(HANDLE pipe, bool write, void *data, DWORD size, DWORD &done) {
    OVERLAPPED overlapped = {};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!overlapped.hEvent) return false;
    BOOL ok = write ? WriteFile(pipe, data, size, nullptr, &overlapped) : ReadFile(pipe, data, size, nullptr, &overlapped);
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        CloseHandle(overlapped.hEvent);
        return false;
    }
    ok = GetOverlappedResult(pipe, &overlapped, &done, TRUE);
    CloseHandle(overlapped.hEvent);
    return ok && (write || done > 0);
}

bool writeAllToRelayPipe(HANDLE pipe, const char *data, size_t size) {
    while (size > 0) {
        DWORD written = 0;
        const DWORD chunk = size > 65536 ? 65536 : static_cast<DWORD>(size);
        if (!relayPipeIo(pipe, true, const_cast<char *>(data), chunk, written) || written == 0) return false;
        data += written;
        size -= written;
    }
    return true;
}

struct RelayConnection {
    HANDLE pipe;
    RelaySocket socket;
    const RelayOptions *options;
};

DWORD WINAPI relayPipeToSocket(void *argument) {
    RelayConnection *connection = static_cast<RelayConnection *>(argument);
    RelayRequestStream stream;
    Buffer forward;
    char buffer[65536];
    DWORD got = 0;
    while (relayPipeIo(connection->pipe, false, buffer, sizeof(buffer), got)) {
        forward.size = 0;
        if (!relayClientData(stream, *connection->options, buffer, got, forward) ||
            !sendAllToRelaySocket(connection->socket, forward.data, forward.size)) {
            break;
        }
    }
    shutdown(connection->socket, SD_BOTH);
    freeBuffer(forward);
    freeBuffer(stream.pending);
    return 0;
}

DWORD WINAPI handleRelayConnection(void *argument) {
    RelayConnection *connection = static_cast<RelayConnection *>(argument);
    connection->socket = connectRelayTarget(*connection->options);
    HANDLE upstream = connection->socket != kInvalidRelaySocket
        ? CreateThread(nullptr, 0, relayPipeToSocket, connection, 0, nullptr)
        : nullptr;
    if (upstream) {
        char buffer[65536];
        int got = 0;
        while ((got = recv(connection->socket, buffer, sizeof(buffer), 0)) > 0) {
            if (!writeAllToRelayPipe(connection->pipe, buffer, static_cast<size_t>(got))) break;
        }
        FlushFileBuffers(connection->pipe);
        CancelIoEx(connection->pipe, nullptr);
        shutdown(connection->socket, SD_BOTH);
        WaitForSingleObject(upstream, INFINITE);
        CloseHandle(upstream);
    }
    if (connection->socket != kInvalidRelaySocket) closeRelaySocket(connection->socket);
    DisconnectNamedPipe(connection->pipe);
    CloseHandle(connection->pipe);
    free(connection);
    return 0;
}

int handleRelay(int argc, char *argv[]) {
    RelayOptions options;
    Buffer errorMessage;
    if (!parseRelayOptions(argc, argv, options, errorMessage)) {
        fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "Invalid relay arguments.");
        printRelayUsage(stderr);
        freeBuffer(errorMessage);
        return 2;
    }
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        fputs("Could not initialize Windows sockets.\n", stderr);
        return 1;
    }
    HANDLE token = nullptr;
    DWORD length = 0;
    TOKEN_USER *user = nullptr;
    char *sid = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        GetTokenInformation(token, TokenUser, nullptr, 0, &length);
        user = length ? static_cast<TOKEN_USER *>(malloc(length)) : nullptr;
        if (user && !GetTokenInformation(token, TokenUser, user, length, &length)) {
            free(user);
            user = nullptr;
        }
        CloseHandle(token);
    }
    Buffer descriptorText;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const bool secured = user && ConvertSidToStringSidA(user->User.Sid, &sid) &&
        assignCString(descriptorText, "D:P(A;;GA;;;") && appendCString(descriptorText, sid) && appendCString(descriptorText, ")") &&
        ConvertStringSecurityDescriptorToSecurityDescriptorA(descriptorText.data, SDDL_REVISION_1, &descriptor, nullptr);
    if (sid) LocalFree(sid);
    free(user);
    freeBuffer(descriptorText);
    if (!secured) {
        fputs("Could not create a named pipe restricted to the current user.\n", stderr);
        return 1;
    }
    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), descriptor, FALSE};
    const int pathLength = MultiByteToWideChar(CP_UTF8, 0, options.listenPath, -1, nullptr, 0);
    wchar_t *pipePath = pathLength > 0 ? static_cast<wchar_t *>(malloc(static_cast<size_t>(pathLength) * sizeof(wchar_t))) : nullptr;
    if (!pipePath || !MultiByteToWideChar(CP_UTF8, 0, options.listenPath, -1, pipePath, pathLength)) {
        fputs("Invalid named pipe path.\n", stderr);
        return 1;
    }
    for (bool first = true;; first = false) {
        HANDLE pipe = CreateNamedPipeW(pipePath,
                                       PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                       PIPE_UNLIMITED_INSTANCES,
                                       65536,
                                       65536,
                                       0,
                                       &attributes);
        if (pipe == INVALID_HANDLE_VALUE) {
            Buffer message;
            setTransportError(message, first ? "Could not create the relay pipe: " : "Could not accept another relay connection: ");
            fprintf(stderr, "%s\n", message.data ? message.data : "Could not create the relay pipe.");
            freeBuffer(message);
            return 1;
        }
        OVERLAPPED overlapped = {};
        overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD ignored = 0;
        const bool connected = overlapped.hEvent &&
            (ConnectNamedPipe(pipe, &overlapped) ||
             GetLastError() == ERROR_PIPE_CONNECTED ||
             (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(pipe, &overlapped, &ignored, TRUE)));
        if (overlapped.hEvent) CloseHandle(overlapped.hEvent);
        RelayConnection *connection = connected ? static_cast<RelayConnection *>(calloc(1, sizeof(RelayConnection))) : nullptr;
        HANDLE thread = nullptr;
        if (connection) {
            connection->pipe = pipe;
            connection->socket = kInvalidRelaySocket;
            connection->options = &options;
            thread = CreateThread(nullptr, 0, handleRelayConnection, connection, 0, nullptr);
        }
        if (thread) {
            CloseHandle(thread);
        } else {
            free(connection);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
        }
    }
}
#else
void relayClientConnection(int client, const RelayOptions &options) {
    const int target = connectRelayTarget(options);
    if (target == kInvalidRelaySocket) return;
    RelayRequestStream stream;
    Buffer forward;
    char buffer[65536];
    pollfd fds[2] = {{client, POLLIN, 0}, {target, POLLIN, 0}};
    while (fds[0].fd >= 0 || fds[1].fd >= 0) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        bool failed = false;
        if (fds[0].fd >= 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t got = read(client, buffer, sizeof(buffer));
            forward.size = 0;
            if (got <= 0) {
                fds[0].fd = -1;
                shutdown(target, SHUT_WR);
            } else if (!relayClientData(stream, options, buffer, static_cast<size_t>(got), forward) ||
                       !sendAllToRelaySocket(target, forward.data, forward.size)) {
                failed = true;
            }
        }
        if (fds[1].fd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            const ssize_t got = read(target, buffer, sizeof(buffer));
            if (got <= 0 || !sendAllToRelaySocket(client, buffer, static_cast<size_t>(got))) failed = true;
        }
        if (failed) break;
    }
    close(target);
    freeBuffer(forward);
    freeBuffer(stream.pending);
}

int handleRelay(int argc, char *argv[]) {
    RelayOptions options;
    Buffer errorMessage;
    if (!parseRelayOptions(argc, argv, options, errorMessage)) {
        fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "Invalid relay arguments.");
        printRelayUsage(stderr);
        freeBuffer(errorMessage);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    const int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un address = {};
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", options.listenPath);
    unlink(options.listenPath);
    const mode_t previousMask = umask(0177);
    const bool bound = listener >= 0 && bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    umask(previousMask);
    if (!bound || listen(listener, 64) != 0) {
        fprintf(stderr, "Could not listen on %s: %s\n", options.listenPath, strerror(errno));
        return 1;
    }
    for (;;) {
        const int client = accept(listener, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "Could not accept a relay connection: %s\n", strerror(errno));
            return 1;
        }
        const pid_t child = fork();
        if (child == 0) {
            close(listener);
            relayClientConnection(client, options);
            close(client);
            _exit(0);
        }
        close(client);
    }
}
#endif

const char *const kContainerOperations[] = {
    "list", "checkRuntimes", "containerStorage", "cleanContainerStorage", "cleanContainerBuildCache",
    "create", "duplicate", "changeRuntime", "rename", "start", "stop", "restart", "delete",
    "mountFolder", "unmountFolder", "chooseFolder", "updateDockerfile", "updateContainerConfiguration",
    "updateResources", "rebuild", "startApp", "stopApp", "restartApp", "appLogs", "publishSocket",
    "prepareShare", "beginImport", "cancelImport", "finishImport", "supportImage", "configure",
};

bool isContainerAction(const char *action) {
    return strcmp(action, "start") == 0 || strcmp(action, "stop") == 0 || strcmp(action, "rebuild") == 0 ||
        strcmp(action, "delete") == 0 || strcmp(action, "describe") == 0 || strcmp(action, "support-image") == 0;
}

bool exchangeOuterctlApi(const Buffer &message, Buffer &response, Buffer &errorMessage) {
    ApiConnection fd = kInvalidApiConnection;
    if (!openOuterctlApi(fd, errorMessage)) return false;
    uint8_t lengthPrefix[4];
    writeLittleEndianUInt32(lengthPrefix, static_cast<uint32_t>(message.size));
    bool ok = writeExact(fd, lengthPrefix, sizeof(lengthPrefix)) && writeExact(fd, message.data, message.size);
    uint8_t responseLengthBytes[4];
    ok = ok && readExact(fd, responseLengthBytes, sizeof(responseLengthBytes));
    const uint32_t responseLength = ok ? readLittleEndianUInt32(responseLengthBytes) : 0;
    ok = ok && responseLength >= 2 && responseLength <= kOuterctlApiMaxFrameLength &&
        reserveBuffer(response, responseLength) && readExact(fd, response.data, responseLength);
    closeApiConnection(fd);
    if (!ok) {
        setTransportError(errorMessage, "Failed to exchange an outershelld API message: ");
        return false;
    }
    response.size = responseLength;
    response.data[response.size] = '\0';
    return true;
}

const OrwvValue *containerWorkspace(const OrwvValue *snapshot, const char *identifier) {
    const OrwvValue *workspaces = orwv_dictionary_get(snapshot, "workspaces");
    for (size_t index = 0; index < orwv_count(workspaces); index += 1) {
        const OrwvValue *workspace = orwv_array_at(workspaces, index);
        char *id = orwv_copy_string(orwv_dictionary_get(workspace, "id"));
        bool match = id && strlen(id) == strlen(identifier);
        for (size_t character = 0; match && id[character]; character += 1) {
            match = tolower(static_cast<unsigned char>(id[character])) ==
                tolower(static_cast<unsigned char>(identifier[character]));
        }
        free(id);
        if (match) return workspace;
    }
    return nullptr;
}

void printContainerField(const OrwvValue *value, const char *key, const char *label) {
    char *text = orwv_copy_string(orwv_dictionary_get(value, key));
    if (text && text[0]) printf("%s: %s\n", label, text);
    free(text);
}

int containerRequest(const char *operation, const char *identifier, const OrwvValue *arguments, OrwvValue **result,
                     OrwvValue **snapshot, Buffer &errorMessage) {
    size_t code = 0;
    while (code < sizeof(kContainerOperations) / sizeof(kContainerOperations[0]) &&
           strcmp(kContainerOperations[code], operation) != 0) code += 1;
    Buffer message;
    const size_t identifierLength = strlen(identifier);
    unsigned char *encoded = nullptr;
    size_t encodedLength = 0;
    if (arguments && !orwv_encode(arguments, &encoded, &encodedLength)) {
        assignCString(errorMessage, "Could not encode the container request.");
        return -1;
    }
    bool ok = appendLittleEndianUInt16(message, 35) &&
        appendLittleEndianUInt16(message, static_cast<uint16_t>(code)) &&
        appendLittleEndianUInt32(message, 0) &&
        appendLittleEndianUInt32(message, 24) &&
        appendLittleEndianUInt32(message, static_cast<uint32_t>(identifierLength)) &&
        appendLittleEndianUInt32(message, static_cast<uint32_t>(24 + identifierLength)) &&
        appendLittleEndianUInt32(message, static_cast<uint32_t>(encodedLength)) &&
        appendBuffer(message, identifier, identifierLength) &&
        appendBuffer(message, reinterpret_cast<const char *>(encoded), encodedLength);
    free(encoded);
    Buffer response;
    ok = ok && exchangeOuterctlApi(message, response, errorMessage);
    freeBuffer(message);
    if (!ok) {
        freeBuffer(response);
        return -1;
    }
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(response.data);
    if (response.size < 30 || readLittleEndianUInt16(bytes) != 109) {
        freeBuffer(response);
        assignCString(errorMessage, "outershelld returned an invalid container response.");
        return -1;
    }
    const uint32_t status = readLittleEndianUInt32(bytes + 2);
    if (status != 0) {
        Buffer error;
        readOuterctlApiStringRef(response, 6, error);
        assignCString(errorMessage, error.size ? error.data : "The container operation failed.");
        freeBuffer(error);
        freeBuffer(response);
        return 1;
    }
    const uint32_t resultOffset = readLittleEndianUInt32(bytes + 14);
    const uint32_t resultLength = readLittleEndianUInt32(bytes + 18);
    if (result && resultLength && resultOffset <= response.size && resultLength <= response.size - resultOffset) {
        *result = orwv_decode(bytes + resultOffset, resultLength);
    }
    const uint32_t snapshotOffset = readLittleEndianUInt32(bytes + 22);
    const uint32_t snapshotLength = readLittleEndianUInt32(bytes + 26);
    if (snapshot && snapshotLength && snapshotOffset <= response.size && snapshotLength <= response.size - snapshotOffset) {
        *snapshot = orwv_decode(bytes + snapshotOffset, snapshotLength);
    }
    freeBuffer(response);
    return 0;
}

enum class ContainerOwnership { failed, unregistered, external, outerShell };

ContainerOwnership containerOwnership(const char *identifier, Buffer &errorMessage) {
    Buffer message;
    Buffer response;
    const char *values[] = {""};
    bool ok = appendLittleEndianUInt16(message, kMessageContainerListRequest) && appendStringRefs(message, values, 1) &&
        exchangeOuterctlApi(message, response, errorMessage);
    freeBuffer(message);
    if (!ok) {
        freeBuffer(response);
        return ContainerOwnership::failed;
    }
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(response.data);
    ContainerOwnership ownership = ContainerOwnership::unregistered;
    if (response.size >= 22 && readLittleEndianUInt16(bytes) == kMessageContainerListResponse &&
        readLittleEndianUInt32(bytes + 2) != 0) {
        Buffer error;
        readOuterctlApiStringRef(response, 6, error);
        assignCString(errorMessage, error.size ? error.data : "outershelld could not list the registered containers.");
        freeBuffer(error);
        ownership = ContainerOwnership::failed;
    } else {
        const uint32_t count = response.size >= 22 ? readLittleEndianUInt32(bytes + 14) : 0;
        const uint32_t rowSize = response.size >= 22 ? readLittleEndianUInt32(bytes + 18) : 0;
        if (response.size < 22 || readLittleEndianUInt16(bytes) != kMessageContainerListResponse ||
            (count && rowSize < 32) || (rowSize && count > (response.size - 22) / rowSize)) {
            assignCString(errorMessage, "outershelld returned an invalid container list.");
            ownership = ContainerOwnership::failed;
        }
        for (uint32_t index = 0; ownership == ContainerOwnership::unregistered && index < count; index += 1) {
            const size_t row = 22 + static_cast<size_t>(index) * rowSize;
            Buffer registered;
            bool match = readOuterctlApiStringRef(response, row + 24, registered) &&
                registered.size == strlen(identifier);
            for (size_t character = 0; match && character < registered.size; character += 1) {
                match = tolower(static_cast<unsigned char>(registered.data[character])) ==
                    tolower(static_cast<unsigned char>(identifier[character]));
            }
            freeBuffer(registered);
            if (match) {
                ownership = readLittleEndianUInt32(bytes + row) & kContainerOwnsRuntime
                    ? ContainerOwnership::outerShell : ContainerOwnership::external;
            }
        }
    }
    freeBuffer(response);
    return ownership;
}

// These options describe how Outer Shell runs a container, so they need one that it runs.
bool containerOptionsAllowed(const CommandRequest &request, Buffer &errorMessage) {
    const uint32_t ownedFields = kContainerSetBuildContext | kContainerSetCPUs | kContainerSetMemory;
    if (request.messageType != kMessageContainerUpsertRequest ||
        (!(request.containerSetMask & ownedFields) && !configuresContainer(request))) return true;
    bool owned = request.containerFlags & kContainerOwnsRuntime;
    if (!(request.containerSetMask & kContainerSetOwnsRuntime)) {
        const ContainerOwnership ownership = containerOwnership(request.containerIdentifier, errorMessage);
        if (ownership == ContainerOwnership::failed) return false;
        owned = ownership == ContainerOwnership::outerShell;
    }
    if (!owned) {
        assignCString(errorMessage,
                      "Build context, CPU, memory, mount, port, and environment options are only for a container that "
                      "Outer Shell runs. Use --outershell-owns-runtime true to have Outer Shell build and run it.");
    }
    return owned;
}

int handleContainerSupportImage(int argc, char *argv[]) {
    const char *provider = "";
    for (int index = 3; index < argc; index += 1) {
        if (strcmp(argv[index], "--provider") == 0 && index + 1 < argc) provider = argv[++index];
        else {
            fprintf(stderr, "Unknown argument: %s\n", argv[index]);
            return 1;
        }
    }
    if (!provider[0]) {
        fputs("Usage: outerctl container support-image --provider docker|apple.container|wsl.container\n", stderr);
        return 1;
    }
    OrwvValue *arguments = orwv_dictionary();
    OrwvValue *result = nullptr;
    Buffer errorMessage;
    orwv_dictionary_set(arguments, "runtimeProviderID", orwv_string(provider));
    const int status = containerRequest("supportImage", "", arguments, &result, nullptr, errorMessage);
    bool built = false;
    if (status == 0) {
        orwv_get_bool(orwv_dictionary_get(result, "built"), &built);
        puts(built ? "Built outershell/support." : "outershell/support is up to date.");
    } else {
        fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "The container operation failed.");
    }
    orwv_free(arguments);
    orwv_free(result);
    freeBuffer(errorMessage);
    return status == 0 ? 0 : 1;
}

int configureContainer(const CommandRequest &request) {
    OrwvValue *arguments = orwv_dictionary();
    if (request.mounts) orwv_dictionary_set(arguments, "mounts", request.mounts);
    if (request.publishedPorts) orwv_dictionary_set(arguments, "publishedPorts", request.publishedPorts);
    if (request.environment) orwv_dictionary_set(arguments, "environment", request.environment);
    Buffer errorMessage;
    const int status = containerRequest("configure", request.containerIdentifier, arguments, nullptr, nullptr, errorMessage);
    orwv_free(arguments);
    if (status != 0) {
        fprintf(stderr, "%s%s\n",
                request.containerSetMask ? "The container was registered, but its mounts, ports, and environment were not changed: " : "",
                errorMessage.data ? errorMessage.data : "The container operation failed.");
    }
    freeBuffer(errorMessage);
    return status == 0 ? 0 : 1;
}

void printContainerConfiguration(const OrwvValue *workspace, const OrwvValue *definition) {
    const OrwvValue *mounts = orwv_dictionary_get(workspace, "mounts");
    for (size_t index = 0; index < orwv_count(mounts); index += 1) {
        const OrwvValue *mount = orwv_array_at(mounts, index);
        bool readOnly = false;
        orwv_get_bool(orwv_dictionary_get(mount, "isReadOnly"), &readOnly);
        char *host = orwv_copy_string(orwv_dictionary_get(mount, "hostPath"));
        char *guest = orwv_copy_string(orwv_dictionary_get(mount, "guestPath"));
        if (host && guest) printf("mount: %s:%s%s\n", host, guest, readOnly ? ":ro" : "");
        free(host);
        free(guest);
    }
    const OrwvValue *ports = orwv_dictionary_get(definition, "publishedPorts");
    for (size_t index = 0; index < orwv_count(ports); index += 1) {
        int64_t host = 0;
        int64_t guest = 0;
        if (orwv_get_int(orwv_dictionary_get(orwv_array_at(ports, index), "hostPort"), &host) &&
            orwv_get_int(orwv_dictionary_get(orwv_array_at(ports, index), "containerPort"), &guest)) {
            printf("port: %lld:%lld\n", static_cast<long long>(host), static_cast<long long>(guest));
        }
    }
    const OrwvValue *environment = orwv_dictionary_get(definition, "environment");
    for (size_t index = 0; index < orwv_count(environment); index += 1) {
        printContainerField(orwv_array_at(environment, index), "name", "env");
    }
}

int handleContainerAction(int argc, char *argv[]) {
    if (strcmp(argv[2], "support-image") == 0) return handleContainerSupportImage(argc, argv);
    const char *action = argv[2];
    const char *identifier = "";
    const bool deletes = strcmp(action, "delete") == 0;
    bool wait = false;
    bool deleteData = false;
    for (int index = 3; index < argc; index += 1) {
        if (strcmp(argv[index], "--container") == 0 && index + 1 < argc) identifier = argv[++index];
        else if (strcmp(argv[index], "--wait") == 0 && !deletes) wait = true;
        else if (strcmp(argv[index], "--delete-data") == 0 && deletes) deleteData = true;
        else {
            fprintf(stderr, "Unknown argument: %s\n", argv[index]);
            return 1;
        }
    }
    if (!identifier[0]) {
        fputs("Missing container identifier.\n", stderr);
        return 1;
    }
    Buffer errorMessage;
    if (strcmp(action, "describe") != 0) {
        const ContainerOwnership ownership = containerOwnership(identifier, errorMessage);
        if (ownership == ContainerOwnership::unregistered) {
            assignCString(errorMessage, "No container is registered with that identifier.");
        } else if (ownership == ContainerOwnership::external) {
            assignCString(errorMessage, "This container is run outside Outer Shell. Use its container runtime instead.");
        } else if (ownership == ContainerOwnership::outerShell && deletes && !deleteData) {
            assignCString(errorMessage,
                          "Deleting a container also deletes its volumes and saved settings, and its Dockerfile if that is "
                          "in Outer Shell's own folder. Pass --delete-data to delete it.");
        }
        if (ownership != ContainerOwnership::outerShell || (deletes && !deleteData)) {
            fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "The container operation failed.");
            freeBuffer(errorMessage);
            return 1;
        }
    }
    OrwvValue *snapshot = nullptr;
    int status = containerRequest(strcmp(action, "describe") == 0 ? "list" : action, identifier, nullptr, nullptr, &snapshot, errorMessage);
    if (status == 0 && wait) {
        for (;;) {
            const OrwvValue *workspace = snapshot ? containerWorkspace(snapshot, identifier) : nullptr;
            char *state = workspace ? orwv_copy_string(orwv_dictionary_get(workspace, "state")) : nullptr;
            bool busy = state && (strcmp(state, "creating") == 0 || strcmp(state, "rebuilding") == 0 ||
                                  strcmp(state, "starting") == 0);
            free(state);
            if (!busy) break;
#ifdef _WIN32
            Sleep(2000);
#else
            sleep(2);
#endif
            orwv_free(snapshot);
            snapshot = nullptr;
            status = containerRequest("list", identifier, nullptr, nullptr, &snapshot, errorMessage);
            if (status != 0) break;
        }
    }
    const OrwvValue *workspace = status == 0 && snapshot ? containerWorkspace(snapshot, identifier) : nullptr;
    if (status == 0 && (wait || strcmp(action, "describe") == 0)) {
        if (!workspace) {
            assignCString(errorMessage, "No container is registered with that identifier.");
            status = 1;
        } else {
            printContainerField(workspace, "name", "name");
            printContainerField(workspace, "state", "state");
            const OrwvValue *progress = orwv_dictionary_get(workspace, "buildProgress");
            char *phase = orwv_copy_string(orwv_dictionary_get(progress, "phase"));
            if (phase && phase[0]) {
                printContainerField(progress, "phase", "build");
                printContainerField(progress, "detail", "detail");
                if (strcmp(phase, "failed") == 0) {
                    printContainerField(progress, "log", "log");
                    status = 1;
                }
            }
            free(phase);
            const OrwvValue *definition = orwv_dictionary_get(workspace, "definition");
            if (strcmp(action, "describe") == 0) printContainerConfiguration(workspace, definition);
            bool needsRebuild = false;
            if (orwv_get_bool(orwv_dictionary_get(definition, "needsRebuild"), &needsRebuild) && needsRebuild) {
                puts("needs rebuild: yes");
            }
        }
    }
    orwv_free(snapshot);
    if (status != 0) {
        fprintf(stderr, "%s\n", errorMessage.data ? errorMessage.data : "The container operation failed.");
    }
    freeBuffer(errorMessage);
    return status == 0 ? 0 : 1;
}

#ifdef _WIN32
bool isSupportedOnWindows(uint16_t messageType) {
    return (messageType >= kMessageBackendUpsertRequest && messageType <= kMessageFileOpenersQuery) ||
        (messageType >= kMessageResourceGetRequest && messageType <= kMessageContainerListRequest);
}

char **utf8Arguments(int &argc) {
    wchar_t **wideArguments = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wideArguments) return nullptr;
    char **arguments = static_cast<char **>(calloc(static_cast<size_t>(argc) + 1, sizeof(char *)));
    for (int i = 0; arguments && i < argc; i += 1) {
        const int length = WideCharToMultiByte(CP_UTF8, 0, wideArguments[i], -1, nullptr, 0, nullptr, nullptr);
        arguments[i] = length > 0 ? static_cast<char *>(malloc(static_cast<size_t>(length))) : nullptr;
        if (!arguments[i] ||
            !WideCharToMultiByte(CP_UTF8, 0, wideArguments[i], -1, arguments[i], length, nullptr, nullptr)) {
            arguments = nullptr;
        }
    }
    LocalFree(wideArguments);
    return arguments;
}
#endif

// A resource command, such as backend upsert, sent to outershelld.
int runResourceCommand(int argc, char *argv[]) {
    int apiExitStatus = 1;
    Buffer apiError;
    CommandRequest request;
    if (!parseCommandRequest(argc, argv, request, apiError)) {
        fprintf(stderr, "%s\n", apiError.data ? apiError.data : "Invalid outerctl command.");
        freeBuffer(apiError);
        return 1;
    }
#ifdef _WIN32
    if (!isSupportedOnWindows(request.messageType)) {
        fprintf(stderr, "outerctl %s %s is not supported by Outer Shell on Windows.\n", argv[1], argv[2]);
        freeBuffer(apiError);
        return 1;
    }
    if (request.usedDeprecatedIcons && _isatty(_fileno(stderr))) {
#else
    if (request.usedDeprecatedIcons && isatty(STDERR_FILENO)) {
#endif
        fputs("warning: --icons is deprecated and has no effect; app list already includes icon_path.\n",
              stderr);
    }
    char sudoPassword[1024] = "";
    Buffer resourceInput;
    if (request.readSudoPasswordFromStdin) {
        if (!fgets(sudoPassword, sizeof(sudoPassword), stdin)) {
            fprintf(stderr, "Failed to read sudo password from stdin.\n");
            freeBuffer(apiError);
            return 1;
        }
        sudoPassword[strcspn(sudoPassword, "\r\n")] = '\0';
        request.sudoPassword = sudoPassword;
    }
    if (request.messageType == kMessageResourceSetRequest) {
        char bytes[65536];
        size_t count = 0;
        while ((count = fread(bytes, 1, sizeof(bytes), stdin)) > 0) {
            if (!appendBuffer(resourceInput, bytes, count)) {
                fprintf(stderr, "Failed to read resource data.\n");
                freeBuffer(resourceInput);
                freeBuffer(apiError);
                return 1;
            }
        }
        if (ferror(stdin)) {
            fprintf(stderr, "Failed to read resource data.\n");
            freeBuffer(resourceInput);
            freeBuffer(apiError);
            return 1;
        }
        request.resourceData = resourceInput.data ? resourceInput.data : "";
        request.resourceDataLength = resourceInput.size;
    }
    Buffer endpointHost;
    Buffer endpointPath;
    if (request.messageType == kMessageAppUpsertRequest &&
        !parseAppEndpoint(request, endpointHost, endpointPath, apiError)) {
        fprintf(stderr, "%s\n", apiError.data ? apiError.data : "Invalid app endpoint.");
        freeBuffer(endpointHost);
        freeBuffer(endpointPath);
        freeBuffer(apiError);
        return 1;
    }
    if (!containerOptionsAllowed(request, apiError)) {
        fprintf(stderr, "%s\n", apiError.data ? apiError.data : "The container registration failed.");
        freeBuffer(apiError);
        return 1;
    }
    if (request.messageType == kMessageContainerUpsertRequest && (request.containerFlags & kContainerSelfModifying) &&
        request.buildContextPath[0]) {
        fprintf(stderr,
                "Warning: processes in this container will be able to modify %s and everything in it.\n",
                request.buildContextPath);
    }
    if (configuresContainer(request) && request.containerSetMask == 0) return configureContainer(request);
    if (tryOuterctlApi(request, apiExitStatus, apiError)) {
        if (apiExitStatus == 0 && configuresContainer(request)) apiExitStatus = configureContainer(request);
        freeBuffer(endpointHost);
        freeBuffer(endpointPath);
        freeBuffer(apiError);
        freeBuffer(resourceInput);
        return apiExitStatus;
    }
    fprintf(stderr, "%s\n", apiError.data ? apiError.data : "Failed to call outershelld API.");
    freeBuffer(endpointHost);
    freeBuffer(endpointPath);
    freeBuffer(apiError);
    freeBuffer(resourceInput);
    return 1;
}

} // namespace

int main(int argc, char *argv[]) {
#ifdef _WIN32
    argv = utf8Arguments(argc);
    if (!argv) {
        fputs("Failed to read the command line.\n", stderr);
        return 1;
    }
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    if (argc >= 2 && strcmp(argv[1], "image") == 0) {
        fputs("outerctl image commands prepare Linux container images and are not available on Windows.\n", stderr);
        return 1;
    }
#else
    if (argc >= 3 && strcmp(argv[1], "image") == 0 &&
        (strcmp(argv[2], "add-endpoint") == 0 || strcmp(argv[2], "add-app") == 0)) {
        return handleImageAddApp(argc, argv);
    }
    if (argc >= 3 && strcmp(argv[1], "image") == 0 &&
        (strcmp(argv[2], "backend") == 0 || strcmp(argv[2], "endpoint") == 0 || strcmp(argv[2], "app") == 0 ||
         strcmp(argv[2], "log") == 0)) {
        return handleImageRegistration(argc, argv);
    }
    if (argc >= 3 && strcmp(argv[1], "image") == 0 && strcmp(argv[2], "apply") == 0) {
        return handleImageApply(argc, argv);
    }
    if (argc >= 3 && strcmp(argv[1], "image") == 0 && strcmp(argv[2], "add-command") == 0) {
        return handleImageAddCommand(argc, argv);
    }
    if (argc >= 3 && strcmp(argv[1], "image") == 0 && strcmp(argv[2], "list-commands") == 0) {
        return handleImageListCommands(argc, argv);
    }
#endif
    if (argc >= 2 && strcmp(argv[1], "relay") == 0) {
        return handleRelay(argc, argv);
    }
    if (argc >= 3 && strcmp(argv[1], "container") == 0 && isContainerAction(argv[2])) {
        return handleContainerAction(argc, argv);
    }
    return runResourceCommand(argc, argv);
}
