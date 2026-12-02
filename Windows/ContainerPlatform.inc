// Windows as the platform of the shared container operations: Docker and WSL
// containers, the registry for records, configuration and state, the thread
// pool for background work, and Win32 files and tar.exe for transfers.

static const char *const windows_runtime_ids[] = {"docker", "wsl.container"};

static bool windows_runtime_of(const char *provider, ContainerRuntime *runtime) {
    if (provider && !strcmp(provider, "docker")) *runtime = RUNTIME_DOCKER;
    else if (provider && !strcmp(provider, "wsl.container")) *runtime = RUNTIME_WSLC;
    else return false;
    return true;
}

static const char *windows_platform_runtime_name(void *context, const char *provider) {
    (void)context;
    ContainerRuntime runtime;
    return windows_runtime_of(provider, &runtime) ? container_provider_name(runtime) : "The container runtime";
}

static bool windows_platform_runtime_ready(void *context, const char *provider, bool recheck, ContainerError *error) {
    Wsl *w = context;
    ContainerRuntime runtime;
    if (!windows_runtime_of(provider, &runtime)) return container_fail(error, "This container runtime is not available on this computer.");
    if (recheck) {
        StringBuilder output = {0};
        const char *info[] = {"info", "--format", "{{.OSType}}", NULL}, *list[] = {"list", "--all", "--format", "json", NULL};
        w->containers_available[runtime] = capture_runtime(w, runtime == RUNTIME_DOCKER ? info : list, &output, runtime) &&
                                           (runtime != RUNTIME_DOCKER || (output.data && !strncmp(output.data, "linux", 5)));
        free(output.data);
    }
    return w->containers_available[runtime] ||
           container_fail(error, "%s is not running. Start it, then try again.", container_provider_name(runtime));
}

static ContainerLimits windows_platform_runtime_limits(void *context, const char *provider) {
    (void)context;
    (void)provider;
    return (ContainerLimits){.default_cpus = 4, .default_memory_mb = 8192};
}

static bool windows_platform_live_resources(void *context, const char *provider) {
    (void)context;
    return provider && !strcmp(provider, "docker");
}

static bool windows_platform_host(void *context, const char *provider, const char *id, bool build, ContainerHost *host) {
    ContainerRuntime runtime;
    WindowsContainerHost *storage = windows_runtime_of(provider, &runtime) ? malloc(sizeof(*storage)) : NULL;
    if (!storage) return false;
    *host = windows_container_host(storage, context, runtime, id, build);
    return true;
}

static void windows_platform_host_free(void *context, ContainerHost *host) {
    (void)context;
    if (!host->context) return;
    windows_container_host_free(host->context);
    free(host->context);
    host->context = NULL;
}

static bool windows_platform_records(void *context, ContainerRecord **records, size_t *count, ContainerError *error) {
    (void)context;
    ContainerRow *rows = NULL;
    size_t row_count = 0;
    *records = NULL;
    *count = 0;
    if (!container_registry_rows(NULL, &rows, &row_count)) return container_fail(error, "Could not read the container registry.");
    ContainerRecord *values = calloc(row_count ? row_count : 1, sizeof(*values));
    bool ok = values != NULL;
    for (size_t i = 0; ok && i < row_count; i++) {
        ContainerRuntime runtime;
        ContainerRecord *record = &values[*count];
        if (!windows_runtime_of(rows[i].provider, &runtime) || !container_canonical_id(rows[i].id, record->id)) continue;
        record->provider_id = win_strdup(rows[i].provider);
        record->name = win_strdup(rows[i].name[0] ? rows[i].name : "Container");
        record->runtime_name = win_strdup(rows[i].runtime_name);
        record->build_context = win_strdup(rows[i].build_context);
        record->cpus = rows[i].cpus;
        record->memory_mb = rows[i].memory_mb;
        record->flags = rows[i].flags;
        (*count)++;
    }
    container_rows_free(rows, row_count);
    if (!ok) return container_fail(error, "Out of memory.");
    *records = values;
    return true;
}

// Finds a container that discovery knows; call with gate held.
static Distribution *windows_known_container(Wsl *w, const char *id) {
    for (Distribution *d = w->distributions; d; d = d->next)
        if (d->container && !_stricmp(d->id, id)) return d;
    return NULL;
}

