static bool container_uuid(const char *id) {
    if (!id || strlen(id) != 36) return false;
    for (size_t i = 0; i < 36; i++)
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return false;
        } else if (!isxdigit((unsigned char)id[i])) return false;
    return true;
}

static char *container_directory(const char *id) {
    if (!container_uuid(id)) return NULL;
    char *local = win_folder(CSIDL_LOCAL_APPDATA);
    char *home = local ? win_join(local, "OuterShell") : NULL;
    char *root = home ? win_join(home, "containers") : NULL;
    char *directory = root && win_secure_directory(root) ? win_join(root, id) : NULL;
    if (directory && !win_secure_directory(directory)) { free(directory); directory = NULL; }
    free(root); free(home); free(local);
    return directory;
}

static char *container_legacy_build_context_directory(const char *id) {
    char *directory = container_directory(id);
    char *legacy = directory ? win_join(directory, "Recipe") : NULL;
    free(directory); return legacy;
}

static bool container_path_exists(const char *path);
// A container whose runtime mount still names the legacy "Recipe" folder keeps
// using it until its next rebuild moves the folder to "BuildContext".
static char *container_build_context_directory(const char *id) {
    char *external = container_registered_build_context(id);
    if (external) {
        wchar_t *wide = win_wide(external);
        DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
        free(wide);
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return external;
        free(external);
        return NULL;
    }
    char *legacy = container_legacy_build_context_directory(id);
    if (legacy && container_path_exists(legacy)) return legacy;
    free(legacy);
    char *directory = container_directory(id);
    char *context = directory ? win_join(directory, "BuildContext") : NULL;
    if (context && !win_secure_directory(context)) { free(context); context = NULL; }
    free(directory); return context;
}

static char *container_move_build_context(const char *source, const char *id) {
    char *directory = container_directory(id);
    char *target = directory ? win_join(directory, "BuildContext") : NULL;
    wchar_t *from = win_wide(source), *to = target ? win_wide(target) : NULL;
    bool moved = from && to && MoveFileExW(from, to, 0);
    free(directory); free(from); free(to);
    if (!moved) { free(target); return NULL; }
    return target;
}

static bool container_remove_path(const wchar_t *path, unsigned depth) {
    if (depth > 64) return false;
    DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    if (attributes & FILE_ATTRIBUTE_READONLY)
        SetFileAttributesW(path, attributes & ~FILE_ATTRIBUTE_READONLY);
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path);
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) return RemoveDirectoryW(path);
    size_t length = wcslen(path);
    wchar_t *pattern = win_alloc((length + 3) * sizeof(wchar_t));
    memcpy(pattern, path, length * sizeof(wchar_t));
    memcpy(pattern + length, L"\\*", 3 * sizeof(wchar_t));
    WIN32_FIND_DATAW entry;
    HANDLE iterator = FindFirstFileW(pattern, &entry);
    free(pattern);
    bool ok = iterator != INVALID_HANDLE_VALUE;
    if (ok) {
        do {
            if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;
            size_t name_length = wcslen(entry.cFileName);
            wchar_t *child = win_alloc((length + name_length + 2) * sizeof(wchar_t));
            memcpy(child, path, length * sizeof(wchar_t));
            child[length] = L'\\';
            memcpy(child + length + 1, entry.cFileName, (name_length + 1) * sizeof(wchar_t));
            if (!container_remove_path(child, depth + 1)) ok = false;
            free(child);
        } while (FindNextFileW(iterator, &entry));
        FindClose(iterator);
    }
    return ok && RemoveDirectoryW(path);
}

static bool container_remove_directory(const char *id) {
    char *directory = container_directory(id);
    wchar_t *wide = directory ? win_wide(directory) : NULL;
    bool ok = wide && container_remove_path(wide, 0);
    free(wide); free(directory);
    return ok;
}

static char *container_file(const char *id, const char *name) {
    char *directory = !strcmp(name, "Dockerfile") ? container_build_context_directory(id) : container_directory(id);
    char *path = directory ? win_join(directory, name) : NULL;
    free(directory);
    return path;
}

static bool container_write(const char *id, const char *name, const void *data, size_t size) {
    char *path = container_file(id, name);
    bool ok = path && win_atomic_write(path, data, size);
    free(path);
    return ok;
}

static char *container_read(const char *id, const char *name, const char *fallback) {
    StringBuilder data = {0};
    char *path = container_file(id, name);
    bool ok = path && (!strcmp(name, "Dockerfile") ? win_read_regular_file(path, WSL_LIMIT, &data)
                                                   : win_read_file(path, WSL_LIMIT, &data));
    free(path);
    if (ok && data.data) return data.data;
    free(data.data);
    return win_strdup(fallback);
}

static OrwvValue *container_empty_configuration(void) {
    OrwvValue *value = orwv_dictionary();
    container_set(value, "mounts", orwv_array());
    container_set(value, "environment", orwv_array());
    container_set(value, "publishedPorts", orwv_array());
    return value;
}

static bool container_write_configuration(const char *id, const char *name, const OrwvValue *configuration) {
    StringBuilder encoded = {0};
    bool ok = container_value_encode(configuration, &encoded) && encoded.length <= WSL_LIMIT &&
              container_resource_set(id, name, encoded.data, encoded.length);
    free(encoded.data);
    return ok;
}

static OrwvValue *container_read_configuration(const char *id, const char *name) {
    StringBuilder data = {0};
    OrwvValue *value = container_resource_get(id, name, &data) ? container_dictionary_decode(&data) : NULL;
    free(data.data);
    return value;
}

static OrwvValue *container_current_configuration(const char *id) {
    OrwvValue *value = container_read_configuration(id, "configuration");
    return value ? value : container_empty_configuration();
}

typedef struct { char **values; size_t count; } ContainerArguments;
static bool container_argument(ContainerArguments *args, const char *value) {
    if (args->count >= 1024) return false;
    char **values = realloc(args->values, (args->count + 2) * sizeof(*values));
    if (!values) return false;
    args->values = values;
    args->values[args->count++] = win_strdup(value);
    args->values[args->count] = NULL;
    return true;
}
static void container_arguments_free(ContainerArguments *args) {
    for (size_t i = 0; i < args->count; i++) free(args->values[i]);
    free(args->values);
}

