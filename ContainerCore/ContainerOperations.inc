// The container operations that Outer Shell's views ask for, once for every
// platform: creating, configuring, rebuilding, starting and stopping, deleting,
// duplicating, moving between runtimes, mounting folders, sharing and importing,
// and controlling apps. A platform describes itself with a ContainerPlatform:
// its runtimes, where it records containers and their state, how it runs work in
// the background, and what only it can do. Discovery, runtime selection, relays,
// image storage, and the platform's own threading stay with the platform.
#include <stdarg.h>

enum {
    CONTAINER_RECORD_OWNS_RUNTIME = 0x01,
    CONTAINER_RECORD_OWNS_BUILD_CONTEXT = 0x04,
    CONTAINER_RECORD_SELF_MODIFYING = 0x08,
    CONTAINER_RECORD_MANAGED = 0x0d,
    CONTAINER_REQUEST_MESSAGE = 35,
    CONTAINER_RESPONSE_MESSAGE = 109,
    CONTAINER_LOG_LIMIT = 64 * 1024,
    CONTAINER_MINIMUM_MEMORY_IN_MB = 128,
};

// The operations of a container request, by their code in the request.
static const char *const container_operation_names[] = {
    "list", "checkRuntimes", "containerStorage", "cleanContainerStorage", "cleanContainerBuildCache",
    "create", "duplicate", "changeRuntime", "rename", "start", "stop", "restart", "delete",
    "mountFolder", "unmountFolder", "chooseFolder", "updateDockerfile", "updateContainerConfiguration",
    "updateResources", "rebuild", "startApp", "stopApp", "restartApp", "appLogs", "publishSocket",
    "prepareShare", "beginImport", "cancelImport", "finishImport", "supportImage", "configure",
};

// Why a request failed. Messages are shown to people as they are.
typedef struct {
    StringBuilder text;
} ContainerError;

static bool container_fail(ContainerError *error, const char *format, ...) {
    if (!error || error->text.length) return false;
    char message[2048];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    sb_append(&error->text, message);
    return false;
}

static bool container_fail_text(ContainerError *error, const char *text, size_t length) {
    if (!error || error->text.length) return false;
    while (length && isspace((unsigned char)text[length - 1])) length--;
    while (length && isspace((unsigned char)*text)) { text++; length--; }
    if (!length) return container_fail(error, "The container operation failed.");
    sb_append_n(&error->text, text, length);
    return false;
}

// What the registry records about a container.
typedef struct {
    char id[37];
    // The runtime, such as docker.
    char *provider_id;
    char *name, *runtime_name;
    // A folder the user chose for the Dockerfile, or an empty string for Outer Shell's own.
    char *build_context;
    uint64_t created_ms;
    unsigned cpus, memory_mb;
    uint32_t flags;
} ContainerRecord;

static void container_record_free(ContainerRecord *record) {
    free(record->provider_id);
    free(record->name);
    free(record->runtime_name);
    free(record->build_context);
    *record = (ContainerRecord){0};
}

static void container_records_free(ContainerRecord *records, size_t count) {
    for (size_t i = 0; i < count; i++) container_record_free(&records[i]);
    free(records);
}

static bool container_owns(const ContainerRecord *record) {
    return record->flags & CONTAINER_RECORD_OWNS_RUNTIME;
}

// How many CPUs and how much memory a runtime gives containers.
typedef struct {
    bool known;
    unsigned default_cpus, max_cpus, default_memory_mb, max_memory_mb;
} ContainerLimits;

// What a platform provides to the container operations. Paths are in the
// platform's own syntax. Errors are set with container_fail.
typedef struct ContainerPlatform ContainerPlatform;
struct ContainerPlatform {
    void *context;
    // What people call this machine in messages: server, or computer.
    const char *place;
    // The runtimes, in order of preference, by provider ID.
    const char *const *runtimes;
    size_t runtime_count;
    // The name people know a runtime by, such as Docker.
    const char *(*runtime_name)(void *context, const char *provider);
    // Whether a runtime can run containers now; otherwise sets why.
    bool (*runtime_ready)(void *context, const char *provider, bool recheck, ContainerError *error);
    ContainerLimits (*runtime_limits)(void *context, const char *provider);
    // Whether a runtime changes the resources of a running container.
    bool (*live_resources)(void *context, const char *provider);
    // A ContainerHost for a runtime and one container or none. A host for a build
    // reports the build's output with container_build_output.
    bool (*host)(void *context, const char *provider, const char *id, bool build, ContainerHost *host);
    void (*host_free)(void *context, ContainerHost *host);

    // The containers the registry records for this platform's runtimes, oldest first.
    bool (*records)(void *context, ContainerRecord **records, size_t *count, ContainerError *error);
    bool (*save_record)(void *context, const ContainerRecord *record, ContainerError *error);
    bool (*remove_record)(void *context, const char *id, ContainerError *error);
    void (*remove_configuration)(void *context, const char *id);
    // The name of a new container's first runtime container, and its image.
    void (*runtime_container_name)(void *context, const char *id, char name[80]);
    void (*image_name)(void *context, const char *id, char image[100]);
    // The container's own folder, created when asked.
    char *(*container_directory)(void *context, const char *id, bool create);
    // The folder with a container's Dockerfile, created when it is Outer Shell's own.
    char *(*build_context)(void *context, const ContainerRecord *record, bool create);
    // What requests record about a container between them: transientState,
    // lastError, buildProgress, cachedApps, and the platform's own. A NULL value
    // removes a key, and a NULL key the container's state.
    OrwvValue *(*state)(void *context, const char *id);
    void (*set_state)(void *context, const char *id, const char *key, OrwvValue *value);
    // running, stopped, absent, or unavailable.
    const char *(*runtime_state)(void *context, const ContainerRecord *record);
    // Removes a container's image from a runtime unless something else uses it.
    bool (*remove_image)(void *context, const ContainerRecord *record, const char *provider, ContainerError *error);
    // Optional. Frees a runtime's storage after images were removed or replaced.
    void (*prune)(void *context, const char *provider);

    // Closes the relays and watcher of a container.
    void (*links_stop)(void *context, const char *id);
    // Optional. The container stopped: its relays keep listening, and start it
    // when a client connects. Without it, links_stop.
    void (*links_sleep)(void *context, const char *id);
    // A container started: tells it its apps' addresses.
    void (*started)(void *context, const ContainerRecord *record);
    // Optional. Before an app starts.
    void (*prepare_app)(void *context, const ContainerRecord *record, const char *service);
    // Optional. Containers changed, for views that show them.
    void (*changed)(void *context);
    // Optional. A container was deleted: forgets what the platform published for it.
    void (*forgotten)(void *context, const char *id);
    // Runs work in the background, keeping the platform running until it finishes.
    bool (*background)(void *context, void (*work)(void *argument), void *argument);
    // A lock around changes to containers and the runtimes' storage. The
    // operations never take it while they hold it.
    void (*lock)(void *context);
    void (*unlock)(void *context);
    // Optional. The folder the person chose in a native picker, or NULL.
    char *(*choose_folder)(void *context);
    // Sends a request to the service manager of Outer Shell's support in a container.
    bool (*service_request)(void *context, const ContainerRecord *record, uint16_t route, const char *query, const char *body,
                            size_t body_length, uint32_t *status, StringBuilder *response, ContainerError *error);

    // Files, for duplicating, sharing, and importing.
    bool (*copy_tree)(void *context, const char *source, const char *destination, ContainerError *error);
    bool (*remove_tree)(void *context, const char *path);
    bool (*tree_has_links)(void *context, const char *path);
    bool (*move)(void *context, const char *source, const char *destination);
    bool (*is_directory)(void *context, const char *path);
    // Whether a path is absolute and not a root.
    bool (*absolute_folder)(void *context, const char *path);
    // The last component of a path, which is not freed.
    const char *(*last_component)(void *context, const char *path);
    // A folder for a transfer, created when asked.
    char *(*transfer_directory)(void *context, const char *transfer, bool create);
    // Writes a gzipped tar archive of NAMES in ROOT.
    bool (*archive)(void *context, const char *archive, const char *root, const char *const *names, ContainerError *error);
    // Unpacks a gzipped tar archive that holds only files and folders, all inside DESTINATION.
    bool (*extract)(void *context, const char *archive, const char *destination, ContainerError *error);
    int64_t (*file_size)(void *context, const char *path);
    // Reads up to LENGTH bytes at OFFSET, or appends at OFFSET, of a regular file.
    bool (*read_at)(void *context, const char *path, uint64_t offset, size_t length, StringBuilder *data, uint64_t *size);
    bool (*write_at)(void *context, const char *path, uint64_t offset, const void *data, size_t length, uint64_t *size);
    // Where imported folders go when the person chooses none, with a final separator.
    char *(*imports_folder)(void *context);
    // The path a person typed, with ~ expanded.
    char *(*expand_path)(void *context, const char *path);
    uint64_t (*wall_milliseconds)(void *context);
    void (*sleep)(void *context, unsigned milliseconds);
    // The runtime part of a container's snapshot, for an image based on BASE_IMAGE.
    OrwvValue *(*runtime_description)(void *context, const char *provider, const char *base_image);
};

static const char *container_platform_runtime(const ContainerPlatform *platform, const char *provider) {
    for (size_t i = 0; provider && i < platform->runtime_count; i++)
        if (!strcmp(platform->runtimes[i], provider)) return platform->runtimes[i];
    return NULL;
}

static bool container_platform_host(const ContainerPlatform *platform, const char *provider, const char *id, bool build,
                                    ContainerHost *host) {
    *host = (ContainerHost){0};
    return platform->host(platform->context, provider, id, build, host);
}

static void container_platform_host_free(const ContainerPlatform *platform, ContainerHost *host) {
    platform->host_free(platform->context, host);
}

static bool container_record(const ContainerPlatform *platform, const char *id, ContainerRecord *record, ContainerError *error) {
    ContainerRecord *records = NULL;
    size_t count = 0;
    if (!container_uuid(id)) return container_fail(error, "The container identifier is invalid.");
    if (!platform->records(platform->context, &records, &count, error)) return false;
    bool found = false;
    for (size_t i = 0; i < count; i++)
        if (!found && !strcmp(records[i].id, id)) {
            *record = records[i];
            records[i] = (ContainerRecord){0};
            found = true;
        }
    container_records_free(records, count);
    return found || container_fail(error, "The selected container no longer exists.");
}

static bool container_require_managed(const ContainerRecord *record, ContainerError *error) {
    return container_owns(record) ||
           container_fail(error, "This container is managed outside Outer Shell. Its Dockerfile and runtime cannot be changed here.");
}

static void container_links_sleep(const ContainerPlatform *platform, const char *id) {
    if (platform->links_sleep) platform->links_sleep(platform->context, id);
    else platform->links_stop(platform->context, id);
}

static const char *container_record_name(const ContainerPlatform *platform, const ContainerRecord *record, char name[80]) {
    if (record->runtime_name && record->runtime_name[0]) return record->runtime_name;
    platform->runtime_container_name(platform->context, record->id, name);
    return name;
}

static void container_set_state(const ContainerPlatform *platform, const char *id, const char *key, OrwvValue *value) {
    platform->set_state(platform->context, id, key, value);
}

static bool container_busy(const ContainerPlatform *platform, const char *id) {
    OrwvValue *state = platform->state(platform->context, id);
    char *transient = container_string(state, "transientState");
    bool busy = transient && transient[0];
    free(transient);
    orwv_free(state);
    return busy;
}

static void container_changed(const ContainerPlatform *platform) {
    if (platform->changed) platform->changed(platform->context);
}

static unsigned container_runnable_cpus(const ContainerPlatform *platform, const char *provider, unsigned cpus);
static unsigned container_runnable_memory(const ContainerPlatform *platform, const char *provider, unsigned memory);

// What a container is: its folders, image, resources and runtime container, for
// the core's builds. STATE is the runtime's, where a restarting container runs.
// Free with container_subject_free.
static ContainerSubject container_subject(const ContainerPlatform *platform, const ContainerRecord *record, const char *state,
                                          char image[100]) {
    char name[80];
    platform->image_name(platform->context, record->id, image);
    bool absent = state && !strcmp(state, "absent");
    char *runtime_id = container_copy_text(absent ? "" : container_record_name(platform, record, name));
    return (ContainerSubject){
        .id = record->id,
        .directory = platform->container_directory(platform->context, record->id, true),
        .build_context = platform->build_context(platform->context, record, true),
        .external_build_context = record->build_context && record->build_context[0],
        .mount_project = record->flags & CONTAINER_RECORD_SELF_MODIFYING,
        .cpus = container_runnable_cpus(platform, record->provider_id, record->cpus),
        .memory_mb = container_runnable_memory(platform, record->provider_id, record->memory_mb),
        .image = image,
        .runtime_id = runtime_id ? runtime_id : "",
        .running = state && !strcmp(state, "running"),
    };
}

static void container_subject_free(ContainerSubject *subject) {
    free((char *)subject->directory);
    free((char *)subject->build_context);
    if (subject->runtime_id && subject->runtime_id[0]) free((char *)subject->runtime_id);
    *subject = (ContainerSubject){0};
}

