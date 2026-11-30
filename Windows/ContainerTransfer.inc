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

static bool container_write_value_file(const char *directory, const char *name, const OrwvValue *value) {
    StringBuilder encoded = {0}; char *path = win_join(directory, name);
    bool ok = path && container_value_encode(value, &encoded) && win_atomic_write(path, encoded.data, encoded.length);
    free(path); free(encoded.data); return ok;
}
static OrwvValue *container_read_value_file(const char *directory, const char *name) {
    StringBuilder data = {0}; char *path = win_join(directory, name);
    OrwvValue *value = path && win_read_file(path, WSL_LIMIT, &data) ? container_dictionary_decode(&data) : NULL;
    free(path); free(data.data);
    return value;
}

static bool container_share(Distribution *d, const OrwvValue *request, OrwvValue *result) {
    if (!d->managed || d->building) return false;
    char *id = container_new_id(), *root = id ? container_transfer_directory(id, true) : NULL;
    char *context = container_build_context_directory(d->id), *build_context = root ? win_join(root, "BuildContext") : NULL;
    OrwvValue *config = container_current_configuration(d->id);
    const OrwvValue *mounts = orwv_dictionary_get(config, "mounts");
    bool included = container_flag(request, "includeMountedFolders");
    bool persistent_included = container_flag(request, "includePersistentData");
    char *dockerfile = container_read(d->id, "Dockerfile", ""), *base_image = container_base_image(dockerfile);
    OrwvValue *shared_configuration = container_copy(config);
    container_set_number(shared_configuration, "version", 1);
    container_set_text(shared_configuration, "baseImage", base_image);
    bool ok = root && context && build_context && container_tree(context, build_context, 0) &&
              container_write_value_file(build_context, "configuration.orwv", shared_configuration);
    free(dockerfile); free(base_image); orwv_free(shared_configuration);
    size_t count = 0;
    if (ok && included && mounts) {
        char *mount_root = win_join(root, "Mounted Folders"); ok = win_secure_directory(mount_root);
        for (size_t i = 0; ok && i < orwv_count(mounts); i++) {
            char *host = container_string(orwv_array_at(mounts, i), "hostPath");
            char *mount_id = container_string(orwv_array_at(mounts, i), "id");
            if (mount_id) CharLowerBuffA(mount_id, (DWORD)strlen(mount_id));
            char *target = container_uuid(mount_id) ? win_join(mount_root, mount_id) : NULL;
            ok = host && target && container_tree(host, target, 0); count += ok;
            free(host); free(mount_id); free(target);
        }
        free(mount_root);
    }
    if (ok && persistent_included) {
        char *archives = win_join(root, "Volume Archives");
        const OrwvValue *items = orwv_dictionary_get(config, "persistentData");
        ok = win_secure_directory(archives);
        for (size_t i = 0; ok && i < orwv_count(items); i++) {
            char *item = container_string(orwv_array_at(items, i), "id");
            if (item) CharLowerBuffA(item, (DWORD)strlen(item));
            ok = container_uuid(item);
            if (ok) {
                char *directory = container_directory(d->id), *pending_root = directory ? win_join(directory, "Volume Archives") : NULL;
                StringBuilder filename = {0}; append(&filename, item); append(&filename, ".tar");
                char *pending = pending_root ? win_join(pending_root, filename.data) : NULL;
                char *target = win_join(archives, filename.data);
                if (container_path_exists(pending)) ok = target && container_tree(pending, target, 0);
                else ok = container_volume_transfer(d->owner, d->container, d->id, item, archives, false);
                free(directory); free(pending_root); free(filename.data); free(pending); free(target);
            }
            free(item);
        }
        free(archives);
    }
    OrwvValue *manifest = orwv_dictionary();
    container_set_number(manifest, "version", 3);
    container_set_text(manifest, "name", d->name);
    container_set_number(manifest, "cpus", d->cpus);
    container_set_number(manifest, "memoryInMB", d->memory_mb);
    container_set_text(manifest, "sourceRuntimeProviderID", container_provider_id(d->container));
    container_set_flag(manifest, "includesPersistentData", persistent_included);
    container_set(manifest, "includedMounts", included ? container_copy_array(config, "mounts") : orwv_array());
    container_set(manifest, "omittedMounts", included ? orwv_array() : container_copy_array(config, "mounts"));
    char *archive = root ? win_join(root, "container.outershell-container") : NULL;
    StringBuilder output = {0};
    if (ok) {
        ok = container_write_value_file(root, "manifest.orwv", manifest);
        const char *args[10] = {"-czf", archive, "-C", root, "manifest.orwv", "BuildContext", NULL};
        size_t argc = 6;
        if (included) args[argc++] = "Mounted Folders";
        if (persistent_included) args[argc++] = "Volume Archives";
        ok = ok && capture_runtime(d->owner, args, &output, RUNTIME_TAR);
    }
    if (ok) {
        wchar_t *wide = win_wide(archive); WIN32_FILE_ATTRIBUTE_DATA info;
        ok = wide && GetFileAttributesExW(wide, GetFileExInfoStandard, &info); free(wide);
        if (ok) {
            container_set_text(result, "transferID", id);
            container_set_text(result, "fileName", "Container.outershell-container");
            container_set_number(result, "byteCount", (int64_t)(((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow));
            container_set_number(result, "includedMountCount", (int64_t)count);
            container_set_number(result, "omittedMountCount", included ? 0 : (int64_t)orwv_count(mounts));
        }
    }
    if (!ok && root) container_tree(root, NULL, 0);
    free(id); free(root); free(context); free(build_context); free(archive); free(output.data);
    orwv_free(config); orwv_free(manifest);
    return ok;
}

static void container_transfer(Wsl *w, Connection *client, HttpRequest *request) {
    (void)w;
    const unsigned char *data = (const unsigned char *)request->body.data;
    StringBuilder result = {0}; unsigned char header[40] = {'O','S','C','T',1}; bytes(&result, header, sizeof(header));
    const char *error = "Invalid container transfer request.";
    HANDLE file = INVALID_HANDLE_VALUE;
    char *root = NULL, *path = NULL;
    if (request->body.length < 48 || memcmp(data, "OSCT\1\0", 6)) goto done;
    char id[37]; snprintf(id, sizeof(id), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                         data[8],data[9],data[10],data[11],data[12],data[13],data[14],data[15],data[16],data[17],data[18],data[19],data[20],data[21],data[22],data[23]);
    unsigned operation = read_uint16_le(data + 6);
    uint64_t offset = payload_read64(data + 24), length = payload_read64(data + 32);
    if ((operation != 1 && operation != 2) || offset > INT64_MAX || length > 16000000) goto done;
    root = container_transfer_directory(id, false);
    path = root ? win_join(root, operation == 1 ? "container.outershell-container" : "upload.outershell-container") : NULL;
    wchar_t *wide = path ? win_wide(path) : NULL;
    file = wide ? CreateFileW(wide, operation == 1 ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL) : INVALID_HANDLE_VALUE; free(wide);
    LARGE_INTEGER size, position; position.QuadPart = (LONGLONG)offset;
    BY_HANDLE_FILE_INFORMATION info;
    if (file == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !GetFileSizeEx(file, &size) || !SetFilePointerEx(file, position, NULL, FILE_BEGIN)) goto done;
    if (operation == 1) {
        if (offset > (uint64_t)size.QuadPart) goto done;
        DWORD count = (DWORD)(length ? length : 1), read = 0;
        void *buffer = win_alloc(count);
        bool ok = ReadFile(file, buffer, count, &read, NULL);
        if (ok) {
            container_write64((unsigned char *)result.data + 8, offset + read); container_write64((unsigned char *)result.data + 16, (uint64_t)size.QuadPart);
            write_uint32_le((unsigned char *)result.data + 24, 40); write_uint32_le((unsigned char *)result.data + 28, read); bytes(&result, buffer, read); error = NULL;
        }
        free(buffer);
    } else {
        uint32_t start = read_uint32_le(data + 40), count = read_uint32_le(data + 44); DWORD written = 0;
        if (start < 48 || start > request->body.length || count > request->body.length - start || length != count || offset + count > 8ull * 1024 * 1024 * 1024) goto done;
        bool ok = false;
        if ((uint64_t)size.QuadPart == offset) ok = WriteFile(file, data + start, count, &written, NULL) && written == count;
        else if ((uint64_t)size.QuadPart == offset + count) {
            void *prior = win_alloc(count); ok = ReadFile(file, prior, count, &written, NULL) && written == count && !memcmp(prior, data + start, count); free(prior);
        }
        if (ok) { container_write64((unsigned char *)result.data + 8, offset + count); container_write64((unsigned char *)result.data + 16, offset + count); error = NULL; }
    }
done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (error) {
        write_uint16_le((unsigned char *)result.data + 6, 1); write_uint32_le((unsigned char *)result.data + 32, (uint32_t)result.length);
        write_uint32_le((unsigned char *)result.data + 36, (uint32_t)strlen(error)); append(&result, error);
    }
    http_send(client, request, 200, "application/vnd.outershell.container-transfer", result.data, result.length);
    free(root); free(path); free(result.data);
}

static bool container_import_destination(const char *path) {
    wchar_t *wide = win_wide(path);
    if (!wide) return false;
    DWORD attributes = GetFileAttributesW(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES && CreateDirectoryW(wide, NULL)) attributes = GetFileAttributesW(wide);
    bool ok = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
    free(wide); return ok;
}

static bool container_import(Wsl *w, const OrwvValue *request, OrwvValue *result, const char **error) {
    char *transfer_id = container_string(request, "transferID"), *provider = container_string(request, "runtimeProviderID");
    char *destination = container_string(request, "mountDestinationRoot");
    char *root = container_transfer_directory(transfer_id, false);
    char *archive = root ? win_join(root, "upload.outershell-container") : NULL;
    char *extracted = root ? win_join(root, "Extracted") : NULL;
    char *build_context = extracted ? win_join(extracted, "BuildContext") : NULL;
    OrwvValue *manifest = NULL, *config = NULL, *imported = NULL;
    char *name = NULL, *id = NULL, *target = NULL;
    const OrwvValue *mounts = NULL;
    bool ok = provider && (!strcmp(provider, "docker") || !strcmp(provider, "wsl.container")) && root;
    wchar_t *wide = extracted ? win_wide(extracted) : NULL;
    if (ok && (!wide || GetFileAttributesW(wide) == INVALID_FILE_ATTRIBUTES)) {
        ok = container_extract(w, archive, extracted);
        if (!ok && extracted) container_tree(extracted, NULL, 0);
    }
    free(wide);
    if (ok) {
        manifest = container_read_value_file(extracted, "manifest.orwv");
        config = container_read_value_file(build_context, "configuration.orwv");
        ok = manifest && config;
    }
    if (ok) {
        ok = container_number(manifest, "version", 0) == 3;
        if (!ok) *error = "This archive uses an unsupported format. Export it again using the latest Outer Shell.";
        name = container_string(manifest, "name"); mounts = orwv_dictionary_get(manifest, "includedMounts");
        ok = ok && valid_container_name(name) && mounts && mounts->type == ORWV_ARRAY;
    }
    if (ok && orwv_count(mounts) && (!destination || !*destination)) {
        char *home = win_folder(CSIDL_PROFILE), *suggested = home ? win_join(home, "Outer Shell Containers") : NULL;
        container_set_flag(result, "needsMountDestination", true);
        container_set_text(result, "importName", name);
        container_set_text(result, "suggestedMountRoot", suggested ? suggested : "");
        OrwvValue *import_mounts = orwv_array();
        for (size_t i = 0; ok && i < orwv_count(mounts); i++) {
            const OrwvValue *item = orwv_array_at(mounts, i);
            char *mount_id = container_string(item, "id"), *mount_name = container_string(item, "name");
            char *host = container_string(item, "hostPath"), *guest = container_string(item, "guestPath");
            ok = container_uuid(mount_id) && mount_name && host && guest;
            if (ok) {
                OrwvValue *mount = orwv_dictionary();
                container_set_text(mount, "id", mount_id);
                container_set_text(mount, "name", mount_name);
                container_set_text(mount, "sourceHostPath", host);
                container_set_text(mount, "guestPath", guest);
                container_set_text(mount, "directoryName", mount_id);
                container_set_flag(mount, "isReadOnly", container_flag(item, "isReadOnly"));
                orwv_array_append(import_mounts, mount);
            }
            free(mount_id); free(mount_name); free(host); free(guest);
        }
        container_set(result, "importMounts", import_mounts);
        free(home); free(suggested); goto done;
    }
    imported = orwv_array();
    if (ok && orwv_count(mounts)) {
        ok = destination && strlen(destination) > 3 && isalpha((unsigned char)destination[0]) && destination[1] == ':' &&
             (destination[2] == '\\' || destination[2] == '/') && container_import_destination(destination);
        for (size_t i = 0; ok && i < orwv_count(mounts); i++) {
            const OrwvValue *item = orwv_array_at(mounts, i);
            char *mount_id = container_string(item, "id"), *mount_name = container_string(item, "name");
            char *guest = container_string(item, "guestPath");
            bool read_only = false;
            char *from_root = win_join(extracted, "Mounted Folders");
            char *from = container_uuid(mount_id) ? win_join(from_root, mount_id) : NULL;
            char *to = from ? win_join(destination, mount_id) : NULL;
            wchar_t *existing = to ? win_wide(to) : NULL;
            ok = from && to && mount_name && guest && orwv_get_bool(orwv_dictionary_get(item, "isReadOnly"), &read_only) &&
                 existing && GetFileAttributesW(existing) == INVALID_FILE_ATTRIBUTES && container_tree(from, to, 0);
            if (ok) {
                OrwvValue *mount = orwv_dictionary();
                container_set_text(mount, "id", mount_id);
                container_set_text(mount, "name", mount_name);
                container_set_text(mount, "hostPath", to);
                container_set_text(mount, "guestPath", guest);
                container_set_flag(mount, "isReadOnly", read_only);
                orwv_array_append(imported, mount);
            }
            free(mount_id); free(mount_name); free(guest); free(from_root); free(from); free(to); free(existing);
        }
    }
    if (ok) {
        id = container_new_id(); target = id ? container_build_context_directory(id) : NULL;
        ok = target && container_tree(build_context, target, 0);
        if (ok) {
            char *metadata = win_join(target, "configuration.orwv");
            wchar_t *wide_metadata = metadata ? win_wide(metadata) : NULL;
            ok = wide_metadata && DeleteFileW(wide_metadata);
            free(metadata); free(wide_metadata);
        }
    }
    if (ok) {
        OrwvValue *value = orwv_dictionary(), *unrealized = orwv_dictionary();
        container_set(value, "mounts", imported); imported = NULL;
        container_set(value, "environment", container_copy_array(config, "environment"));
        container_set(value, "publishedPorts", container_copy_array(config, "publishedPorts"));
        const OrwvValue *persistent = orwv_dictionary_get(config, "persistentData");
        if (persistent) container_set(value, "persistentData", container_copy(persistent));
        ContainerArguments args = {0};
        ok = container_configuration(value, &args) && container_write_configuration(id, "configuration", value) &&
             container_write_configuration(id, "configuration.realized", unrealized) && container_write(id, "Dockerfile.realized", "", 0);
        orwv_free(value); orwv_free(unrealized); container_arguments_free(&args);
    }
    if (ok) {
        char *directory = container_directory(id), *from = win_join(extracted, "Volume Archives");
        char *to = directory ? win_join(directory, "Volume Archives") : NULL;
        wchar_t *wide = win_wide(from);
        if (wide && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES) ok = to && container_tree(from, to, 0);
        free(directory); free(from); free(to); free(wide);
    }
    if (ok) {
        unsigned cpus = container_number(manifest, "cpus", 4), memory = container_number(manifest, "memoryInMB", 8192);
        char runtime_name[64];
        snprintf(runtime_name, sizeof(runtime_name), "outershell-%s", id);
        ok = cpus && cpus <= 128 && memory >= 128 && memory <= 1048576 &&
             container_registry_upsert(id, name, !strcmp(provider, "docker") ? RUNTIME_DOCKER : RUNTIME_WSLC,
                                       runtime_name, cpus, memory, CONTAINER_MANAGED_FLAGS, CONTAINER_SET_ALL);
        if (ok) {
            Distribution *d = win_alloc(sizeof(*d)); d->owner = w; d->id = win_strdup(id); d->name = win_strdup(name);
            d->user = win_strdup("root"); d->runtime_id = win_strdup(""); d->managed = true; d->present = true;
            d->container = !strcmp(provider, "docker") ? RUNTIME_DOCKER : RUNTIME_WSLC; d->cpus = cpus; d->memory_mb = memory;
            EnterCriticalSection(&w->gate); d->next = w->distributions; w->distributions = d; LeaveCriticalSection(&w->gate);
            ok = container_rebuild(d);
            if (ok) {
                container_set_text(result, "importedWorkspaceID", id);
                container_set_number(result, "omittedMountCount",
                                     (int64_t)orwv_count(orwv_dictionary_get(manifest, "omittedMounts")));
                container_tree(root, NULL, 0);
            }
        }
    }
done:
    free(transfer_id); free(provider); free(destination); free(root); free(archive); free(extracted); free(build_context);
    free(name); free(id); free(target); orwv_free(manifest); orwv_free(config); orwv_free(imported);
    return ok;
}

static bool container_transfer_operation(Wsl *w, Connection *client, HttpRequest *request, const OrwvValue *arguments,
                                         const char *operation) {
    OrwvValue *result = orwv_dictionary(); bool ok = false;
    const char *error = "Could not import the container. Check the archive, destination folders, and runtime log.";
    if (!strcmp(operation, "beginImport")) {
        char *id = container_new_id(), *root = id ? container_transfer_directory(id, true) : NULL;
        char *path = root ? win_join(root, "upload.outershell-container") : NULL;
        ok = path && win_atomic_write(path, "", 0);
        if (ok) container_set_text(result, "transferID", id);
        free(id); free(root); free(path);
    } else if (!strcmp(operation, "cancelImport")) {
        char *id = container_string(arguments, "transferID"), *root = container_transfer_directory(id, false);
        ok = root && container_tree(root, NULL, 0); free(root); free(id);
    } else if (!strcmp(operation, "finishImport")) ok = container_import(w, arguments, result, &error);
    container_send_reply(w, client, request, ok ? NULL : error, ok ? result : NULL, ok);
    orwv_free(result); return ok;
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