static bool container_configuration_array(const OrwvValue *array, const char *kind, ContainerArguments *args) {
    if (!array || array->type != ORWV_ARRAY || orwv_count(array) > 128) return false;
    for (size_t i = 0; i < orwv_count(array); i++) {
        const OrwvValue *item = orwv_array_at(array, i);
        if (item->type != ORWV_DICTIONARY) return false;
        StringBuilder option = {0};
        bool ok = false;
        if (!strcmp(kind, "mounts")) {
            char *host = container_string(item, "hostPath"), *guest = container_string(item, "guestPath");
            char *id = container_string(item, "id"), *name = container_string(item, "name");
            bool read_only = false;
            wchar_t *wide = host ? win_wide(host) : NULL;
            DWORD attr = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
            ok = container_uuid(id) && name && host && strlen(host) > 3 && isalpha((unsigned char)host[0]) &&
                 host[1] == ':' && (host[2] == '\\' || host[2] == '/') && !strpbrk(host, ",\r\n\"") &&
                 guest && guest[0] == '/' && guest[1] && !strpbrk(guest, ",\r\n\"") &&
                 attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) &&
                 orwv_get_bool(orwv_dictionary_get(item, "isReadOnly"), &read_only);
            if (ok) {
                append(&option, "type=bind,source="); append(&option, host);
                append(&option, ",target="); append(&option, guest);
                if (read_only) append(&option, ",readonly");
                ok = container_argument(args, "--mount") && container_argument(args, option.data);
            }
            free(host); free(guest); free(id); free(name); free(wide);
        } else if (!strcmp(kind, "environment")) {
            char *name = container_string(item, "name"), *value = container_string(item, "value");
            ok = name && *name && !strpbrk(name, "=\r\n") && value;
            if (ok) {
                append(&option, name); append(&option, "="); append(&option, value);
                ok = container_argument(args, "--env") && container_argument(args, option.data);
            }
            free(name); free(value);
        } else {
            unsigned host = container_number(item, "hostPort", 0), guest = container_number(item, "containerPort", 0);
            ok = host && host <= 65535 && guest && guest <= 65535;
            if (ok) {
                char port[64]; snprintf(port, sizeof(port), "127.0.0.1:%u:%u", host, guest);
                ok = container_argument(args, "--publish") && container_argument(args, port);
            }
        }
        free(option.data);
        if (!ok) return false;
    }
    return true;
}

static bool container_configuration(const OrwvValue *configuration, ContainerArguments *args) {
    const char *keys[] = {"mounts", "environment", "publishedPorts"};
    for (size_t i = 0; i < 3; i++)
        if (!container_configuration_array(orwv_dictionary_get(configuration, keys[i]), keys[i], args)) return false;
    return true;
}

static bool container_path_exists(const char *path) {
    wchar_t *wide = path ? win_wide(path) : NULL;
    bool exists = wide && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
    free(wide); return exists;
}

static char *container_volume_name(const char *id, const char *item) {
    if (!container_uuid(id) || !container_uuid(item)) return NULL;
    StringBuilder name = {0}; append(&name, "outershell-"); append(&name, id); append(&name, "-"); append(&name, item);
    CharLowerBuffA(name.data, (DWORD)name.length); return name.data;
}

static char *container_volume_mount(const char *id, const char *item) {
    char *directory = container_directory(id), *root = directory ? win_join(directory, "Persistent Data") : NULL;
    char *legacy = root && container_uuid(item) ? win_join(root, item) : NULL;
    char *name = container_volume_name(id, item);
    StringBuilder mount = {0};
    if (name) {
        append(&mount, container_path_exists(legacy) ? "type=bind,source=" : "type=volume,source=");
        append(&mount, container_path_exists(legacy) ? legacy : name);
    }
    free(directory); free(root); free(legacy); free(name); return mount.data;
}

static bool container_volume_transfer(Wsl *w, ContainerRuntime runtime, const char *id, const char *item,
                                      const char *directory, bool restore) {
    char *source = container_volume_mount(id, item);
    StringBuilder data = {0}, transfer = {0}, file = {0}, output = {0};
    if (source) append(&data, source);
    append(&data, restore ? ",target=/data" : ",target=/data,readonly");
    append(&transfer, "type=bind,source="); append(&transfer, directory);
    append(&transfer, restore ? ",target=/transfer,readonly" : ",target=/transfer");
    append(&file, "/transfer/"); append(&file, item); append(&file, ".tar");
    const char *args[] = {"run", "--rm", "--network", "none", "--user", "0", "--mount", data.data,
                          "--mount", transfer.data, "--entrypoint", "/bin/tar", "alpine:3.22",
                          restore ? "-xpf" : "-cpf", file.data, "-C", "/data", restore ? NULL : ".", NULL};
    bool ok = source && win_secure_directory(directory) && capture_runtime(w, args, &output, runtime);
    free(source); free(data.data); free(transfer.data); free(file.data); free(output.data); return ok;
}

static bool container_volume_prepare(Wsl *w, ContainerRuntime runtime, const char *id, const char *item) {
    char *mount = container_volume_mount(id, item);
    if (mount && !strncmp(mount, "type=bind,", 10)) { free(mount); return true; }
    free(mount);
    char *name = container_volume_name(id, item), *directory = container_directory(id);
    char *archives = directory ? win_join(directory, "Volume Archives") : NULL;
    StringBuilder filename = {0}; append(&filename, item); append(&filename, ".tar");
    char *archive = archives ? win_join(archives, filename.data) : NULL;
    StringBuilder output = {0};
    const char *inspect[] = {"volume", "inspect", name, NULL};
    bool exists = name && capture_runtime(w, inspect, &output, runtime);
    bool pending = container_path_exists(archive), ok = name && !(exists && pending);
    free(output.data); output = (StringBuilder){0};
    if (ok && !exists) {
        const char *create[] = {"volume", "create", name, NULL};
        ok = capture_runtime(w, create, &output, runtime);
        if (ok && pending) {
            ok = container_volume_transfer(w, runtime, id, item, archives, true);
            if (ok) {
                wchar_t *wide = win_wide(archive); ok = wide && DeleteFileW(wide); free(wide);
            } else {
                const char *remove[] = {"volume", runtime == RUNTIME_DOCKER ? "rm" : "remove", name, NULL};
                free(output.data); output = (StringBuilder){0}; capture_runtime(w, remove, &output, runtime);
            }
        }
    }
    free(name); free(directory); free(archives); free(filename.data); free(archive); free(output.data); return ok;
}

