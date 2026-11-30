#define LOG_TAIL_LIMIT 262144
typedef struct {
    char **paths;
    size_t count;
    bool has_output;
} LogList;

static bool log_path_absolute(const char *path) {
    return ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
        path[1] == ':' && (path[2] == '\\' || path[2] == '/');
}
/* The output log of an app made with Run commands comes first. */
static LogList log_list(ShellHost *s, const RegistryStore *store, const char *id) {
    LogList list = {win_alloc((store->log_count + 1) * sizeof(char *)), 0, false};
    if (command_find(s, id)) {
        list.paths[list.count++] = command_path(s, id, "output.log");
        list.has_output = true;
    }
    for (size_t i = 0; i < store->log_count; i++)
        if (!strcmp(store->logs[i].service_id, id) && log_path_absolute(store->logs[i].path))
            list.paths[list.count++] = win_strdup(store->logs[i].path);
    return list;
}
static void log_list_free(LogList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->paths[i]);
    free(list->paths);
}
/* Directory metadata can lag behind a file that is still being written, so ask
 * the file itself. */
static bool log_stat(const char *path, uint64_t *size, uint64_t *modified) {
    BY_HANDLE_FILE_INFORMATION data;
    wchar_t *wide = win_wide(path);
    HANDLE file = wide ? CreateFileW(wide, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    free(wide);
    bool ok = file != INVALID_HANDLE_VALUE && GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &data);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    *size = ok ? (uint64_t)data.nFileSizeHigh << 32 | data.nFileSizeLow : 0;
    *modified = ok ? (uint64_t)data.ftLastWriteTime.dwHighDateTime << 32 | data.ftLastWriteTime.dwLowDateTime : 0;
    return ok;
}
static void payload_filetime(StringBuilder *builder, size_t offset, uint64_t filetime) {
    double seconds = filetime ? (double)filetime / 1e7 - 11644473600.0 : 0;
    uint64_t bits;
    memcpy(&bits, &seconds, sizeof(bits));
    payload_u64(builder, offset, bits);
}
static StringBuilder log_rows(ShellHost *s, const RegistryStore *store, const char *id) {
    LogList list = log_list(s, store, id);
    StringBuilder rows = payload(4 + list.count * 8);
    payload_u32(&rows, 0, (uint32_t)list.count);
    for (size_t i = 0; i < list.count; i++) {
        const char *path = list.paths[i], *name = path;
        for (const char *at = path; *at; at++)
            if ((*at == '\\' || *at == '/') && at[1]) name = at + 1;
        bool output = list.has_output && i == 0;
        char identifier[32];
        snprintf(identifier, sizeof(identifier), "log:%zu", i);
        uint64_t size, modified;
        bool readable = log_stat(path, &size, &modified);
        StringBuilder row = payload(44);
        payload_text(&row, 0, output ? "output" : identifier);
        payload_text(&row, 8, output ? "Output" : name);
        payload_text(&row, 16, path);
        payload_u64(&row, 24, size);
        payload_filetime(&row, 32, modified);
        payload_u32(&row, 40, readable || output ? 1 : 0);
        payload_data(&rows, 4 + i * 8, row.data, row.length);
        free(row.data);
    }
    log_list_free(&list);
    return rows;
}
static char *log_select_in(ShellHost *s, HttpRequest *r, const char *id) {
    RegistryStore store;
    if (!store_open(s, &store, false)) return NULL;
    LogList list = log_list(s, &store, id);
    store_close(s, &store, false);
    char *wanted = http_query(r, "path"), *number = http_query(r, "logIndex"), *result = NULL;
    size_t index = number ? (size_t)strtoul(number, NULL, 10) : 0;
    for (size_t i = 0; !result && i < list.count; i++)
        if (wanted && wanted[0] ? !strcmp(list.paths[i], wanted) : i == index) result = win_strdup(list.paths[i]);
    free(wanted);
    free(number);
    log_list_free(&list);
    return result;
}
static char *log_select(ShellHost *s, HttpRequest *r) {
    char *id = http_query(r, "serviceID"), *scope = http_query(r, "scope"), *path = NULL;
    if (id && (!scope || strcmp(scope, "system"))) path = log_select_in(s, r, id);
    if (id && !path && (!scope || !strcmp(scope, "system"))) {
        ShellHost admin = {0};
        if (admin_host(&admin, false)) {
            commands_load(&admin);
            path = log_select_in(&admin, r, id);
            admin_host_free(&admin);
        }
    }
    free(id);
    free(scope);
    return path;
}
static uint64_t log_version(const char *path) {
    uint64_t size = 0, modified = 0, hash = UINT64_C(1469598103934665603);
    if (path) log_stat(path, &size, &modified);
    uint64_t values[] = {size, modified};
    for (const char *at = path ? path : ""; *at; at++) hash = (hash ^ (unsigned char)*at) * UINT64_C(1099511628211);
    for (size_t i = 0; i < sizeof(values); i++) hash = (hash ^ ((unsigned char *)values)[i]) * UINT64_C(1099511628211);
    return hash ? hash : 1;
}
/* Windows PowerShell redirects output as UTF-16, and other programs may write
 * the ANSI code page or be cut off mid-character. */
