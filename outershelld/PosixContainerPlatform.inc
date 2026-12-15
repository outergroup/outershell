// This server as the platform of the shared container operations: Docker on
// Linux, Apple container and Docker on macOS, the registry for records and
// state, threads for background work, and POSIX files and tar for transfers.

static const PosixRuntime *posix_platform_runtime(const char *provider) {
    return posix_runtime_named(provider);
}

static const char *posix_platform_runtime_name(void *context, const char *provider) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    return runtime ? runtime->name : "The container runtime";
}

static bool posix_platform_runtime_ready(void *context, const char *provider, bool recheck, ContainerError *error) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    if (!runtime) return container_fail(error, "This container runtime is not available on this server.");
    PosixReadiness readiness = posix_readiness(runtime, recheck);
    if (posix_runtime_usable(&readiness, runtime) && (recheck || !strcmp(readiness.status, "ready") || runtime->apple)) return true;
    return container_fail(error, "%s", readiness.detail);
}

static ContainerLimits posix_platform_runtime_limits(void *context, const char *provider) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    PosixLimits limits = runtime ? posix_limits(runtime) : (PosixLimits){0};
    if (!limits.known) return (ContainerLimits){.default_cpus = POSIX_DEFAULT_CPUS, .default_memory_mb = POSIX_DEFAULT_MEMORY_IN_MB};
    return (ContainerLimits){.known = true, .default_cpus = (unsigned)limits.default_cpus, .max_cpus = (unsigned)limits.max_cpus,
                             .default_memory_mb = (unsigned)limits.default_memory_mb, .max_memory_mb = (unsigned)limits.max_memory_mb};
}

static bool posix_platform_live_resources(void *context, const char *provider) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    return runtime && !runtime->apple;
}

static bool posix_platform_host(void *context, const char *provider, const char *id, bool build, ContainerHost *host) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    PosixHost *storage = runtime ? malloc(sizeof(*storage)) : NULL;
    if (!storage) return false;
    *host = posix_container_host(storage, runtime, id, build);
    return true;
}

static void posix_platform_host_free(void *context, ContainerHost *host) {
    (void)context;
    if (!host->context) return;
    posix_container_host_free(host->context);
    free(host->context);
    host->context = NULL;
}

static bool posix_platform_records(void *context, ContainerRecord **records, size_t *count, ContainerError *error) {
    (void)context;
    return posix_records(records, count, error);
}

static bool posix_platform_save_record(void *context, const ContainerRecord *record, ContainerError *error) {
    (void)context;
    return posix_record_save(record, error);
}

static bool posix_platform_remove_record(void *context, const char *id, ContainerError *error) {
    (void)context;
    char message[512] = "";
    return OuterShellRegistryRemoveContainer(id, message, sizeof(message)) ||
           container_fail(error, "%s", message[0] ? message : "Could not remove the container record.");
}

static void posix_platform_remove_configuration(void *context, const char *id) {
    (void)context;
    posix_remove_configuration(id);
}

static void posix_platform_runtime_container_name(void *context, const char *id, char name[80]) {
    (void)context;
    snprintf(name, 80, "outershell-container-%s", id);
}

static void posix_platform_image_name(void *context, const char *id, char image[100]) {
    (void)context;
    posix_image_name(id, image);
}

static char *posix_platform_container_directory(void *context, const char *id, bool create) {
    (void)context;
    char *directory = posix_container_directory(id);
    if (directory && create && (!mkdir_p(directory) || chmod(directory, 0700) != 0)) {
        free(directory);
        return NULL;
    }
    return directory;
}

static char *posix_platform_build_context(void *context, const ContainerRecord *record, bool create) {
    (void)context;
    char *path = posix_build_context(record);
    if (path && create && !record->build_context[0] && !mkdir_p(path)) {
        free(path);
        return NULL;
    }
    return path;
}

static OrwvValue *posix_platform_state(void *context, const char *id) {
    (void)context;
    return posix_state(id);
}

static void posix_platform_set_state(void *context, const char *id, const char *key, OrwvValue *value) {
    (void)context;
    posix_state_set(id, key, value);
}

static const char *posix_platform_runtime_state(void *context, const ContainerRecord *record) {
    (void)context;
    bool restarting = false;
    const char *state = posix_runtime_state(record, &restarting);
    return restarting ? "running" : state;
}

