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
// A container whose build context is still the legacy "Recipe" folder keeps
// using it.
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

static bool container_path_exists(const char *path) {
    wchar_t *wide = path ? win_wide(path) : NULL;
    bool exists = wide && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
    free(wide); return exists;
}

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
// Builds the support image from the installed container bootstrap unless the
// runtime already has the current build of it.

static char *container_new_id(void);

// The container core's view of Windows, for one container runtime.
typedef struct {
    Wsl *w;
    ContainerRuntime runtime;
    char *support_context, *support_dockerfile;
    char id[37];
    bool report_progress;
    ULONGLONG progress_ms;
} WindowsContainerHost;

static ContainerHost windows_container_host(WindowsContainerHost *storage, Wsl *w, ContainerRuntime runtime, const char *id, bool build);
static void windows_container_host_free(WindowsContainerHost *storage);

// A build's output so far, reported at most twice a second.
static void windows_build_output(void *context, const StringBuilder *output) {
    WindowsContainerHost *host = context;
    ULONGLONG now = GetTickCount64();
    if (now - host->progress_ms < 500) return;
    host->progress_ms = now;
    WindowsContainerHost storage;
    ContainerHost reader = windows_container_host(&storage, host->w, host->runtime, host->id, false);
    container_build_output(host->w->platform, &reader, host->id, output);
    windows_container_host_free(&storage);
}

static bool windows_host_run(void *context, const char *const *arguments, StringBuilder *output) {
    WindowsContainerHost *host = context;
    bool build = host->report_progress && host->id[0] && !strcmp(arguments[0], "build");
    return capture_runtime_progress(host->w, arguments, output, host->runtime, build ? windows_build_output : NULL, host);
}

static bool windows_host_exists(void *context, const char *path) {
    (void)context;
    return container_path_exists(path);
}

static bool windows_host_mount_source_valid(void *context, const char *path) {
    (void)context;
    wchar_t *wide = win_wide(path);
    DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    free(wide);
    return strlen(path) > 3 && isalpha((unsigned char)path[0]) && path[1] == ':' && (path[2] == '\\' || path[2] == '/') &&
           attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static bool windows_host_path_protected(void *context, const char *path) {
    (void)context;
    return container_path_protected(path);
}

static char *windows_host_join(void *context, const char *directory, const char *name) {
    (void)context;
    return win_join(directory, name);
}

static bool windows_host_make_directory(void *context, const char *path) {
    (void)context;
    return win_secure_directory(path);
}

static bool windows_host_read_file(void *context, const char *path, size_t limit, StringBuilder *data) {
    (void)context;
    return win_read_regular_file(path, limit, data);
}

static bool windows_host_write_file(void *context, const char *path, const void *data, size_t length) {
    (void)context;
    return win_atomic_write(path, data, length);
}

static bool windows_host_remove_file(void *context, const char *path) {
    (void)context;
    wchar_t *wide = win_wide(path);
    bool removed = wide && DeleteFileW(wide);
    free(wide);
    return removed;
}

static OrwvValue *windows_host_load_configuration(void *context, const char *id) {
    (void)context;
    return container_read_configuration(id, "configuration");
}

static bool windows_host_save_configuration(void *context, const char *id, const OrwvValue *configuration) {
    (void)context;
    return container_write_configuration(id, "configuration", configuration);
}

static bool windows_host_new_identifier(void *context, char id[37]) {
    (void)context;
    char *created = container_new_id();
    if (created) snprintf(id, 37, "%s", created);
    free(created);
    return created != NULL;
}

static bool windows_host_prepare_helpers(void *context, const char *directory) {
    WindowsContainerHost *host = context;
    return host->runtime == RUNTIME_DOCKER && container_helpers_context(directory);
}

static bool windows_host_register_replacement(void *context, const char *id, const char *runtime_name) {
    WindowsContainerHost *host = context;
    return container_registry_upsert(id, "", host->runtime, runtime_name, "", 0, 0, 0, CONTAINER_SET_RUNTIME);
}

static uint64_t windows_host_milliseconds(void *context) {
    (void)context;
    return GetTickCount64();
}

static void windows_host_log(void *context, const char *message) {
    (void)context;
    fprintf(stderr, "%s\n", message);
}

static const char *const windows_support_files[] = {
    "Dockerfile", "outershell-container-init", "bin/outershelld", "bin/outerctl", "bin/outershell-socket-bridge",
    "share/OUTERCTL.md", "share/skills/outer-shell/SKILL.md"};

static bool windows_host_support_context(void *context, ContainerSupportContext *support) {
    WindowsContainerHost *host = context;
    *support = (ContainerSupportContext){host->support_context, windows_support_files,
                                         sizeof(windows_support_files) / sizeof(*windows_support_files), host->support_dockerfile};
    return host->support_context && host->support_dockerfile;
}

static ContainerHost windows_container_host(WindowsContainerHost *storage, Wsl *w, ContainerRuntime runtime, const char *id, bool build) {
    char *directory = win_executable_directory(), *local = win_folder(CSIDL_LOCAL_APPDATA);
    char *home = local ? win_join(local, "OuterShell") : NULL;
    *storage = (WindowsContainerHost){
        .w = w,
        .runtime = runtime,
        .support_context = directory ? win_join(directory, "container-bootstrap") : NULL,
        .support_dockerfile = home ? win_join(home, runtime == RUNTIME_DOCKER ? "support-image-docker.Dockerfile"
                                                                               : "support-image-wslc.Dockerfile") : NULL,
    };
    if (id) snprintf(storage->id, sizeof(storage->id), "%s", id);
    storage->report_progress = build;
    free(directory); free(local); free(home);
    return (ContainerHost){
        .context = storage,
        .provider_id = container_provider_id(runtime),
        .remove_verb = runtime == RUNTIME_DOCKER ? "rm" : "remove",
        .supports_rename = runtime == RUNTIME_DOCKER,
        .supports_init = runtime == RUNTIME_DOCKER,
        .supports_stop_timeout = true,
        .supports_restart_policies = true,
        .supports_host_network = true,
        .supports_network_none = true,
        .publish_protocol = runtime == RUNTIME_DOCKER,
        .path_separators = "\\/",
        .support_context = windows_host_support_context,
        .run = windows_host_run,
        .exists = windows_host_exists,
        .mount_source_valid = windows_host_mount_source_valid,
        .path_protected = windows_host_path_protected,
        .join = windows_host_join,
        .make_directory = windows_host_make_directory,
        .read_file = windows_host_read_file,
        .write_file = windows_host_write_file,
        .remove_file = windows_host_remove_file,
        .load_configuration = windows_host_load_configuration,
        .save_configuration = windows_host_save_configuration,
        .new_identifier = windows_host_new_identifier,
        .prepare_helpers = windows_host_prepare_helpers,
        .register_replacement = windows_host_register_replacement,
        .milliseconds = windows_host_milliseconds,
        .log = windows_host_log,
    };
}

static void windows_container_host_free(WindowsContainerHost *storage) {
    free(storage->support_context);
    free(storage->support_dockerfile);
}

static bool container_definition_create(const char *id, const char *image) {
    char *dockerfile = win_required(container_default_dockerfile(image));
    OrwvValue *configuration = container_empty_configuration();
    bool ok = container_write(id, "Dockerfile", dockerfile, strlen(dockerfile)) &&
              container_write_configuration(id, "configuration", configuration);
    orwv_free(configuration);
    free(dockerfile);
    return ok;
}