// The CPUs and memory a runtime can give, at most what was asked.
static unsigned container_runnable_cpus(const ContainerPlatform *platform, const char *provider, unsigned cpus) {
    ContainerLimits limits = platform->runtime_limits(platform->context, provider);
    if (!cpus) cpus = limits.default_cpus;
    return limits.known && cpus > limits.max_cpus ? limits.max_cpus : cpus;
}

static unsigned container_runnable_memory(const ContainerPlatform *platform, const char *provider, unsigned memory) {
    ContainerLimits limits = platform->runtime_limits(platform->context, provider);
    if (!memory) memory = limits.default_memory_mb;
    if (memory < CONTAINER_MINIMUM_MEMORY_IN_MB) memory = CONTAINER_MINIMUM_MEMORY_IN_MB;
    return limits.known && memory > limits.max_memory_mb ? limits.max_memory_mb : memory;
}

// A build step that BuildKit's plain progress names, such as "#7 [2/5] RUN make":
// its position, its instruction, and the lines of the Dockerfile it came from.
typedef struct {
    unsigned current, total, first_line, last_line;
    char instruction[512];
} ContainerBuildStep;

static OrwvValue *container_build_progress(const char *phase, const char *detail, const char *log, size_t log_length,
                                           const ContainerBuildStep *step) {
    OrwvValue *progress = orwv_dictionary();
    container_set_text(progress, "phase", phase);
    container_set_text(progress, "detail", detail);
    if (step && step->instruction[0]) {
        container_set_text(progress, "instruction", step->instruction);
        container_set_number(progress, "currentStep", step->current);
        container_set_number(progress, "totalSteps", step->total);
        if (step->first_line) {
            container_set_number(progress, "sourceStartLine", step->first_line);
            container_set_number(progress, "sourceEndLine", step->last_line);
        }
    }
    if (log && log_length > CONTAINER_LOG_LIMIT) {
        log += log_length - CONTAINER_LOG_LIMIT;
        log_length = CONTAINER_LOG_LIMIT;
    }
    container_set(progress, "log", container_text_n(log ? log : "", log ? log_length : 0));
    return progress;
}

// Text with runs of white space as single spaces, without leading or trailing space.
static void container_collapse_space(const char *text, size_t length, StringBuilder *out) {
    bool space = false;
    for (size_t i = 0; i < length; i++) {
        if (isspace((unsigned char)text[i])) { space = out->length > 0; continue; }
        if (space) sb_append(out, " ");
        space = false;
        sb_append_n(out, text + i, 1);
    }
    if (!out->data) sb_append(out, "");
}

// The last build step in BuildKit's output, if any.
static bool container_last_build_step(const StringBuilder *output, ContainerBuildStep *step) {
    for (size_t end = output->length; end > 0;) {
        size_t start = end;
        while (start && output->data[start - 1] != '\n' && output->data[start - 1] != '\r') start--;
        const char *line = output->data + start, *close = NULL, *open = NULL;
        size_t length = end - start;
        if (length && line[0] == '#') open = memchr(line, '[', length);
        for (const char *p = open; p && p + 1 < line + length && !close; p++) if (p[0] == ']' && p[1] == ' ') close = p;
        if (open && close) {
            const char *slash = NULL, *digits = close;
            while (digits > open + 1 && (isdigit((unsigned char)digits[-1]) || digits[-1] == '/')) {
                digits--;
                if (*digits == '/') slash = digits;
            }
            StringBuilder instruction = {0};
            container_collapse_space(close + 2, (size_t)(line + length - close - 2), &instruction);
            if (slash && slash > digits && slash + 1 < close && instruction.length) {
                *step = (ContainerBuildStep){.current = (unsigned)strtoul(digits, NULL, 10),
                                             .total = (unsigned)strtoul(slash + 1, NULL, 10)};
                snprintf(step->instruction, sizeof(step->instruction), "%s", instruction.data);
                free(instruction.data);
                return true;
            }
            free(instruction.data);
        }
        end = start;
        while (end && (output->data[end - 1] == '\n' || output->data[end - 1] == '\r')) end--;
    }
    return false;
}

// The lines of a Dockerfile whose instruction, continuations joined, is the step's.
static void container_locate_build_step(const char *dockerfile, ContainerBuildStep *step) {
    StringBuilder joined = {0};
    unsigned line = 1, first = 1;
    for (const char *p = dockerfile; p && *p; line++) {
        const char *end = strchr(p, '\n');
        size_t length = end ? (size_t)(end - p) : strlen(p);
        while (length && isspace((unsigned char)p[length - 1])) length--;
        bool continued = length && p[length - 1] == '\\';
        if (!joined.length) first = line;
        if (joined.length) sb_append(&joined, " ");
        sb_append_n(&joined, p, continued ? length - 1 : length);
        if (!continued) {
            StringBuilder collapsed = {0};
            container_collapse_space(joined.data ? joined.data : "", joined.length, &collapsed);
            bool match = collapsed.data && !strcmp(collapsed.data, step->instruction);
            free(collapsed.data);
            joined.length = 0;
            if (match) {
                step->first_line = first;
                step->last_line = line;
                break;
            }
        }
        p = end ? end + 1 : NULL;
    }
    free(joined.data);
}

static char *container_read_dockerfile(const ContainerPlatform *platform, const ContainerRecord *record, const ContainerHost *host) {
    char *context = platform->build_context(platform->context, record, false);
    char *path = context ? container_join(host, context, "Dockerfile") : NULL;
    char *dockerfile = path ? container_read_text(host, path) : NULL;
    free(context);
    free(path);
    return dockerfile;
}

// A build host's output so far: records the container's build progress, naming
// the build step and the Dockerfile lines it came from.
static void container_build_output(const ContainerPlatform *platform, const ContainerHost *host, const char *id,
                                   const StringBuilder *output) {
    ContainerBuildStep step = {0};
    char detail[256] = "Building the container image…";
    if (container_last_build_step(output, &step)) {
        ContainerRecord record = {0};
        ContainerError ignored = {0};
        char *dockerfile = container_record(platform, id, &record, &ignored) ? container_read_dockerfile(platform, &record, host) : NULL;
        if (dockerfile) container_locate_build_step(dockerfile, &step);
        container_record_free(&record);
        free(ignored.text.data);
        free(dockerfile);
        size_t length = strlen(step.instruction);
        snprintf(detail, sizeof(detail), "Step %u of %u: %.*s%s", step.current, step.total, length > 120 ? 117 : (int)length,
                 step.instruction, length > 120 ? "…" : "");
    }
    container_set_state(platform, id, "buildProgress", container_build_progress("building", detail, output->data, output->length, &step));
}

static OrwvValue *container_preparing_progress(const char *detail) {
    return container_build_progress("preparing", detail, "", 0, NULL);
}

// Removes the image a container left in the runtime it moved from.
static void container_remove_previous_image(const ContainerPlatform *platform, const ContainerRecord *record, const char *provider) {
    ContainerError error = {0};
    platform->remove_image(platform->context, record, provider, &error);
    if (error.text.length) fprintf(stderr, "Could not remove the previous image of %s: %s\n", record->id, error.text.data);
    free(error.text.data);
}

static void container_prune(const ContainerPlatform *platform, const char *provider) {
    if (platform->prune) platform->prune(platform->context, provider);
}

// Rebuilds a container, replacing its runtime container, or with a target, moves
// it to that runtime.
static void container_rebuild_now(const ContainerPlatform *platform, const char *id, const char *target) {
    platform->lock(platform->context);
    ContainerRecord record = {0};
    ContainerError error = {0};
    ContainerResult result = {0};
    bool ok = container_record(platform, id, &record, &error);
    char *previous = ok ? container_copy_text(record.provider_id) : NULL;
    if (ok) {
        char image[100];
        const char *state = platform->runtime_state(platform->context, &record);
        ContainerSubject subject = container_subject(platform, &record, state, image);
        ContainerHost host, previous_host;
        bool hosts = container_platform_host(platform, target ? target : record.provider_id, record.id, true, &host);
        bool previous_ready = container_platform_host(platform, record.provider_id, record.id, false, &previous_host);
        if (target) {
            subject.cpus = container_runnable_cpus(platform, target, record.cpus);
            subject.memory_mb = container_runnable_memory(platform, target, record.memory_mb);
            container_links_sleep(platform, record.id);
        }
        char *log = subject.directory ? container_join(&host, subject.directory, "build.log") : NULL;
        if (log && hosts) host.remove_file(host.context, log);
        ok = hosts && previous_ready && subject.directory && subject.build_context &&
             (target ? container_change_runtime(&host, &previous_host, &subject, &result)
                     : container_rebuild(&host, &subject, &result));
        if (!ok) {
            container_fail(&error, "%s", result.error ? result.error : "The container build failed.");
            StringBuilder output = {0};
            if (log && hosts && host.read_file(host.context, log, CONTAINER_FILE_LIMIT, &output) && output.length) {
                sb_append(&error.text, "\n");
                sb_append_n(&error.text, output.data, output.length);
            }
            free(output.data);
        }
        free(log);
        if (result.replaced) container_links_sleep(platform, record.id);
        if (hosts) container_platform_host_free(platform, &host);
        if (previous_ready) container_platform_host_free(platform, &previous_host);
        container_subject_free(&subject);
        if (ok && target) container_remove_previous_image(platform, &record, previous);
        container_prune(platform, previous);
        if (target && strcmp(target, previous)) container_prune(platform, target);
    }
    if (ok && result.running) {
        ContainerRecord current = {0};
        ContainerError ignored = {0};
        if (container_record(platform, id, &current, &ignored)) platform->started(platform->context, &current);
        container_record_free(&current);
        free(ignored.text.data);
    }
    container_set_state(platform, id, "transientState", NULL);
    if (ok) {
        container_set_state(platform, id, "buildProgress", NULL);
        container_set_state(platform, id, "lastError", container_text_n("", 0));
    } else {
        const char *message = error.text.data ? error.text.data : "The container build failed.";
        container_set_state(platform, id, "buildProgress",
                            container_build_progress("failed", "The container build failed.", message, strlen(message), NULL));
        container_set_state(platform, id, "lastError", container_text_n(message, strlen(message)));
    }
    container_result_free(&result);
    container_record_free(&record);
    free(previous);
    free(error.text.data);
    platform->unlock(platform->context);
    container_changed(platform);
}

// Work in the background: a rebuild, a move to another runtime, or a duplicate
// that first copies the data of its source.
typedef struct {
    const ContainerPlatform *platform;
    char id[37], source[37];
    const char *target;
} ContainerJob;

static bool container_copy_persistent_data(const ContainerPlatform *platform, const char *source_id, const char *id,
                                           ContainerError *error);

static void container_job(void *argument) {
    ContainerJob *job = argument;
    const ContainerPlatform *platform = job->platform;
    ContainerError error = {0};
    if (job->source[0] && !container_copy_persistent_data(platform, job->source, job->id, &error)) {
        const char *message = error.text.data ? error.text.data : "Could not copy the container's persistent data.";
        container_set_state(platform, job->id, "transientState", NULL);
        container_set_state(platform, job->id, "buildProgress",
                            container_build_progress("failed", "The container could not be duplicated.", message, strlen(message), NULL));
        container_set_state(platform, job->id, "lastError", container_text_n(message, strlen(message)));
        container_changed(platform);
    } else {
        container_rebuild_now(platform, job->id, job->target);
    }
    free(error.text.data);
    free(job);
}

static bool container_start_job(const ContainerPlatform *platform, const char *id, const char *source, const char *target,
                                const char *transient, ContainerError *error) {
    container_set_state(platform, id, "transientState", container_text_n(transient, strlen(transient)));
    container_set_state(platform, id, "lastError", container_text_n("", 0));
    container_set_state(platform, id, "terminalShell", NULL);
    container_set_state(platform, id, "buildProgress",
                        container_preparing_progress(target ? "Preparing the container for its new runtime…"
                                                            : "Preparing the container build…"));
    ContainerJob *job = calloc(1, sizeof(*job));
    if (job) {
        job->platform = platform;
        snprintf(job->id, sizeof(job->id), "%s", id);
        snprintf(job->source, sizeof(job->source), "%s", source ? source : "");
        job->target = target;
    }
    if (!job || !platform->background(platform->context, container_job, job)) {
        free(job);
        container_set_state(platform, id, "transientState", NULL);
        return container_fail(error, "Could not start the container build.");
    }
    return true;
}

static bool container_start_rebuild(const ContainerPlatform *platform, const char *id, ContainerError *error) {
    if (container_busy(platform, id)) return container_fail(error, "The container is already rebuilding.");
    return container_start_job(platform, id, NULL, NULL, "creating", error);
}

static bool container_integer(const OrwvValue *request, const char *key, int64_t fallback, int64_t *value) {
    const OrwvValue *item = orwv_dictionary_get(request, key);
    *value = fallback;
    return !item || (item->type == ORWV_INTEGER && orwv_get_int(item, value));
}