static bool container_volumes_remove(Wsl *w, ContainerRuntime runtime, const char *id, const OrwvValue *config) {
    const OrwvValue *items = orwv_dictionary_get(config, "persistentData");
    bool ok = true;
    for (size_t i = 0; ok && i < orwv_count(items); i++) {
        char *item = container_string(orwv_array_at(items, i), "id");
        char *name = container_volume_name(id, item);
        StringBuilder output = {0};
        const char *inspect[] = {"volume", "inspect", name, NULL};
        ok = name != NULL;
        if (ok && capture_runtime(w, inspect, &output, runtime)) {
            const char *remove[] = {"volume", runtime == RUNTIME_DOCKER ? "rm" : "remove", name, NULL};
            free(output.data); output = (StringBuilder){0};
            ok = capture_runtime(w, remove, &output, runtime);
        }
        free(item); free(name); free(output.data);
    }
    return ok;
}

static bool container_persistent_arguments(Wsl *w, ContainerRuntime runtime, const char *id,
                                            const OrwvValue *config, ContainerArguments *args) {
    const OrwvValue *items = orwv_dictionary_get(config, "persistentData");
    if (!items) return true;
    bool ok = items->type == ORWV_ARRAY && orwv_count(items) <= 128;
    for (size_t i = 0; ok && i < orwv_count(items); i++) {
        char *item = container_string(orwv_array_at(items, i), "id");
        char *guest = container_string(orwv_array_at(items, i), "guestPath");
        if (item) CharLowerBuffA(item, (DWORD)strlen(item));
        ok = container_uuid(item) && guest && guest[0] == '/' && guest[1] && !strpbrk(guest, ",\r\n\"");
        StringBuilder mount = {0};
        if (ok) {
            ok = container_volume_prepare(w, runtime, id, item);
            char *source = container_volume_mount(id, item);
            if (source) append(&mount, source);
            append(&mount, ",target="); append(&mount, guest);
            ok = ok && source && container_argument(args, "--mount") && container_argument(args, mount.data);
            free(source);
        }
        free(item); free(guest); free(mount.data);
    }
    return ok;
}

static const OrwvValue *container_item_with_guest_path(const OrwvValue *array, const char *guest) {
    for (size_t i = 0; array && array->type == ORWV_ARRAY && i < orwv_count(array); i++) {
        char *path = container_string(orwv_array_at(array, i), "guestPath");
        bool match = path && !strcmp(path, guest);
        free(path);
        if (match) return orwv_array_at(array, i);
    }
    return NULL;
}

static bool container_image_volumes(Wsl *w, ContainerRuntime runtime, const char *id, const char *image) {
    const char *inspect[] = {"image", "inspect", image, NULL};
    StringBuilder output = {0};
    bool ok = capture_runtime(w, inspect, &output, runtime);
    char *text = output.data ? strchr(output.data, '{') : NULL;
    OrwvValue *object = text ? container_runtime_object(text, strlen(text)) : NULL;
    const OrwvValue *volumes = orwv_dictionary_get(orwv_dictionary_get(object, "Config"), "Volumes");
    OrwvValue *config = container_current_configuration(id);
    const OrwvValue *previous = orwv_dictionary_get(config, "persistentData");
    const OrwvValue *mounts = orwv_dictionary_get(config, "mounts");
    OrwvValue *items = orwv_array(), *updated = orwv_dictionary();
    ok = ok && orwv_dictionary_get(object, "Config") != NULL;
    for (size_t i = 0; ok && volumes && volumes->type == ORWV_DICTIONARY && i < orwv_count(volumes); i++) {
        const OrwvEntry *volume = &volumes->as.collection.entries[i];
        StringBuilder guest = {0};
        bytes(&guest, volume->key, volume->key_length);
        ok = guest.length > 1 && guest.data[0] == '/' && !strpbrk(guest.data, ",\r\n\"");
        if (ok && !container_item_with_guest_path(mounts, guest.data)) {
            char item_id[37];
            ok = container_identity(runtime, guest.data, item_id);
            char *old_id = container_string(container_item_with_guest_path(previous, guest.data), "id");
            if (container_uuid(old_id)) strcpy_s(item_id, sizeof(item_id), old_id);
            free(old_id);
            if (ok) {
                OrwvValue *item = orwv_dictionary();
                container_set_text(item, "id", item_id);
                container_set_text(item, "guestPath", guest.data);
                orwv_array_append(items, item);
            }
        }
        free(guest.data);
    }
    const char *keys[] = {"mounts", "environment", "publishedPorts"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++)
        container_set(updated, keys[i], container_copy_array(config, keys[i]));
    container_set(updated, "persistentData", items);
    ok = ok && container_write_configuration(id, "configuration", updated);
    free(output.data);
    orwv_free(object); orwv_free(config); orwv_free(updated);
    return ok;
}

static const char container_support_image[] = "outershell/support";
static const char container_support_line[] = "COPY --from=outershell/support /outershell-rootfs/ /";
static const char container_default_base_image[] = "debian:bookworm";
static const char container_init_path[] = "/usr/local/bin/outershell-container-init";
static const char container_entrypoint_line[] = "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]";

static char *container_default_dockerfile(const char *image) {
    StringBuilder dockerfile = {0};
    append(&dockerfile, "FROM "); append(&dockerfile, image); append(&dockerfile, "\n");
    append(&dockerfile, container_support_line); append(&dockerfile, "\n");
    append(&dockerfile, container_entrypoint_line); append(&dockerfile, "\n");
    return dockerfile.data;
}

static bool container_definition_create(const char *id, const char *image) {
    StringBuilder dockerfile = {0}; dockerfile.data = container_default_dockerfile(image);
    dockerfile.length = dockerfile.data ? strlen(dockerfile.data) : 0;
    OrwvValue *configuration = container_empty_configuration();
    bool ok = container_write(id, "Dockerfile", dockerfile.data, dockerfile.length) &&
              container_write(id, "Dockerfile.realized", dockerfile.data, dockerfile.length) &&
              container_write_configuration(id, "configuration", configuration) &&
              container_write_configuration(id, "configuration.realized", configuration);
    orwv_free(configuration);
    free(dockerfile.data);
    return ok;
}

static bool container_definition_update(Distribution *d, const OrwvValue *request, bool configuration) {
    if (!d->managed) return false;
    if (!configuration) {
        char *contents = container_string(request, "dockerfile");
        bool ok = contents && *contents && container_write(d->id, "Dockerfile", contents, strlen(contents));
        free(contents); return ok;
    }
    OrwvValue *value = orwv_dictionary();
    const char *keys[] = {"mounts", "environment", "publishedPorts"};
    for (size_t i = 0; i < 3; i++) container_set(value, keys[i], container_copy_array(request, keys[i]));
    OrwvValue *previous = container_current_configuration(d->id);
    const OrwvValue *persistent = orwv_dictionary_get(previous, "persistentData");
    if (persistent) container_set(value, "persistentData", container_copy(persistent));
    ContainerArguments args = {0};
    bool ok = container_configuration(value, &args) && container_write_configuration(d->id, "configuration", value);
    container_arguments_free(&args);
    orwv_free(previous); orwv_free(value);
    return ok;
}

