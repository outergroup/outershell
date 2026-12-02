static char *container_new_id(void) {
    GUID guid; wchar_t text[40];
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(&guid, text, 40)) return NULL;
    char *id = win_utf8(text + 1);
    if (id) { id[36] = 0; CharLowerBuffA(id, 36); }
    return id;
}

static char *container_transfer_directory(const char *id, bool create) {
    if (!container_uuid(id)) return NULL;
    char *local = win_folder(CSIDL_LOCAL_APPDATA), *home = local ? win_join(local, "OuterShell") : NULL;
    char *root = home ? win_join(home, "container-transfers") : NULL;
    char *path = root && win_secure_directory(root) ? win_join(root, id) : NULL;
    if (path && create && !win_secure_directory(path)) { free(path); path = NULL; }
    free(local); free(home); free(root); return path;
}
static bool container_tree(const char *source, const char *destination, unsigned depth) {
    if (depth > 64) return false;
    wchar_t *wide = win_wide(source);
    DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    bool ok = attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
    if (ok && !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        wchar_t *target = destination ? win_wide(destination) : NULL;
        ok = destination ? target && CopyFileW(wide, target, TRUE) : DeleteFileW(wide);
        free(target); free(wide); return ok;
    }
    if (!ok || (destination && !win_secure_directory(destination))) { free(wide); return false; }
    char *pattern = win_join(source, "*"); wchar_t *search = win_wide(pattern); free(pattern);
    WIN32_FIND_DATAW entry; HANDLE iterator = search ? FindFirstFileW(search, &entry) : INVALID_HANDLE_VALUE; free(search);
    if (iterator == INVALID_HANDLE_VALUE) { free(wide); return false; }
    do {
        if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;
        char *name = win_utf8(entry.cFileName), *from = name ? win_join(source, name) : NULL;
        char *to = destination && name ? win_join(destination, name) : NULL;
        ok = from && (!destination || to) && container_tree(from, to, depth + 1);
        free(name); free(from); free(to);
    } while (ok && FindNextFileW(iterator, &entry));
    DWORD error = GetLastError(); FindClose(iterator);
    ok = ok && error == ERROR_NO_MORE_FILES;
    if (ok && !destination) ok = RemoveDirectoryW(wide);
    free(wide); return ok;
}

static bool container_archive_path(const char *name) {
    if (!*name || *name == '/' || strchr(name, '\\') || strchr(name, ':') || strlen(name) > 2000) return false;
    for (const char *p = name; *p; p++) if ((unsigned char)*p < 32 || strchr("<>|?*\"", *p)) return false;
    for (const char *p = name; *p;) {
        const char *slash = strchr(p, '/'); size_t length = slash ? (size_t)(slash - p) : strlen(p);
        if (!length || p[length - 1] == '.' || p[length - 1] == ' ') return false;
        char part[256]; if (length >= sizeof(part)) return false;
        memcpy(part, p, length); part[length] = 0;
        char *dot = strchr(part, '.'); if (dot) *dot = 0;
        if (!_stricmp(part, "CON") || !_stricmp(part, "PRN") || !_stricmp(part, "AUX") || !_stricmp(part, "NUL") ||
            ((!_strnicmp(part, "COM", 3) || !_strnicmp(part, "LPT", 3)) && strlen(part) == 4 && part[3] >= '0' && part[3] <= '9')) return false;
        p += length; if (*p == '/') p++;
    }
    return true;
}

static bool container_extract(Wsl *w, const char *archive, const char *destination) {
    StringBuilder names = {0}, types = {0}, output = {0};
    const char *list[] = {"-tzf", archive, NULL}, *verbose[] = {"-tvzf", archive, NULL};
    bool ok = capture_runtime(w, list, &names, RUNTIME_TAR) && capture_runtime(w, verbose, &types, RUNTIME_TAR);
    for (char *p = names.data; ok && p && *p;) {
        char *end = strchr(p, '\n'); if (end) *end = 0;
        size_t length = strlen(p); if (length && p[length - 1] == '\r') p[--length] = 0;
        ok = container_archive_path(p);
        p = end ? end + 1 : NULL;
    }
    for (char *p = types.data; ok && p && *p;) {
        ok = *p == '-' || *p == 'd';
        p = strchr(p, '\n'); if (p) p++;
    }
    if (ok) {
        const char *extract[] = {"-xzf", archive, "--no-same-owner", "--no-same-permissions", "-C", destination, NULL};
        ok = win_secure_directory(destination) && capture_runtime(w, extract, &output, RUNTIME_TAR);
    }
    free(names.data); free(types.data); free(output.data); return ok;
}