static bool container_requested_resources(const ContainerPlatform *platform, const char *provider, const OrwvValue *request,
                                          unsigned *cpus, unsigned *memory, ContainerError *error) {
    ContainerLimits limits = platform->runtime_limits(platform->context, provider);
    const char *name = platform->runtime_name(platform->context, provider);
    int64_t max_cpus = limits.known ? limits.max_cpus : 1024, max_memory = limits.known ? limits.max_memory_mb : 1073741824;
    int64_t requested_cpus, requested_memory;
    if (!container_integer(request, "cpus", limits.default_cpus, &requested_cpus) || requested_cpus < 1 ||
        requested_cpus > max_cpus) {
        if (!limits.known) return container_fail(error, "Choose between 1 and %lld CPUs.", (long long)max_cpus);
        return container_fail(error, "Choose between 1 and %lld CPUs. %s on this %s has %lld.", (long long)max_cpus, name,
                              platform->place, (long long)max_cpus);
    }
    if (!container_integer(request, "memoryInMB", limits.default_memory_mb, &requested_memory) ||
        requested_memory < CONTAINER_MINIMUM_MEMORY_IN_MB || requested_memory > max_memory) {
        if (!limits.known)
            return container_fail(error, "Choose between %d MB and %lld MB of memory.", CONTAINER_MINIMUM_MEMORY_IN_MB,
                                  (long long)max_memory);
        return container_fail(error, "Choose between %d MB and %lld MB of memory. %s on this %s has %lld MB.",
                              CONTAINER_MINIMUM_MEMORY_IN_MB, (long long)max_memory, name, platform->place, (long long)max_memory);
    }
    *cpus = (unsigned)requested_cpus;
    *memory = (unsigned)requested_memory;
    return true;
}

static bool container_runtime_unavailable(const ContainerPlatform *platform, ContainerError *error) {
    if (platform->runtime_count == 1)
        return container_fail(error, "Only %s is available on this %s.", platform->runtime_name(platform->context, platform->runtimes[0]),
                              platform->place);
    return container_fail(error, "This container runtime is not available on this %s.", platform->place);
}

static bool container_ready(const ContainerPlatform *platform, const char *provider, ContainerError *error) {
    return platform->runtime_ready(platform->context, provider, true, error);
}

// The runtime a request names in runtimeProviderID, or without one, the first
// that is ready.
static const char *container_requested_runtime(const ContainerPlatform *platform, const OrwvValue *request, ContainerError *error) {
    char *id = container_string(request, "runtimeProviderID");
    const char *runtime = id ? container_platform_runtime(platform, id) : NULL;
    if (id && !runtime) {
        container_runtime_unavailable(platform, error);
    } else if (!id) {
        for (size_t i = 0; !runtime && i < platform->runtime_count; i++)
            if (platform->runtime_ready(platform->context, platform->runtimes[i], false, NULL)) runtime = platform->runtimes[i];
        if (!runtime && platform->runtime_count) runtime = platform->runtimes[0];
    }
    free(id);
    return runtime;
}

// A runtime that a request names, which must be one of this platform's.
static const char *container_named_runtime(const ContainerPlatform *platform, const OrwvValue *request, ContainerError *error) {
    char *id = container_string(request, "runtimeProviderID");
    const char *runtime = container_platform_runtime(platform, id);
    if (!runtime) container_runtime_unavailable(platform, error);
    free(id);
    return runtime;
}

static char *container_trimmed(const OrwvValue *request, const char *key) {
    char *text = container_string(request, key);
    if (!text) return NULL;
    char *start = text;
    while (isspace((unsigned char)*start)) start++;
    size_t length = strlen(start);
    while (length && isspace((unsigned char)start[length - 1])) length--;
    memmove(text, start, length);
    text[length] = 0;
    return text;
}

static bool container_blank(const char *text) {
    for (const char *p = text; p && *p; p++)
        if (!isspace((unsigned char)*p)) return false;
    return true;
}

static bool container_write_dockerfile(const ContainerPlatform *platform, const ContainerRecord *record, const char *contents,
                                       ContainerError *error) {
    ContainerHost host;
    bool hosted = container_platform_host(platform, record->provider_id, record->id, false, &host);
    char *context = hosted ? platform->build_context(platform->context, record, true) : NULL;
    char *path = context ? container_join(&host, context, "Dockerfile") : NULL;
    bool ok = path && host.write_file(host.context, path, contents, strlen(contents));
    free(context);
    free(path);
    if (hosted) container_platform_host_free(platform, &host);
    return ok || container_fail(error, "The Dockerfile could not be saved.");
}

static bool container_save_configuration(const ContainerPlatform *platform, const char *provider, const char *id,
                                         const OrwvValue *configuration) {
    ContainerHost host;
    if (!container_platform_host(platform, provider, id, false, &host)) return false;
    bool ok = host.save_configuration(host.context, id, configuration);
    container_platform_host_free(platform, &host);
    return ok;
}

static OrwvValue *container_configuration_of(const ContainerPlatform *platform, const ContainerRecord *record) {
    ContainerHost host;
    if (!container_platform_host(platform, record->provider_id, record->id, false, &host)) return container_empty_configuration();
    OrwvValue *configuration = container_load_configuration(&host, record->id);
    container_platform_host_free(platform, &host);
    return configuration ? configuration : container_empty_configuration();
}

// A new record for a container that Outer Shell owns, with a new identifier.
static bool container_new_record(const ContainerPlatform *platform, const char *provider, const char *name, unsigned cpus,
                                 unsigned memory, ContainerRecord *record, ContainerError *error) {
    ContainerHost host;
    bool ok = container_platform_host(platform, provider, NULL, false, &host);
    ok = ok && host.new_identifier(host.context, record->id);
    if (ok) container_platform_host_free(platform, &host);
    if (!ok) return container_fail(error, "Could not create a container identifier.");
    char runtime_name[80];
    platform->runtime_container_name(platform->context, record->id, runtime_name);
    record->provider_id = container_copy_text(provider);
    record->name = container_copy_text(name && name[0] ? name : "Container");
    record->runtime_name = container_copy_text(runtime_name);
    record->build_context = container_copy_text("");
    record->created_ms = platform->wall_milliseconds(platform->context);
    record->cpus = cpus;
    record->memory_mb = memory;
    record->flags = CONTAINER_RECORD_MANAGED;
    return (record->provider_id && record->name && record->runtime_name && record->build_context) ||
           container_fail(error, "Out of memory.");
}

static bool container_operation_create(const ContainerPlatform *platform, const OrwvValue *request, ContainerError *error) {
    OrwvValue *configuration = container_empty_configuration();
    const char *settings[] = {"networkMode", "useInit", "restartPolicy"};
    for (size_t i = 0; i < 3; i++)
        if (orwv_dictionary_get(request, settings[i]))
            container_set(configuration, settings[i], container_copy(orwv_dictionary_get(request, settings[i])));
    ContainerSettings parsed;
    const char *invalid = container_settings(configuration, &parsed);
    char *name = container_trimmed(request, "name"), *base = container_string(request, "baseImage");
    const OrwvValue *initial = orwv_dictionary_get(request, "dockerfile");
    char *dockerfile = initial ? orwv_copy_string(initial) : NULL;
    unsigned cpus = 0, memory = 0;
    ContainerRecord record = {0};
    const char *runtime = container_requested_runtime(platform, request, error);
    bool ok = runtime && (!invalid || container_fail(error, "%s", invalid));
    if (ok) {
        ContainerHost host;
        ok = container_platform_host(platform, runtime, NULL, false, &host) || container_fail(error, "The container runtime is unavailable.");
        invalid = ok ? container_settings_unsupported(&host, &parsed) : NULL;
        if (ok) container_platform_host_free(platform, &host);
        ok = ok && (!invalid || container_fail(error, "%s", invalid));
    }
    ok = ok && container_ready(platform, runtime, error);
    if (ok && initial && (!dockerfile || container_blank(dockerfile) || strlen(dockerfile) > 1000000))
        ok = container_fail(error, "Invalid initial Dockerfile.");
    char *chosen = ok ? (dockerfile ? container_copy_text(dockerfile)
                                    : container_default_dockerfile(base && base[0] ? base : container_default_base_image)) : NULL;
    if (ok && !chosen) ok = container_fail(error, "Out of memory.");
    if (ok) {
        StringBuilder problem = {0};
        char *completed = container_completed_dockerfile(chosen, false, &problem);
        if (!completed) container_fail_text(error, problem.data ? problem.data : "", problem.length);
        ok = completed != NULL;
        free(completed);
        free(problem.data);
    }
    ok = ok && container_requested_resources(platform, runtime, request, &cpus, &memory, error) &&
         container_new_record(platform, runtime, name, cpus, memory, &record, error);
    char *directory = ok ? platform->container_directory(platform->context, record.id, true) : NULL;
    ok = ok && (directory || container_fail(error, "Could not create the container's folder.")) &&
         container_write_dockerfile(platform, &record, chosen, error) &&
         (container_save_configuration(platform, runtime, record.id, configuration) ||
          container_fail(error, "Could not save the container configuration."));
    if (ok) {
        container_set_state(platform, record.id, "cachedApps", orwv_array());
        ok = platform->save_record(platform->context, &record, error);
    }
    if (!ok && directory) platform->remove_tree(platform->context, directory);
    if (ok) {
        container_set_state(platform, record.id, "transientState", container_text_n("creating", 8));
        container_set_state(platform, record.id, "buildProgress", container_preparing_progress("Preparing the container…"));
        ok = container_start_job(platform, record.id, NULL, NULL, "creating", error);
    }
    container_record_free(&record);
    orwv_free(configuration);
    free(name); free(base); free(dockerfile); free(chosen); free(directory);
    return ok;
}

static bool container_operation_rename(const ContainerPlatform *platform, const ContainerRecord *record, const OrwvValue *request,
                                       ContainerError *error) {
    char *name = container_trimmed(request, "name");
    bool ok = (name && name[0] && strlen(name) <= 200 && !strpbrk(name, "\r\n\t")) ||
              container_fail(error, "Enter a name of at most 200 characters, on one line.");
    ContainerRecord changed = *record;
    changed.name = name;
    ok = ok && platform->save_record(platform->context, &changed, error);
    free(name);
    return ok;
}

static void container_remove_runtime_container(const ContainerPlatform *platform, const ContainerRecord *record) {
    char name[80];
    ContainerHost host;
    platform->links_stop(platform->context, record->id);
    if (!container_platform_host(platform, record->provider_id, record->id, false, &host)) return;
    const char *stop[] = {"stop", "--time", container_stop_timeout, container_record_name(platform, record, name), NULL};
    const char *remove[] = {host.remove_verb, "--force", container_record_name(platform, record, name), NULL};
    if (host.supports_stop_timeout) container_run(&host, stop, NULL);
    else container_command(&host, "stop", NULL, container_record_name(platform, record, name));
    container_run(&host, remove, NULL);
    container_platform_host_free(platform, &host);
}

static bool container_operation_delete(const ContainerPlatform *platform, const ContainerRecord *record, ContainerError *error) {
    platform->lock(platform->context);
    bool ok = true;
    if (container_owns(record)) {
        container_remove_runtime_container(platform, record);
        // Apple container can list a container for a moment after deleting it,
        // which would keep its image in use.
        for (int i = 0; i < 20 && strcmp(platform->runtime_state(platform->context, record), "absent"); i++)
            platform->sleep(platform->context, 500);
        OrwvValue *configuration = container_configuration_of(platform, record);
        ContainerHost host;
        ok = container_platform_host(platform, record->provider_id, record->id, false, &host);
        ok = ok && (container_volumes_remove(&host, record->id, configuration) ||
                    container_fail(error, "Could not remove the container's volumes."));
        if (host.context) container_platform_host_free(platform, &host);
        orwv_free(configuration);
        ok = ok && platform->remove_image(platform->context, record, record->provider_id, error);
        if (ok) container_prune(platform, record->provider_id);
        if (ok) {
            platform->remove_configuration(platform->context, record->id);
            char *directory = platform->container_directory(platform->context, record->id, false);
            if (directory) platform->remove_tree(platform->context, directory);
            free(directory);
        }
    } else {
        platform->links_stop(platform->context, record->id);
    }
    ok = ok && platform->remove_record(platform->context, record->id, error);
    if (ok) container_set_state(platform, record->id, NULL, NULL);
    if (ok && platform->forgotten) platform->forgotten(platform->context, record->id);
    platform->unlock(platform->context);
    return ok;
}

static bool container_operation_update_dockerfile(const ContainerPlatform *platform, const ContainerRecord *record,
                                                  const OrwvValue *request, ContainerError *error) {
    char *contents = container_string(request, "dockerfile");
    bool ok = container_require_managed(record, error) &&
              ((contents && !container_blank(contents) && strlen(contents) <= 1000000) ||
               container_fail(error, "The Dockerfile cannot be empty.")) &&
              container_write_dockerfile(platform, record, contents, error);
    free(contents);
    return ok;
}

static bool container_operation_configure(const ContainerPlatform *platform, const ContainerRecord *record,
                                          const OrwvValue *request, bool replace, ContainerError *error) {
    if (!container_require_managed(record, error)) return false;
    OrwvValue *configuration = container_configuration_of(platform, record);
    ContainerHost host;
    bool ok = container_platform_host(platform, record->provider_id, record->id, false, &host) ||
              container_fail(error, "The container runtime is unavailable.");
    const char *invalid = ok ? (replace ? container_update_configuration(&host, configuration, request)
                                        : container_configure(&host, configuration, request)) : NULL;
    ok = ok && (!invalid || container_fail(error, "%s", invalid));
    ok = ok && (host.save_configuration(host.context, record->id, configuration) ||
                container_fail(error, "The container configuration could not be saved."));
    if (host.context) container_platform_host_free(platform, &host);
    orwv_free(configuration);
    return ok;
}

