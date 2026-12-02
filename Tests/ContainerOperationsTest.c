#include "../Backend/OuterShellBuffer.h"
#include "../Backend/OffsetArchive.inc"
#include "../Backend/OuterShellJSON.h"
#include "../Resources/ContainerHelper.h"
#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ContainerCore/ContainerCore.inc"

static int failures;

#define EXPECT(condition) expect((condition), #condition, __LINE__)
static void expect(bool ok, const char *text, int line) {
    if (ok) return;
    failures++;
    fprintf(stderr, "FAIL line %d: %s\n", line, text);
}

// A platform in memory: files, records, state, and the commands its hosts run.
typedef struct {
    char *path;
    StringBuilder data;
    bool directory;
} FakeFile;

static struct {
    FakeFile files[256];
    size_t file_count;
    ContainerRecord records[16];
    size_t record_count;
    OrwvValue *state, *configurations;
    StringBuilder commands, service;
    unsigned identifiers;
    bool ready, queued, service_ok;
    uint32_t service_status;
    const char *service_reply;
    char *chosen;
    void (*work)(void *argument);
    void *argument;
} fake;

static char *fake_copy(const char *text) {
    return container_copy_text(text ? text : "");
}

static FakeFile *fake_file(const char *path) {
    for (size_t i = 0; i < fake.file_count; i++)
        if (!strcmp(fake.files[i].path, path)) return &fake.files[i];
    return NULL;
}

static void fake_put(const char *path, const char *text, bool directory) {
    FakeFile *file = fake_file(path);
    if (!file) {
        file = &fake.files[fake.file_count++];
        *file = (FakeFile){.path = fake_copy(path)};
    }
    file->directory = directory;
    file->data.length = 0;
    if (text) sb_append(&file->data, text);
}

static bool fake_under(const char *path, const char *root) {
    size_t length = strlen(root);
    return !strncmp(path, root, length) && (path[length] == '/' || !path[length]);
}

static void fake_reset(void) {
    for (size_t i = 0; i < fake.file_count; i++) {
        free(fake.files[i].path);
        free(fake.files[i].data.data);
    }
    for (size_t i = 0; i < fake.record_count; i++) container_record_free(&fake.records[i]);
    orwv_free(fake.state);
    orwv_free(fake.configurations);
    free(fake.commands.data);
    free(fake.service.data);
    free(fake.chosen);
    memset(&fake, 0, sizeof(fake));
    fake.state = orwv_dictionary();
    fake.configurations = orwv_dictionary();
    fake.ready = true;
    fake.queued = true;
    fake.service_ok = true;
    fake.service_status = 200;
}

static bool host_run(void *context, const char *const *arguments, StringBuilder *output) {
    (void)context;
    (void)output;
    for (size_t i = 0; arguments[i]; i++) {
        if (i) sb_append(&fake.commands, " ");
        sb_append(&fake.commands, arguments[i]);
    }
    sb_append(&fake.commands, "\n");
    return true;
}
static bool host_exists(void *context, const char *path) { (void)context; return fake_file(path) != NULL; }
static bool host_valid(void *context, const char *path) { (void)context; FakeFile *file = fake_file(path); return file && file->directory; }
static bool host_protected(void *context, const char *path) { (void)context; return fake_under(path, "/os"); }
static char *host_join(void *context, const char *directory, const char *name) {
    (void)context;
    StringBuilder path = {0};
    sb_append(&path, directory);
    sb_append(&path, "/");
    sb_append(&path, name);
    return path.data;
}
static bool host_make_directory(void *context, const char *path) {
    (void)context;
    if (!fake_file(path)) fake_put(path, NULL, true);
    return true;
}
static bool host_read(void *context, const char *path, size_t limit, StringBuilder *data) {
    (void)context;
    FakeFile *file = fake_file(path);
    if (!file || file->directory || file->data.length > limit) return false;
    sb_append_n(data, file->data.data ? file->data.data : "", file->data.length);
    return true;
}
static bool host_write(void *context, const char *path, const void *data, size_t length) {
    (void)context;
    fake_put(path, "", false);
    sb_append_n(&fake_file(path)->data, data, length);
    return true;
}
static bool host_remove(void *context, const char *path) {
    (void)context;
    FakeFile *file = fake_file(path);
    if (!file) return false;
    free(file->path);
    free(file->data.data);
    *file = fake.files[--fake.file_count];
    return true;
}
static OrwvValue *host_load(void *context, const char *id) {
    (void)context;
    const OrwvValue *value = orwv_dictionary_get(fake.configurations, id);
    return value ? container_copy(value) : NULL;
}
static bool host_save(void *context, const char *id, const OrwvValue *configuration) {
    (void)context;
    container_set(fake.configurations, id, container_copy(configuration));
    return true;
}
static bool host_identifier(void *context, char id[37]) {
    (void)context;
    snprintf(id, 37, "00000000-0000-4000-8000-%012u", ++fake.identifiers);
    return true;
}
static uint64_t host_milliseconds(void *context) { (void)context; return 1000; }