static bool windows_platform_save_record(void *context, const ContainerRecord *record, ContainerError *error) {
    Wsl *w = context;
    ContainerRuntime runtime;
    bool ok = windows_runtime_of(record->provider_id, &runtime) &&
              container_registry_upsert(record->id, record->name, runtime, record->runtime_name, record->build_context,
                                        record->cpus, record->memory_mb, record->flags, CONTAINER_SET_ALL);
    if (!ok) return container_fail(error, "Could not save the container record.");
    EnterCriticalSection(&w->gate);
    Distribution *d = windows_known_container(w, record->id);
    if (d) {
        free(d->name);
        d->name = win_strdup(record->name);
        d->cpus = record->cpus;
        d->memory_mb = record->memory_mb;
    }
    LeaveCriticalSection(&w->gate);
    return true;
}

static bool windows_platform_remove_record(void *context, const char *id, ContainerError *error) {
    (void)context;
    return container_registry_remove(id) || container_fail(error, "The container could not be removed from Outer Shell.");
}

static void windows_platform_remove_configuration(void *context, const char *id) {
    (void)context;
    container_resource_remove(id, "configuration");
}

static void windows_platform_runtime_container_name(void *context, const char *id, char name[80]) {
    (void)context;
    snprintf(name, 80, "outershell-container-%s", id);
}

static void windows_platform_image_name(void *context, const char *id, char image[100]) {
    (void)context;
    snprintf(image, 100, "outershell/managed-%s:latest", id);
}

static char *windows_platform_container_directory(void *context, const char *id, bool create) {
    (void)context;
    (void)create;
    return container_directory(id);
}

static char *windows_platform_build_context(void *context, const ContainerRecord *record, bool create) {
    (void)context;
    (void)create;
    return container_build_context_directory(record->id);
}

static OrwvValue *windows_platform_state(void *context, const char *id) {
    Wsl *w = context;
    AcquireSRWLockShared(&w->state_lock);
    OrwvValue *state = container_read_configuration(id, "state");
    ReleaseSRWLockShared(&w->state_lock);
    if (state && state->type == ORWV_DICTIONARY) return state;
    orwv_free(state);
    return orwv_dictionary();
}

static void windows_platform_set_state(void *context, const char *id, const char *key, OrwvValue *value) {
    Wsl *w = context;
    AcquireSRWLockExclusive(&w->state_lock);
    OrwvValue *state = key ? container_read_configuration(id, "state") : NULL;
    if (!state || state->type != ORWV_DICTIONARY) {
        orwv_free(state);
        state = orwv_dictionary();
    }
    if (key && value) container_set(state, key, value);
    else if (key) orwv_dictionary_remove(state, key);
    else orwv_free(value);
    bool ok = key && orwv_count(state) ? container_write_configuration(id, "state", state) : container_resource_remove(id, "state");
    ReleaseSRWLockExclusive(&w->state_lock);
    if (!ok) fprintf(stderr, "Could not save the state of container %s.\n", id);
    orwv_free(state);
}

// The runtime's state of a container, from its listing of containers.
static const char *windows_platform_runtime_state(void *context, const ContainerRecord *record) {
    Wsl *w = context;
    ContainerRuntime runtime;
    if (!windows_runtime_of(record->provider_id, &runtime)) return "unavailable";
    const char *args[] = {runtime == RUNTIME_DOCKER ? "ps" : "list", "--all", "--no-trunc", "--format",
                          runtime == RUNTIME_DOCKER ? "{{json .}}" : "json", NULL};
    StringBuilder output = {0};
    if (!capture_runtime(w, args, &output, runtime)) {
        free(output.data);
        return "unavailable";
    }
    const char *state = "absent";
    for (char *line = output.data; line && *line;) {
        char *end = strchr(line, '\n');
        OrwvValue *object = container_runtime_object(line, end ? (size_t)(end - line) : strlen(line));
        char *name = container_string(object, "Names"), *status = container_string(object, "State");
        if (name && status && record->runtime_name && !strcmp(name, record->runtime_name))
            state = !strcmp(status, "running") || !strcmp(status, "restarting") ? "running" : "stopped";
        free(name); free(status);
        orwv_free(object);
        line = end ? end + 1 : NULL;
    }
    free(output.data);
    return state;
}

static bool windows_platform_remove_image(void *context, const ContainerRecord *record, const char *provider, ContainerError *error) {
    Wsl *w = context;
    ContainerRuntime runtime;
    if (!windows_runtime_of(provider, &runtime)) return true;
    StorageImage *images = NULL;
    if (!storage_inventory(w, runtime, record->id, &images)) return container_fail(error, "Could not list the runtime's images.");
    char reference[100];
    windows_platform_image_name(context, record->id, reference);
    bool remove = storage_candidate(images, reference);
    storage_images_free(images);
    if (!remove) return true;
    StringBuilder output = {0};
    const char *args[] = {"image", runtime == RUNTIME_DOCKER ? "rm" : "delete", reference, NULL};
    bool ok = capture_runtime(w, args, &output, runtime) ||
              container_fail(error, "Container deletion or image cleanup failed. The registration was retained; check the "
                                    "runtime log and retry.");
    free(output.data);
    return ok;
}

