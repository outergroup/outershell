#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <io.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "../Backend/OuterShellAPI.h"
#define PATH_MAX 32768
#define LOCK_EX 2
#define LOCK_UN 8
#define close _close
#define strdup _strdup
#define strncasecmp _strnicmp
#define strcasecmp _stricmp
#define S_ISREG(mode) ((mode) == 1)
static int g_registry_write_lock_fd = -1;
static char g_registry_write_lock_path[PATH_MAX];
static SRWLOCK registry_mutex = SRWLOCK_INIT;
static wchar_t *windows_path(const char *path) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *result = count > 0 ? malloc((size_t)count * sizeof(wchar_t)) : NULL;
    if (result && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, result, count)) { free(result); return NULL; }
    return result;
}
struct windows_stat { int st_mode; };
static int windows_stat(const char *path, struct windows_stat *info) {
    wchar_t *wide = windows_path(path);
    DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    DWORD error = GetLastError(); free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES) { errno = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? ENOENT : EIO; return -1; }
    info->st_mode = (attributes & FILE_ATTRIBUTE_DIRECTORY) ? 0 : 1; return 0;
}
#define stat windows_stat
static int flock(int fd, int operation) {
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    OVERLAPPED overlap = {0};
    BOOL ok = operation == LOCK_UN ? UnlockFileEx(handle, 0, MAXDWORD, MAXDWORD, &overlap)
        : LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap);
    return ok ? 0 : -1;
}
static uint64_t read_uint64_le(const unsigned char *bytes) {
    uint64_t result = 0;
    for (int i = 7; i >= 0; i--) result = (result << 8) | bytes[i];
    return result;
}
static uint32_t normalize_opener_capabilities(uint32_t value) {
    value &= OUTERSHELLD_API_OPENER_CAPABILITY_VIEW | OUTERSHELLD_API_OPENER_CAPABILITY_EDIT;
    return value ? value : OUTERSHELLD_API_OPENER_CAPABILITY_DEFAULT;
}
static bool ensure_parent_directory(const char *path, char *error, size_t error_size) {
    wchar_t *wide = windows_path(path);
    if (!wide) return false;
    wchar_t *slash = wcsrchr(wide, L'/');
    if (!slash) slash = wcsrchr(wide, L'\\');
    if (slash) *slash = 0;
    DWORD attributes = slash ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        snprintf(error, error_size, "Registry directory must already exist and must not be a reparse point."); return false;
    }
    return true;
}
static char *read_text_file_alloc(const char *path, size_t *size) {
    *size = 0;
    wchar_t *wide = windows_path(path);
    HANDLE file = wide ? CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER length;
    char *result = NULL;
    if (GetFileSizeEx(file, &length) && length.QuadPart >= 0 && length.QuadPart <= 32 * 1024 * 1024) result = malloc((size_t)length.QuadPart + 1);
    size_t offset = 0;
    while (result && offset < (size_t)length.QuadPart) {
        DWORD count = 0;
        if (!ReadFile(file, result + offset, (DWORD)((size_t)length.QuadPart - offset), &count, NULL) || !count) { free(result); result = NULL; break; }
        offset += count;
    }
    CloseHandle(file);
    if (result) { result[offset] = 0; *size = offset; }
    return result;
}
static bool quarantine_invalid_registry_binary(const char *path, const char *reason, char *error, size_t error_size) {
    (void)path;
    snprintf(error, error_size, "Registry could not be loaded: %s", reason);
    return false;
}
#include "../outershelld/RegistryStore.inc"
#include "../outershelld/AllowlistRecords.inc"
#include "../outershelld/ContainerRegistration.inc"
#include "../outershelld/FileOpeners.inc"