static char *container_new_id(void);

// Whether a path is, contains, or is inside Outer Shell's own folder.
static bool container_path_protected(const char *path) {
    char *local = win_folder(CSIDL_LOCAL_APPDATA), *home = local ? win_join(local, "OuterShell") : NULL;
    const char *paths[] = {path, home};
    wchar_t *resolved[2] = {NULL, NULL};
    bool ok = home != NULL;
    for (size_t i = 0; ok && i < 2; i++) {
        wchar_t *wide = win_wide(paths[i]);
        HANDLE file = wide ? CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL) : INVALID_HANDLE_VALUE;
        resolved[i] = win_alloc(32768 * sizeof(wchar_t));
        DWORD length = file != INVALID_HANDLE_VALUE ? GetFinalPathNameByHandleW(file, resolved[i], 32766, 0) : 0;
        ok = length && length < 32766;
        if (ok && resolved[i][length - 1] != L'\\') wcscat_s(resolved[i], 32768, L"\\");
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        free(wide);
    }
    bool protected = !ok || !_wcsnicmp(resolved[0], resolved[1], wcslen(resolved[0])) ||
                     !_wcsnicmp(resolved[0], resolved[1], wcslen(resolved[1]));
    free(local); free(home); free(resolved[0]); free(resolved[1]);
    return protected;
}

static const OrwvValue *container_item(const OrwvValue *array, const char *key, const char *text) {
    for (size_t i = 0; text && i < orwv_count(array); i++) {
        char *value = container_string(orwv_array_at(array, i), key);
        bool match = value && !strcmp(value, text);
        free(value);
        if (match) return orwv_array_at(array, i);
    }
    return NULL;
}

// Replaces only the lists that the request includes. Returns an error, or NULL.
static const char *container_configure(const char *id, const OrwvValue *request) {
    ContainerRow *rows = NULL;
    size_t count = 0;
    bool found = container_uuid(id) && container_registry_rows(id, &rows, &count) && count == 1;
    bool managed = found && (rows[0].flags & CONTAINER_OWNS_RUNTIME);
    char row_id[37] = {0};
    if (found) snprintf(row_id, sizeof(row_id), "%s", rows[0].id);
    if (rows) container_rows_free(rows, count);
    if (!found) return "No container is registered with that identifier.";
    if (!managed) return "This container is managed outside Outer Shell. Its Dockerfile and runtime cannot be changed here.";
    OrwvValue *config = container_current_configuration(row_id);
    const char *error = NULL;
    const OrwvValue *requested = orwv_dictionary_get(request, "mounts");
    if (requested) {
        OrwvValue *mounts = orwv_array();
        for (size_t i = 0; !error && i < orwv_count(requested); i++) {
            const OrwvValue *item = orwv_array_at(requested, i);
            char *host = container_string(item, "hostPath"), *guest = container_string(item, "guestPath");
            bool read_only = false;
            if (!host || !guest || strchr(guest, ':') || !strcmp(guest, "/var/lib/outershell/project") ||
                !orwv_get_bool(orwv_dictionary_get(item, "isReadOnly"), &read_only) ||
                container_item(mounts, "guestPath", guest))
                error = "Each mounted folder needs an existing local folder and a unique absolute container path.";
            else if (!read_only && container_path_protected(host))
                error = "A writable folder mount cannot include or be inside Outer Shell's own folders.";
            else {
                const OrwvValue *existing = container_item(orwv_dictionary_get(config, "mounts"), "guestPath", guest);
                char *previous = existing ? container_string(existing, "hostPath") : NULL;
                char *mount_id = existing ? container_string(existing, "id") : container_new_id();
                char *name = previous && !strcmp(previous, host) ? container_string(existing, "name") : NULL;
                const char *slash = strrchr(host, '\\');
                OrwvValue *mount = orwv_dictionary();
                container_set_text(mount, "id", mount_id ? mount_id : "");
                container_set_text(mount, "name", name ? name : slash && slash[1] ? slash + 1 : "Folder");
                container_set_text(mount, "hostPath", host);
                container_set_text(mount, "guestPath", guest);
                container_set_flag(mount, "isReadOnly", read_only);
                orwv_array_append(mounts, mount);
                free(previous); free(mount_id); free(name);
            }
            free(host); free(guest);
        }
        container_set(config, "mounts", mounts);
    }
    if (orwv_dictionary_get(request, "environment"))
        container_set(config, "environment", container_copy_array(request, "environment"));
    if (orwv_dictionary_get(request, "publishedPorts"))
        container_set(config, "publishedPorts", container_copy_array(request, "publishedPorts"));
    ContainerArguments args = {0};
    if (!error && !container_configuration(config, &args)) error = "Check the folder paths, environment, and ports.";
    if (!error && !container_write_configuration(row_id, "configuration", config)) error = "The container configuration could not be saved.";
    container_arguments_free(&args);
    orwv_free(config);
    return error;
}

static char *container_base_image(const char *dockerfile) {
    char *copy = win_strdup(dockerfile), *context = NULL, *result = NULL;
    for (char *line = strtok_s(copy, "\r\n", &context); line; line = strtok_s(NULL, "\r\n", &context)) {
        while (*line == ' ' || *line == '\t') line++;
        if (_strnicmp(line, "FROM", 4) || (line[4] != ' ' && line[4] != '\t')) continue;
        char *token_context = NULL;
        for (char *token = strtok_s(line + 4, " \t", &token_context); token; token = strtok_s(NULL, " \t", &token_context)) {
            if (!strncmp(token, "--", 2)) continue;
            result = win_strdup(token); break;
        }
        break;
    }
    free(copy); return result ? result : win_strdup("");
}

static bool container_configurations_equal(const OrwvValue *left, const OrwvValue *right) {
    StringBuilder a = {0}, b = {0};
    bool equal = left && right && container_value_encode(left, &a) && container_value_encode(right, &b) &&
                 a.length == b.length && !memcmp(a.data, b.data, a.length);
    free(a.data); free(b.data);
    return equal;
}