// A container stopped, or is being replaced: its relays refuse connections
// until it runs again, and its bridges end with its runtime container.
static void windows_platform_links_stop(void *context, const char *id) {
    Wsl *w = context;
    EnterCriticalSection(&w->gate);
    Distribution *d = windows_known_container(w, id);
    if (d) d->running = false;
    LeaveCriticalSection(&w->gate);
}

// A container started: discovery finds its runtime container and assigns its apps' addresses.
static void windows_platform_started(void *context, const ContainerRecord *record) {
    Wsl *w = context;
    EnterCriticalSection(&w->gate);
    Distribution *d = windows_known_container(w, record->id);
    if (d && d->runtime_id && *d->runtime_id) d->running = true;
    LeaveCriticalSection(&w->gate);
    SetEvent(w->refresh);
}

static void publish_snapshot(Wsl *w);

static void windows_platform_changed(void *context) {
    Wsl *w = context;
    publish_snapshot(w);
    SetEvent(w->refresh);
}

// Stops serving a deleted container's pipes.
static void windows_platform_forgotten(void *context, const char *id) {
    Wsl *w = context;
    EnterCriticalSection(&w->gate);
    for (Distribution *d = w->distributions; d; d = d->next) {
        if (!d->container || _stricmp(d->id, id)) continue;
        for (Endpoint *endpoint = w->endpoints; endpoint; endpoint = endpoint->next) {
            if (endpoint->distribution != d) continue;
            endpoint->enabled = false;
            win_set_pipe_activation(endpoint->pipe, NULL);
            win_disallow_pipe(endpoint->pipe);
        }
        d->present = false;
    }
    LeaveCriticalSection(&w->gate);
}

typedef struct {
    Wsl *w;
    void (*work)(void *argument);
    void *argument;
} WindowsWork;

static void CALLBACK windows_platform_work(PTP_CALLBACK_INSTANCE instance, void *context) {
    (void)instance;
    WindowsWork *work = context;
    Wsl *w = work->w;
    work->work(work->argument);
    free(work);
    pipe_servers_hold(false);
    InterlockedDecrement(&w->jobs);
}

// Runs work on the thread pool, and keeps Outer Shell running until it finishes.
static bool windows_platform_background(void *context, void (*function)(void *argument), void *argument) {
    Wsl *w = context;
    WindowsWork *work = malloc(sizeof(*work));
    if (!work) return false;
    *work = (WindowsWork){w, function, argument};
    pipe_servers_hold(true);
    InterlockedIncrement(&w->jobs);
    if (TrySubmitThreadpoolCallback(windows_platform_work, work, NULL)) return true;
    InterlockedDecrement(&w->jobs);
    pipe_servers_hold(false);
    free(work);
    return false;
}

static void windows_platform_lock(void *context) {
    Wsl *w = context;
    EnterCriticalSection(&w->commands);
}

static void windows_platform_unlock(void *context) {
    Wsl *w = context;
    LeaveCriticalSection(&w->commands);
}

static bool container_ui_request(Distribution *d, uint16_t route, const char *query, const char *form, uint32_t *status,
                                 StringBuilder *body);

static bool windows_platform_service_request(void *context, const ContainerRecord *record, uint16_t route, const char *query,
                                             const char *body, size_t body_length, uint32_t *status, StringBuilder *response,
                                             ContainerError *error) {
    Wsl *w = context;
    EnterCriticalSection(&w->gate);
    Distribution *d = w->distributions;
    while (d && (!d->container || _stricmp(d->id, record->id))) d = d->next;
    bool running = d && d->present && d->running && d->runtime_id && *d->runtime_id;
    LeaveCriticalSection(&w->gate);
    if (!running) return container_fail(error, "Start the container first.");
    StringBuilder form = {0};
    bytes(&form, body, body_length);
    bytes(&form, "", 0);
    bool ok = container_ui_request(d, route, query, form.data ? form.data : "", status, response) ||
              container_fail(error, "The container service manager returned an invalid response.");
    free(form.data);
    return ok;
}

static bool windows_platform_copy_tree(void *context, const char *source, const char *destination, ContainerError *error) {
    (void)context;
    return container_tree(source, destination, 0) || container_fail(error, "Could not copy %s. Linked folders and files cannot be copied.",
                                                                    source);
}