static bool platform_host(void *context, const char *provider, const char *id, bool build, ContainerHost *host) {
    (void)context; (void)id; (void)build;
    *host = (ContainerHost){
        .context = (void *)1,
        .provider_id = provider,
        .remove_verb = "rm",
        .supports_init = true,
        .supports_stop_timeout = strcmp(provider, "other"),
        .supports_restart_policies = strcmp(provider, "other"),
        .supports_host_network = strcmp(provider, "other"),
        .supports_network_none = true,
        .path_separators = "/",
        .run = host_run,
        .exists = host_exists,
        .mount_source_valid = host_valid,
        .path_protected = host_protected,
        .join = host_join,
        .make_directory = host_make_directory,
        .read_file = host_read,
        .write_file = host_write,
        .remove_file = host_remove,
        .load_configuration = host_load,
        .save_configuration = host_save,
        .new_identifier = host_identifier,
        .milliseconds = host_milliseconds,
    };
    return true;
}
static void platform_host_free(void *context, ContainerHost *host) { (void)context; host->context = NULL; }

static const char *platform_runtime_name(void *context, const char *provider) {
    (void)context;
    return !strcmp(provider, "docker") ? "Docker" : "Other";
}
static bool platform_ready(void *context, const char *provider, bool recheck, ContainerError *error) {
    (void)context; (void)recheck;
    return fake.ready || container_fail(error, "%s is not running.", provider);
}
static ContainerLimits platform_limits(void *context, const char *provider) {
    (void)context;
    if (!strcmp(provider, "other")) return (ContainerLimits){.known = true, .default_cpus = 2, .max_cpus = 2,
                                                            .default_memory_mb = 1024, .max_memory_mb = 2048};
    return (ContainerLimits){.default_cpus = 4, .default_memory_mb = 8192};
}
static bool platform_live(void *context, const char *provider) { (void)context; return !strcmp(provider, "docker"); }