static bool request_text(const unsigned char *request, size_t length, size_t ref, char **value) {
    *value = NULL;
    if (ref > length || length - ref < 8) return false;
    uint32_t offset = read_uint32_le(request + ref), size = read_uint32_le(request + ref + 4);
    if (offset > length || size > length - offset || size > 32767 || memchr(request + offset, 0, size)) return false;
    if (size && !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)request + offset, (int)size, NULL, 0)) return false;
    *value = malloc((size_t)size + 1);
    if (!*value) return false;
    memcpy(*value, request + offset, size); (*value)[size] = 0; return true;
}
static bool request_text_list(const unsigned char *request, size_t length, size_t ref, char **value) {
    *value = NULL;
    if (ref > length || length - ref < 8) return false;
    uint32_t offset = read_uint32_le(request + ref), count = read_uint32_le(request + ref + 4);
    if (count && (!offset || offset > length || count > (length - offset) / 8)) return false;
    StringBuilder joined = {0};
    bool ok = sb_append(&joined, "");
    for (uint32_t i = 0; ok && i < count; i++) {
        char *item = NULL;
        ok = request_text(request, length, offset + (size_t)i * 8, &item) &&
            (!i || sb_append(&joined, ",")) && sb_append(&joined, item);
        free(item);
    }
    if (!ok) { free(joined.data); return false; }
    *value = joined.data; return true;
}
static bool response_text(StringBuilder *response, size_t ref, const char *value) {
    return binary_append_string_ref_at(response, ref, value ? value : "");
}
static bool response_text_list(StringBuilder *response, size_t ref, const char *const *items, size_t count) {
    size_t start = response->length;
    if (!binary_write_u32_at(response, ref, count ? (uint32_t)start : 0) || !binary_write_u32_at(response, ref + 4, (uint32_t)count)) return false;
    if (count && !binary_append_zero(response, count * 8)) return false;
    for (size_t i = 0; i < count; i++) if (!response_text(response, start + i * 8, items[i])) return false;
    return true;
}
static bool content_type_argument(const char *raw, bool required, char *out, size_t out_size, char *error, size_t error_size) {
    out[0] = 0;
    if (!raw[0] && !required) return true;
    if (!raw[0]) { snprintf(error, error_size, "Missing content type."); return false; }
    if (!normalize_content_type_identifier(raw, out, out_size)) { snprintf(error, error_size, "Invalid content type."); return false; }
    return true;
}
static bool backend_argument(RegistryStore *store, const char *backend, bool required, char *error, size_t error_size) {
    if (!backend[0] && !required) return true;
    if (!backend[0]) { snprintf(error, error_size, "Missing backend identifier."); return false; }
    if (!registry_store_find_backend(store, backend)) {
        snprintf(error, error_size, "Backend not registered. Run outerctl backend upsert first."); return false;
    }
    return true;
}
static bool valid_pipe(const char *path) {
    size_t length = strlen(path);
    if (length <= 9 || length > 110 || strncmp(path, "\\\\.\\pipe\\", 9)) return false;
    for (size_t i = 9; i < length; i++) {
        unsigned char c = path[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')) return false;
    }
    return true;
}
static bool valid_task_path(const char *path) {
    size_t length = strlen(path);
    if (length < 2 || length > 1024 || path[0] != '\\') return false;
    for (const char *part = path + 1;;) {
        size_t size = strcspn(part, "\\");
        if (!size || (size == 1 && part[0] == '.') || (size == 2 && !strncmp(part, "..", 2))) return false;
        for (size_t i = 0; i < size; i++)
            if ((unsigned char)part[i] < 32 || strchr("/:*?\"<>|", part[i])) return false;
        if (!part[size]) return true;
        part += size + 1;
    }
}
static bool upsert_backend(RegistryStore *store, const char *id, const char *name, const char *task,
                           uint16_t flags, char *error, size_t error_size) {
    bool names_task = (flags & OUTERSHELLD_API_FLAG_WINDOWS_TASK_ENTRY) != 0;
    if (names_task ? !valid_task_path(task) : task[0] != 0) {
        snprintf(error, error_size, "%s", names_task
            ? "--windows-task needs a full Task Scheduler path, such as \\MyApp."
            : "Windows backends can name only a Task Scheduler task. Use --windows-task.");
        return false;
    }
    return registry_store_upsert_backend(store, id, name, task, "", (flags & OUTERSHELLD_API_FLAG_OWNS_SERVICE_MANAGER_ENTRY) != 0);
}
static bool build_list(RegistryStore *store, uint16_t type, const char *filter, StringBuilder *response) {
    size_t count = 0, row_size = type == 12 ? 36 : type == 15 ? 88 : 16;
    if (type == 12) for (size_t i = 0; i < store->backend_count; i++) if (!filter[0] || !strcmp(filter, store->backends[i].service_id)) count++;
    if (type == 15) for (size_t i = 0; i < store->frontend_count; i++) if (!filter[0] || !strcmp(filter, store->frontends[i].service_id)) count++;
    if (type == 18) for (size_t i = 0; i < store->log_count; i++) if (!filter[0] || !strcmp(filter, store->logs[i].service_id)) count++;
    if (count > (OUTERSHELL_API_MAX_FRAME_SIZE - 22) / row_size || !binary_append_zero(response, 22 + count * row_size)) return false;
    uint16_t response_type = type == 12 ? 101 : type == 15 ? 102 : 103;
    binary_write_u16_at(response, 0, response_type); binary_write_u32_at(response, 14, (uint32_t)count); binary_write_u32_at(response, 18, (uint32_t)row_size);
    size_t row = 22;
    bool ok = true;
    if (type == 12) for (size_t i = 0; ok && i < store->backend_count; i++) {
        RegistryBackendRecord *record = &store->backends[i];
        if (filter[0] && strcmp(filter, record->service_id)) continue;
        binary_write_u32_at(response, row, record->owns_unit ? 1 : 0);
        ok = response_text(response, row + 4, record->service_id) && response_text(response, row + 12, record->display_name) &&
            response_text(response, row + 20, record->unit_name) && response_text(response, row + 28, record->unit_path);
        row += row_size;
    }
    if (type == 15) for (size_t i = 0; ok && i < store->frontend_count; i++) {
        RegistryFrontendRecord *record = &store->frontends[i];
        if (filter[0] && strcmp(filter, record->service_id)) continue;
        binary_write_u16_at(response, row, record->endpoint_kind); binary_write_u16_at(response, row + 2, record->endpoint_scheme);
        binary_write_u16_at(response, row + 4, record->endpoint_flags); binary_write_u16_at(response, row + 6, (uint16_t)record->port);
        const char *fields[] = {record->frontend_id, record->service_id, record->display_name, record->host, record->socket_path,
            record->external_socket_path, record->path, record->url, record->icon_path};
        for (size_t field = 0; ok && field < 9; field++) ok = response_text(response, row + 8 + field * 8, fields[field]);
        row += row_size;
    }
    if (type == 18) for (size_t i = 0; ok && i < store->log_count; i++) {
        RegistryLogFileRecord *record = &store->logs[i];
        if (filter[0] && strcmp(filter, record->service_id)) continue;
        ok = response_text(response, row, record->path) && response_text(response, row + 8, record->service_id); row += row_size;
    }
    return ok;
}

static bool begin_list(StringBuilder *response, uint16_t type, size_t count, size_t row_size) {
    if (count > (OUTERSHELL_API_MAX_FRAME_SIZE - 22) / row_size || !binary_append_zero(response, 22 + count * row_size)) return false;
    return binary_write_u16_at(response, 0, type) && binary_write_u32_at(response, 14, (uint32_t)count) &&
        binary_write_u32_at(response, 18, (uint32_t)row_size);
}
static bool build_content_type_list(RegistryStore *store, const char *backend, const char *type, StringBuilder *response) {
    size_t builtins = sizeof(kBuiltInContentTypes) / sizeof(kBuiltInContentTypes[0]), count = 0;
    for (size_t i = 0; !backend[0] && i < builtins; i++) if (!type[0] || !strcmp(type, kBuiltInContentTypes[i].identifier)) count++;
    for (size_t i = 0; i < store->content_type_count; i++) {
        RegistryContentTypeRecord *record = &store->content_types[i];
        if ((!backend[0] || !strcmp(backend, record->service_id)) && (!type[0] || !strcmp(type, record->identifier))) count++;
    }
    if (!begin_list(response, OUTERSHELLD_API_CONTENT_TYPE_LIST_RESPONSE, count, 48)) return false;
    size_t row = 22;
    bool ok = true;
    for (size_t i = 0; ok && !backend[0] && i < builtins; i++) {
        const BuiltInContentType *record = &kBuiltInContentTypes[i];
        if (type[0] && strcmp(type, record->identifier)) continue;
        ok = response_text(response, row, "") && response_text(response, row + 8, record->identifier) &&
            response_text(response, row + 16, record->display_name) &&
            response_text_list(response, row + 24, record->conforms_to.items, record->conforms_to.count) &&
            response_text_list(response, row + 32, record->extensions.items, record->extensions.count) &&
            response_text_list(response, row + 40, record->mime_types.items, record->mime_types.count);
        row += 48;
    }
    for (size_t i = 0; ok && i < store->content_type_count; i++) {
        RegistryContentTypeRecord *record = &store->content_types[i];
        if ((backend[0] && strcmp(backend, record->service_id)) || (type[0] && strcmp(type, record->identifier))) continue;
        ok = response_text(response, row, record->service_id) && response_text(response, row + 8, record->identifier) &&
            response_text(response, row + 16, record->display_name) &&
            response_text_list(response, row + 24, (const char *const *)record->conforms_to.items, record->conforms_to.count) &&
            response_text_list(response, row + 32, (const char *const *)record->extensions.items, record->extensions.count) &&
            response_text_list(response, row + 40, (const char *const *)record->mime_types.items, record->mime_types.count);
        row += 48;
    }
    return ok;
}
static bool opener_listed(RegistryStore *store, const RegistryFileOpenerRecord *record, const char *backend, const char *endpoint,
                          const char *type) {
    const RegistryFrontendRecord *owner = registry_store_find_frontend_const(store, record->frontend_id);
    return (!backend[0] || (owner && !strcmp(owner->service_id ? owner->service_id : "", backend))) &&
        (!endpoint[0] || !strcmp(record->frontend_id ? record->frontend_id : "", endpoint)) && (!type[0] || !strcmp(record->extension, type));
}
static bool build_opener_list(RegistryStore *store, const char *backend, const char *endpoint, const char *type, StringBuilder *response) {
    size_t count = 0;
    for (size_t i = 0; i < store->opener_count; i++) if (opener_listed(store, &store->openers[i], backend, endpoint, type)) count++;
    if (!begin_list(response, OUTERSHELLD_API_OPENER_LIST_RESPONSE, count, 32)) return false;
    size_t row = 22;
    bool ok = true;
    for (size_t i = 0; ok && i < store->opener_count; i++) {
        RegistryFileOpenerRecord *record = &store->openers[i];
        if (!opener_listed(store, record, backend, endpoint, type)) continue;
        ok = binary_write_u32_at(response, row, record->rank > 0 ? (uint32_t)record->rank : 0) &&
            response_text(response, row + 4, record->extension) && response_text(response, row + 12, record->frontend_id) &&
            response_text(response, row + 20, record->url_template) &&
            binary_write_u32_at(response, row + 28, normalize_opener_capabilities(record->capabilities));
        row += 32;
    }
    return ok;
}
typedef struct {
    StringBuilder *response;
    size_t row;
} FileOpenerResponse;
static bool count_file_opener(void *context, const RegistryFileOpenerRecord *opener, const RegistryFrontendRecord *endpoint,
                              const char *socket_path, const char *url) {
    (void)opener; (void)endpoint; (void)socket_path; (void)url;
    *(size_t *)context += 1;
    return true;
}
static bool append_file_opener(void *context, const RegistryFileOpenerRecord *opener, const RegistryFrontendRecord *endpoint,
                               const char *socket_path, const char *url) {
    FileOpenerResponse *output = context;
    size_t row = output->row;
    output->row += OUTERSHELLD_API_FILE_OPENERS_ROW_SIZE;
    return response_text(output->response, row, opener->extension) && response_text(output->response, row + 8, endpoint->service_id) &&
        response_text(output->response, row + 16, endpoint->display_name) && response_text(output->response, row + 24, socket_path) &&
        response_text(output->response, row + 32, url) &&
        binary_write_u32_at(output->response, row + 40, normalize_opener_capabilities(opener->capabilities));
}
static bool build_file_openers(RegistryStore *store, const char *file, const char *type, StringBuilder *response,
                               char *error, size_t error_size) {
    ContentTypeList types = {0};
    size_t count = 0;
    if (!content_type_list_for_opener_query(store, file, type, &types, error, error_size) ||
        !visit_file_openers(store, &types, file, count_file_opener, &count)) return false;
    if (count > (OUTERSHELL_API_MAX_FRAME_SIZE - 18) / OUTERSHELLD_API_FILE_OPENERS_ROW_SIZE ||
        !binary_append_zero(response, 18 + count * OUTERSHELLD_API_FILE_OPENERS_ROW_SIZE) ||
        !binary_write_u16_at(response, 0, OUTERSHELLD_API_FILE_OPENERS_RESPONSE) || !binary_write_u32_at(response, 14, (uint32_t)count)) return false;
    FileOpenerResponse output = {response, 18};
    return visit_file_openers(store, &types, file, append_file_opener, &output);
}

static bool build_container_list(RegistryStore *store, const char *filter, StringBuilder *response) {
    size_t count = 0;
    for (size_t i = 0; i < store->container_count; i++) if (!filter[0] || !strcmp(filter, store->containers[i].identifier)) count++;
    if (count > (OUTERSHELL_API_MAX_FRAME_SIZE - 22) / CONTAINER_LIST_ROW_SIZE ||
        !binary_append_zero(response, 22 + count * CONTAINER_LIST_ROW_SIZE)) return false;
    binary_write_u16_at(response, 0, OUTERSHELLD_API_CONTAINER_LIST_RESPONSE);
    binary_write_u32_at(response, 14, (uint32_t)count); binary_write_u32_at(response, 18, CONTAINER_LIST_ROW_SIZE);
    size_t row = 22;
    bool ok = true;
    for (size_t i = 0; ok && i < store->container_count; i++) {
        RegistryContainerRecord *record = &store->containers[i];
        if (filter[0] && strcmp(filter, record->identifier)) continue;
        binary_write_u32_at(response, row, record->flags); binary_write_u32_at(response, row + 4, record->cpus);
        binary_write_u32_at(response, row + 8, record->memory_in_mb);
        binary_write_u32_at(response, row + 16, (uint32_t)record->created_at_milliseconds);
        binary_write_u32_at(response, row + 20, (uint32_t)(record->created_at_milliseconds >> 32));
        const char *fields[] = {record->identifier, record->display_name, record->provider_id, record->runtime_name, record->build_context_path};
        for (size_t field = 0; ok && field < 5; field++) ok = response_text(response, row + 24 + field * 8, fields[field]);
        row += CONTAINER_LIST_ROW_SIZE;
    }
    return ok;
}
static uint64_t windows_wall_clock_milliseconds(void) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    uint64_t ticks = ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
    return ticks / 10000u - 11644473600000ull;
}
static bool register_container(RegistryStore *store, const char *registry_path, const unsigned char *request,
                               uint32_t length, char *error, size_t error_size) {
    ContainerRegistrationRequest registration;
    if (!container_registration_decode(request, length, &registration)) {
        snprintf(error, error_size, "Invalid container registration.");
        return false;
    }
    char registry_directory[PATH_MAX];
    snprintf(registry_directory, sizeof(registry_directory), "%s", registry_path);
    char *slash = strrchr(registry_directory, '/');
    if (slash) *slash = 0;
    char local_data[PATH_MAX] = "";
    const char *local = getenv("LOCALAPPDATA");
    if (local && local[0]) snprintf(local_data, sizeof(local_data), "%s\\OuterShell", local);
    const char *protected_paths[] = {registry_directory, local_data};
    bool ok = container_registration_apply(store, &registration, windows_wall_clock_milliseconds(),
                                           protected_paths, 2, error, error_size);
    container_registration_request_free(&registration);
    return ok;
}