static bool windows_platform_remove_tree(void *context, const char *path) {
    (void)context;
    wchar_t *wide = win_wide(path);
    bool ok = wide && container_remove_path(wide, 0);
    free(wide);
    return ok;
}

static bool windows_tree_has_links(const char *path, unsigned depth) {
    wchar_t *wide = win_wide(path);
    DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    free(wide);
    if (depth > 64 || attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    char *pattern = win_join(path, "*");
    wchar_t *search = pattern ? win_wide(pattern) : NULL;
    free(pattern);
    WIN32_FIND_DATAW entry;
    HANDLE iterator = search ? FindFirstFileW(search, &entry) : INVALID_HANDLE_VALUE;
    free(search);
    if (iterator == INVALID_HANDLE_VALUE) return true;
    bool links = false;
    do {
        if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;
        char *name = win_utf8(entry.cFileName), *child = name ? win_join(path, name) : NULL;
        links = !child || windows_tree_has_links(child, depth + 1);
        free(name); free(child);
    } while (!links && FindNextFileW(iterator, &entry));
    FindClose(iterator);
    return links;
}

static bool windows_platform_tree_has_links(void *context, const char *path) {
    (void)context;
    return windows_tree_has_links(path, 0);
}

static bool windows_platform_move(void *context, const char *source, const char *destination) {
    (void)context;
    wchar_t *from = source ? win_wide(source) : NULL, *to = destination ? win_wide(destination) : NULL;
    bool ok = from && to && MoveFileExW(from, to, MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH);
    free(from); free(to);
    return ok;
}

static bool windows_platform_is_directory(void *context, const char *path) {
    (void)context;
    wchar_t *wide = path ? win_wide(path) : NULL;
    DWORD attributes = wide ? GetFileAttributesW(wide) : INVALID_FILE_ATTRIBUTES;
    free(wide);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

// A folder on a drive, such as C:\Projects, but not a drive's root.
static bool windows_platform_absolute_folder(void *context, const char *path) {
    (void)context;
    return path && isalpha((unsigned char)path[0]) && path[1] == ':' && (path[2] == '\\' || path[2] == '/') && path[3];
}

static const char *windows_platform_last_component(void *context, const char *path) {
    (void)context;
    const char *last = path;
    for (const char *p = path; *p; p++)
        if ((*p == '\\' || *p == '/') && p[1]) last = p + 1;
    return last;
}

static char *windows_platform_transfer_directory(void *context, const char *transfer, bool create) {
    (void)context;
    return container_transfer_directory(transfer, create);
}

static bool windows_platform_archive(void *context, const char *archive, const char *root, const char *const *names,
                                     ContainerError *error) {
    Wsl *w = context;
    const char *arguments[12] = {"-czf", archive, "-C", root};
    size_t count = 4;
    for (size_t i = 0; names[i] && count < 11; i++) arguments[count++] = names[i];
    arguments[count] = NULL;
    StringBuilder output = {0};
    bool ok = capture_runtime(w, arguments, &output, RUNTIME_TAR) ||
              container_fail_text(error, output.data ? output.data : "", output.length);
    free(output.data);
    return ok;
}

static bool windows_platform_extract(void *context, const char *archive, const char *destination, ContainerError *error) {
    return container_extract(context, archive, destination) ||
           container_fail(error, "The shared container is not a valid archive, or contains unsafe paths or links.");
}

static HANDLE windows_open_file(const char *path, bool write) {
    wchar_t *wide = path ? win_wide(path) : NULL;
    HANDLE file = wide ? CreateFileW(wide, GENERIC_READ | (write ? GENERIC_WRITE : 0), FILE_SHARE_READ, NULL, OPEN_EXISTING,
                                     FILE_FLAG_OPEN_REPARSE_POINT, NULL) : INVALID_HANDLE_VALUE;
    free(wide);
    BY_HANDLE_FILE_INFORMATION info;
    if (file != INVALID_HANDLE_VALUE && (!GetFileInformationByHandle(file, &info) ||
                                         (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))) {
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
    }
    return file;
}

static int64_t windows_platform_file_size(void *context, const char *path) {
    (void)context;
    HANDLE file = windows_open_file(path, false);
    LARGE_INTEGER size;
    bool ok = file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &size);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    return ok ? (int64_t)size.QuadPart : -1;
}

static bool windows_platform_read_at(void *context, const char *path, uint64_t offset, size_t length, StringBuilder *data,
                                     uint64_t *size) {
    (void)context;
    HANDLE file = windows_open_file(path, false);
    LARGE_INTEGER total, position;
    position.QuadPart = (LONGLONG)offset;
    DWORD count = 0;
    bool ok = file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &total) && SetFilePointerEx(file, position, NULL, FILE_BEGIN) &&
              sb_reserve(data, length ? length : 1) && ReadFile(file, data->data, (DWORD)length, &count, NULL);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (!ok) return false;
    data->length = count;
    *size = (uint64_t)total.QuadPart;
    return true;
}