static ContainerRecord fake_record_copy(const ContainerRecord *record) {
    ContainerRecord copy = *record;
    copy.provider_id = fake_copy(record->provider_id);
    copy.name = fake_copy(record->name);
    copy.runtime_name = fake_copy(record->runtime_name);
    copy.build_context = fake_copy(record->build_context);
    return copy;
}
static bool platform_records(void *context, ContainerRecord **records, size_t *count, ContainerError *error) {
    (void)context; (void)error;
    *records = calloc(fake.record_count + 1, sizeof(**records));
    for (size_t i = 0; i < fake.record_count; i++) (*records)[i] = fake_record_copy(&fake.records[i]);
    *count = fake.record_count;
    return true;
}
static bool platform_save_record(void *context, const ContainerRecord *record, ContainerError *error) {
    (void)context; (void)error;
    for (size_t i = 0; i < fake.record_count; i++)
        if (!strcmp(fake.records[i].id, record->id)) {
            container_record_free(&fake.records[i]);
            fake.records[i] = fake_record_copy(record);
            return true;
        }
    fake.records[fake.record_count++] = fake_record_copy(record);
    return true;
}
static bool platform_remove_record(void *context, const char *id, ContainerError *error) {
    (void)context; (void)error;
    for (size_t i = 0; i < fake.record_count; i++)
        if (!strcmp(fake.records[i].id, id)) {
            container_record_free(&fake.records[i]);
            fake.records[i] = fake.records[--fake.record_count];
            return true;
        }
    return false;
}
static void platform_remove_configuration(void *context, const char *id) { (void)context; orwv_dictionary_remove(fake.configurations, id); }
static void platform_container_name(void *context, const char *id, char name[80]) { (void)context; snprintf(name, 80, "first-%s", id); }
static void platform_image(void *context, const char *id, char image[100]) { (void)context; snprintf(image, 100, "image-%s", id); }
static char *platform_directory(void *context, const char *id, bool create) {
    StringBuilder path = {0};
    sb_append(&path, "/home/");
    sb_append(&path, id);
    if (create) host_make_directory(context, path.data);
    return path.data;
}
static char *platform_build_context(void *context, const ContainerRecord *record, bool create) {
    if (record->build_context[0]) return fake_copy(record->build_context);
    char *directory = platform_directory(context, record->id, create), *path = host_join(context, directory, "BuildContext");
    if (create) host_make_directory(context, path);
    free(directory);
    return path;
}
static OrwvValue *platform_state(void *context, const char *id) {
    (void)context;
    const OrwvValue *value = orwv_dictionary_get(fake.state, id);
    return value ? container_copy(value) : orwv_dictionary();
}
static void platform_set_state(void *context, const char *id, const char *key, OrwvValue *value) {
    (void)context;
    if (!key) { orwv_dictionary_remove(fake.state, id); orwv_free(value); return; }
    if (!orwv_dictionary_get(fake.state, id)) container_set(fake.state, id, orwv_dictionary());
    OrwvValue *state = (OrwvValue *)orwv_dictionary_get(fake.state, id);
    if (value) container_set(state, key, value);
    else orwv_dictionary_remove(state, key);
}
static const char *platform_runtime_state(void *context, const ContainerRecord *record) {
    (void)context;
    return strstr(record->name, "absent") ? "absent" : "running";
}
static bool platform_remove_image(void *context, const ContainerRecord *record, const char *provider, ContainerError *error) {
    (void)error;
    char image[100];
    platform_image(context, record->id, image);
    const char *arguments[] = {"image", "rm", image, provider, NULL};
    return host_run(context, arguments, NULL);
}
static void platform_note(const char *text) { sb_append(&fake.commands, text); sb_append(&fake.commands, "\n"); }
static void platform_links_stop(void *context, const char *id) { (void)context; (void)id; platform_note("links stopped"); }
static void platform_started(void *context, const ContainerRecord *record) { (void)context; (void)record; platform_note("started"); }
static bool platform_background(void *context, void (*work)(void *argument), void *argument) {
    (void)context;
    if (!fake.queued) return false;
    fake.work = work;
    fake.argument = argument;
    return true;
}
static void platform_lock(void *context) { (void)context; }
static char *platform_choose(void *context) { (void)context; return fake.chosen ? fake_copy(fake.chosen) : NULL; }
static bool platform_service(void *context, const ContainerRecord *record, uint16_t route, const char *query, const char *body,
                             size_t body_length, uint32_t *status, StringBuilder *response, ContainerError *error) {
    (void)context; (void)record;
    char line[64];
    snprintf(line, sizeof(line), "route %u ", route);
    sb_append(&fake.service, line);
    sb_append(&fake.service, query);
    sb_append(&fake.service, "|");
    sb_append_n(&fake.service, body, body_length);
    sb_append(&fake.service, "\n");
    if (!fake.service_ok) return container_fail(error, "unreachable");
    *status = fake.service_status;
    if (route == 3) {
        const char *message = fake.service_reply ? fake.service_reply : "";
        unsigned char header[12];
        write_uint32_le(header, fake.service_status == 200 && !fake.service_reply);
        write_uint32_le(header + 4, 12);
        write_uint32_le(header + 8, (uint32_t)strlen(message));
        sb_append_n(response, (const char *)header, 12);
        sb_append(response, message);
    } else {
        sb_append(response, route == 1 ? "backends" : "the log");
    }
    return true;
}
static bool platform_copy_tree(void *context, const char *source, const char *destination, ContainerError *error) {
    (void)context; (void)error;
    size_t count = fake.file_count, length = strlen(source);
    for (size_t i = 0; i < count; i++)
        if (fake_under(fake.files[i].path, source)) {
            char *target = host_join(context, destination, fake.files[i].path + length + (fake.files[i].path[length] ? 1 : 0));
            if (!fake.files[i].path[length]) { free(target); target = fake_copy(destination); }
            fake_put(target, fake.files[i].data.data, fake.files[i].directory);
            free(target);
        }
    return true;
}
static bool platform_remove_tree(void *context, const char *path) {
    for (size_t i = fake.file_count; i-- > 0;)
        if (fake_under(fake.files[i].path, path)) host_remove(context, fake.files[i].path);
    return true;
}
static bool platform_no_links(void *context, const char *path) { (void)context; (void)path; return false; }
static bool platform_move(void *context, const char *source, const char *destination) {
    return platform_copy_tree(context, source, destination, NULL) && platform_remove_tree(context, source);
}
static bool platform_is_directory(void *context, const char *path) { return host_valid(context, path); }
static bool platform_absolute(void *context, const char *path) { (void)context; return path[0] == '/' && path[1]; }
static const char *platform_last(void *context, const char *path) { (void)context; const char *slash = strrchr(path, '/'); return slash ? slash + 1 : path; }
static char *platform_transfer(void *context, const char *transfer, bool create) {
    char *path = host_join(context, "/transfers", transfer);
    if (create) host_make_directory(context, path);
    return path;
}
static int64_t platform_size(void *context, const char *path) {
    (void)context;
    FakeFile *file = fake_file(path);
    return file && !file->directory ? (int64_t)file->data.length : -1;
}
static bool platform_read_at(void *context, const char *path, uint64_t offset, size_t length, StringBuilder *data, uint64_t *size) {
    (void)context;
    FakeFile *file = fake_file(path);
    if (!file || offset > file->data.length) return false;
    size_t count = file->data.length - offset < length ? file->data.length - (size_t)offset : length;
    sb_append_n(data, file->data.data + offset, count);
    *size = file->data.length;
    return true;
}
static bool platform_write_at(void *context, const char *path, uint64_t offset, const void *data, size_t length, uint64_t *size) {
    (void)context;
    FakeFile *file = fake_file(path);
    if (!file || offset != file->data.length) return false;
    sb_append_n(&file->data, data, length);
    *size = file->data.length;
    return true;
}
static uint64_t platform_wall(void *context) { (void)context; return 5000; }
static void platform_sleep(void *context, unsigned milliseconds) { (void)context; (void)milliseconds; }
static OrwvValue *platform_description(void *context, const char *provider, const char *base) {
    (void)context;
    OrwvValue *value = orwv_dictionary();
    container_set_text(value, "provider", provider);
    container_set_text(value, "base", base ? base : "");
    return value;
}