static bool posix_platform_remove_image(void *context, const ContainerRecord *record, const char *provider, ContainerError *error) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    if (!runtime) return true;
    OrwvValue *images = NULL;
    char image[100];
    posix_image_name(record->id, image);
    bool ok = posix_storage_inventory(runtime, record->id, &images, error);
    if (ok && container_item(images, "reference", image)) {
        const char *remove[] = {"image", runtime->remove_verb, image, NULL};
        ok = posix_run_do(runtime, remove, error);
    }
    orwv_free(images);
    return ok;
}

static void posix_platform_prune(void *context, const char *provider) {
    (void)context;
    const PosixRuntime *runtime = posix_platform_runtime(provider);
    if (runtime) posix_prune_image_cache(runtime);
}

static void posix_platform_links_stop(void *context, const char *id) {
    (void)context;
    posix_stop_relays(id);
}

static void posix_platform_links_sleep(void *context, const char *id) {
    (void)context;
    posix_relays_sleep(id);
}

static void posix_platform_started(void *context, const ContainerRecord *record) {
    (void)context;
    char name[80];
    posix_assign_addresses_after_start(record);
    posix_wait_for_app_sockets(record);
    posix_relays_wake(record->id, posix_record_runtime(record), posix_container_name(record, name));
}

// Tells a container the address of an app before it starts.
static void posix_platform_prepare_app(void *context, const ContainerRecord *record, const char *service) {
    (void)context;
    OrwvValue *configuration = posix_configuration(record->id);
    OrwvValue *apps = posix_app_snapshots(record, configuration), *selected = orwv_array();
    const OrwvValue *app = apps ? container_item(apps, "serviceID", service) : NULL;
    if (app) orwv_array_append(selected, container_copy(app));
    posix_assign_addresses(record, selected);
    orwv_free(configuration); orwv_free(apps); orwv_free(selected);
}

typedef struct {
    void (*work)(void *argument);
    void *argument;
} PosixWork;

static void *posix_platform_thread(void *context) {
    PosixWork *work = context;
    work->work(work->argument);
    free(work);
    atomic_fetch_sub(&g_active_container_callbacks, 1);
    return NULL;
}

// Runs work on a thread of its own, and keeps outershelld running until it finishes.
static bool posix_platform_background(void *context, void (*function)(void *argument), void *argument) {
    (void)context;
    PosixWork *work = malloc(sizeof(*work));
    pthread_t thread;
    if (!work) return false;
    *work = (PosixWork){function, argument};
    atomic_fetch_add(&g_active_container_callbacks, 1);
    if (posix_start_thread(&thread, posix_platform_thread, work) != 0) {
        atomic_fetch_sub(&g_active_container_callbacks, 1);
        free(work);
        return false;
    }
    pthread_detach(thread);
    return true;
}

static void posix_platform_lock(void *context) {
    (void)context;
    pthread_mutex_lock(&g_posix_storage_mutex);
}

static void posix_platform_unlock(void *context) {
    (void)context;
    pthread_mutex_unlock(&g_posix_storage_mutex);
}

static char *posix_platform_choose_folder(void *context) {
    (void)context;
    return g_choose_folder_callback ? g_choose_folder_callback() : NULL;
}

static bool posix_platform_service_request(void *context, const ContainerRecord *record, uint16_t route, const char *query,
                                           const char *body, size_t body_length, uint32_t *status, StringBuilder *response,
                                           ContainerError *error) {
    (void)context;
    return posix_container_ui(record, route, query, body, body_length, status, response, error);
}

static bool posix_platform_copy_tree(void *context, const char *source, const char *destination, ContainerError *error) {
    (void)context;
    return posix_copy_tree(source, destination, 0, error);
}

static bool posix_platform_remove_tree(void *context, const char *path) {
    (void)context;
    return posix_remove_tree(path, 0);
}

static bool posix_tree_has_links(const char *path, unsigned depth) {
    struct stat status;
    if (depth > 64 || lstat(path, &status) != 0) return true;
    if (S_ISLNK(status.st_mode) || (!S_ISDIR(status.st_mode) && status.st_nlink > 1)) return true;
    if (!S_ISDIR(status.st_mode)) return false;
    size_t count = 0;
    char **names = posix_list_directory(path, &count);
    bool links = names == NULL;
    for (size_t i = 0; !links && i < count; i++) {
        char *child = posix_join(path, names[i]);
        links = !child || posix_tree_has_links(child, depth + 1);
        free(child);
    }
    posix_names_free(names, count);
    return links;
}

static bool posix_platform_tree_has_links(void *context, const char *path) {
    (void)context;
    return posix_tree_has_links(path, 0);
}