static void container_definition_snapshot(Distribution *d, OrwvValue *snapshot) {
    char *dockerfile = container_read(d->id, "Dockerfile", "");
    char *realized = container_read(d->id, "Dockerfile.realized", "");
    OrwvValue *config = container_current_configuration(d->id);
    OrwvValue *prior = container_read_configuration(d->id, "configuration.realized");
    char *path = container_file(d->id, "Dockerfile"), *directory = container_build_context_directory(d->id);
    container_set(snapshot, "mounts", container_copy_array(config, "mounts"));
    OrwvValue *persistent_data = orwv_array();
    const OrwvValue *persistent = orwv_dictionary_get(config, "persistentData");
    for (size_t i = 0; persistent && persistent->type == ORWV_ARRAY && i < orwv_count(persistent); i++) {
        char *item = container_string(orwv_array_at(persistent, i), "id");
        char *guest = container_string(orwv_array_at(persistent, i), "guestPath");
        char *root = container_directory(d->id), *data = root ? win_join(root, "Persistent Data") : NULL;
        char *host = data && container_uuid(item) ? win_join(data, item) : NULL;
        if (host && !container_path_exists(host)) { free(host); host = container_volume_name(d->id, item); }
        if (host && guest) {
            OrwvValue *value = orwv_dictionary();
            container_set_text(value, "id", item);
            container_set_text(value, "hostPath", host);
            container_set_text(value, "guestPath", guest);
            orwv_array_append(persistent_data, value);
        }
        free(item); free(guest); free(root); free(data); free(host);
    }
    container_set(snapshot, "persistentData", persistent_data);
    OrwvValue *definition = orwv_dictionary();
    char *base_image = container_base_image(dockerfile);
    container_set_text(definition, "baseImage", base_image); free(base_image);
    container_set_text(definition, "containerfile", dockerfile);
    container_set_text(definition, "dockerfileHostPath", path ? path : "");
    container_set_text(definition, "definitionDirectory", directory ? directory : "");
    container_set_text(definition, "dockerfileGuestPath", "/var/lib/outershell/project/Dockerfile");
    container_set_flag(definition, "buildEngineAvailable", true);
    container_set(definition, "transferItems", orwv_array());
    container_set_flag(definition, "hasUntrackedChanges", false);
    container_set_flag(definition, "needsRebuild", strcmp(dockerfile, realized) || !container_configurations_equal(config, prior));
    container_set(definition, "environment", container_copy_array(config, "environment"));
    container_set(definition, "publishedPorts", container_copy_array(config, "publishedPorts"));
    container_set(snapshot, "definition", definition);
    free(dockerfile); free(realized); free(path); free(directory);
    orwv_free(config); orwv_free(prior);
}