static const char *const fake_runtimes[] = {"docker", "other"};
static const ContainerPlatform platform = {
    .place = "computer",
    .runtimes = fake_runtimes,
    .runtime_count = 2,
    .runtime_name = platform_runtime_name,
    .runtime_ready = platform_ready,
    .runtime_limits = platform_limits,
    .live_resources = platform_live,
    .host = platform_host,
    .host_free = platform_host_free,
    .records = platform_records,
    .save_record = platform_save_record,
    .remove_record = platform_remove_record,
    .remove_configuration = platform_remove_configuration,
    .runtime_container_name = platform_container_name,
    .image_name = platform_image,
    .container_directory = platform_directory,
    .build_context = platform_build_context,
    .state = platform_state,
    .set_state = platform_set_state,
    .runtime_state = platform_runtime_state,
    .remove_image = platform_remove_image,
    .links_stop = platform_links_stop,
    .started = platform_started,
    .background = platform_background,
    .lock = platform_lock,
    .unlock = platform_lock,
    .choose_folder = platform_choose,
    .service_request = platform_service,
    .copy_tree = platform_copy_tree,
    .remove_tree = platform_remove_tree,
    .tree_has_links = platform_no_links,
    .move = platform_move,
    .is_directory = platform_is_directory,
    .absolute_folder = platform_absolute,
    .last_component = platform_last,
    .transfer_directory = platform_transfer,
    .file_size = platform_size,
    .read_at = platform_read_at,
    .write_at = platform_write_at,
    .wall_milliseconds = platform_wall,
    .sleep = platform_sleep,
    .runtime_description = platform_description,
};

// Runs a request; returns its error, or NULL.
static char *run(const char *operation, const char *id, OrwvValue *arguments, OrwvValue **result) {
    ContainerRequest request = {.operation = operation, .arguments = arguments ? arguments : orwv_dictionary()};
    if (id) {
        request.has_workspace = true;
        snprintf(request.workspace, sizeof(request.workspace), "%s", id);
    }
    OrwvValue *value = orwv_dictionary();
    ContainerError error = {0};
    bool handled = false;
    bool ok = container_operate(&platform, &request, value, &error, &handled);
    orwv_free(request.arguments);
    if (result) *result = value;
    else orwv_free(value);
    if (!handled) return fake_copy("unhandled");
    if (ok) { free(error.text.data); return NULL; }
    return error.text.data ? error.text.data : fake_copy("failed");
}

static OrwvValue *arguments(const char *key, const char *value) {
    OrwvValue *dictionary = orwv_dictionary();
    if (key) container_set_text(dictionary, key, value);
    return dictionary;
}

static bool succeeds(char *error) {
    if (error) fprintf(stderr, "  unexpected error: %s\n", error);
    free(error);
    return !error;
}

static bool fails_with(char *error, const char *text) {
    bool ok = error && strstr(error, text);
    if (!ok) fprintf(stderr, "  expected \"%s\", got \"%s\"\n", text, error ? error : "(success)");
    free(error);
    return ok;
}

static void finish_job(void) {
    void (*work)(void *argument) = fake.work;
    void *argument = fake.argument;
    fake.work = NULL;
    if (work) free(argument);
}

static void test_create(void) {
    fake_reset();
    OrwvValue *request = arguments("name", "  Web  ");
    container_set_text(request, "dockerfile", "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
                                              "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]\nUSER app\n");
    EXPECT(fails_with(run("create", NULL, request, NULL), "USER root"));
    EXPECT(fake.record_count == 0 && !fake.work);
    request = arguments("name", "Web");
    container_set_number(request, "cpus", 3);
    EXPECT(succeeds(run("create", NULL, request, NULL)));
    finish_job();
    request = arguments("runtimeProviderID", "other");
    container_set_number(request, "cpus", 3);
    EXPECT(fails_with(run("create", NULL, request, NULL), "Choose between 1 and 2 CPUs. Other on this computer has 2."));
    request = arguments("runtimeProviderID", "podman");
    EXPECT(fails_with(run("create", NULL, request, NULL), "not available on this computer"));
    request = arguments("runtimeProviderID", "other");
    container_set_text(request, "networkMode", "host");
    EXPECT(fails_with(run("create", NULL, request, NULL), "host"));
    fake.ready = false;
    EXPECT(fails_with(run("create", NULL, arguments(NULL, NULL), NULL), "docker is not running."));
    fake.ready = true;
    fake_reset();
    request = arguments("name", "  Web  ");
    container_set_text(request, "baseImage", "alpine:3.22");
    EXPECT(succeeds(run("create", NULL, request, NULL)));
    EXPECT(fake.record_count == 1 && fake.work);
    ContainerRecord *record = &fake.records[0];
    EXPECT(!strcmp(record->name, "Web") && !strcmp(record->provider_id, "docker") && record->cpus == 4 && record->memory_mb == 8192 &&
           record->flags == CONTAINER_RECORD_MANAGED && !strncmp(record->runtime_name, "first-", 6));
    char *path = host_join(NULL, "/home", record->id), *dockerfile = host_join(NULL, path, "BuildContext/Dockerfile");
    EXPECT(fake_file(dockerfile) && strstr(fake_file(dockerfile)->data.data, "FROM alpine:3.22"));
    OrwvValue *state = platform_state(NULL, record->id);
    char *transient = container_string(state, "transientState");
    EXPECT(transient && !strcmp(transient, "creating") && orwv_dictionary_get(state, "buildProgress"));
    free(transient); orwv_free(state); free(path); free(dockerfile);
    EXPECT(fails_with(run("rebuild", record->id, NULL, NULL), "already rebuilding"));
    finish_job();
    fake_reset();
    fake.queued = false;
    EXPECT(fails_with(run("create", NULL, arguments(NULL, NULL), NULL), "Could not start the container build."));
}