static bool container_operation_update_resources(const ContainerPlatform *platform, const ContainerRecord *record,
                                                 const OrwvValue *request, OrwvValue *result, ContainerError *error) {
    unsigned cpus = 0, memory = 0;
    if (!container_require_managed(record, error) ||
        !container_requested_resources(platform, record->provider_id, request, &cpus, &memory, error))
        return false;
    ContainerRecord changed = *record;
    changed.cpus = cpus;
    changed.memory_mb = memory;
    if (!platform->save_record(platform->context, &changed, error)) return false;
    if (!platform->live_resources(platform->context, record->provider_id) ||
        !strcmp(platform->runtime_state(platform->context, record), "absent")) {
        container_set_flag(result, "resourcesApplied", false);
        return true;
    }
    unsigned applied_cpus = container_runnable_cpus(platform, record->provider_id, cpus);
    unsigned applied_memory = container_runnable_memory(platform, record->provider_id, memory);
    char cpu_text[16], memory_text[24], swap_text[24], name[80];
    snprintf(cpu_text, sizeof(cpu_text), "%u", applied_cpus);
    snprintf(memory_text, sizeof(memory_text), "%um", applied_memory);
    snprintf(swap_text, sizeof(swap_text), "%um", applied_memory * 2);
    const char *update[] = {"update", "--cpus", cpu_text, "--memory", memory_text, "--memory-swap", swap_text,
                            container_record_name(platform, record, name), NULL};
    ContainerHost host;
    StringBuilder output = {0};
    bool hosted = container_platform_host(platform, record->provider_id, record->id, false, &host);
    bool applied = hosted && container_run(&host, update, &output);
    container_set_flag(result, "resourcesApplied", applied);
    if (!applied) {
        size_t start = 0, end = output.length;
        while (start < end && isspace((unsigned char)output.data[start])) start++;
        while (end > start && isspace((unsigned char)output.data[end - 1])) end--;
        if (end - start > 400) end = start + 400;
        container_set(result, "resourcesDetail", container_text_n(output.data ? output.data + start : "", end - start));
    } else {
        OrwvValue *configuration = container_load_configuration(&host, record->id);
        OrwvValue *realized = configuration ? (OrwvValue *)orwv_dictionary_get(configuration, "realized") : NULL;
        if (realized && realized->type == ORWV_DICTIONARY) {
            container_set_number(realized, "cpus", applied_cpus);
            container_set_number(realized, "memoryInMB", applied_memory);
            host.save_configuration(host.context, record->id, configuration);
        }
        orwv_free(configuration);
    }
    if (hosted) container_platform_host_free(platform, &host);
    free(output.data);
    return true;
}

static bool container_operation_rebuild(const ContainerPlatform *platform, const ContainerRecord *record, ContainerError *error) {
    return container_require_managed(record, error) && container_start_rebuild(platform, record->id, error);
}

static bool container_operation_start(const ContainerPlatform *platform, const ContainerRecord *record, const char *verb,
                                      ContainerError *error) {
    const char *state = platform->runtime_state(platform->context, record);
    if (!strcmp(state, "absent")) {
        if (!container_owns(record))
            return container_fail(error, "The attached container is not currently available. Outer Shell will reconnect when "
                                         "its runtime reappears.");
        return container_operation_rebuild(platform, record, error);
    }
    char name[80];
    ContainerHost host;
    if (!container_platform_host(platform, record->provider_id, record->id, false, &host))
        return container_fail(error, "The container runtime is unavailable.");
    const char *arguments[] = {verb, container_record_name(platform, record, name), NULL};
    StringBuilder output = {0}, detail = {0};
    bool ok = container_run(&host, arguments, &output) ||
              container_fail_text(error, output.data ? output.data : "", output.length);
    if (ok && !strcmp(verb, "restart")) container_links_sleep(platform, record->id);
    if (ok && host.check_started && !host.check_started(host.context, container_record_name(platform, record, name), &detail))
        ok = container_fail_text(error, detail.data ? detail.data : "", detail.length);
    container_platform_host_free(platform, &host);
    free(output.data);
    free(detail.data);
    if (ok) platform->started(platform->context, record);
    return ok;
}

static bool container_operation_stop(const ContainerPlatform *platform, const ContainerRecord *record, ContainerError *error) {
    char name[80];
    ContainerHost host;
    if (!container_platform_host(platform, record->provider_id, record->id, false, &host))
        return container_fail(error, "The container runtime is unavailable.");
    const char *stop[] = {"stop", "--time", container_stop_timeout, container_record_name(platform, record, name), NULL};
    const char *plain[] = {"stop", container_record_name(platform, record, name), NULL};
    StringBuilder output = {0};
    bool ok = container_run(&host, host.supports_stop_timeout ? stop : plain, &output) ||
              container_fail_text(error, output.data ? output.data : "", output.length);
    container_links_sleep(platform, record->id);
    container_platform_host_free(platform, &host);
    free(output.data);
    return ok;
}

static bool container_operation_support_image(const ContainerPlatform *platform, const OrwvValue *request, OrwvValue *result,
                                              ContainerError *error) {
    const char *runtime = container_named_runtime(platform, request, error);
    if (!runtime || !container_ready(platform, runtime, error)) return false;
    platform->lock(platform->context);
    ContainerHost host;
    StringBuilder log = {0};
    bool built = false;
    bool ok = container_platform_host(platform, runtime, NULL, false, &host) || container_fail(error, "The container runtime is unavailable.");
    if (ok) {
        ok = container_ensure_support(&host, &built, &log) ||
             container_fail_text(error, log.data ? log.data : "", log.length);
        container_platform_host_free(platform, &host);
    }
    if (ok) container_set_flag(result, "built", built);
    free(log.data);
    if (built) container_prune(platform, runtime);
    platform->unlock(platform->context);
    return ok;
}

// Copies the data of a container's persistent data items into another
// container's pending volume archives, which its creation restores. The source
// stops while its data is copied, and starts again if it ran.
static bool container_copy_persistent_data(const ContainerPlatform *platform, const char *source_id, const char *id,
                                           ContainerError *error) {
    platform->lock(platform->context);
    ContainerRecord source = {0};
    bool ok = container_record(platform, source_id, &source, error);
    bool running = ok && !strcmp(platform->runtime_state(platform->context, &source), "running");
    ContainerHost host = {0};
    ok = ok && container_platform_host(platform, source.provider_id, source_id, false, &host);
    char name[80];
    if (ok && running) {
        ok = container_command(&host, "stop", NULL, container_record_name(platform, &source, name)) ||
             container_fail(error, "Could not stop the source container to copy its data.");
        container_links_sleep(platform, source.id);
    }
    ContainerRecord target = {.provider_id = source.provider_id};
    snprintf(target.id, sizeof(target.id), "%s", id);
    OrwvValue *configuration = ok ? container_configuration_of(platform, &target) : NULL;
    const OrwvValue *items = orwv_dictionary_get(configuration, "persistentData");
    char *source_directory = platform->container_directory(platform->context, source_id, false);
    char *directory = platform->container_directory(platform->context, id, true);
    char *archives = directory && host.context ? container_join(&host, directory, "Volume Archives") : NULL;
    for (size_t i = 0; ok && i < orwv_count(items); i++) {
        if (!container_declared(orwv_array_at(items, i))) continue;
        char *item = container_string(orwv_array_at(items, i), "id");
        container_lowercase(item);
        ok = item && source_directory && archives &&
             (container_volume_transfer(&host, source_id, source_directory, item, archives, false) ||
              container_fail(error, "Could not copy the container's persistent data."));
        free(item);
    }
    if (running && !container_command(&host, "start", NULL, container_record_name(platform, &source, name)) && ok)
        ok = container_fail(error, "The source container's data was copied, but it could not start again.");
    if (host.context) container_platform_host_free(platform, &host);
    free(source_directory); free(directory); free(archives);
    orwv_free(configuration);
    container_record_free(&source);
    platform->unlock(platform->context);
    return ok;
}

// A new container that Outer Shell owns, from a copy of another's definition,
// configuration, and persistent data, with the runtime the request names.
static bool container_operation_duplicate(const ContainerPlatform *platform, const ContainerRecord *source,
                                          const OrwvValue *request, ContainerError *error) {
    const char *runtime = container_require_managed(source, error) ? container_named_runtime(platform, request, error) : NULL;
    if (!runtime || !container_ready(platform, runtime, error)) return false;
    char *requested = container_trimmed(request, "name");
    StringBuilder name = {0};
    if (requested && requested[0]) {
        sb_append(&name, requested);
    } else {
        sb_append(&name, source->name);
        sb_append(&name, " (");
        sb_append(&name, platform->runtime_name(platform->context, runtime));
        sb_append(&name, ")");
    }
    free(requested);
    ContainerRecord record = {0};
    bool ok = name.data && container_new_record(platform, runtime, name.data, container_runnable_cpus(platform, runtime, source->cpus),
                                                container_runnable_memory(platform, runtime, source->memory_mb), &record, error);
    char *directory = ok ? platform->container_directory(platform->context, record.id, true) : NULL;
    char *from = platform->build_context(platform->context, source, false);
    char *to = ok ? platform->build_context(platform->context, &record, false) : NULL;
    ok = ok && directory && from && to && platform->copy_tree(platform->context, from, to, error);
    OrwvValue *configuration = ok ? container_configuration_of(platform, source) : NULL;
    if (configuration) orwv_dictionary_remove(configuration, "realized");
    ok = ok && (container_save_configuration(platform, runtime, record.id, configuration) ||
                container_fail(error, "Could not save the container configuration."));
    bool saved = false;
    if (ok) {
        container_set_state(platform, record.id, "cachedApps", orwv_array());
        ok = saved = platform->save_record(platform->context, &record, error);
    }
    ok = ok && container_start_job(platform, record.id, source->id, NULL, "creating", error);
    if (!saved && directory) platform->remove_tree(platform->context, directory);
    orwv_free(configuration);
    free(directory); free(from); free(to); free(name.data);
    container_record_free(&record);
    return ok;
}

// Moves a container that Outer Shell owns to the runtime the request names.
static bool container_operation_change_runtime(const ContainerPlatform *platform, const ContainerRecord *record,
                                               const OrwvValue *request, ContainerError *error) {
    const char *runtime = container_require_managed(record, error) ? container_named_runtime(platform, request, error) : NULL;
    if (!runtime) return false;
    if (!strcmp(runtime, record->provider_id)) return true;
    if (container_busy(platform, record->id)) return container_fail(error, "The container is already rebuilding.");
    return container_ready(platform, runtime, error) && container_start_job(platform, record->id, NULL, runtime, "rebuilding", error);
}

// A folder name for a mount: the name's letters and digits, lowercase and joined
// by hyphens, numbered if another mount uses it.
static char *container_mount_component(const char *name, const OrwvValue *mounts) {
    StringBuilder base = {0};
    bool separator = false;
    for (const char *p = name; *p; p++) {
        if (isalnum((unsigned char)*p)) {
            if (separator && base.length) sb_append(&base, "-");
            char c = (char)tolower((unsigned char)*p);
            sb_append_n(&base, &c, 1);
            separator = false;
        } else {
            separator = true;
        }
    }
    if (!base.length) sb_append(&base, "folder");
    for (unsigned suffix = 1; base.data; suffix++) {
        char candidate[512];
        if (suffix == 1) snprintf(candidate, sizeof(candidate), "%s", base.data);
        else snprintf(candidate, sizeof(candidate), "%s-%u", base.data, suffix);
        bool used = false;
        for (size_t i = 0; !used && i < orwv_count(mounts); i++) {
            char *guest = container_string(orwv_array_at(mounts, i), "guestPath");
            const char *last = guest ? strrchr(guest, '/') : NULL;
            used = last && !strcmp(last + 1, candidate);
            free(guest);
        }
        if (!used) {
            free(base.data);
            return container_copy_text(candidate);
        }
    }
    free(base.data);
    return NULL;
}

static bool container_operation_choose_folder(const ContainerPlatform *platform, OrwvValue *result, ContainerError *error) {
    if (!platform->choose_folder) return container_fail(error, "This server cannot show a folder picker. Enter the folder's path instead.");
    char *path = platform->choose_folder(platform->context);
    container_set_text(result, "selectedFolderPath", path ? path : "");
    free(path);
    return true;
}