static bool windows_platform_write_at(void *context, const char *path, uint64_t offset, const void *data, size_t length,
                                      uint64_t *size) {
    (void)context;
    HANDLE file = windows_open_file(path, true);
    LARGE_INTEGER position, total;
    position.QuadPart = (LONGLONG)offset;
    DWORD written = 0;
    bool ok = file != INVALID_HANDLE_VALUE && SetFilePointerEx(file, position, NULL, FILE_BEGIN) &&
              WriteFile(file, data, (DWORD)length, &written, NULL) && written == length && GetFileSizeEx(file, &total);
    if (ok) *size = (uint64_t)total.QuadPart;
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    return ok;
}

static char *windows_platform_imports_folder(void *context) {
    (void)context;
    char *profile = win_folder(CSIDL_PROFILE);
    StringBuilder folder = {0};
    append(&folder, profile ? profile : "C:\\");
    append(&folder, "\\Outer Shell Containers\\");
    free(profile);
    return folder.data;
}

static char *windows_platform_expand_path(void *context, const char *path) {
    (void)context;
    return win_strdup(path ? path : "");
}

static uint64_t windows_platform_wall_milliseconds(void *context) {
    (void)context;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER value = {.LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime};
    return value.QuadPart / 10000 - 11644473600000ull;
}

static void windows_platform_sleep(void *context, unsigned milliseconds) {
    (void)context;
    Sleep(milliseconds);
}

static OrwvValue *windows_platform_runtime_description(void *context, const char *provider, const char *base_image) {
    (void)context;
    (void)base_image;
    ContainerRuntime runtime = RUNTIME_DOCKER;
    windows_runtime_of(provider, &runtime);
    return container_runtime_description(container_provider_id(runtime), container_provider_name(runtime),
                                         runtime == RUNTIME_DOCKER ? "container" : "wslContainer");
}

static ContainerPlatform windows_container_platform(Wsl *w) {
    return (ContainerPlatform){
        .context = w,
        .place = "computer",
        .runtimes = windows_runtime_ids,
        .runtime_count = sizeof(windows_runtime_ids) / sizeof(*windows_runtime_ids),
        .runtime_name = windows_platform_runtime_name,
        .runtime_ready = windows_platform_runtime_ready,
        .runtime_limits = windows_platform_runtime_limits,
        .live_resources = windows_platform_live_resources,
        .host = windows_platform_host,
        .host_free = windows_platform_host_free,
        .records = windows_platform_records,
        .save_record = windows_platform_save_record,
        .remove_record = windows_platform_remove_record,
        .remove_configuration = windows_platform_remove_configuration,
        .runtime_container_name = windows_platform_runtime_container_name,
        .image_name = windows_platform_image_name,
        .container_directory = windows_platform_container_directory,
        .build_context = windows_platform_build_context,
        .state = windows_platform_state,
        .set_state = windows_platform_set_state,
        .runtime_state = windows_platform_runtime_state,
        .remove_image = windows_platform_remove_image,
        .links_stop = windows_platform_links_stop,
        .started = windows_platform_started,
        .changed = windows_platform_changed,
        .forgotten = windows_platform_forgotten,
        .background = windows_platform_background,
        .lock = windows_platform_lock,
        .unlock = windows_platform_unlock,
        .service_request = windows_platform_service_request,
        .copy_tree = windows_platform_copy_tree,
        .remove_tree = windows_platform_remove_tree,
        .tree_has_links = windows_platform_tree_has_links,
        .move = windows_platform_move,
        .is_directory = windows_platform_is_directory,
        .absolute_folder = windows_platform_absolute_folder,
        .last_component = windows_platform_last_component,
        .transfer_directory = windows_platform_transfer_directory,
        .archive = windows_platform_archive,
        .extract = windows_platform_extract,
        .file_size = windows_platform_file_size,
        .read_at = windows_platform_read_at,
        .write_at = windows_platform_write_at,
        .imports_folder = windows_platform_imports_folder,
        .expand_path = windows_platform_expand_path,
        .wall_milliseconds = windows_platform_wall_milliseconds,
        .sleep = windows_platform_sleep,
        .runtime_description = windows_platform_runtime_description,
    };
}