static const char *add_container(const char *name, uint32_t flags) {
    static char id[37];
    ContainerRecord record = {.provider_id = "docker", .name = (char *)name, .runtime_name = "rt", .build_context = "",
                              .cpus = 2, .memory_mb = 512, .flags = flags};
    host_identifier(NULL, record.id);
    platform_save_record(NULL, &record, NULL);
    char *context = platform_build_context(NULL, &record, true), *dockerfile = host_join(NULL, context, "Dockerfile");
    fake_put(dockerfile, "FROM debian:bookworm\nRUN make\n", false);
    free(context); free(dockerfile);
    host_save(NULL, record.id, container_empty_configuration() ? NULL : NULL);
    OrwvValue *configuration = container_empty_configuration();
    host_save(NULL, record.id, configuration);
    orwv_free(configuration);
    snprintf(id, sizeof(id), "%s", record.id);
    return id;
}

static void test_definition_operations(void) {
    fake_reset();
    char id[37];
    snprintf(id, sizeof(id), "%s", add_container("App", CONTAINER_RECORD_MANAGED));
    EXPECT(fails_with(run("rename", id, arguments("name", "two\nlines"), NULL), "one line"));
    EXPECT(succeeds(run("rename", id, arguments("name", " Renamed "), NULL)) && !strcmp(fake.records[0].name, "Renamed"));
    EXPECT(fails_with(run("updateDockerfile", id, arguments("dockerfile", "  \n"), NULL), "cannot be empty"));
    EXPECT(succeeds(run("updateDockerfile", id, arguments("dockerfile", "FROM alpine\n"), NULL)));
    EXPECT(fails_with(run("rename", "00000000-0000-4000-8000-000000000099", arguments("name", "x"), NULL), "no longer exists"));
    OrwvValue *request = orwv_dictionary(), *ports = orwv_array(), *port = orwv_dictionary();
    container_set_number(port, "hostPort", 8080);
    container_set_number(port, "containerPort", 80);
    orwv_array_append(ports, port);
    container_set(request, "publishedPorts", ports);
    EXPECT(succeeds(run("configure", id, request, NULL)));
    const OrwvValue *saved = orwv_dictionary_get(orwv_dictionary_get(fake.configurations, id), "publishedPorts");
    EXPECT(orwv_count(saved) == 1);
    fake_put("/data/Project Files", NULL, true);
    fake_put("/data/other/project-files", NULL, true);
    EXPECT(succeeds(run("mountFolder", id, arguments("hostPath", "/data/Project Files/"), NULL)));
    EXPECT(succeeds(run("mountFolder", id, arguments("hostPath", "/data/other/project-files"), NULL)));
    EXPECT(fails_with(run("mountFolder", id, arguments("hostPath", "relative"), NULL), "absolute path"));
    EXPECT(fails_with(run("mountFolder", id, arguments("hostPath", "/missing"), NULL), ""));
    const OrwvValue *mounts = orwv_dictionary_get(orwv_dictionary_get(fake.configurations, id), "mounts");
    char *first = orwv_count(mounts) == 2 ? container_string(orwv_array_at(mounts, 0), "guestPath") : NULL;
    char *second = orwv_count(mounts) == 2 ? container_string(orwv_array_at(mounts, 1), "guestPath") : NULL;
    char *mount_id = orwv_count(mounts) == 2 ? container_string(orwv_array_at(mounts, 0), "id") : NULL;
    EXPECT(first && !strcmp(first, "/workspaces/mounts/project-files") && second && !strcmp(second, "/workspaces/mounts/project-files-2"));
    EXPECT(succeeds(run("unmountFolder", id, arguments("mountID", mount_id), NULL)));
    EXPECT(orwv_count(orwv_dictionary_get(orwv_dictionary_get(fake.configurations, id), "mounts")) == 1);
    EXPECT(fails_with(run("unmountFolder", id, arguments("mountID", "x"), NULL), "mount identifier is invalid"));
    free(first); free(second); free(mount_id);
    EXPECT(succeeds(run("mountFolder", id, arguments(NULL, NULL), NULL)));
    fake.chosen = fake_copy("/data/other/project-files");
    EXPECT(succeeds(run("mountFolder", id, arguments(NULL, NULL), NULL)));
    OrwvValue *result = NULL;
    EXPECT(succeeds(run("chooseFolder", NULL, NULL, &result)));
    char *selected = container_string(result, "selectedFolderPath");
    EXPECT(selected && !strcmp(selected, "/data/other/project-files"));
    free(selected); orwv_free(result);
    request = orwv_dictionary();
    container_set_number(request, "cpus", 2);
    container_set_number(request, "memoryInMB", 1024);
    fake.commands.length = 0;
    EXPECT(succeeds(run("updateResources", id, request, &result)));
    EXPECT(container_flag(result, "resourcesApplied") && fake.records[0].cpus == 2 && fake.records[0].memory_mb == 1024);
    EXPECT(fake.commands.data && strstr(fake.commands.data, "update --cpus 2 --memory 1024m --memory-swap 2048m rt\n"));
    orwv_free(result);
    snprintf(id, sizeof(id), "%s", add_container("Attached", 0));
    EXPECT(fails_with(run("updateDockerfile", id, arguments("dockerfile", "FROM a\n"), NULL), "managed outside Outer Shell"));
    EXPECT(fails_with(run("mountFolder", id, arguments("hostPath", "/data"), NULL), "managed outside Outer Shell"));
    EXPECT(fails_with(run("publishSocket", id, NULL, NULL), "unhandled"));
}