static void container_http_upload(Wsl *w, Connection *client, HttpRequest *request) {
    (void)w;
    const char *id = request->path + strlen("/api/container-transfers/");
    if ((!strcmp(request->method, "HEAD") || !strcmp(request->method, "PATCH")) &&
        container_uuid(id) && request->upload_protocol && !strcmp(request->upload_protocol, "outershell-resumable-v1")) {
        char *root = container_transfer_directory(id, false);
        char *path = root ? win_join(root, "upload.outershell-container") : NULL;
        wchar_t *wide = path ? win_wide(path) : NULL;
        bool patch = !strcmp(request->method, "PATCH");
        HANDLE file = wide ? CreateFileW(wide, GENERIC_READ | (patch ? GENERIC_WRITE : 0), 0, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL) : INVALID_HANDLE_VALUE;
        free(wide); free(root); free(path);
        LARGE_INTEGER size; BY_HANDLE_FILE_INFORMATION info;
        if (file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) || !GetFileSizeEx(file, &size)) {
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            http_text(client, request, 404, "The container transfer does not exist."); return;
        }
        int status = 200;
        if (patch) {
            const char *text = request->upload_offset;
            uint64_t offset = 0;
            bool valid = text && *text;
            for (const char *p = text; valid && *p; p++) {
                if (*p < '0' || *p > '9' || offset > (UINT64_MAX - 9) / 10) valid = false;
                else offset = offset * 10 + (unsigned)(*p - '0');
            }
            if (!valid) status = 400;
            else if (offset != (uint64_t)size.QuadPart) status = 409;
            else if (offset > 8ull * 1024 * 1024 * 1024 || request->body.length > 8ull * 1024 * 1024 * 1024 - offset) status = 413;
            else {
                DWORD written = 0;
                if (!SetFilePointerEx(file, size, NULL, FILE_BEGIN) ||
                    !WriteFile(file, request->body.data, (DWORD)request->body.length, &written, NULL) || written != request->body.length || !FlushFileBuffers(file)) status = 500;
                if (!GetFileSizeEx(file, &size)) status = 500;
            }
        }
        CloseHandle(file);
        char response[384];
        int length = snprintf(response, sizeof(response),
            "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nUpload-Protocol: outershell-resumable-v1\r\nUpload-Offset: %llu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
            status, status == 200 ? "OK" : status == 409 ? "Conflict" : "Upload Error", (unsigned long long)size.QuadPart);
        if (length > 0 && (size_t)length < sizeof(response)) connection_write(client, response, (size_t)length);
        return;
    }
    http_text(client, request, 400, "Invalid container upload request.");
}

static void container_http_download(Connection *client, HttpRequest *request) {
    const char *suffix = request->path + strlen("/api/container-downloads/");
    if (strcmp(request->method, "GET") && strcmp(request->method, "HEAD")) {
        http_text(client, request, 405, "Unsupported method."); return;
    }
    if (strlen(suffix) < 38 || suffix[36] != '/') {
        http_text(client, request, 404, "Not found."); return;
    }
    char id[37]; memcpy(id, suffix, 36); id[36] = 0;
    const char *name = suffix + 37;
    if (!container_uuid(id) || !*name || strlen(name) > 240 ||
        strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != strlen(name)) {
        http_text(client, request, 404, "Not found."); return;
    }
    char *root = container_transfer_directory(id, false);
    wchar_t *wide_root = root ? win_wide(root) : NULL;
    DWORD attributes = wide_root ? GetFileAttributesW(wide_root) : INVALID_FILE_ATTRIBUTES;
    free(wide_root);
    char *path = root ? win_join(root, "container.outershell-container") : NULL;
    wchar_t *wide = path ? win_wide(path) : NULL;
    HANDLE file = wide && attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)
        ? CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL)
        : INVALID_HANDLE_VALUE;
    free(wide); free(root); free(path);
    LARGE_INTEGER size; BY_HANDLE_FILE_INFORMATION info;
    if (file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !GetFileSizeEx(file, &size) || size.QuadPart < 0) {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        http_text(client, request, 404, "The prepared container archive does not exist."); return;
    }
    char disposition[280]; snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", name);
    uint64_t remaining = (uint64_t)size.QuadPart;
    if (http_header(client, 200, "application/octet-stream", remaining, disposition) && strcmp(request->method, "HEAD")) {
        char buffer[65536];
        while (remaining) {
            DWORD count = 0, wanted = remaining < sizeof(buffer) ? (DWORD)remaining : (DWORD)sizeof(buffer);
            if (!ReadFile(file, buffer, wanted, &count, NULL) || !count || !connection_write(client, buffer, count)) break;
            remaining -= count;
        }
    }
    CloseHandle(file);
}