// Adds a host folder to a container's mounts, at /workspaces/mounts/<name>. The
// container uses it once it is rebuilt.
static bool container_operation_mount_folder(const ContainerPlatform *platform, const ContainerRecord *record,
                                             const OrwvValue *request, ContainerError *error) {
    if (!container_require_managed(record, error)) return false;
    char *path = container_trimmed(request, "hostPath");
    if (!path || !path[0]) {
        free(path);
        if (!platform->choose_folder) return container_fail(error, "Enter the path of the folder to mount.");
        path = platform->choose_folder(platform->context);
        if (!path || !path[0]) { free(path); return true; }
    }
    size_t length = strlen(path);
    while (length > 1 && (path[length - 1] == '/' || path[length - 1] == '\\') && path[length - 2] != ':') path[--length] = 0;
    char *requested = container_trimmed(request, "name");
    const char *last = platform->last_component(platform->context, path);
    const char *name = requested && requested[0] ? requested : last && last[0] ? last : path;
    OrwvValue *configuration = container_configuration_of(platform, record);
    OrwvValue *mounts = container_copy_array(configuration, "mounts");
    char *component = container_mount_component(name, mounts), mount_id[37];
    ContainerHost host;
    bool hosted = container_platform_host(platform, record->provider_id, record->id, false, &host);
    bool ok = hosted || container_fail(error, "The container runtime is unavailable.");
    ok = ok && (platform->absolute_folder(platform->context, path) || container_fail(error, "Choose a folder with an absolute path."));
    ok = ok && component && (host.new_identifier(host.context, mount_id) || container_fail(error, "Could not create a mount identifier."));
    if (ok) {
        StringBuilder guest = {0};
        sb_append(&guest, "/workspaces/mounts/");
        sb_append(&guest, component);
        bool read_only = false;
        orwv_get_bool(orwv_dictionary_get(request, "readOnly"), &read_only);
        OrwvValue *mount = orwv_dictionary();
        container_set_text(mount, "id", mount_id);
        container_set_text(mount, "name", name);
        container_set_text(mount, "hostPath", path);
        container_set_text(mount, "guestPath", guest.data ? guest.data : "");
        container_set_flag(mount, "isReadOnly", read_only);
        orwv_array_append(mounts, mount);
        free(guest.data);
        const char *invalid = container_mounts_error(&host, mounts);
        ok = !invalid || container_fail(error, "%s", invalid);
    }
    if (ok) {
        container_set(configuration, "mounts", mounts);
        mounts = NULL;
        ok = host.save_configuration(host.context, record->id, configuration) ||
             container_fail(error, "The container configuration could not be saved.");
    }
    if (hosted) container_platform_host_free(platform, &host);
    orwv_free(mounts);
    orwv_free(configuration);
    free(component); free(requested); free(path);
    return ok;
}

static bool container_operation_unmount_folder(const ContainerPlatform *platform, const ContainerRecord *record,
                                               const OrwvValue *request, ContainerError *error) {
    if (!container_require_managed(record, error)) return false;
    char *mount_id = container_string(request, "mountID");
    container_lowercase(mount_id);
    bool ok = container_uuid(mount_id) || container_fail(error, "The mount identifier is invalid.");
    OrwvValue *configuration = ok ? container_configuration_of(platform, record) : NULL;
    const OrwvValue *mounts = orwv_dictionary_get(configuration, "mounts");
    OrwvValue *kept = orwv_array();
    for (size_t i = 0; ok && i < orwv_count(mounts); i++) {
        char *id = container_string(orwv_array_at(mounts, i), "id");
        container_lowercase(id);
        if (!id || strcmp(id, mount_id)) orwv_array_append(kept, container_copy(orwv_array_at(mounts, i)));
        free(id);
    }
    if (ok) {
        container_set(configuration, "mounts", kept);
        kept = NULL;
        ok = container_save_configuration(platform, record->provider_id, record->id, configuration) ||
             container_fail(error, "The container configuration could not be saved.");
    }
    orwv_free(kept);
    orwv_free(configuration);
    free(mount_id);
    return ok;
}

static void container_append_escaped(StringBuilder *text, const char *value) {
    for (const char *p = value; *p; p++) {
        char escaped[4];
        snprintf(escaped, sizeof(escaped), isalnum((unsigned char)*p) || strchr("-._~", *p) ? "%c" : "%%%02X", (unsigned char)*p);
        sb_append(text, escaped);
    }
}

static bool container_service_id_valid(const char *service) {
    if (!service || !isalnum((unsigned char)service[0]) || strlen(service) >= 256) return false;
    for (const char *p = service; *p; p++)
        if (!isalnum((unsigned char)*p) && !strchr("._-", *p)) return false;
    return true;
}

static bool container_operation_control_app(const ContainerPlatform *platform, const ContainerRecord *record,
                                            const OrwvValue *request, const char *verb, ContainerError *error) {
    char *service = container_string(request, "serviceID");
    bool ok = container_service_id_valid(service) || container_fail(error, "Invalid app identifier.");
    if (ok && strcmp(verb, "stop") && platform->prepare_app) platform->prepare_app(platform->context, record, service);
    StringBuilder form = {0}, body = {0};
    if (ok) {
        sb_append(&form, "serviceID=");
        container_append_escaped(&form, service);
        sb_append(&form, "&operation=");
        sb_append(&form, verb);
        sb_append(&form, "&scope=user");
    }
    uint32_t status = 0;
    ok = ok && platform->service_request(platform->context, record, 3, "", form.data, form.length, &status, &body, error);
    if (ok && body.length < 12) ok = container_fail(error, "The container app control response was invalid.");
    if (ok) {
        bool succeeded = read_uint32_le((const unsigned char *)body.data) & 1;
        uint32_t offset = read_uint32_le((const unsigned char *)body.data + 4), length = read_uint32_le((const unsigned char *)body.data + 8);
        bool has_message = offset <= body.length && length <= body.length - offset && length;
        if (status < 200 || status >= 300 || !succeeded) {
            if (has_message) container_fail_text(error, body.data + offset, length);
            else container_fail(error, "Could not %s the container app.", verb);
            ok = false;
        }
    }
    free(form.data); free(body.data); free(service);
    return ok;
}

static char *container_base64(const char *data, size_t length) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc((length + 2) / 3 * 4 + 1);
    if (!out) return NULL;
    size_t used = 0;
    for (size_t i = 0; i < length; i += 3) {
        uint32_t value = (uint32_t)(unsigned char)data[i] << 16;
        if (i + 1 < length) value |= (uint32_t)(unsigned char)data[i + 1] << 8;
        if (i + 2 < length) value |= (unsigned char)data[i + 2];
        out[used++] = alphabet[(value >> 18) & 63];
        out[used++] = alphabet[(value >> 12) & 63];
        out[used++] = i + 1 < length ? alphabet[(value >> 6) & 63] : '=';
        out[used++] = i + 2 < length ? alphabet[value & 63] : '=';
    }
    out[used] = 0;
    return out;
}

// An app's log, and the backends its service manager registered, which name the
// app's log files.
static bool container_operation_app_logs(const ContainerPlatform *platform, const ContainerRecord *record,
                                         const OrwvValue *request, OrwvValue *result, ContainerError *error) {
    char *service = container_string(request, "serviceID");
    const OrwvValue *index_value = orwv_dictionary_get(request, "logIndex");
    int64_t index = 0;
    bool ok = (service && service[0]) || container_fail(error, "A service ID is required.");
    if (ok && index_value && (!orwv_get_int(index_value, &index) || index_value->type != ORWV_INTEGER || index < 0))
        ok = container_fail(error, "Log index must be a nonnegative integer.");
    uint32_t status = 0;
    StringBuilder backends = {0}, log = {0}, query = {0};
    if (ok && !(platform->service_request(platform->context, record, 1, "", "", 0, &status, &backends, error) && status == 200))
        ok = container_fail(error, "Could not list the container's registered logs.");
    if (ok) {
        sb_append(&query, "serviceID=");
        container_append_escaped(&query, service);
        char tail[64];
        snprintf(tail, sizeof(tail), "&logIndex=%lld&bytes=%d", (long long)index, 512 * 1024);
        sb_append(&query, tail);
    }
    if (ok && !(platform->service_request(platform->context, record, 2, query.data, "", 0, &status, &log, error) && status == 200))
        ok = container_fail(error, "Could not read the container app log.");
    if (ok) {
        char *encoded_backends = container_base64(backends.data ? backends.data : "", backends.length);
        char *encoded_log = container_base64(log.data ? log.data : "", log.length);
        OrwvValue *value = orwv_dictionary();
        container_set_text(value, "backendsPayload", encoded_backends ? encoded_backends : "");
        container_set_text(value, "logPayload", encoded_log ? encoded_log : "");
        container_set(result, "appLog", value);
        free(encoded_backends); free(encoded_log);
    }
    free(service); free(backends.data); free(log.data); free(query.data);
    return ok;
}

// Sharing a container as a .outershell-container archive, and importing one, in
// chunks that the client sends and receives.
enum {
    CONTAINER_TRANSFER_READ = 1,
    CONTAINER_TRANSFER_APPEND = 2,
    CONTAINER_TRANSFER_HEADER = 48,
    CONTAINER_TRANSFER_RESPONSE_HEADER = 40,
    CONTAINER_TRANSFER_MAX_CHUNK = 16000000,
};

static bool container_write_value(const ContainerHost *host, const char *directory, const char *name, const OrwvValue *value) {
    StringBuilder encoded = {0};
    char *path = container_join(host, directory, name);
    bool ok = path && container_value_encode(value, &encoded) && host->write_file(host->context, path, encoded.data, encoded.length);
    free(path);
    free(encoded.data);
    return ok;
}

static OrwvValue *container_read_value(const ContainerHost *host, const char *directory, const char *name) {
    StringBuilder data = {0};
    char *path = container_join(host, directory, name);
    OrwvValue *value = path && host->read_file(host->context, path, CONTAINER_FILE_LIMIT, &data) ? container_dictionary_decode(&data) : NULL;
    free(path);
    free(data.data);
    return value;
}

static char *container_transfer_file_name(const char *name) {
    StringBuilder text = {0};
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (isalnum(*p) || *p == '-' || *p == '_' || *p >= 0x80) sb_append_n(&text, (const char *)p, 1);
        else sb_append(&text, "-");
    }
    if (!text.length) sb_append(&text, "Container");
    sb_append(&text, ".outershell-container");
    return text.data;
}