static void test_lifecycle(void) {
    fake_reset();
    char id[37];
    snprintf(id, sizeof(id), "%s", add_container("App", CONTAINER_RECORD_MANAGED));
    fake.commands.length = 0;
    EXPECT(succeeds(run("stop", id, NULL, NULL)));
    EXPECT(succeeds(run("restart", id, NULL, NULL)));
    EXPECT(fake.commands.data && !strcmp(fake.commands.data, "stop --time 30 rt\nlinks stopped\nrestart rt\nlinks stopped\nstarted\n"));
    char absent[37];
    snprintf(absent, sizeof(absent), "%s", add_container("absent one", CONTAINER_RECORD_MANAGED));
    EXPECT(succeeds(run("start", absent, NULL, NULL)) && fake.work);
    finish_job();
    char attached[37];
    snprintf(attached, sizeof(attached), "%s", add_container("absent attached", 0));
    EXPECT(fails_with(run("start", attached, NULL, NULL), "not currently available"));
    fake.commands.length = 0;
    EXPECT(succeeds(run("delete", attached, NULL, NULL)));
    EXPECT(fake.commands.data && !strcmp(fake.commands.data, "links stopped\n"));
    fake.commands.length = 0;
    EXPECT(succeeds(run("delete", id, NULL, NULL)));
    EXPECT(fake.commands.data && strstr(fake.commands.data, "stop --time 30 rt\nrm --force rt\n") && strstr(fake.commands.data, "image rm image-"));
    char *directory = host_join(NULL, "/home", id);
    EXPECT(!fake_file(directory) && !orwv_dictionary_get(fake.configurations, id) && fake.record_count == 1);
    free(directory);
}

static void test_duplicate_and_runtime(void) {
    fake_reset();
    char id[37];
    snprintf(id, sizeof(id), "%s", add_container("Source", CONTAINER_RECORD_MANAGED));
    EXPECT(fails_with(run("duplicate", id, arguments("runtimeProviderID", "podman"), NULL), "not available"));
    EXPECT(succeeds(run("duplicate", id, arguments("runtimeProviderID", "other"), NULL)));
    EXPECT(fake.record_count == 2 && !strcmp(fake.records[1].name, "Source (Other)") && fake.records[1].cpus == 2 &&
           !strcmp(fake.records[1].provider_id, "other"));
    char *context = platform_build_context(NULL, &fake.records[1], false), *dockerfile = host_join(NULL, context, "Dockerfile");
    EXPECT(fake_file(dockerfile) && strstr(fake_file(dockerfile)->data.data, "RUN make"));
    free(context); free(dockerfile);
    ContainerJob *job = fake.argument;
    EXPECT(job && !strcmp(job->source, id) && !job->target);
    finish_job();
    EXPECT(succeeds(run("changeRuntime", id, arguments("runtimeProviderID", "docker"), NULL)) && !fake.work);
    EXPECT(succeeds(run("changeRuntime", id, arguments("runtimeProviderID", "other"), NULL)) && fake.work);
    job = fake.argument;
    EXPECT(job && job->target && !strcmp(job->target, "other"));
    EXPECT(fails_with(run("changeRuntime", id, arguments("runtimeProviderID", "other"), NULL), "already rebuilding"));
    finish_job();
}

static void test_apps(void) {
    fake_reset();
    char id[37];
    snprintf(id, sizeof(id), "%s", add_container("App", CONTAINER_RECORD_MANAGED));
    EXPECT(fails_with(run("startApp", id, arguments("serviceID", "../x"), NULL), "Invalid app identifier."));
    EXPECT(succeeds(run("startApp", id, arguments("serviceID", "org.example.web"), NULL)));
    EXPECT(fake.service.data && !strcmp(fake.service.data, "route 3 |serviceID=org.example.web&operation=start&scope=user\n"));
    fake.service_reply = "The app is missing.";
    EXPECT(fails_with(run("stopApp", id, arguments("serviceID", "org.example.web"), NULL), "The app is missing."));
    fake.service_reply = NULL;
    fake.service_ok = false;
    EXPECT(fails_with(run("restartApp", id, arguments("serviceID", "org.example.web"), NULL), "unreachable"));
    fake.service_ok = true;
    fake.service.length = 0;
    OrwvValue *request = arguments("serviceID", "a b"), *result = NULL;
    container_set_number(request, "logIndex", 2);
    EXPECT(succeeds(run("appLogs", id, request, &result)));
    EXPECT(fake.service.data && strstr(fake.service.data, "route 2 serviceID=a%20b&logIndex=2&bytes=524288|"));
    const OrwvValue *log = orwv_dictionary_get(result, "appLog");
    char *payload = container_string(log, "logPayload"), *backends = container_string(log, "backendsPayload");
    EXPECT(payload && !strcmp(payload, "dGhlIGxvZw==") && backends && !strcmp(backends, "YmFja2VuZHM="));
    free(payload); free(backends); orwv_free(result);
    fake.service_status = 404;
    EXPECT(fails_with(run("appLogs", id, arguments("serviceID", "web"), NULL), "registered logs"));
}