__declspec(dllexport) void __cdecl OuterShellRegistryFree(void *bytes) { free(bytes); }
__declspec(dllexport) int __cdecl OuterShellRegistryRequest(const char *path, const unsigned char *request,
    uint32_t length, unsigned char **bytes, uint32_t *byte_count)
{
    if (!path || !request || !bytes || !byte_count || length < 2 || length > OUTERSHELL_API_MAX_FRAME_SIZE) return 0;
    *bytes = NULL; *byte_count = 0;
    char normalized_path[PATH_MAX];
    size_t path_length = strlen(path);
    if (path_length >= sizeof(normalized_path)) return 0;
    for (size_t i = 0; i <= path_length; i++) normalized_path[i] = path[i] == '\\' ? '/' : path[i];
    path = normalized_path;
    AcquireSRWLockExclusive(&registry_mutex);
    uint16_t type = read_uint16_le(request);
    bool writable = type != 12 && type != 15 && type != 18 && type != 21 && type != 24 && type != 25 && type != 28 && type != 33;
    bool opened = false, ok = false;
    char error[1024] = "Invalid registry request.";
    char *fields[10] = {0};
    char content_type[160] = "", endpoint[PATH_MAX] = "";
    RegistryStore store;
    StringBuilder response = {0}, output = {0};
    opened = registry_store_open_at(&store, path, writable, error, sizeof(error));
    if (opened) {
#define READ_REF(slot, offset) request_text(request, length, offset, &fields[slot])
        switch (type) {
        case 10:
            ok = length >= 28 && READ_REF(0, 4) && READ_REF(1, 12) && READ_REF(2, 20) && fields[0][0] &&
                upsert_backend(&store, fields[0], fields[1], fields[2], read_uint16_le(request + 2), error, sizeof(error));
            break;
        case 11:
            ok = READ_REF(0, 2) && fields[0][0];
            if (ok) registry_store_remove_backend_and_owned_records(&store, fields[0]);
            break;
        case 12: case 15: case 18:
            ok = READ_REF(0, 2) && build_list(&store, type, fields[0], &response);
            break;
        case 13:
            ok = length >= 82;
            for (size_t i = 0; ok && i < 7; i++) ok = READ_REF(i, 10 + i * 8);
            if (ok) ok = READ_REF(7, 74);
            if (ok && fields[0][0] && !fields[1][0]) {
                size_t size = strlen(fields[0]) + sizeof(":main");
                free(fields[1]);
                fields[1] = malloc(size);
                ok = fields[1] && snprintf(fields[1], size, "%s:main", fields[0]) > 0;
            }
            if (ok && fields[0][0] && !fields[2][0]) {
                const RegistryBackendRecord *owner = registry_store_find_backend(&store, fields[0]);
                if (owner && owner->display_name && owner->display_name[0]) {
                    free(fields[2]);
                    fields[2] = _strdup(owner->display_name);
                    ok = fields[2] != NULL;
                }
            }
            if (ok) {
                uint16_t kind = read_uint16_le(request + 2), scheme = read_uint16_le(request + 4);
                ok = fields[0][0] && fields[1][0] && fields[2][0] && registry_store_find_backend(&store, fields[0]) &&
                    (kind == OUTERSHELLD_API_FRONTEND_ENDPOINT_TCP || (kind == OUTERSHELLD_API_FRONTEND_ENDPOINT_NAMED_PIPE && valid_pipe(fields[5]))) &&
                    (scheme <= OUTERSHELLD_API_FRONTEND_SCHEME_HTTPS) && !read_uint16_le(request + 6) &&
                    (!fields[7][0] || valid_pipe(fields[7]));
                if (ok) ok = registry_store_upsert_frontend_endpoint(&store, fields[1], fields[0], fields[2], kind, scheme, 0,
                    fields[4], read_uint16_le(request + 8), fields[3], fields[5], fields[6], true);
                if (ok) ok = registry_assign_string(&registry_store_find_frontend(&store, fields[1])->external_socket_path, fields[7]);
            }
            break;
        case 14:
            ok = length >= 30 && READ_REF(0, 6) && READ_REF(1, 14) && READ_REF(2, 22);
            if (ok) for (size_t i = store.frontend_count; i > 0; i--) {
                RegistryFrontendRecord *record = &store.frontends[i - 1];
                if (strcmp(fields[0], record->service_id)) continue;
                if ((fields[1][0] && !strcmp(fields[1], record->frontend_id)) ||
                    (!fields[1][0] && fields[2][0] && !strcmp(fields[2], record->socket_path)) ||
                    (!fields[1][0] && !fields[2][0] && read_uint32_le(request + 2) == (uint32_t)record->port)) registry_store_remove_frontend_at(&store, i - 1);
            }
            break;
        case 16: case 17:
            ok = READ_REF(0, 2) && READ_REF(1, 10) && fields[0][0] && fields[1][0];
            if (ok && type == 16 && !(isalpha((unsigned char)fields[1][0]) && fields[1][1] == ':' && (fields[1][2] == '\\' || fields[1][2] == '/'))) {
                snprintf(error, sizeof(error), "Log paths must be absolute, such as C:\\Logs\\app.log.");
                ok = false;
            }
            if (ok && type == 16) ok = registry_store_upsert_log(&store, fields[1], fields[0]);
            if (ok && type == 17) for (size_t i = store.log_count; i > 0; i--) {
                if (!strcmp(store.logs[i - 1].service_id, fields[0]) && !strcmp(store.logs[i - 1].path, fields[1])) registry_store_remove_log_at(&store, i - 1);
            }
            break;
        case 19:
            ok = length >= 50 && READ_REF(0, 2) && READ_REF(1, 10) && READ_REF(2, 18) &&
                request_text_list(request, length, 26, &fields[3]) && request_text_list(request, length, 34, &fields[4]) &&
                request_text_list(request, length, 42, &fields[5]);
            if (ok) ok = backend_argument(&store, fields[0], true, error, sizeof(error)) &&
                content_type_argument(fields[1], true, content_type, sizeof(content_type), error, sizeof(error));
            if (ok) ok = registry_store_upsert_content_type(&store, fields[0], content_type, fields[2][0] ? fields[2] : content_type,
                fields[3], fields[4], fields[5]);
            break;
        case 20:
            ok = length >= 18 && READ_REF(0, 2) && READ_REF(1, 10);
            if (ok) ok = backend_argument(&store, fields[0], true, error, sizeof(error)) &&
                content_type_argument(fields[1], true, content_type, sizeof(content_type), error, sizeof(error));
            if (ok) for (size_t i = store.content_type_count; i > 0; i--) {
                RegistryContentTypeRecord *record = &store.content_types[i - 1];
                if (!strcmp(record->service_id, fields[0]) && !strcmp(record->identifier, content_type)) registry_store_remove_content_type_at(&store, i - 1);
            }
            break;
        case 21:
            ok = length >= 18 && READ_REF(0, 2) && READ_REF(1, 10) &&
                content_type_argument(fields[1], false, content_type, sizeof(content_type), error, sizeof(error)) &&
                build_content_type_list(&store, fields[0], content_type, &response);
            break;
        case 22: case 23: {
            size_t base = type == 22 ? 10 : 2;
            ok = length >= (type == 22 ? 42u : 26u) && READ_REF(0, base) && READ_REF(1, base + 8) && READ_REF(2, base + 16) &&
                (type == 23 || READ_REF(3, 34)) &&
                backend_argument(&store, fields[0], false, error, sizeof(error)) &&
                content_type_argument(fields[2], true, content_type, sizeof(content_type), error, sizeof(error)) &&
                registry_resolve_frontend_id_for_backend(&store, fields[0], fields[1], endpoint, sizeof(endpoint), error, sizeof(error));
            if (ok && type == 22) {
                ok = registry_store_find_frontend_const(&store, endpoint) != NULL;
                if (!ok) snprintf(error, sizeof(error), "Frontend not registered.");
                else ok = registry_store_upsert_opener(&store, content_type, endpoint, fields[3], (int)read_uint32_le(request + 2),
                    read_uint32_le(request + 6));
            }
            if (ok && type == 23) for (size_t i = store.opener_count; i > 0; i--) {
                RegistryFileOpenerRecord *record = &store.openers[i - 1];
                if (!strcmp(record->frontend_id, endpoint) && !strcmp(record->extension, content_type)) registry_store_remove_opener_at(&store, i - 1);
            }
            break;
        }
        case 24:
            ok = length >= 26 && READ_REF(0, 2) && READ_REF(1, 10) && READ_REF(2, 18) &&
                content_type_argument(fields[2], false, content_type, sizeof(content_type), error, sizeof(error)) &&
                build_opener_list(&store, fields[0], fields[1], content_type, &response);
            break;
        case 25:
            ok = length >= 18 && READ_REF(0, 2) && READ_REF(1, 10) &&
                build_file_openers(&store, fields[0], fields[1], &response, error, sizeof(error));
            break;
        case 28: case 29: case 30:
            ok = READ_REF(0, 2) && fields[0][0];
            if (ok && type == 28) {
                RegistryResourceRecord *record = registry_store_find_resource(&store, fields[0]);
                ok = record && sb_append_n(&output, (const char *)record->data, record->data_length);
                if (!ok) snprintf(error, sizeof(error), "Resource not found.");
            } else if (ok && type == 29) {
                if (length < 18) ok = false;
                else {
                    uint32_t offset = read_uint32_le(request + 10), size = read_uint32_le(request + 14);
                    ok = offset <= length && size <= length - offset && registry_store_upsert_resource(&store, fields[0], request + offset, size);
                }
            } else if (ok && type == 30) registry_store_remove_resource(&store, fields[0]);
            break;
        case 31:
            ok = register_container(&store, path, request, length, error, sizeof(error));
            break;
        case 32:
            ok = READ_REF(0, 2) && container_identifier_valid(fields[0]) && registry_store_remove_container(&store, fields[0]);
            if (!ok) snprintf(error, sizeof(error), "No container is registered with that identifier.");
            break;
        case 33:
            ok = READ_REF(0, 2) && build_container_list(&store, fields[0], &response);
            break;
        default: snprintf(error, sizeof(error), "This registry operation is not supported on Windows."); break;
        }
#undef READ_REF
        bool committed = registry_store_close(&store, ok && writable, error, sizeof(error));
        ok = ok && committed;
    }
    if (!ok || !response.length) {
        free(response.data); response = (StringBuilder){0};
        bool list = type == 12 || type == 15 || type == 18 || type == 21 || type == 24 || type == 33;
        uint16_t response_type = type == 12 ? 101 : type == 15 ? 102 : type == 18 ? 103 : type == 21 ? 104 : type == 24 ? 105 :
            type == 25 ? 106 : type == 33 ? 108 : 100;
        bool built = binary_append_zero(&response, type == 25 ? 18 : 22) && binary_write_u16_at(&response, 0, response_type) &&
            binary_write_u32_at(&response, 2, ok ? 0 : 1);
        if (built && type == 25) built = response_text(&response, 6, ok ? "" : error);
        else if (built && list) built = response_text(&response, 6, ok ? "" : error) &&
            binary_write_u32_at(&response, 18, type == 12 ? 36 : type == 15 ? 88 : type == 18 ? 16 : type == 21 ? 48 : type == 24 ? 32 :
                CONTAINER_LIST_ROW_SIZE);
        else if (built) built = binary_append_data_ref_at(&response, 6, output.data, output.length) &&
            response_text(&response, 14, ok ? "" : error);
        if (!built) { free(response.data); response = (StringBuilder){0}; }
    }
    for (size_t i = 0; i < 10; i++) free(fields[i]);
    free(output.data);
    ReleaseSRWLockExclusive(&registry_mutex);
    if (!response.data || response.length > OUTERSHELL_API_MAX_FRAME_SIZE) { free(response.data); return 0; }
    *bytes = (unsigned char *)response.data; *byte_count = (uint32_t)response.length; return 1;
}