// Packs a container that Outer Shell owns into an archive that another computer
// can import: its build context and configuration, and when asked, its
// persistent data and mounted folders.
static bool container_operation_prepare_share(const ContainerPlatform *platform, const ContainerRecord *record,
                                              const OrwvValue *request, OrwvValue *result, ContainerError *error) {
    if (!container_require_managed(record, error)) return false;
    if (container_busy(platform, record->id)) return container_fail(error, "Wait for the container build to finish, then share it.");
    ContainerHost host;
    if (!container_platform_host(platform, record->provider_id, record->id, false, &host))
        return container_fail(error, "The container runtime is unavailable.");
    OrwvValue *configuration = container_configuration_of(platform, record);
    bool include_persistent = container_flag(request, "includePersistentData");
    bool include_mounts = container_flag(request, "includeMountedFolders");
    char transfer[37];
    char *root = host.new_identifier(host.context, transfer) ? platform->transfer_directory(platform->context, transfer, true) : NULL;
    char *archive = root ? container_join(&host, root, "container.outershell-container") : NULL;
    char *shared_context = root ? container_join(&host, root, "BuildContext") : NULL;
    char *context = platform->build_context(platform->context, record, false);
    char *directory = platform->container_directory(platform->context, record->id, false);
    bool ok = (archive && shared_context && context && directory) || container_fail(error, "Could not prepare the container for sharing.");
    ok = ok && platform->copy_tree(platform->context, context, shared_context, error);
    if (ok && platform->tree_has_links(platform->context, shared_context))
        ok = container_fail(error, "Linked files and folders cannot be shared.");
    OrwvValue *shared = container_copy(configuration), *items = orwv_array(), *included = orwv_array(), *omitted = orwv_array();
    const OrwvValue *all_items = orwv_dictionary_get(configuration, "persistentData");
    for (size_t i = 0; i < orwv_count(all_items); i++)
        if (container_declared(orwv_array_at(all_items, i))) orwv_array_append(items, container_copy(orwv_array_at(all_items, i)));
    container_set(shared, "persistentData", container_copy(items));
    orwv_dictionary_remove(shared, "realized");
    if (ok) {
        char *dockerfile = container_read_dockerfile(platform, record, &host), *base = dockerfile ? container_base_image(dockerfile) : NULL;
        container_set_text(shared, "baseImage", base && base[0] ? base : container_default_base_image);
        char *stale = container_join(&host, shared_context, "configuration.orwv");
        if (stale) host.remove_file(host.context, stale);
        free(stale); free(dockerfile); free(base);
        ok = container_write_value(&host, shared_context, "configuration.orwv", shared) ||
             container_fail(error, "Could not write the shared configuration.");
    }
    char *archives = root ? container_join(&host, root, "Volume Archives") : NULL;
    for (size_t i = 0; ok && include_persistent && i < orwv_count(items); i++) {
        char *item = container_string(orwv_array_at(items, i), "id");
        container_lowercase(item);
        char *pending = container_uuid(item) ? container_volume_archive(&host, directory, item) : NULL;
        StringBuilder file = {0};
        sb_append(&file, item ? item : "");
        sb_append(&file, ".tar");
        char *target = archives ? container_join(&host, archives, file.data) : NULL;
        ok = container_uuid(item) && target && host.make_directory(host.context, archives);
        if (ok && container_exists(&host, pending)) {
            ok = platform->copy_tree(platform->context, pending, target, error);
        } else if (ok) {
            ok = container_volume_transfer(&host, record->id, directory, item, archives, false) ||
                 container_fail(error, "Could not archive the container's persistent data.");
        }
        free(item); free(pending); free(file.data); free(target);
    }
    char *mounted = root ? container_join(&host, root, "Mounted Folders") : NULL;
    const OrwvValue *mounts = orwv_dictionary_get(configuration, "mounts");
    for (size_t i = 0; ok && i < orwv_count(mounts); i++) {
        const OrwvValue *mount = orwv_array_at(mounts, i);
        char *source = container_string(mount, "hostPath"), *mount_id = container_string(mount, "id");
        container_lowercase(mount_id);
        if (include_mounts && source && platform->is_directory(platform->context, source) && container_uuid(mount_id)) {
            char *target = container_join(&host, mounted, mount_id);
            ok = target && host.make_directory(host.context, mounted) && platform->copy_tree(platform->context, source, target, error);
            free(target);
            if (ok) orwv_array_append(included, container_copy(mount));
        } else {
            orwv_array_append(omitted, container_copy(mount));
        }
        free(source); free(mount_id);
    }
    ContainerLimits limits = platform->runtime_limits(platform->context, record->provider_id);
    OrwvValue *manifest = orwv_dictionary();
    container_set_number(manifest, "version", 3);
    container_set_text(manifest, "name", record->name);
    container_set_number(manifest, "cpus", record->cpus ? record->cpus : limits.default_cpus);
    container_set_number(manifest, "memoryInMB", record->memory_mb ? record->memory_mb : limits.default_memory_mb);
    container_set_text(manifest, "sourceRuntimeProviderID", record->provider_id);
    container_set_flag(manifest, "includesPersistentData", include_persistent);
    container_set(manifest, "includedMounts", container_copy(included));
    container_set(manifest, "omittedMounts", container_copy(omitted));
    ok = ok && (container_write_value(&host, root, "manifest.orwv", manifest) || container_fail(error, "Could not write the share manifest."));
    if (ok) {
        const char *names[5] = {"manifest.orwv", "BuildContext"};
        size_t count = 2;
        if (include_persistent && orwv_count(items)) names[count++] = "Volume Archives";
        if (orwv_count(included)) names[count++] = "Mounted Folders";
        names[count] = NULL;
        ok = platform->archive(platform->context, archive, root, names, error);
    }
    int64_t size = ok ? platform->file_size(platform->context, archive) : -1;
    if (ok && size >= 0) {
        char *file_name = container_transfer_file_name(record->name);
        container_set_text(result, "transferID", transfer);
        container_set_text(result, "fileName", file_name ? file_name : "Container.outershell-container");
        container_set_number(result, "byteCount", size);
        container_set_number(result, "includedMountCount", (int64_t)orwv_count(included));
        container_set_number(result, "omittedMountCount", (int64_t)orwv_count(omitted));
        free(file_name);
        const char *names[] = {"manifest.orwv", "BuildContext", "Volume Archives", "Mounted Folders"};
        for (size_t i = 0; i < 4; i++) {
            char *path = container_join(&host, root, names[i]);
            if (path) platform->remove_tree(platform->context, path);
            free(path);
        }
    } else if (root) {
        if (ok) container_fail(error, "Could not create the shared container archive.");
        ok = false;
        platform->remove_tree(platform->context, root);
    }
    container_platform_host_free(platform, &host);
    orwv_free(configuration); orwv_free(shared); orwv_free(items); orwv_free(included); orwv_free(omitted); orwv_free(manifest);
    free(root); free(archive); free(shared_context); free(context); free(directory); free(archives); free(mounted);
    return ok;
}

static bool container_files_host(const ContainerPlatform *platform, ContainerHost *host, ContainerError *error) {
    return (platform->runtime_count && container_platform_host(platform, platform->runtimes[0], NULL, false, host)) ||
           container_fail(error, "Outer Shell could not prepare the transfer.");
}

static bool container_operation_begin_import(const ContainerPlatform *platform, OrwvValue *result, ContainerError *error) {
    ContainerHost host;
    if (!container_files_host(platform, &host, error)) return false;
    char transfer[37];
    char *root = host.new_identifier(host.context, transfer) ? platform->transfer_directory(platform->context, transfer, true) : NULL;
    char *archive = root ? container_join(&host, root, "upload.outershell-container") : NULL;
    bool ok = archive && host.write_file(host.context, archive, "", 0);
    if (ok) container_set_text(result, "transferID", transfer);
    container_platform_host_free(platform, &host);
    free(root); free(archive);
    return ok || container_fail(error, "Could not prepare the import.");
}

static bool container_transfer_id(const OrwvValue *request, char transfer[37], ContainerError *error) {
    char *text = container_string(request, "transferID");
    container_lowercase(text);
    bool ok = container_uuid(text);
    if (ok) snprintf(transfer, 37, "%s", text);
    free(text);
    return ok || container_fail(error, "The transfer identifier is invalid.");
}

static bool container_operation_cancel_import(const ContainerPlatform *platform, const OrwvValue *request, ContainerError *error) {
    char transfer[37];
    if (!container_transfer_id(request, transfer, error)) return false;
    char *root = platform->transfer_directory(platform->context, transfer, false);
    if (root) platform->remove_tree(platform->context, root);
    free(root);
    return true;
}

static void container_transfer_reply(StringBuilder *reply, uint64_t next_offset, uint64_t total, const char *data, size_t length,
                                     const char *error) {
    size_t error_length = error ? strlen(error) : 0;
    reply->length = 0;
    binary_append_zero(reply, CONTAINER_TRANSFER_RESPONSE_HEADER);
    unsigned char *header = (unsigned char *)reply->data;
    memcpy(header, "OSCT", 4);
    write_uint16_le(header + 4, 1);
    write_uint16_le(header + 6, error_length ? 1 : 0);
    write_uint64_le(header + 8, next_offset);
    write_uint64_le(header + 16, total);
    write_uint32_le(header + 24, length ? CONTAINER_TRANSFER_RESPONSE_HEADER : 0);
    write_uint32_le(header + 28, (uint32_t)length);
    write_uint32_le(header + 32, error_length ? (uint32_t)(CONTAINER_TRANSFER_RESPONSE_HEADER + length) : 0);
    write_uint32_le(header + 36, (uint32_t)error_length);
    if (length) sb_append_n(reply, data, length);
    if (error_length) sb_append_n(reply, error, error_length);
}

static uint64_t container_read_u64(const unsigned char *bytes) {
    return (uint64_t)read_uint32_le(bytes) | (uint64_t)read_uint32_le(bytes + 4) << 32;
}

// A chunk of a shared archive, or a chunk appended to an imported one: an OSCT
// request and its reply.
static void container_transfer_chunk(const ContainerPlatform *platform, const unsigned char *request, size_t length,
                                     StringBuilder *reply) {
    if (length < CONTAINER_TRANSFER_HEADER) {
        container_transfer_reply(reply, 0, 0, NULL, 0, "The container transfer request is incomplete.");
        return;
    }
    if (memcmp(request, "OSCT", 4) || read_uint16_le(request + 4) != 1) {
        container_transfer_reply(reply, 0, 0, NULL, 0, "The container transfer request has an unsupported format.");
        return;
    }
    ContainerHost host;
    ContainerError ignored = {0};
    if (!container_files_host(platform, &host, &ignored)) {
        free(ignored.text.data);
        container_transfer_reply(reply, 0, 0, NULL, 0, "Outer Shell could not prepare the transfer.");
        return;
    }
    uint16_t operation = read_uint16_le(request + 6);
    const unsigned char *id = request + 8;
    char transfer[37];
    snprintf(transfer, sizeof(transfer), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7], id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]);
    uint64_t offset = container_read_u64(request + 24), size = container_read_u64(request + 32);
    uint32_t data_offset = read_uint32_le(request + 40), data_length = read_uint32_le(request + 44);
    char *root = platform->transfer_directory(platform->context, transfer, false);
    if (operation == CONTAINER_TRANSFER_READ) {
        char *archive = root ? container_join(&host, root, "container.outershell-container") : NULL;
        size_t wanted = size < 1 ? 1 : size > CONTAINER_TRANSFER_MAX_CHUNK ? CONTAINER_TRANSFER_MAX_CHUNK : (size_t)size;
        StringBuilder data = {0};
        uint64_t total = 0;
        if (archive && platform->read_at(platform->context, archive, offset, wanted, &data, &total)) {
            uint64_t next = offset + data.length;
            container_transfer_reply(reply, next, total, data.data, data.length, NULL);
            if (next >= total) platform->remove_tree(platform->context, root);
        } else {
            container_transfer_reply(reply, 0, 0, NULL, 0, "The shared container is no longer available.");
        }
        free(data.data); free(archive);
    } else if (operation == CONTAINER_TRANSFER_APPEND) {
        char *archive = root ? container_join(&host, root, "upload.outershell-container") : NULL;
        if (data_offset < CONTAINER_TRANSFER_HEADER || data_offset > length || data_length > length - data_offset ||
            data_length > CONTAINER_TRANSFER_MAX_CHUNK || size != data_length) {
            container_transfer_reply(reply, 0, 0, NULL, 0, "The container transfer data reference is invalid.");
        } else {
            int64_t current = archive ? platform->file_size(platform->context, archive) : -1;
            uint64_t next = offset + data_length, written = 0;
            if (current < 0) {
                container_transfer_reply(reply, 0, 0, NULL, 0, "The import is no longer available.");
            } else if ((uint64_t)current == next) {
                StringBuilder existing = {0};
                uint64_t total = 0;
                bool same = platform->read_at(platform->context, archive, offset, data_length, &existing, &total) &&
                            existing.length == data_length && !memcmp(existing.data, request + data_offset, data_length);
                free(existing.data);
                container_transfer_reply(reply, same ? next : 0, same ? next : 0, NULL, 0,
                                         same ? NULL : "The repeated container transfer chunk does not match.");
            } else if ((uint64_t)current != offset) {
                char message[128];
                snprintf(message, sizeof(message), "The container transfer expected offset %llu, not %llu.",
                         (unsigned long long)current, (unsigned long long)offset);
                container_transfer_reply(reply, 0, 0, NULL, 0, message);
            } else {
                bool ok = platform->write_at(platform->context, archive, offset, request + data_offset, data_length, &written);
                container_transfer_reply(reply, ok ? next : 0, ok ? next : 0, NULL, 0,
                                         ok ? NULL : "Could not save the container transfer chunk.");
            }
        }
        free(archive);
    } else {
        container_transfer_reply(reply, 0, 0, NULL, 0, "This binary container transfer operation is unsupported.");
    }
    container_platform_host_free(platform, &host);
    free(root);
}

static char *container_import_directory_name(const char *value, const char *fallback) {
    StringBuilder text = {0};
    for (const unsigned char *p = (const unsigned char *)value; p && *p; p++) {
        if (isalnum(*p) || strchr("-_ .", *p) || *p >= 0x80) sb_append_n(&text, (const char *)p, 1);
        else sb_append(&text, "-");
    }
    size_t start = 0, end = text.length;
    while (start < end && (text.data[start] == ' ' || text.data[start] == '.')) start++;
    while (end > start && (text.data[end - 1] == ' ' || text.data[end - 1] == '.')) end--;
    StringBuilder name = {0};
    if (end > start) sb_append_n(&name, text.data + start, end - start);
    else sb_append(&name, fallback);
    free(text.data);
    return name.data;
}

static bool container_text_listed(const OrwvValue *array, const char *text) {
    for (size_t i = 0; i < orwv_count(array); i++) {
        char *item = orwv_copy_string(orwv_array_at(array, i));
        bool same = item && !strcmp(item, text);
        free(item);
        if (same) return true;
    }
    return false;
}

// A folder name for each included mount, unique without regard to case.
static OrwvValue *container_mount_directory_names(const ContainerPlatform *platform, const OrwvValue *mounts) {
    OrwvValue *names = orwv_dictionary(), *used = orwv_array();
    for (size_t i = 0; i < orwv_count(mounts); i++) {
        const OrwvValue *mount = orwv_array_at(mounts, i);
        char *mount_name = container_string(mount, "name"), *source = container_string(mount, "hostPath");
        char *id = container_string(mount, "id");
        const char *last = source ? platform->last_component(platform->context, source) : NULL;
        char *base = container_import_directory_name(mount_name && mount_name[0] ? mount_name : last ? last : "", "Mounted Folder");
        char candidate[512];
        snprintf(candidate, sizeof(candidate), "%s", base ? base : "Mounted Folder");
        for (int suffix = 2;; suffix++) {
            char lower[512];
            for (size_t c = 0; c < sizeof(lower); c++) lower[c] = (char)tolower((unsigned char)candidate[c]);
            if (!container_text_listed(used, lower)) { orwv_array_append(used, orwv_string(lower)); break; }
            snprintf(candidate, sizeof(candidate), "%s %d", base ? base : "Mounted Folder", suffix);
        }
        if (id) container_set_text(names, id, candidate);
        free(mount_name); free(source); free(id); free(base);
    }
    orwv_free(used);
    return names;
}