static void test_snapshot_parts(void) {
    fake_reset();
    char id[37];
    snprintf(id, sizeof(id), "%s", add_container("App", CONTAINER_RECORD_MANAGED));
    OrwvValue *snapshot = orwv_dictionary();
    ContainerRecord record = fake_record_copy(&fake.records[0]);
    platform_set_state(NULL, id, "buildProgress", container_preparing_progress("Preparing…"));
    EXPECT(container_definition_snapshot(&platform, &record, snapshot));
    const OrwvValue *mounts = orwv_dictionary_get(snapshot, "mounts"), *definition = orwv_dictionary_get(snapshot, "definition");
    char *guest = orwv_count(mounts) ? container_string(orwv_array_at(mounts, 0), "guestPath") : NULL;
    char *base = container_string(definition, "baseImage");
    EXPECT(guest && !strcmp(guest, container_project_path) && base && !strcmp(base, "debian:bookworm"));
    EXPECT(orwv_dictionary_get(snapshot, "buildProgress") && container_flag(definition, "needsRebuild"));
    free(guest); free(base); orwv_free(snapshot);
    char *state = container_shown_state(&platform, id, "running");
    EXPECT(state && !strcmp(state, "running"));
    free(state);
    platform_set_state(NULL, id, "transientState", container_text_n("creating", 8));
    state = container_shown_state(&platform, id, "running");
    EXPECT(state && !strcmp(state, "creating"));
    free(state);
    snapshot = orwv_dictionary();
    ContainerError error = {0};
    EXPECT(container_configuration_workspace(&platform, id, snapshot, &error));
    const OrwvValue *workspace = orwv_array_at(orwv_dictionary_get(snapshot, "workspaces"), 0);
    char *provider = container_string(orwv_dictionary_get(workspace, "runtime"), "provider");
    EXPECT(provider && !strcmp(provider, "docker") && container_number(workspace, "cpus", 0) == 2);
    free(provider); orwv_free(snapshot); free(error.text.data);
    container_record_free(&record);
    OrwvValue *flags = container_capability_flags(&platform, true, false);
    EXPECT(container_flag(flags, "canChangeRuntime") && container_flag(flags, "canShare") && !container_flag(flags, "supportsLiveMounts"));
    orwv_free(flags);
}

static void test_build_progress(void) {
    fake_reset();
    char id[37];
    snprintf(id, sizeof(id), "%s", add_container("App", CONTAINER_RECORD_MANAGED));
    char *context = platform_build_context(NULL, &fake.records[0], false), *path = host_join(NULL, context, "Dockerfile");
    fake_put(path, "FROM debian\nRUN apt-get update && \\\n    apt-get   install make\nCOPY . /src\n", false);
    free(context); free(path);
    StringBuilder output = {0};
    sb_append(&output, "#1 [internal] load build definition\n#5 [2/3] RUN apt-get update &&     apt-get install make\n"
                       "#5 0.3 Reading package lists...\n");
    ContainerHost host;
    platform_host(NULL, "docker", id, true, &host);
    container_build_output(&platform, &host, id, &output);
    OrwvValue *state = platform_state(NULL, id);
    const OrwvValue *progress = orwv_dictionary_get(state, "buildProgress");
    char *detail = container_string(progress, "detail");
    EXPECT(detail && !strcmp(detail, "Step 2 of 3: RUN apt-get update && apt-get install make"));
    EXPECT(container_number(progress, "sourceStartLine", 0) == 2 && container_number(progress, "sourceEndLine", 0) == 3);
    free(detail); orwv_free(state);
    output.length = 0;
    sb_append(&output, "#1 [internal] load .dockerignore\n");
    container_build_output(&platform, &host, id, &output);
    state = platform_state(NULL, id);
    detail = container_string(orwv_dictionary_get(state, "buildProgress"), "detail");
    EXPECT(detail && !strcmp(detail, "Building the container image…"));
    free(detail); orwv_free(state); free(output.data);
}

static void test_requests(void) {
    StringBuilder message = {0};
    OrwvValue *arguments_value = arguments("workspaceID", "{00000000-0000-4000-8000-00000000002A}");
    StringBuilder encoded = {0};
    container_value_encode(arguments_value, &encoded);
    binary_append_zero(&message, 24);
    binary_write_u16_at(&message, 0, CONTAINER_REQUEST_MESSAGE);
    binary_write_u16_at(&message, 2, 13);
    binary_write_u32_at(&message, 4, 1);
    binary_append_data_ref_at(&message, 8, NULL, 0);
    binary_append_data_ref_at(&message, 16, encoded.data, encoded.length);
    ContainerRequest request;
    ContainerError error = {0};
    EXPECT(container_request_decode((const unsigned char *)message.data, message.length, &request, &error));
    EXPECT(!strcmp(request.operation, "mountFolder") && request.has_workspace && request.flags == 1 &&
           !strcmp(request.workspace, "00000000-0000-4000-8000-00000000002a"));
    orwv_free(request.arguments);
    binary_write_u16_at(&message, 2, 200);
    EXPECT(!container_request_decode((const unsigned char *)message.data, message.length, &request, &error) &&
           strstr(error.text.data, "not supported"));
    orwv_free(request.arguments);
    free(error.text.data);
    StringBuilder response = {0};
    OrwvValue *result = arguments("built", "yes");
    EXPECT(container_response(NULL, result, NULL, &response) && read_uint16_le((unsigned char *)response.data) == CONTAINER_RESPONSE_MESSAGE &&
           read_uint32_le((unsigned char *)response.data + 2) == 0 && read_uint32_le((unsigned char *)response.data + 18) > 0);
    EXPECT(container_response("no", result, NULL, &response) && read_uint32_le((unsigned char *)response.data + 2) == 1 &&
           read_uint32_le((unsigned char *)response.data + 10) == 2 && read_uint32_le((unsigned char *)response.data + 18) == 0);
    orwv_free(result); orwv_free(arguments_value);
    free(message.data); free(encoded.data); free(response.data);
    char id[37];
    EXPECT(container_canonical_id("0000000000004000800000000000002A", id) && !strcmp(id, "00000000-0000-4000-8000-00000000002a"));
    EXPECT(!container_canonical_id("not an id", id));
}