#ifndef OUTERSHELL_ARCHITECTURE
#define OUTERSHELL_ARCHITECTURE "x64"
#endif
static bool container_tree(const char *source, const char *destination, unsigned depth);
// Lays out the container helpers of the apps installed through Outer Shell, for
// this machine's architecture, at their content-addressed paths in directory
// (see Resources/ContainerHelper.h). Returns false when there are none.
static bool container_helpers_context(const char *directory) {
    const char *architecture = !strcmp(OUTERSHELL_ARCHITECTURE, "arm64") ? "linux-aarch64" : "linux-x86_64";
    wchar_t *existing = win_wide(directory);
    if (existing && GetFileAttributesW(existing) != INVALID_FILE_ATTRIBUTES) container_tree(directory, NULL, 0);
    free(existing);
    char *local = win_folder(CSIDL_LOCAL_APPDATA), *home = local ? win_join(local, "OuterShell") : NULL;
    char *apps = home ? win_join(home, "apps") : NULL, *pattern = apps ? win_join(apps, "*") : NULL;
    wchar_t *search = pattern ? win_wide(pattern) : NULL;
    WIN32_FIND_DATAW app;
    HANDLE iterator = search ? FindFirstFileW(search, &app) : INVALID_HANDLE_VALUE;
    bool found = false;
    if (iterator != INVALID_HANDLE_VALUE) {
        do {
            if (!(app.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || app.cFileName[0] == L'.') continue;
            char *id = win_utf8(app.cFileName), *root = id ? win_join(apps, id) : NULL;
            char *current_path = root ? win_join(root, "current") : NULL;
            StringBuilder current = {0};
            char *helpers = NULL;
            if (current_path && win_read_file(current_path, 64, &current) && current.data && current.length &&
                !strpbrk(current.data, "\\/.:")) {
                char *folder = win_join(root, current.data), *all = folder ? win_join(folder, "helpers") : NULL;
                helpers = all ? win_join(all, architecture) : NULL;
                free(folder); free(all);
            }
            char *files = helpers ? win_join(helpers, "*") : NULL;
            wchar_t *files_wide = files ? win_wide(files) : NULL;
            WIN32_FIND_DATAW helper;
            HANDLE helper_iterator = files_wide ? FindFirstFileW(files_wide, &helper) : INVALID_HANDLE_VALUE;
            if (helper_iterator != INVALID_HANDLE_VALUE) {
                do {
                    if (helper.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                    char *name = win_utf8(helper.cFileName), *source = name ? win_join(helpers, name) : NULL;
                    size_t length = 0;
                    unsigned char *data = source ? container_helper_read_file(source, &length) : NULL;
                    char hash[65];
                    if (data) container_helper_sha256(data, length, hash);
                    char *app_directory = data ? win_join(directory, id) : NULL;
                    char *hash_directory = app_directory ? win_join(app_directory, hash) : NULL;
                    char *target = hash_directory ? win_join(hash_directory, name) : NULL;
                    if (target && win_secure_directory(directory) && win_secure_directory(app_directory) &&
                        win_secure_directory(hash_directory) && win_atomic_write(target, data, length))
                        found = true;
                    free(name); free(source); free(data); free(app_directory); free(hash_directory); free(target);
                } while (FindNextFileW(helper_iterator, &helper));
                FindClose(helper_iterator);
            }
            free(id); free(root); free(current_path); free(current.data); free(helpers); free(files); free(files_wide);
        } while (FindNextFileW(iterator, &app));
        FindClose(iterator);
    }
    free(local); free(home); free(apps); free(pattern); free(search);
    return found;
}
static bool container_line_is(const char *start, size_t length, const char *text) {
    return length == strlen(text) && !memcmp(start, text, length);
}

// Rewrites Dockerfiles from before the support image. The old Outer Shell base
// image becomes Debian plus the support line, and the old bootstrap install
// steps become the support line.
static char *container_upgraded_dockerfile(const char *dockerfile) {
    static const char legacy_base[] = "outershell/container-base:";
    static const char legacy_copy[] = "COPY --chmod=0755 .outershell/bootstrap/ /tmp/outershell-bootstrap/";
    static const char legacy_run[] = "RUN /tmp/outershell-bootstrap/install.sh && rm -rf /tmp/outershell-bootstrap";
    StringBuilder text = {0};
    const char *line = dockerfile;
    while (*line) {
        const char *newline = strchr(line, '\n');
        size_t length = newline ? (size_t)(newline - line) : strlen(line);
        const char *start = line, *end = line + length;
        while (start < end && (*start == ' ' || *start == '\t')) start++;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) end--;
        size_t trimmed = (size_t)(end - start);
        const char *image = NULL;
        size_t image_length = 0;
        if (trimmed > 5 && !_strnicmp(start, "FROM", 4) && (start[4] == ' ' || start[4] == '\t')) {
            const char *field = start + 4;
            while (field < end) {
                while (field < end && (*field == ' ' || *field == '\t')) field++;
                const char *field_end = field;
                while (field_end < end && *field_end != ' ' && *field_end != '\t') field_end++;
                if (field_end > field && strncmp(field, "--", 2)) { image = field; image_length = (size_t)(field_end - field); break; }
                field = field_end;
            }
        }
        if (container_line_is(start, trimmed, legacy_copy)) {
            append(&text, container_support_line);
            if (newline) append(&text, "\n");
        } else if (container_line_is(start, trimmed, legacy_run)) {
        } else if (image && image_length > strlen(legacy_base) && !strncmp(image, legacy_base, strlen(legacy_base))) {
            bytes(&text, line, (size_t)(image - line));
            append(&text, container_default_base_image);
            bytes(&text, image + image_length, (size_t)(line + length - (image + image_length)));
            append(&text, "\n");
            append(&text, container_support_line);
            if (newline) append(&text, "\n");
        } else {
            bytes(&text, line, length);
            if (newline) append(&text, "\n");
        }
        line = newline ? newline + 1 : line + length;
    }
    return text.data ? text.data : win_strdup("");
}

typedef struct {
    char name[128], user[128];
    bool support, entrypoint, init;
} ContainerStage;

static bool container_word(const char **cursor, const char *end, char *word, size_t capacity) {
    const char *p = *cursor;
    while (p < end && isspace((unsigned char)*p)) p++;
    const char *start = p;
    while (p < end && !isspace((unsigned char)*p)) p++;
    size_t length = (size_t)(p - start);
    *cursor = p;
    if (length >= capacity) length = capacity - 1;
    memcpy(word, start, length);
    word[length] = 0;
    return length > 0;
}

// The lines a Dockerfile that copies in Outer Shell's support still needs to start
// it, or an empty string. Sets *entrypoint if they include the entrypoint.
static char *container_missing_support_lines(const char *dockerfile, bool *entrypoint) {
    enum { STAGES = 64, HEREDOCS = 8 };
    ContainerStage *stages = win_alloc(STAGES * sizeof(*stages));
    size_t count = 0;
    ContainerStage stage = {0};
    char heredocs[HEREDOCS][64];
    size_t heredoc = 0, heredoc_count = 0;
    bool continued = false;
    for (const char *line = dockerfile; line && *line;) {
        const char *newline = strchr(line, '\n');
        const char *start = line, *end = newline ? newline : line + strlen(line);
        line = newline ? newline + 1 : NULL;
        while (start < end && isspace((unsigned char)*start)) start++;
        while (end > start && isspace((unsigned char)end[-1])) end--;
        if (heredoc < heredoc_count) {
            if (container_line_is(start, (size_t)(end - start), heredocs[heredoc])) heredoc++;
            continue;
        }
        if (start == end || *start == '#') continue;
        bool continuation = continued;
        continued = end[-1] == '\\';
        char instruction[16] = "", word[256], first[256] = "";
        const char *cursor = start;
        if (!continuation) container_word(&cursor, end, instruction, sizeof(instruction));
        if (continuation || !_stricmp(instruction, "RUN") || !_stricmp(instruction, "COPY") || !_stricmp(instruction, "ADD")) {
            heredoc = heredoc_count = 0;
            for (const char *p = start; p < end;) {
                size_t run = 0;
                while (p + run < end && p[run] == '<') run++;
                if (run != 2) { p += run ? run : 1; continue; }
                p += run;
                if (p < end && *p == '-') p++;
                if (p < end && (*p == '"' || *p == '\'')) p++;
                size_t length = 0;
                while (p + length < end && (isalnum((unsigned char)p[length]) || p[length] == '_')) length++;
                if (length && length < sizeof(*heredocs) && !isdigit((unsigned char)*p) && heredoc_count < HEREDOCS) {
                    memcpy(heredocs[heredoc_count], p, length);
                    heredocs[heredoc_count++][length] = 0;
                }
                p += length;
            }
        }
        if (!_stricmp(instruction, "FROM")) {
            if (stage.name[0] && count < STAGES) stages[count++] = stage;
            stage = (ContainerStage){0};
            while (container_word(&cursor, end, first, sizeof(first)) && !strncmp(first, "--", 2)) first[0] = 0;
            for (size_t i = count; i-- > 0;)
                if (!_stricmp(stages[i].name, first)) { stage = stages[i]; break; }
            stage.name[0] = 0;
            if (container_word(&cursor, end, word, sizeof(word)) && !_stricmp(word, "AS"))
                container_word(&cursor, end, stage.name, sizeof(stage.name));
        } else if (!_stricmp(instruction, "COPY")) {
            while (container_word(&cursor, end, word, sizeof(word)))
                if (!strcmp(word, "--from=outershell/support") || !strncmp(word, "--from=outershell/support:", 26))
                    stage.support = true;
        } else if (!_stricmp(instruction, "ENTRYPOINT")) {
            stage.entrypoint = true;
            stage.init = false;
            size_t length = strlen(container_init_path);
            for (const char *p = cursor; p + length <= end; p++)
                if (!memcmp(p, container_init_path, length)) { stage.init = true; break; }
        } else if (!_stricmp(instruction, "USER") && container_word(&cursor, end, word, sizeof(word))) {
            char *group = strchr(word, ':');
            if (group) *group = 0;
            snprintf(stage.user, sizeof(stage.user), "%s", word);
        }
    }
    free(stages);
    StringBuilder lines = {0};
    *entrypoint = false;
    if (stage.support && (!stage.entrypoint || stage.init)) {
        if (stage.user[0] && strcmp(stage.user, "root") && strcmp(stage.user, "0") && !strchr(stage.user, '$'))
            append(&lines, "USER root\n");
        *entrypoint = !stage.entrypoint;
        if (*entrypoint) { append(&lines, container_entrypoint_line); append(&lines, "\n"); }
    }
    return lines.data ? lines.data : win_strdup("");
}

// Adds the missing lines to a Dockerfile in Outer Shell's own folder. Returns NULL
// and an error if they have to be added by hand.
static char *container_completed_dockerfile(const char *dockerfile, bool external, StringBuilder *error) {
    bool entrypoint = false;
    char *missing = container_missing_support_lines(dockerfile, &entrypoint);
    StringBuilder completed = {0};
    if (*missing && (!entrypoint || external)) {
        append(error, "To start Outer Shell's support, add this to the end of the Dockerfile:\n");
        append(error, missing);
    } else {
        append(&completed, dockerfile);
        if (*missing && *dockerfile && dockerfile[strlen(dockerfile) - 1] != '\n') append(&completed, "\n");
        append(&completed, missing);
        if (!completed.data) completed.data = win_strdup("");
    }
    free(missing);
    return completed.data;
}

// Builds the support image from the installed container bootstrap unless the
// runtime already has the current build of it.
static bool container_ensure_support(Wsl *w, ContainerRuntime runtime, bool *built, StringBuilder *log) {
    *built = false;
    static const char *const files[] = {"Dockerfile", "outershell-container-init", "bin\\outershelld",
                                        "bin\\outerctl", "bin\\outershell-socket-bridge",
                                        "share\\OUTERCTL.md", "share\\skills\\outer-shell\\SKILL.md"};
    char *directory = win_executable_directory();
    char *context = directory ? win_join(directory, "container-bootstrap") : NULL;
    char *local = win_folder(CSIDL_LOCAL_APPDATA);
    char *home = local ? win_join(local, "OuterShell") : NULL;
    char *marker = home ? win_join(home, runtime == RUNTIME_DOCKER ? "support-image-docker.sha256" : "support-image-wslc.sha256") : NULL;
    StringBuilder hashes = {0}, previous = {0}, output = {0};
    bool ok = context && marker;
    for (size_t i = 0; ok && i < sizeof(files) / sizeof(*files); i++) {
        char *path = win_join(context, files[i]);
        StringBuilder data = {0};
        char hash[65];
        ok = path && win_read_file(path, 64u * 1024u * 1024u, &data);
        if (ok) {
            container_helper_sha256((const unsigned char *)(data.data ? data.data : ""), data.length, hash);
            append(&hashes, files[i]); append(&hashes, "="); append(&hashes, hash); append(&hashes, "\n");
        }
        free(path); free(data.data);
    }
    char fingerprint[65] = {0};
    if (ok) container_helper_sha256((const unsigned char *)hashes.data, hashes.length, fingerprint);
    bool current = ok && win_read_file(marker, 1024, &previous) && previous.data && !strncmp(previous.data, fingerprint, 64);
    if (current) {
        const char *inspect[] = {"image", "inspect", container_support_image, NULL};
        current = capture_runtime(w, inspect, &output, runtime);
    }
    if (ok && !current) {
        free(output.data); output = (StringBuilder){0};
        const char *build[] = {"build", "--progress", "plain", "--tag", container_support_image, context, NULL};
        ok = capture_runtime(w, build, &output, runtime) && win_atomic_write(marker, fingerprint, 64);
        *built = ok;
        if (!ok) bytes(log, output.data ? output.data : "", output.length);
    }
    free(directory); free(context); free(local); free(home); free(marker);
    free(hashes.data); free(previous.data); free(output.data);
    return ok;
}

static char *container_support_operation(Wsl *w, const OrwvValue *arguments, OrwvValue *result) {
    char *provider = container_string(arguments, "runtimeProviderID");
    bool docker = provider && !strcmp(provider, "docker"), wslc = provider && !strcmp(provider, "wsl.container");
    free(provider);
    if (!docker && !wslc) return win_strdup("Choose the docker or wsl.container provider.");
    StringBuilder log = {0};
    bool built = false;
    bool ok = container_ensure_support(w, docker ? RUNTIME_DOCKER : RUNTIME_WSLC, &built, &log);
    char *error = NULL;
    if (ok) orwv_dictionary_set(result, "built", orwv_bool(built));
    else {
        append(&log, log.length ? "\n" : "");
        append(&log, "Could not build the Outer Shell support image. Check that the container runtime is running.");
        error = win_strdup(log.data);
    }
    free(log.data);
    return error;
}

// Builds a container's image from its build context. Docker builds also copy the
// installed apps' container helpers into the image, in a final layer.
static bool container_build(Wsl *w, ContainerRuntime runtime, const char *id, const char *dockerfile,
                            const char *image, const char *context, StringBuilder *output) {
    char *directory = container_directory(id);
    char *helpers = directory && runtime == RUNTIME_DOCKER ? win_join(directory, "Helpers") : NULL;
    char *derived = directory ? win_join(directory, "Dockerfile.outershell") : NULL;
    StringBuilder text = {0}, source = {0};
    bool support_built;
    if (strstr(dockerfile, container_support_image) && !container_ensure_support(w, runtime, &support_built, output)) {
        append(output, "Could not prepare the Outer Shell support image from the installed container bootstrap.\n");
        free(directory); free(helpers); free(derived);
        return false;
    }
    bool baked = helpers && derived && container_helpers_context(helpers);
    append(&text, dockerfile);
    if (baked) {
        append(&text, "\nCOPY --from=outershell-helpers / /usr/local/lib/outershell/helpers/\n");
        append(&source, "outershell-helpers=");
        append(&source, helpers);
    }
    bool ok = derived && text.data && win_atomic_write(derived, text.data, text.length);
    const char *plain[] = {"build", "--progress", "plain", "--tag", image, "--file", derived, context, NULL};
    const char *with_helpers[] = {"build", "--progress", "plain", "--tag", image, "--file", derived,
                                  "--build-context", source.data, context, NULL};
    ok = ok && capture_runtime(w, baked ? with_helpers : plain, output, runtime);
    free(directory); free(helpers); free(derived); free(text.data); free(source.data);
    return ok;
}

static void publish_snapshot(Wsl *w);
static DWORD WINAPI container_rebuild_thread(void *context) {
    Distribution *d = context;
    Wsl *w = d->owner;
    EnterCriticalSection(&w->commands);
    char *directory = container_build_context_directory(d->id);
    char *legacy_directory = container_legacy_build_context_directory(d->id);
    if (directory && legacy_directory && !strcmp(directory, legacy_directory)) {
        char *moved = container_move_build_context(directory, d->id);
        if (moved) { free(directory); directory = moved; }
        else { free(legacy_directory); legacy_directory = NULL; }
    } else {
        free(legacy_directory); legacy_directory = NULL;
    }
    char *dockerfile = container_read(d->id, "Dockerfile", "");
    OrwvValue *config = container_current_configuration(d->id);
    ContainerArguments args = {0};
    StringBuilder output = {0};
    char image[100], name[100], cpus[16], memory[16];
    snprintf(image, sizeof(image), "outershell/managed-%s:latest", d->id);
    snprintf(name, sizeof(name), "outershell-%s-%llu", d->id, (unsigned long long)GetTickCount64());
    snprintf(cpus, sizeof(cpus), "%u", d->cpus ? d->cpus : 4);
    snprintf(memory, sizeof(memory), "%uM", d->memory_mb ? d->memory_mb : 8192);
    const char *error = "The container configuration is invalid.";
    bool ok = directory && *dockerfile && container_configuration(config, &args);
    container_arguments_free(&args); args = (ContainerArguments){0};
    char *current = container_upgraded_dockerfile(dockerfile);
    StringBuilder missing_error = {0};
    char *completed = container_completed_dockerfile(current, d->build_context && *d->build_context, &missing_error);
    if (completed) {
        free(current); current = completed;
    } else if (ok) {
        error = missing_error.data;
        ok = false;
    }
    if (ok && strcmp(current, dockerfile)) {
        error = "Could not update the Dockerfile to use the Outer Shell support image.";
        ok = container_write(d->id, "Dockerfile", current, strlen(current));
    }
    free(dockerfile); dockerfile = current;
    if (ok) {
        error = "The image build failed. The existing container was retained. See the container runtime log.";
        ok = container_build(w, d->container, d->id, dockerfile, image, directory, &output);
        if (output.data) container_write(d->id, "build.log", output.data, output.length);
    }
    if (ok) {
        error = "Could not prepare persistent image volumes.";
        ok = container_image_volumes(w, d->container, d->id, image);
        orwv_free(config); config = container_current_configuration(d->id);
    }
    bool created = false, stopped = false;
    char candidate[65] = {0};
    if (ok) {
        const char *prefix[] = {"create", "--name", name, "--cpus", cpus, "--memory", memory};
        for (size_t i = 0; i < sizeof(prefix) / sizeof(*prefix); i++) ok = container_argument(&args, prefix[i]) && ok;
        StringBuilder mount = {0}; append(&mount, "type=bind,source="); append(&mount, directory);
        append(&mount, ",target=/var/lib/outershell/project");
        if (d->self_modifying || !d->build_context)
            ok = ok && container_argument(&args, "--mount") && container_argument(&args, mount.data);
        ok = ok && container_configuration(config, &args) && container_persistent_arguments(w, d->container, d->id, config, &args) && container_argument(&args, image);
        free(mount.data); free(output.data); output = (StringBuilder){0};
        error = "Could not create the replacement container. The existing container was retained.";
        ok = ok && capture_runtime(w, (const char *const *)args.values, &output, d->container);
        if (ok) {
            char *line = output.data;
            while (line && strspn(line, "0123456789abcdef") != 64) { line = strchr(line, '\n'); if (line) line++; }
            ok = line != NULL;
            if (ok) { memcpy(candidate, line, 64); created = true; }
        }
    }
    bool start_replacement = d->running || !*d->runtime_id;
    if (ok && d->running) {
        const char *stop[] = {"stop", d->runtime_id, NULL};
        free(output.data); output = (StringBuilder){0};
        ok = capture_runtime(w, stop, &output, d->container); stopped = ok;
        error = "Could not stop the existing container for replacement.";
    }
    if (ok && start_replacement) {
        const char *start[] = {"start", candidate, NULL};
        free(output.data); output = (StringBuilder){0};
        ok = capture_runtime(w, start, &output, d->container);
        error = "The replacement container could not start. The previous container was retained.";
    }
    if (ok) {
        ok = container_registry_upsert(d->id, "", d->container, name, 0, 0, 0, CONTAINER_SET_RUNTIME);
        error = "The replacement container could not be registered. The previous container was retained.";
    }
    if (ok) {
        const char *remove[] = {d->container == RUNTIME_DOCKER ? "rm" : "remove", "--force", d->runtime_id, NULL};
        free(output.data); output = (StringBuilder){0};
        bool removed = !*d->runtime_id || capture_runtime(w, remove, &output, d->container);
        if (!removed) fprintf(stderr, "Could not remove replaced container %s\n", d->runtime_id);
        EnterCriticalSection(&w->gate);
        free(d->runtime_id); d->runtime_id = win_strdup(candidate); d->running = start_replacement;
        LeaveCriticalSection(&w->gate);
        ok = container_write(d->id, "Dockerfile.realized", dockerfile, strlen(dockerfile)) &&
             container_write_configuration(d->id, "configuration.realized", config);
        error = "The container was rebuilt, but its saved build state could not be updated.";
    } else {
        wchar_t *from = legacy_directory && directory ? win_wide(directory) : NULL;
        wchar_t *to = from ? win_wide(legacy_directory) : NULL;
        if (from && to && !MoveFileExW(from, to, 0))
            fprintf(stderr, "Could not restore the build context folder of container %s\n", d->id);
        free(from); free(to);
        if (created) {
            const char *remove[] = {d->container == RUNTIME_DOCKER ? "rm" : "remove", "--force", candidate, NULL};
            free(output.data); output = (StringBuilder){0};
            capture_runtime(w, remove, &output, d->container);
        }
        if (stopped) {
            const char *start[] = {"start", d->runtime_id, NULL};
            free(output.data); output = (StringBuilder){0};
            if (!capture_runtime(w, start, &output, d->container))
                error = "The replacement failed, and the previous container could not restart. Its data was retained.";
        }
    }
    container_arguments_free(&args); free(directory); free(legacy_directory); free(dockerfile); orwv_free(config); free(output.data);
    EnterCriticalSection(&w->gate);
    free(d->build_error); d->build_error = ok ? NULL : win_strdup(error); d->building = false;
    LeaveCriticalSection(&w->gate);
    free(missing_error.data);
    publish_snapshot(w);
    LeaveCriticalSection(&w->commands);
    SetEvent(w->refresh);
    return 0;
}

static bool container_rebuild(Distribution *d) {
    if (!d->managed || d->building) return false;
    if (d->build_thread) {
        if (WaitForSingleObject(d->build_thread, 0) != WAIT_OBJECT_0) return false;
        CloseHandle(d->build_thread); d->build_thread = NULL;
    }
    d->building = true; free(d->build_error); d->build_error = NULL;
    d->build_thread = CreateThread(NULL, 0, container_rebuild_thread, d, 0, NULL);
    if (!d->build_thread) d->building = false;
    publish_snapshot(d->owner);
    return d->build_thread != NULL;
}