// Asks where included folders go, then makes a container that Outer Shell owns
// from an uploaded archive, and builds it.
static bool container_operation_finish_import(const ContainerPlatform *platform, const OrwvValue *request, OrwvValue *result,
                                              ContainerError *error) {
    char transfer[37];
    if (!container_transfer_id(request, transfer, error)) return false;
    ContainerHost host;
    if (!container_files_host(platform, &host, error)) return false;
    char *root = platform->transfer_directory(platform->context, transfer, false);
    char *archive = root ? container_join(&host, root, "upload.outershell-container") : NULL;
    char *extracted = root ? container_join(&host, root, "Extracted") : NULL;
    bool ok = extracted || container_fail(error, "The import is no longer available.");
    if (ok && !container_exists(&host, extracted)) {
        char *staging = container_join(&host, root, "Staging");
        ok = staging && platform->remove_tree(platform->context, staging) && platform->extract(platform->context, archive, staging, error) &&
             (platform->move(platform->context, staging, extracted) || container_fail(error, "Could not unpack the shared container."));
        if (!ok && staging) platform->remove_tree(platform->context, staging);
        free(staging);
    }
    OrwvValue *manifest = ok ? container_read_value(&host, extracted, "manifest.orwv") : NULL;
    if (ok && (!manifest || container_number(manifest, "version", 0) != 3))
        ok = container_fail(error, "This shared container uses an unsupported format.");
    const OrwvValue *included = orwv_dictionary_get(manifest, "includedMounts");
    OrwvValue *directory_names = container_mount_directory_names(platform, included);
    char *manifest_name = container_string(manifest, "name"), *requested = container_trimmed(request, "name");
    const char *name = requested && requested[0] ? requested : manifest_name ? manifest_name : "Container";
    char *destination_root = container_trimmed(request, "mountDestinationRoot");
    if (ok && orwv_count(included) && (!destination_root || !destination_root[0])) {
        char *folder = container_import_directory_name(name, "Imported Container"), *imports = platform->imports_folder(platform->context);
        StringBuilder suggested = {0};
        sb_append(&suggested, imports ? imports : "");
        sb_append(&suggested, folder ? folder : "Imported Container");
        container_set_flag(result, "needsMountDestination", true);
        container_set_text(result, "importName", name);
        container_set_text(result, "suggestedMountRoot", suggested.data ? suggested.data : "");
        OrwvValue *mounts = orwv_array();
        for (size_t i = 0; i < orwv_count(included); i++) {
            const OrwvValue *mount = orwv_array_at(included, i);
            char *id = container_string(mount, "id"), *mount_name = container_string(mount, "name");
            char *source = container_string(mount, "hostPath"), *guest = container_string(mount, "guestPath");
            char *directory = container_string(directory_names, id ? id : "");
            OrwvValue *value = orwv_dictionary();
            container_set_text(value, "id", id ? id : "");
            container_set_text(value, "name", mount_name ? mount_name : "Mounted Folder");
            container_set_text(value, "sourceHostPath", source ? source : "");
            container_set_text(value, "guestPath", guest ? guest : "");
            container_set_flag(value, "isReadOnly", container_flag(mount, "isReadOnly"));
            container_set_text(value, "directoryName", directory ? directory : "");
            orwv_array_append(mounts, value);
            free(id); free(mount_name); free(source); free(guest); free(directory);
        }
        container_set(result, "importMounts", mounts);
        free(folder); free(imports); free(suggested.data);
        container_platform_host_free(platform, &host);
        orwv_free(manifest); orwv_free(directory_names);
        free(manifest_name); free(requested); free(destination_root); free(root); free(archive); free(extracted);
        return true;
    }
    char *expanded_root = ok && orwv_count(included) ? platform->expand_path(platform->context, destination_root) : NULL;
    if (ok && orwv_count(included)) {
        if (!expanded_root || !platform->absolute_folder(platform->context, expanded_root))
            ok = container_fail(error, "Choose an absolute destination folder on this computer.");
        else if (container_exists(&host, expanded_root) && !platform->is_directory(platform->context, expanded_root))
            ok = container_fail(error, "The mounted-folder destination is not a folder.");
    }
    char *mounted = extracted ? container_join(&host, extracted, "Mounted Folders") : NULL;
    for (size_t i = 0; ok && i < orwv_count(included); i++) {
        char *id = container_string(orwv_array_at(included, i), "id");
        container_lowercase(id);
        char *directory = container_string(directory_names, id ? id : "");
        char *destination = directory ? container_join(&host, expanded_root, directory) : NULL;
        char *source = container_uuid(id) ? container_join(&host, mounted, id) : NULL;
        if (destination && container_exists(&host, destination)) {
            ok = container_fail(error, "The destination already contains %s. Choose another folder so imported data is not overwritten.",
                                directory);
        } else if (!container_exists(&host, source)) {
            char *mount_name = container_string(orwv_array_at(included, i), "name");
            ok = container_fail(error, "The shared container is missing the included folder %s.", mount_name ? mount_name : "Mounted Folder");
            free(mount_name);
        }
        free(id); free(directory); free(destination); free(source);
    }
    ContainerRecord record = {0};
    const char *runtime = ok ? container_requested_runtime(platform, request, error) : NULL;
    ok = ok && runtime;
    unsigned cpus = ok ? container_runnable_cpus(platform, runtime, container_number(manifest, "cpus", 0)) : 0;
    unsigned memory = ok ? container_runnable_memory(platform, runtime, container_number(manifest, "memoryInMB", 0)) : 0;
    ok = ok && container_new_record(platform, runtime, name, cpus, memory, &record, error);
    char *directory = ok ? platform->container_directory(platform->context, record.id, true) : NULL;
    char *context = directory ? container_join(&host, directory, "BuildContext") : NULL;
    char *shared_context = extracted ? container_join(&host, extracted, "BuildContext") : NULL;
    ok = ok && directory && context &&
         (platform->move(platform->context, shared_context, context) || container_fail(error, "Could not move the shared definition."));
    OrwvValue *shared = ok ? container_read_value(&host, context, "configuration.orwv") : NULL;
    if (ok && !shared) ok = container_fail(error, "The shared container configuration is invalid.");
    if (ok) {
        char *stale = container_join(&host, context, "configuration.orwv");
        if (stale) host.remove_file(host.context, stale);
        free(stale);
    }
    OrwvValue *configuration = container_empty_configuration(), *imported = orwv_array();
    const char *keys[] = {"environment", "publishedPorts", "persistentData", "networkMode", "useInit", "restartPolicy"};
    for (size_t i = 0; ok && i < sizeof(keys) / sizeof(*keys); i++)
        if (orwv_dictionary_get(shared, keys[i])) container_set(configuration, keys[i], container_copy(orwv_dictionary_get(shared, keys[i])));
    for (size_t i = 0; ok && i < orwv_count(included); i++) {
        const OrwvValue *mount = orwv_array_at(included, i);
        char *id = container_string(mount, "id");
        container_lowercase(id);
        char *folder = container_string(directory_names, id ? id : "");
        char *destination = folder ? container_join(&host, expanded_root, folder) : NULL;
        char *source = container_uuid(id) ? container_join(&host, mounted, id) : NULL;
        ok = destination && source && host.make_directory(host.context, expanded_root) &&
             (platform->move(platform->context, source, destination) || container_fail(error, "Could not move the included folder %s.", folder));
        if (ok) {
            OrwvValue *value = container_copy(mount);
            container_set_text(value, "hostPath", destination);
            orwv_array_append(imported, value);
        }
        free(id); free(folder); free(destination); free(source);
    }
    container_set(configuration, "mounts", imported);
    ok = ok && (container_save_configuration(platform, runtime, record.id, configuration) ||
                container_fail(error, "Could not save the container configuration."));
    if (ok) {
        char *volumes = container_join(&host, extracted, "Volume Archives"), *target = container_join(&host, directory, "Volume Archives");
        if (volumes && container_exists(&host, volumes) && !platform->move(platform->context, volumes, target))
            ok = container_fail(error, "Could not move the shared data.");
        free(volumes); free(target);
    }
    if (ok) {
        container_set_state(platform, record.id, "cachedApps", orwv_array());
        ok = platform->save_record(platform->context, &record, error) &&
             container_start_job(platform, record.id, NULL, NULL, "creating", error);
    }
    if (ok) {
        platform->remove_tree(platform->context, root);
        container_set_text(result, "importedWorkspaceID", record.id);
        container_set_number(result, "omittedMountCount", (int64_t)orwv_count(orwv_dictionary_get(manifest, "omittedMounts")));
    } else if (directory && record.id[0]) {
        ContainerError ignored = {0};
        ContainerRecord *records = NULL;
        size_t count = 0;
        bool registered = false;
        if (platform->records(platform->context, &records, &count, &ignored))
            for (size_t i = 0; i < count; i++) registered = registered || !strcmp(records[i].id, record.id);
        container_records_free(records, count);
        free(ignored.text.data);
        if (!registered) platform->remove_tree(platform->context, directory);
    }
    container_platform_host_free(platform, &host);
    container_record_free(&record);
    orwv_free(manifest); orwv_free(directory_names); orwv_free(shared); orwv_free(configuration);
    free(manifest_name); free(requested); free(destination_root); free(expanded_root); free(root); free(archive); free(extracted);
    free(mounted); free(directory); free(context); free(shared_context);
    return ok;
}

// What Outer Shell can do with a container. LIVE_MOUNTS: a runtime that changes
// a container's mounts without rebuilding it.
static OrwvValue *container_capability_flags(const ContainerPlatform *platform, bool owns, bool live_mounts) {
    OrwvValue *value = orwv_dictionary();
    container_set_flag(value, "supportsApps", true);
    container_set_flag(value, "supportsShell", true);
    container_set_flag(value, "supportsLiveMounts", owns && live_mounts);
    container_set_flag(value, "supportsMounts", owns);
    container_set_flag(value, "supportsDefinitions", owns);
    container_set_flag(value, "canChangeRuntime", owns && platform->runtime_count > 1);
    container_set_flag(value, "canShare", owns);
    container_set_flag(value, "canDeleteRuntime", owns);
    return value;
}

// Parts of a container's snapshot that come from its definition.

static OrwvValue *container_transfer_item(const char *name, const char *detail, const char *status) {
    OrwvValue *item = orwv_dictionary();
    container_set_text(item, "name", name);
    container_set_text(item, "detail", detail);
    container_set_text(item, "status", status);
    return item;
}

static OrwvValue *container_definition(const ContainerPlatform *platform, const ContainerRecord *record,
                                       const OrwvValue *configuration, const char *dockerfile, const char *context,
                                       const ContainerHost *host) {
    char image[100];
    ContainerSubject subject = container_subject(platform, record, NULL, image);
    ContainerSettings settings;
    container_settings(configuration, &settings);
    OrwvValue *definition = orwv_dictionary(), *items = orwv_array();
    char *base = container_base_image(dockerfile), *path = container_join(host, context, "Dockerfile");
    char mounts[64];
    snprintf(mounts, sizeof(mounts), "%zu local folder mapping(s)", orwv_count(orwv_dictionary_get(configuration, "mounts")));
    container_set_text(definition, "baseImage", base && base[0] ? base : container_default_base_image);
    container_set_text(definition, "containerfile", dockerfile);
    container_set_text(definition, "dockerfileHostPath", path ? path : "");
    if (record->flags & CONTAINER_RECORD_SELF_MODIFYING)
        container_set_text(definition, "dockerfileGuestPath", "/var/lib/outershell/project/Dockerfile");
    container_set_flag(definition, "buildEngineAvailable", platform->runtime_ready(platform->context, record->provider_id, false, NULL));
    container_set_text(definition, "definitionDirectory", context);
    orwv_array_append(items, container_transfer_item("Container definition", "Dockerfile and its build context", "Included"));
    orwv_array_append(items, container_transfer_item("Mounted folders", mounts, "Reconnect at destination"));
    orwv_array_append(items, container_transfer_item("Environment", "Runtime environment values", "Review at destination"));
    orwv_array_append(items, container_transfer_item("OCI image", image, "Rebuild or push to a registry"));
    container_set(definition, "transferItems", items);
    container_set_flag(definition, "needsRebuild", container_needs_rebuild(configuration, dockerfile, &subject));
    container_set_flag(definition, "hasUntrackedChanges", false);
    container_set(definition, "environment", container_copy_array(configuration, "environment"));
    container_set(definition, "publishedPorts", container_copy_array(configuration, "publishedPorts"));
    container_set_flag(definition, "supportsRuntimeSettings", true);
    container_set_text(definition, "networkMode", settings.network_mode);
    container_set_flag(definition, "useInit", settings.use_init);
    container_set_text(definition, "restartPolicy", settings.restart_policy);
    container_subject_free(&subject);
    free(base); free(path);
    return definition;
}