static void transfer_request(StringBuilder *request, uint16_t operation, const char *transfer, uint64_t offset, uint64_t size,
                             const char *data) {
    request->length = 0;
    binary_append_zero(request, 48);
    unsigned char *header = (unsigned char *)request->data;
    memcpy(header, "OSCT", 4);
    write_uint16_le(header + 4, 1);
    write_uint16_le(header + 6, operation);
    for (size_t i = 0, j = 0; i < 16; j++) {
        if (transfer[j] == '-') continue;
        unsigned value = 0;
        sscanf(transfer + j, "%2x", &value);
        header[8 + i++] = (unsigned char)value;
        j++;
    }
    write_uint64_le(header + 24, offset);
    write_uint64_le(header + 32, size);
    if (data) {
        write_uint32_le(header + 40, 48);
        write_uint32_le(header + 44, (uint32_t)strlen(data));
        sb_append(request, data);
    }
}

static void test_transfers(void) {
    fake_reset();
    OrwvValue *result = NULL;
    EXPECT(succeeds(run("beginImport", NULL, NULL, &result)));
    char *transfer = container_string(result, "transferID");
    orwv_free(result);
    StringBuilder request = {0}, reply = {0};
    transfer_request(&request, CONTAINER_TRANSFER_APPEND, transfer, 0, 5, "hello");
    container_transfer_chunk(&platform, (const unsigned char *)request.data, request.length, &reply);
    EXPECT(read_uint16_le((unsigned char *)reply.data + 6) == 0 && container_read_u64((unsigned char *)reply.data + 8) == 5);
    container_transfer_chunk(&platform, (const unsigned char *)request.data, request.length, &reply);
    EXPECT(read_uint16_le((unsigned char *)reply.data + 6) == 0 && container_read_u64((unsigned char *)reply.data + 8) == 5);
    transfer_request(&request, CONTAINER_TRANSFER_APPEND, transfer, 9, 2, "!!");
    container_transfer_chunk(&platform, (const unsigned char *)request.data, request.length, &reply);
    EXPECT(read_uint16_le((unsigned char *)reply.data + 6) == 1 && strstr(reply.data + 40, "expected offset 5, not 9"));
    char *root = platform_transfer(NULL, transfer, false), *archive = host_join(NULL, root, "container.outershell-container");
    fake_put(archive, "0123456789", false);
    transfer_request(&request, CONTAINER_TRANSFER_READ, transfer, 4, 4, NULL);
    container_transfer_chunk(&platform, (const unsigned char *)request.data, request.length, &reply);
    EXPECT(container_read_u64((unsigned char *)reply.data + 8) == 8 && container_read_u64((unsigned char *)reply.data + 16) == 10 &&
           read_uint32_le((unsigned char *)reply.data + 28) == 4 && !memcmp(reply.data + 40, "4567", 4));
    transfer_request(&request, CONTAINER_TRANSFER_READ, transfer, 8, 4, NULL);
    container_transfer_chunk(&platform, (const unsigned char *)request.data, request.length, &reply);
    EXPECT(read_uint32_le((unsigned char *)reply.data + 28) == 2 && !fake_file(root));
    transfer_request(&request, 9, transfer, 0, 0, NULL);
    container_transfer_chunk(&platform, (const unsigned char *)request.data, request.length, &reply);
    EXPECT(strstr(reply.data + 40, "unsupported"));
    OrwvValue *cancel = arguments("transferID", transfer);
    EXPECT(succeeds(run("cancelImport", NULL, cancel, NULL)));
    EXPECT(fails_with(run("cancelImport", NULL, arguments("transferID", "x"), NULL), "transfer identifier is invalid"));
    free(transfer); free(root); free(archive); free(request.data); free(reply.data);
    char *name = container_transfer_file_name("My App/2");
    EXPECT(!strcmp(name, "My-App-2.outershell-container"));
    free(name);
}

int main(void) {
    test_create();
    test_definition_operations();
    test_lifecycle();
    test_duplicate_and_runtime();
    test_apps();
    test_snapshot_parts();
    test_build_progress();
    test_requests();
    test_transfers();
    fake_reset();
    orwv_free(fake.state);
    orwv_free(fake.configurations);
    if (failures) {
        fprintf(stderr, "%d container operations checks failed\n", failures);
        return 1;
    }
    puts("Container operations tests passed.");
    return 0;
}