static void log_make_utf8(StringBuilder *text, bool utf16, bool cut) {
    if (!text->length) return;
    const char *data = text->data;
    int length = (int)text->length;
    wchar_t *wide = NULL;
    int count = 0;
    if (utf16) {
        count = length / 2;
        wide = win_alloc(((size_t)count + 1) * sizeof(wchar_t));
        memcpy(wide, data, (size_t)count * sizeof(wchar_t));
    } else {
        for (int i = 0; cut && i < 3 && length && ((unsigned char)*data & 0xc0) == 0x80; i++) { data++; length--; }
        if (!length) { text->length = 0; return; }
        count = MultiByteToWideChar(CP_UTF8, 0, data, length, NULL, 0);
        wide = win_alloc(((size_t)count + 1) * sizeof(wchar_t));
        MultiByteToWideChar(CP_UTF8, 0, data, length, wide, count);
    }
    wchar_t *start = wide;
    if (count && *start == 0xfeff) { start++; count--; }
    StringBuilder result = {0};
    int size = count ? WideCharToMultiByte(CP_UTF8, 0, start, count, NULL, 0, NULL, NULL) : 0;
    if (size) {
        char *bytes = win_alloc((size_t)size);
        WideCharToMultiByte(CP_UTF8, 0, start, count, bytes, size, NULL, NULL);
        sb_append_n(&result, bytes, (size_t)size);
        free(bytes);
    }
    free(wide);
    free(text->data);
    *text = result;
}
static bool log_read(const char *path, StringBuilder *contents, LARGE_INTEGER *size, LARGE_INTEGER *offset) {
    wchar_t *wide = win_wide(path);
    HANDLE file = wide ? CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    free(wide);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = GetFileType(file) == FILE_TYPE_DISK && GetFileSizeEx(file, size);
    unsigned char mark[2] = {0};
    DWORD count = 0;
    bool utf16 = ok && ReadFile(file, mark, 2, &count, NULL) && count == 2 && mark[0] == 0xff && mark[1] == 0xfe;
    offset->QuadPart = size->QuadPart > LOG_TAIL_LIMIT ? (size->QuadPart - LOG_TAIL_LIMIT) & ~(LONGLONG)(utf16 ? 1 : 0) : 0;
    ok = ok && SetFilePointerEx(file, *offset, NULL, FILE_BEGIN);
    char buffer[8192];
    while (ok && contents->length < LOG_TAIL_LIMIT) {
        size_t wanted = LOG_TAIL_LIMIT - contents->length;
        ok = ReadFile(file, buffer, (DWORD)(wanted < sizeof(buffer) ? wanted : sizeof(buffer)), &count, NULL) != 0;
        if (!ok || !count) break;
        ok = sb_append_n(contents, buffer, count);
    }
    CloseHandle(file);
    log_make_utf8(contents, utf16, offset->QuadPart != 0);
    return ok;
}
static StringBuilder log_response(ShellHost *s, HttpRequest *r) {
    char *id = http_query(r, "serviceID"), *path = log_select(s, r);
    StringBuilder result = payload(52), contents = {0};
    const char *error = "No log file is registered for this backend.";
    if (path) {
        LARGE_INTEGER size = {0}, offset = {0};
        uint64_t ignored, modified;
        error = log_read(path, &contents, &size, &offset) ? "" :
            log_stat(path, &ignored, &modified) ? "Could not read the log file." : "The log file doesn't exist yet.";
        log_stat(path, &ignored, &modified);
        payload_text(&result, 0, id);
        payload_text(&result, 8, path);
        payload_data(&result, 16, contents.data, contents.length);
        payload_u32(&result, 24, offset.QuadPart ? 1 : 0);
        payload_u64(&result, 28, (uint64_t)size.QuadPart);
        payload_filetime(&result, 36, modified);
    }
    payload_text(&result, 44, error);
    free(id);
    free(path);
    free(contents.data);
    return result;
}