// A container's mounts: its project, when it mounts its build context, then its
// configured folders.
static OrwvValue *container_mounts(const ContainerRecord *record, const OrwvValue *configuration, const char *context) {
    OrwvValue *mounts = orwv_array();
    if (record->flags & CONTAINER_RECORD_SELF_MODIFYING) {
        OrwvValue *project = orwv_dictionary();
        container_set_text(project, "id", "00000000-0000-4000-8000-000000000002");
        container_set_text(project, "name", "Container project");
        container_set_text(project, "hostPath", context ? context : "");
        container_set_text(project, "guestPath", container_project_path);
        container_set_flag(project, "isReadOnly", false);
        container_set_flag(project, "isInfrastructure", true);
        container_set_flag(project, "isBuildContextMount", true);
        orwv_array_append(mounts, project);
    }
    const OrwvValue *configured = orwv_dictionary_get(configuration, "mounts");
    for (size_t i = 0; i < orwv_count(configured); i++) {
        OrwvValue *mount = container_copy(orwv_array_at(configured, i));
        container_set_flag(mount, "isInfrastructure", false);
        container_set_flag(mount, "isBuildContextMount", false);
        orwv_array_append(mounts, mount);
    }
    return mounts;
}

// Where each persistent data item the image declares keeps its data: a legacy
// folder, or a runtime volume.
static OrwvValue *container_persistent_data(const ContainerPlatform *platform, const ContainerRecord *record,
                                            const OrwvValue *configuration, const ContainerHost *host) {
    OrwvValue *persistent = orwv_array();
    const OrwvValue *items = orwv_dictionary_get(configuration, "persistentData");
    char *directory = platform->container_directory(platform->context, record->id, false);
    for (size_t i = 0; directory && i < orwv_count(items); i++) {
        const OrwvValue *item = orwv_array_at(items, i);
        if (!container_declared(item)) continue;
        char *id = container_string(item, "id"), *guest = container_string(item, "guestPath");
        container_lowercase(id);
        char *legacy = container_uuid(id) ? container_legacy_persistent_folder(host, directory, id) : NULL;
        char *source = legacy && platform->is_directory(platform->context, legacy) ? container_copy_text(legacy)
                                                                                    : container_volume_name(record->id, id);
        if (source && guest) {
            OrwvValue *entry = orwv_dictionary();
            container_set_text(entry, "id", id);
            container_set_text(entry, "hostPath", source);
            container_set_text(entry, "guestPath", guest);
            orwv_array_append(persistent, entry);
        }
        free(id); free(guest); free(legacy); free(source);
    }
    free(directory);
    return persistent;
}

// Adds to a snapshot of a container that Outer Shell owns its definition, mounts,
// persistent data and build progress. Returns false when its Dockerfile can't be read.
static bool container_definition_snapshot(const ContainerPlatform *platform, const ContainerRecord *record, OrwvValue *snapshot) {
    ContainerHost host;
    if (!container_platform_host(platform, record->provider_id, record->id, false, &host)) return false;
    OrwvValue *configuration = container_configuration_of(platform, record);
    char *context = platform->build_context(platform->context, record, false);
    char *dockerfile = container_read_dockerfile(platform, record, &host);
    if (dockerfile) {
        container_set(snapshot, "mounts", container_mounts(record, configuration, context));
        container_set(snapshot, "persistentData", container_persistent_data(platform, record, configuration, &host));
        container_set(snapshot, "definition", container_definition(platform, record, configuration, dockerfile, context ? context : "", &host));
    }
    OrwvValue *state = platform->state(platform->context, record->id);
    const OrwvValue *progress = orwv_dictionary_get(state, "buildProgress");
    if (progress) container_set(snapshot, "buildProgress", container_copy(progress));
    orwv_free(state);
    orwv_free(configuration);
    container_platform_host_free(platform, &host);
    bool ok = dockerfile != NULL;
    free(context); free(dockerfile);
    return ok;
}

// The state a container shows: what a running operation makes it, or the runtime's.
static char *container_shown_state(const ContainerPlatform *platform, const char *id, const char *runtime_state) {
    OrwvValue *state = platform->state(platform->context, id);
    char *transient = container_string(state, "transientState");
    orwv_free(state);
    if (transient && transient[0]) return transient;
    free(transient);
    return container_copy_text(runtime_state);
}

// What the configuration editor shows for a container that Outer Shell owns,
// without asking the runtime about its apps.
static bool container_configuration_workspace(const ContainerPlatform *platform, const char *id, OrwvValue *snapshot,
                                              ContainerError *error) {
    ContainerRecord record = {0};
    if (!id) return container_fail(error, "The container identifier is invalid.");
    if (!container_record(platform, id, &record, error)) return false;
    bool ok = container_require_managed(&record, error);
    OrwvValue *value = ok ? orwv_dictionary() : NULL;
    if (ok) {
        ContainerLimits limits = platform->runtime_limits(platform->context, record.provider_id);
        container_set_text(value, "id", record.id);
        container_set_text(value, "name", record.name);
        container_set_number(value, "cpus", record.cpus ? record.cpus : limits.default_cpus);
        container_set_number(value, "memoryInMB", record.memory_mb ? record.memory_mb : limits.default_memory_mb);
        container_set_flag(value, "ownsContainer", true);
        container_set_text(value, "managementKind", "managed");
        ok = container_definition_snapshot(platform, &record, value) || container_fail(error, "The Dockerfile could not be read.");
    }
    if (ok) {
        const OrwvValue *definition = orwv_dictionary_get(value, "definition");
        char *base = container_string(definition, "baseImage");
        container_set(value, "runtime", platform->runtime_description(platform->context, record.provider_id, base));
        free(base);
        OrwvValue *workspaces = orwv_array();
        orwv_array_append(workspaces, value);
        value = NULL;
        container_set(snapshot, "workspaces", workspaces);
    }
    orwv_free(value);
    container_record_free(&record);
    return ok;
}

// A container identifier in its canonical form: lowercase, with hyphens.
static bool container_canonical_id(const char *text, char id[37]) {
    if (!text) return false;
    size_t length = strlen(text), used = 0;
    if (length == 38 && text[0] == '{' && text[37] == '}') { text++; length -= 2; }
    if (length != 32 && length != 36) return false;
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '-' && length == 36) continue;
        if (!isxdigit((unsigned char)text[i]) || used >= 36) return false;
        if (used == 8 || used == 13 || used == 18 || used == 23) id[used++] = '-';
        id[used++] = (char)tolower((unsigned char)text[i]);
    }
    id[used] = 0;
    return used == 36 && container_uuid(id);
}

// A container request: its operation, the container it names (or an empty
// string), and its arguments. Free arguments with orwv_free.
typedef struct {
    const char *operation;
    uint32_t flags;
    bool has_workspace;
    char workspace[37];
    OrwvValue *arguments;
} ContainerRequest;

static bool container_request_reference(const unsigned char *message, size_t length, size_t offset, const unsigned char **data,
                                        size_t *size) {
    uint32_t start = read_uint32_le(message + offset), count = read_uint32_le(message + offset + 4);
    if (start > length || count > length - start) return false;
    *data = message + start;
    *size = count;
    return true;
}

static bool container_request_decode(const unsigned char *message, size_t length, ContainerRequest *request, ContainerError *error) {
    *request = (ContainerRequest){0};
    if (length < 24 || read_uint16_le(message) != CONTAINER_REQUEST_MESSAGE) return container_fail(error, "The container request is invalid.");
    uint16_t code = read_uint16_le(message + 2);
    if (code >= sizeof(container_operation_names) / sizeof(*container_operation_names))
        return container_fail(error, "This container operation is not supported on this server.");
    const unsigned char *workspace = NULL, *arguments = NULL;
    size_t workspace_length = 0, argument_length = 0;
    if (!container_request_reference(message, length, 8, &workspace, &workspace_length) ||
        !container_request_reference(message, length, 16, &arguments, &argument_length) || workspace_length > 64 ||
        memchr(workspace, 0, workspace_length))
        return container_fail(error, "The container request is invalid.");
    StringBuilder encoded = {(char *)arguments, argument_length, 0};
    request->arguments = argument_length ? container_dictionary_decode(&encoded) : orwv_dictionary();
    if (!request->arguments) return container_fail(error, "The container request arguments are invalid.");
    request->operation = container_operation_names[code];
    request->flags = read_uint32_le(message + 4);
    char text[65] = "";
    if (workspace_length) memcpy(text, workspace, workspace_length);
    char *named = workspace_length ? NULL : container_string(request->arguments, "workspaceID");
    const char *id = workspace_length ? text : named;
    if (id && id[0]) {
        request->has_workspace = true;
        if (!container_canonical_id(id, request->workspace)) {
            free(named);
            return container_fail(error, "The container identifier is invalid.");
        }
    }
    free(named);
    return true;
}

// A container response: an error, or a result and a snapshot.
static bool container_response(const char *error, const OrwvValue *result, const OrwvValue *snapshot, StringBuilder *message) {
    StringBuilder encoded_result = {0}, encoded_snapshot = {0};
    bool ok = (!result || !orwv_count(result) || container_value_encode(result, &encoded_result)) &&
              (!snapshot || container_value_encode(snapshot, &encoded_snapshot));
    if (!ok) error = "Outer Shell could not encode the container response.";
    message->length = 0;
    ok = binary_append_zero(message, 30) && binary_write_u16_at(message, 0, CONTAINER_RESPONSE_MESSAGE) &&
         binary_write_u32_at(message, 2, error ? 1 : 0) &&
         binary_append_data_ref_at(message, 6, error, error ? strlen(error) : 0) &&
         binary_append_data_ref_at(message, 14, error ? NULL : encoded_result.data, error ? 0 : encoded_result.length) &&
         binary_append_data_ref_at(message, 22, error ? NULL : encoded_snapshot.data, error ? 0 : encoded_snapshot.length);
    free(encoded_result.data);
    free(encoded_snapshot.data);
    return ok;
}

// Runs the shared operations. Sets *handled to false for an operation the
// platform runs itself, such as list, storage, or publishSocket.
static bool container_operate(const ContainerPlatform *platform, const ContainerRequest *request, OrwvValue *result,
                              ContainerError *error, bool *handled) {
    const char *operation = request->operation;
    const OrwvValue *arguments = request->arguments;
    *handled = true;
    if (!strcmp(operation, "create")) return container_operation_create(platform, arguments, error);
    if (!strcmp(operation, "chooseFolder")) return container_operation_choose_folder(platform, result, error);
    if (!strcmp(operation, "supportImage")) return container_operation_support_image(platform, arguments, result, error);
    if (!strcmp(operation, "beginImport")) return container_operation_begin_import(platform, result, error);
    if (!strcmp(operation, "cancelImport")) return container_operation_cancel_import(platform, arguments, error);
    if (!strcmp(operation, "finishImport")) return container_operation_finish_import(platform, arguments, result, error);
    static const char *const per_container[] = {"rename", "start", "stop", "restart", "delete", "updateDockerfile",
                                                "updateContainerConfiguration", "configure", "updateResources", "rebuild",
                                                "startApp", "stopApp", "restartApp", "appLogs", "prepareShare",
                                                "duplicate", "changeRuntime", "mountFolder", "unmountFolder"};
    bool known = false;
    for (size_t i = 0; i < sizeof(per_container) / sizeof(*per_container); i++) known = known || !strcmp(operation, per_container[i]);
    if (!known) {
        *handled = false;
        return false;
    }
    if (!request->has_workspace) return container_fail(error, "The container identifier is invalid.");
    ContainerRecord record = {0};
    if (!container_record(platform, request->workspace, &record, error)) return false;
    bool ok;
    if (!strcmp(operation, "rename")) ok = container_operation_rename(platform, &record, arguments, error);
    else if (!strcmp(operation, "start") || !strcmp(operation, "restart")) ok = container_operation_start(platform, &record, operation, error);
    else if (!strcmp(operation, "stop")) ok = container_operation_stop(platform, &record, error);
    else if (!strcmp(operation, "delete")) ok = container_operation_delete(platform, &record, error);
    else if (!strcmp(operation, "updateDockerfile")) ok = container_operation_update_dockerfile(platform, &record, arguments, error);
    else if (!strcmp(operation, "updateContainerConfiguration")) ok = container_operation_configure(platform, &record, arguments, true, error);
    else if (!strcmp(operation, "configure")) ok = container_operation_configure(platform, &record, arguments, false, error);
    else if (!strcmp(operation, "updateResources")) ok = container_operation_update_resources(platform, &record, arguments, result, error);
    else if (!strcmp(operation, "rebuild")) ok = container_operation_rebuild(platform, &record, error);
    else if (!strcmp(operation, "appLogs")) ok = container_operation_app_logs(platform, &record, arguments, result, error);
    else if (!strcmp(operation, "prepareShare")) ok = container_operation_prepare_share(platform, &record, arguments, result, error);
    else if (!strcmp(operation, "duplicate")) ok = container_operation_duplicate(platform, &record, arguments, error);
    else if (!strcmp(operation, "changeRuntime")) ok = container_operation_change_runtime(platform, &record, arguments, error);
    else if (!strcmp(operation, "mountFolder")) ok = container_operation_mount_folder(platform, &record, arguments, error);
    else if (!strcmp(operation, "unmountFolder")) ok = container_operation_unmount_folder(platform, &record, arguments, error);
    else ok = container_operation_control_app(platform, &record, arguments,
                                              !strcmp(operation, "startApp") ? "start" : !strcmp(operation, "stopApp") ? "stop" : "restart",
                                              error);
    container_record_free(&record);
    if (ok) container_changed(platform);
    return ok;
}