static bool posix_platform_move(void *context, const char *source, const char *destination) {
    (void)context;
    return source && destination && rename(source, destination) == 0;
}

static bool posix_platform_is_directory(void *context, const char *path) {
    (void)context;
    return path && posix_is_directory(path);
}

static bool posix_platform_absolute_folder(void *context, const char *path) {
    (void)context;
    return path && path[0] == '/' && strcmp(path, "/");
}

static const char *posix_platform_last_component(void *context, const char *path) {
    (void)context;
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static char *posix_platform_transfer_directory(void *context, const char *transfer, bool create) {
    (void)context;
    char *root = posix_root(), *transfers = root ? posix_join(root, "Transfers") : NULL;
    char *directory = transfers && transfer ? posix_join(transfers, transfer) : NULL;
    if (directory && create && (!mkdir_p(directory) || chmod(directory, 0700) != 0)) { free(directory); directory = NULL; }
    if (transfers) chmod(transfers, 0700);
    free(root); free(transfers);
    return directory;
}

static bool posix_tar(char *const *arguments, ContainerError *error) {
    PosixProcess process = {0};
    bool ok = posix_spawn_process(arguments, NULL, 0, false, NULL, NULL, &process) &&
              (process.status == 0 || posix_process_error("tar", &process, error));
    if (!ok) container_fail(error, "Could not run tar.");
    posix_process_free(&process);
    return ok;
}

static bool posix_platform_archive(void *context, const char *archive, const char *root, const char *const *names,
                                   ContainerError *error) {
    (void)context;
    char *arguments[12] = {"tar", "-czf", (char *)archive, "-C", (char *)root};
    size_t count = 5;
    for (size_t i = 0; names[i] && count < 11; i++) arguments[count++] = (char *)names[i];
    arguments[count] = NULL;
    bool ok = posix_tar(arguments, error);
    if (ok) chmod(archive, 0600);
    return ok;
}

static bool posix_archive_path(const char *name) {
    if (!*name || *name == '/' || strlen(name) > 2000) return false;
    for (const char *p = name; *p; p++) if ((unsigned char)*p < 32) return false;
    for (const char *p = name; *p;) {
        size_t length = strcspn(p, "/");
        if (length == 2 && !strncmp(p, "..", 2)) return false;
        p += length;
        if (*p == '/') p++;
    }
    return true;
}

// Unpacks an archive that holds only files and folders, all inside the destination.
static bool posix_platform_extract(void *context, const char *archive, const char *destination, ContainerError *error) {
    (void)context;
    char *names_command[] = {"tar", "-tzf", (char *)archive, NULL}, *types_command[] = {"tar", "-tvzf", (char *)archive, NULL};
    PosixProcess names = {0}, types = {0};
    bool ok = posix_spawn_process(names_command, NULL, 0, false, NULL, NULL, &names) && names.status == 0 &&
              posix_spawn_process(types_command, NULL, 0, false, NULL, NULL, &types) && types.status == 0;
    if (!ok) container_fail(error, "The shared container is not a valid archive.");
    for (char *p = ok ? names.out.data : NULL; ok && p && *p;) {
        char *end = strchr(p, '\n');
        if (end) *end = 0;
        size_t length = strlen(p);
        if (length > 1 && p[length - 1] == '/') p[length - 1] = 0;
        if (!posix_archive_path(p)) ok = container_fail(error, "The shared container contains unsafe paths.");
        p = end ? end + 1 : NULL;
    }
    for (char *p = ok ? types.out.data : NULL; ok && p && *p;) {
        if (*p != '-' && *p != 'd')
            ok = container_fail(error, "The shared container contains symbolic or hard links, which cannot be imported safely.");
        p = strchr(p, '\n');
        if (p) p++;
    }
    posix_process_free(&names);
    posix_process_free(&types);
    char *extract[] = {"tar", "-xzf", (char *)archive, "-C", (char *)destination, NULL};
    return ok && mkdir_p(destination) && chmod(destination, 0700) == 0 && posix_tar(extract, error);
}

static int64_t posix_platform_file_size(void *context, const char *path) {
    (void)context;
    struct stat status;
    return path && stat(path, &status) == 0 && S_ISREG(status.st_mode) ? (int64_t)status.st_size : -1;
}

static bool posix_platform_read_at(void *context, const char *path, uint64_t offset, size_t length, StringBuilder *data,
                                   uint64_t *size) {
    (void)context;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    struct stat status;
    bool ok = fd >= 0 && fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && sb_reserve(data, length ? length : 1);
    ssize_t count = ok ? pread(fd, data->data, length, (off_t)offset) : -1;
    if (fd >= 0) close(fd);
    if (count < 0) return false;
    data->length = (size_t)count;
    *size = (uint64_t)status.st_size;
    return true;
}

static bool posix_platform_write_at(void *context, const char *path, uint64_t offset, const void *data, size_t length,
                                    uint64_t *size) {
    (void)context;
    int fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    bool ok = fd >= 0 && pwrite(fd, data, length, (off_t)offset) == (ssize_t)length;
    struct stat status;
    if (ok && fstat(fd, &status) == 0) *size = (uint64_t)status.st_size;
    if (fd >= 0) close(fd);
    return ok;
}

static char *posix_platform_imports_folder(void *context) {
    (void)context;
    const char *home = getenv("HOME");
    StringBuilder folder = {0};
    sb_append(&folder, home && home[0] ? home : "/");
    sb_append(&folder, "/Outer Shell Containers/");
    return folder.data;
}

static char *posix_platform_expand_path(void *context, const char *path) {
    (void)context;
    char expanded[PATH_MAX] = "";
    expand_tilde_path(path, expanded, sizeof(expanded));
    return posix_copy(expanded);
}

static uint64_t posix_platform_wall_milliseconds(void *context) {
    (void)context;
    return posix_wall_ms();
}

static void posix_platform_sleep(void *context, unsigned milliseconds) {
    (void)context;
    usleep(milliseconds * 1000u);
}

static OrwvValue *posix_platform_runtime_description(void *context, const char *provider, const char *base_image) {
    (void)context;
    char system[512], version[128];
    posix_runtime_description(base_image && base_image[0] ? base_image : container_default_base_image, system, sizeof(system),
                              version, sizeof(version));
    return posix_runtime_dictionary(posix_platform_runtime(provider), system, version);
}

#ifdef __APPLE__
static const char *const posix_platform_runtime_ids[] = {"apple.container", "docker"};
#else
static const char *const posix_platform_runtime_ids[] = {"docker"};
#endif

static const ContainerPlatform posix_platform_value = {
    .place = "server",
    .runtimes = posix_platform_runtime_ids,
    .runtime_count = sizeof(posix_platform_runtime_ids) / sizeof(*posix_platform_runtime_ids),
    .runtime_name = posix_platform_runtime_name,
    .runtime_ready = posix_platform_runtime_ready,
    .runtime_limits = posix_platform_runtime_limits,
    .live_resources = posix_platform_live_resources,
    .host = posix_platform_host,
    .host_free = posix_platform_host_free,
    .records = posix_platform_records,
    .save_record = posix_platform_save_record,
    .remove_record = posix_platform_remove_record,
    .remove_configuration = posix_platform_remove_configuration,
    .runtime_container_name = posix_platform_runtime_container_name,
    .image_name = posix_platform_image_name,
    .container_directory = posix_platform_container_directory,
    .build_context = posix_platform_build_context,
    .state = posix_platform_state,
    .set_state = posix_platform_set_state,
    .runtime_state = posix_platform_runtime_state,
    .remove_image = posix_platform_remove_image,
    .prune = posix_platform_prune,
    .links_stop = posix_platform_links_stop,
    .links_sleep = posix_platform_links_sleep,
    .started = posix_platform_started,
    .prepare_app = posix_platform_prepare_app,
    .background = posix_platform_background,
    .lock = posix_platform_lock,
    .unlock = posix_platform_unlock,
    .choose_folder = posix_platform_choose_folder,
    .service_request = posix_platform_service_request,
    .copy_tree = posix_platform_copy_tree,
    .remove_tree = posix_platform_remove_tree,
    .tree_has_links = posix_platform_tree_has_links,
    .move = posix_platform_move,
    .is_directory = posix_platform_is_directory,
    .absolute_folder = posix_platform_absolute_folder,
    .last_component = posix_platform_last_component,
    .transfer_directory = posix_platform_transfer_directory,
    .archive = posix_platform_archive,
    .extract = posix_platform_extract,
    .file_size = posix_platform_file_size,
    .read_at = posix_platform_read_at,
    .write_at = posix_platform_write_at,
    .imports_folder = posix_platform_imports_folder,
    .expand_path = posix_platform_expand_path,
    .wall_milliseconds = posix_platform_wall_milliseconds,
    .sleep = posix_platform_sleep,
    .runtime_description = posix_platform_runtime_description,
};

static const ContainerPlatform *posix_platform(void) {
    return &posix_platform_value;
}
