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

static void expect_text(const char *name, const char *input, char *actual, const char *expected) {
    if (actual && !strcmp(actual, expected)) { free(actual); return; }
    failures++;
    fprintf(stderr, "FAIL %s\ninput:\n%s\nexpected:\n%s\nactual:\n%s\n\n", name, input, expected,
            actual ? actual : "(null)");
    free(actual);
}

static char *joined(const char *a, const char *b, const char *c) {
    StringBuilder text = {0};
    sb_append(&text, a);
    sb_append(&text, b);
    sb_append(&text, c);
    return text.data;
}

static void test_missing_support_lines(void) {
    const char *copy = "COPY --from=outershell/support /outershell-rootfs/ /\n";
    const char *entry = "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]";
    char *entry_line = joined(entry, "\n", "");
    char *root_entry = joined("USER root\n", entry, "\n");
    char *from_copy = joined("FROM a\n", copy, "");
    struct { char *dockerfile; const char *missing; } cases[] = {
        {joined("FROM a\n", copy, ""), entry_line},
        {joined(from_copy, entry, "\n"), ""},
        {joined("FROM a\nRUN x\n", "", ""), ""},
        {joined("", "", ""), ""},
        {joined(from_copy, "ENTRYPOINT [\"/mine\"]\n", ""), ""},
        {joined(from_copy, "USER app\n", ""), root_entry},
        {joined(from_copy, entry, "\nUSER app:staff\n"), "USER root\n"},
        {joined(from_copy, entry, "\nUSER app\nUSER 0:0\n"), ""},
        {joined("FROM a\nUSER $NAME\n", copy, entry), ""},
        {joined("FROM a AS b\n", copy, "FROM c\n"), ""},
        {joined("FROM a AS b\n", copy, "FROM --platform=x B\n"), entry_line},
        {joined("FROM a AS b\nCOPY --from=outershell/support /outershell-rootfs/ /\n", entry, "\nFROM b as c\nFROM c\n"), ""},
        {joined("FROM a\nCOPY --chmod=1 --from=outershell/support:latest /x /\n", "", ""), entry_line},
        {joined("FROM a\nCOPY --from=outershell/supports /x /\n", "", ""), ""},
        {joined(from_copy, "RUN python <<'EOF'\nfrom x import y\nENTRYPOINT z\nEOF\n", ""), entry_line},
        {joined(from_copy, "RUN cat <<-A <<B\nUSER q\nA\nUSER q\nB\n", ""), entry_line},
        {joined(from_copy, "RUN x \\\n  # note\n  USER q\n", ""), entry_line},
        {joined(from_copy, "RUN cat <<<word\nUSER q\n", ""), root_entry},
        {joined("from a\n  copy --from=outershell/support /outershell-rootfs/ /\n",
                "\tentrypoint exec /usr/local/bin/outershell-container-init\n", ""), ""},
        {joined("FROM a\r\nCOPY --from=outershell/support /outershell-rootfs/ /", "\r\nUSER root\r\n", ""), entry_line},
        {joined("# syntax=x\nFROM a\n# ENTRYPOINT [\"z\"]\n", copy, ""), entry_line},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        bool entrypoint = true;
        char name[64];
        snprintf(name, sizeof(name), "missing support lines %zu", i);
        expect_text(name, cases[i].dockerfile, container_missing_support_lines(cases[i].dockerfile, &entrypoint),
                    cases[i].missing);
        if (entrypoint != (strstr(cases[i].missing, "ENTRYPOINT") != NULL)) {
            failures++;
            fprintf(stderr, "FAIL %s entrypoint flag\n", name);
        }
        free(cases[i].dockerfile);
    }
    free(entry_line); free(root_entry); free(from_copy);
}

static void test_upgraded_dockerfile(void) {
    const char *legacy = "# syntax=docker/dockerfile:1\nFROM outershell/container-base:21\nUSER root\n";
    expect_text("legacy base", legacy, container_upgraded_dockerfile(legacy),
                "# syntax=docker/dockerfile:1\nFROM debian:bookworm\n"
                "COPY --from=outershell/support /outershell-rootfs/ /\nUSER root\n");
    const char *bootstrapped = "FROM alpine:3.22\n\nCOPY --chmod=0755 .outershell/bootstrap/ /tmp/outershell-bootstrap/\n"
                               "RUN /tmp/outershell-bootstrap/install.sh && rm -rf /tmp/outershell-bootstrap\nRUN true\n";
    expect_text("legacy bootstrap", bootstrapped, container_upgraded_dockerfile(bootstrapped),
                "FROM alpine:3.22\n\nCOPY --from=outershell/support /outershell-rootfs/ /\nRUN true\n");
    const char *current = "FROM debian:bookworm\nCOPY --from=outershell/support /outershell-rootfs/ /\n";
    expect_text("current", current, container_upgraded_dockerfile(current), current);
    const char *flags = "from --platform=linux/amd64 outershell/container-base:7 AS build\r\nRUN x";
    expect_text("legacy base with flags", flags, container_upgraded_dockerfile(flags),
                "from --platform=linux/amd64 debian:bookworm AS build\r\n"
                "COPY --from=outershell/support /outershell-rootfs/ /\nRUN x");
    expect_text("empty", "", container_upgraded_dockerfile(""), "");
}

static void test_completed_dockerfile(void) {
    const char *copy = "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /";
    StringBuilder error = {0};
    expect_text("completed", copy, container_completed_dockerfile(copy, false, &error),
                "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
                "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]\n");
    char *external = container_completed_dockerfile(copy, true, &error);
    if (external || !error.data || !strstr(error.data, "add this to the end of the Dockerfile:\nENTRYPOINT")) {
        failures++;
        fprintf(stderr, "FAIL external Dockerfiles are not completed\n");
    }
    free(external); free(error.data); error = (StringBuilder){0};
    const char *user = "FROM a\nCOPY --from=outershell/support /x /\nENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]\nUSER app\n";
    char *root = container_completed_dockerfile(user, false, &error);
    if (root || !error.data || !strstr(error.data, "USER root\n")) {
        failures++;
        fprintf(stderr, "FAIL a missing USER root line is not added\n");
    }
    free(root); free(error.data); error = (StringBuilder){0};
    expect_text("nothing missing", "FROM a\n", container_completed_dockerfile("FROM a\n", true, &error), "FROM a\n");
    expect_text("empty completed", "", container_completed_dockerfile("", false, &error), "");
    free(error.data);
}

static void test_base_image(void) {
    struct { const char *dockerfile, *image; } cases[] = {
        {"FROM debian:bookworm\n", "debian:bookworm"},
        {"# syntax=x\r\n\tfrom --platform=linux/arm64  alpine AS build\nFROM other\n", "alpine"},
        {"FROM\nFROM b\n", "b"},
        {"FROM --platform=x\nFROM b\n", ""},
        {"FROMx a\n", ""},
        {"", ""},
        {"FROM - a\n", "-"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++)
        expect_text("base image", cases[i].dockerfile, container_base_image(cases[i].dockerfile), cases[i].image);
    expect_text("default", "", container_default_dockerfile("alpine:3.22"),
                "FROM alpine:3.22\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
                "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]\n");
}


typedef struct {
    const char *prefix;
    bool ok;
    const char *output;
} FakeResponse;

typedef struct {
    char *paths[64];
    StringBuilder files[64];
    size_t file_count;
    const char *folders[16];
    size_t folder_count;
    const char *protected_prefix;
    StringBuilder commands;
    FakeResponse responses[16];
    size_t response_count;
    StringBuilder configuration;
    unsigned identifiers;
    bool helpers, register_ok;
    char registered[100];
} FakeHost;

static FakeHost fake;

static bool fake_run(void *context, const char *const *arguments, StringBuilder *output) {
    (void)context;
    StringBuilder line = {0};
    for (size_t i = 0; arguments[i]; i++) {
        if (i) sb_append(&line, " ");
        sb_append(&line, arguments[i]);
    }
    sb_append(&fake.commands, line.data);
    sb_append(&fake.commands, "\n");
    bool ok = true;
    for (size_t i = fake.response_count; i-- > 0;)
        if (!strncmp(line.data, fake.responses[i].prefix, strlen(fake.responses[i].prefix))) {
            ok = fake.responses[i].ok;
            sb_append(output, fake.responses[i].output);
            break;
        }
    free(line.data);
    return ok;
}

static void fake_respond(const char *prefix, bool ok, const char *output) {
    fake.responses[fake.response_count++] = (FakeResponse){prefix, ok, output};
}

static ptrdiff_t fake_file(const char *path) {
    for (size_t i = 0; i < fake.file_count; i++)
        if (!strcmp(fake.paths[i], path)) return (ptrdiff_t)i;
    return -1;
}

static void fake_put(const char *path, const char *text) {
    ptrdiff_t index = fake_file(path);
    if (index < 0) {
        index = (ptrdiff_t)fake.file_count++;
        fake.paths[index] = container_copy_text(path);
    }
    fake.files[index].length = 0;
    sb_append_n(&fake.files[index], text, strlen(text));
}

static char *fake_contents(const char *path) {
    ptrdiff_t index = fake_file(path);
    return index < 0 ? NULL : container_copy_text(fake.files[index].data ? fake.files[index].data : "");
}

static bool fake_folder(const char *path) {
    for (size_t i = 0; i < fake.folder_count; i++)
        if (!strcmp(fake.folders[i], path)) return true;
    return false;
}

static bool fake_exists(void *context, const char *path) {
    (void)context;
    return fake_file(path) >= 0 || fake_folder(path);
}

static bool fake_mount_source_valid(void *context, const char *path) {
    (void)context;
    return path[0] == '/' && fake_folder(path);
}

static bool fake_path_protected(void *context, const char *path) {
    (void)context;
    return fake.protected_prefix && !strncmp(path, fake.protected_prefix, strlen(fake.protected_prefix));
}

static char *fake_join(void *context, const char *directory, const char *name) {
    (void)context;
    StringBuilder path = {0};
    sb_append(&path, directory);
    sb_append(&path, "/");
    sb_append(&path, name);
    return path.data;
}

static bool fake_make_directory(void *context, const char *path) {
    (void)context; (void)path;
    return true;
}

static bool fake_read_file(void *context, const char *path, size_t limit, StringBuilder *data) {
    (void)context; (void)limit;
    ptrdiff_t index = fake_file(path);
    return index >= 0 && sb_append_n(data, fake.files[index].data ? fake.files[index].data : "", fake.files[index].length);
}

static bool fake_write_file(void *context, const char *path, const void *data, size_t length) {
    (void)context;
    StringBuilder text = {0};
    sb_append_n(&text, data, length);
    fake_put(path, text.data ? text.data : "");
    free(text.data);
    return true;
}

static bool fake_remove_file(void *context, const char *path) {
    (void)context;
    ptrdiff_t index = fake_file(path);
    if (index < 0) return false;
    free(fake.paths[index]);
    free(fake.files[index].data);
    fake.paths[index] = container_copy_text("(removed)");
    fake.files[index] = (StringBuilder){0};
    return true;
}

static OrwvValue *fake_load_configuration(void *context, const char *id) {
    (void)context; (void)id;
    return container_dictionary_decode(&fake.configuration);
}

static bool fake_save_configuration(void *context, const char *id, const OrwvValue *configuration) {
    (void)context; (void)id;
    return container_value_encode(configuration, &fake.configuration);
}

static bool fake_new_identifier(void *context, char id[37]) {
    (void)context;
    snprintf(id, 37, "00000000-0000-4000-8000-%012u", ++fake.identifiers);
    return true;
}

static bool fake_prepare_helpers(void *context, const char *directory) {
    (void)context; (void)directory;
    return fake.helpers;
}

static bool fake_register_replacement(void *context, const char *id, const char *runtime_name) {
    (void)context; (void)id;
    snprintf(fake.registered, sizeof(fake.registered), "%s", runtime_name);
    return fake.register_ok;
}

static uint64_t fake_milliseconds(void *context) {
    (void)context;
    return 42;
}

static const char *const fake_support_files[] = {"Dockerfile", "bin/outerctl"};

static bool fake_support_context(void *context, ContainerSupportContext *support) {
    (void)context;
    *support = (ContainerSupportContext){"/bootstrap", fake_support_files, 2, "/home/support.Dockerfile"};
    return true;
}

static ContainerHost fake_host(bool docker) {
    for (size_t i = 0; i < fake.file_count; i++) { free(fake.paths[i]); free(fake.files[i].data); }
    free(fake.commands.data);
    free(fake.configuration.data);
    fake = (FakeHost){.register_ok = true};
    return (ContainerHost){
        .provider_id = docker ? "docker" : "wsl.container",
        .remove_verb = docker ? "rm" : "remove",
        .supports_rename = docker,
        .supports_init = docker,
        .supports_stop_timeout = true,
        .supports_restart_policies = true,
        .supports_host_network = true,
        .supports_network_none = true,
        .publish_protocol = docker,
        .path_separators = "/",
        .support_context = fake_support_context,
        .run = fake_run,
        .exists = fake_exists,
        .mount_source_valid = fake_mount_source_valid,
        .path_protected = fake_path_protected,
        .join = fake_join,
        .make_directory = fake_make_directory,
        .read_file = fake_read_file,
        .write_file = fake_write_file,
        .remove_file = fake_remove_file,
        .load_configuration = fake_load_configuration,
        .save_configuration = fake_save_configuration,
        .new_identifier = fake_new_identifier,
        .prepare_helpers = fake_prepare_helpers,
        .register_replacement = fake_register_replacement,
        .milliseconds = fake_milliseconds,
    };
}

static void expect(bool condition, const char *name) {
    if (condition) return;
    failures++;
    fprintf(stderr, "FAIL %s\n", name);
}

static void expect_commands(const char *name, const char *expected) {
    expect_text(name, "", container_copy_text(fake.commands.data ? fake.commands.data : ""), expected);
    fake.commands.length = 0;
    if (fake.commands.data) fake.commands.data[0] = 0;
}

static OrwvValue *mount_value(const char *source, const char *guest, bool read_only) {
    OrwvValue *mount = orwv_dictionary();
    container_set_text(mount, "hostPath", source);
    container_set_text(mount, "guestPath", guest);
    container_set_flag(mount, "isReadOnly", read_only);
    return mount;
}

static OrwvValue *pair_value(const char *key, const char *a, const char *key2, const char *b) {
    OrwvValue *value = orwv_dictionary();
    container_set_text(value, key, a);
    container_set_text(value, key2, b);
    return value;
}

static OrwvValue *port_value(int64_t source, int64_t target) {
    OrwvValue *port = orwv_dictionary();
    container_set_number(port, "hostPort", source);
    container_set_number(port, "containerPort", target);
    return port;
}

static const char *configure_with(const ContainerHost *host, OrwvValue *configuration, OrwvValue *request) {
    const char *error = container_configure(host, configuration, request);
    orwv_free(request);
    return error;
}

static OrwvValue *request_with(const char *key, OrwvValue *a, OrwvValue *b) {
    OrwvValue *request = orwv_dictionary(), *list = orwv_array();
    if (a) orwv_array_append(list, a);
    if (b) orwv_array_append(list, b);
    container_set(request, key, list);
    return request;
}

static void test_configure(void) {
    ContainerHost host = fake_host(true);
    fake.folders[fake.folder_count++] = "/work/project";
    fake.folders[fake.folder_count++] = "/work/other";
    fake.folders[fake.folder_count++] = "/home/me/.outershell";
    fake.protected_prefix = "/home/me/.outershell";
    OrwvValue *configuration = container_empty_configuration();
    OrwvValue *request = request_with("mounts", mount_value("/work/project", "/src", false), NULL);
    container_set(request, "environment", orwv_array());
    orwv_array_append((OrwvValue *)orwv_dictionary_get(request, "environment"), pair_value("name", "GREETING", "value", "hi"));
    container_set(request, "publishedPorts", orwv_array());
    orwv_array_append((OrwvValue *)orwv_dictionary_get(request, "publishedPorts"), port_value(8080, 80));
    expect(!configure_with(&host, configuration, request), "configure accepts a valid request");
    const OrwvValue *mount = orwv_array_at(orwv_dictionary_get(configuration, "mounts"), 0);
    expect_text("mount identifier", "", container_string(mount, "id"), "00000000-0000-4000-8000-000000000001");
    expect_text("mount name", "", container_string(mount, "name"), "project");
    expect(!configure_with(&host, configuration, request_with("mounts", mount_value("/work/project", "/src", true), NULL)),
           "configure keeps a mount");
    mount = orwv_array_at(orwv_dictionary_get(configuration, "mounts"), 0);
    expect_text("kept identifier", "", container_string(mount, "id"), "00000000-0000-4000-8000-000000000001");
    expect(container_flag(mount, "isReadOnly"), "configure updates read-only");
    expect(!configure_with(&host, configuration, request_with("mounts", mount_value("/work/other", "/src", true), NULL)),
           "configure moves a mount");
    mount = orwv_array_at(orwv_dictionary_get(configuration, "mounts"), 0);
    expect_text("moved identifier", "", container_string(mount, "id"), "00000000-0000-4000-8000-000000000001");
    expect_text("moved name", "", container_string(mount, "name"), "other");
    expect(orwv_count(orwv_dictionary_get(configuration, "environment")) == 1, "configure keeps lists it was not given");
    const char *invalid_mounts = "Each mounted folder needs an existing local folder and a unique absolute container path.";
    struct { OrwvValue *request; const char *error; } failures_expected[] = {
        {request_with("mounts", mount_value("/missing", "/src", true), NULL), invalid_mounts},
        {request_with("mounts", mount_value("/work/project", "/a:b", true), NULL), invalid_mounts},
        {request_with("mounts", mount_value("/work/project", "/", true), NULL), invalid_mounts},
        {request_with("mounts", mount_value("/work/project", "/var/lib/outershell/project", true), NULL), invalid_mounts},
        {request_with("mounts", mount_value("/work/project", "/a", true), mount_value("/work/other", "/a", true)), invalid_mounts},
        {request_with("mounts", mount_value("/home/me/.outershell", "/a", false), NULL),
         "A writable folder mount cannot include or be inside Outer Shell's own folders."},
        {request_with("environment", pair_value("name", "1X", "value", ""), NULL),
         "Environment variable names must be unique shell identifiers."},
        {request_with("environment", pair_value("name", "A", "value", "1"), pair_value("name", "A", "value", "2")),
         "Environment variable names must be unique shell identifiers."},
        {request_with("publishedPorts", port_value(80, 80), port_value(80, 81)),
         "Published ports need a unique host port and values from 1 through 65535."},
        {request_with("publishedPorts", port_value(0, 80), NULL),
         "Published ports need a unique host port and values from 1 through 65535."},
    };
    for (size_t i = 0; i < sizeof(failures_expected) / sizeof(*failures_expected); i++) {
        OrwvValue *copy = container_copy(configuration);
        const char *error = configure_with(&host, copy, failures_expected[i].request);
        expect_text("configure rejects", "", container_copy_text(error ? error : "(accepted)"), failures_expected[i].error);
        orwv_free(copy);
    }
    OrwvValue *settings = orwv_dictionary();
    container_set_text(settings, "networkMode", "host");
    expect_text("host networking", "", container_copy_text(configure_with(&host, configuration, settings)),
                "Host networking uses server ports directly; remove published port mappings.");
    orwv_free(configuration);
}

static ContainerSubject fake_subject(const char *runtime_id, bool running) {
    return (ContainerSubject){
        .id = "11111111-2222-3333-4444-555555555555",
        .directory = "/home/c",
        .build_context = "/home/c/BuildContext",
        .mount_project = true,
        .cpus = 2,
        .memory_mb = 2048,
        .image = "outershell/managed-11111111-2222-3333-4444-555555555555:latest",
        .runtime_id = runtime_id,
        .running = running,
    };
}

static void test_create_arguments(void) {
    ContainerSubject subject = fake_subject("", false);
    for (int docker = 1; docker >= 0; docker--) {
        ContainerHost host = fake_host(docker);
        fake.folders[fake.folder_count++] = "/work/project";
        fake.folders[fake.folder_count++] = "/home/c/Persistent Data/00000000-0000-4000-8000-000000000009";
        OrwvValue *configuration = container_empty_configuration();
        orwv_array_append((OrwvValue *)orwv_dictionary_get(configuration, "mounts"), mount_value("/work/project", "/src", true));
        OrwvValue *mount = (OrwvValue *)orwv_array_at(orwv_dictionary_get(configuration, "mounts"), 0);
        container_set_text(mount, "id", "00000000-0000-4000-8000-000000000001");
        container_set_text(mount, "name", "project");
        OrwvValue *items = (OrwvValue *)orwv_dictionary_get(configuration, "persistentData");
        orwv_array_append(items, pair_value("id", "00000000-0000-4000-8000-000000000008", "guestPath", "/var/data"));
        orwv_array_append(items, pair_value("id", "00000000-0000-4000-8000-000000000009", "guestPath", "/var/old"));
        orwv_array_append(items, pair_value("id", "00000000-0000-4000-8000-00000000000a", "guestPath", "/src"));
        OrwvValue *gone = pair_value("id", "00000000-0000-4000-8000-00000000000b", "guestPath", "/var/gone");
        container_set_flag(gone, "isDeclared", false);
        orwv_array_append(items, gone);
        orwv_array_append((OrwvValue *)orwv_dictionary_get(configuration, "environment"), pair_value("name", "A", "value", "b c"));
        orwv_array_append((OrwvValue *)orwv_dictionary_get(configuration, "publishedPorts"), port_value(8080, 80));
        if (!docker) {
            container_set_text(configuration, "restartPolicy", "unless-stopped");
            container_set(configuration, "publishedPorts", orwv_array());
            container_set_text(configuration, "networkMode", "host");
        }
        fake_put("/home/c/Volume Archives/00000000-0000-4000-8000-000000000008.tar", "tar");
        fake_respond("volume inspect", false, "");
        expect(!container_configuration_error(&host, configuration), "the configuration is valid");
        ContainerArguments args = {0};
        expect(container_create_arguments(&host, &subject, "outershell-x", configuration, &args), "create arguments");
        StringBuilder line = {0};
        for (size_t i = 0; i < args.count; i++) { if (i) sb_append(&line, " "); sb_append(&line, args.values[i]); }
        expect_text(docker ? "docker create" : "wslc create", "", line.data, docker
            ? "create --name outershell-x --label org.outershell.container-id=11111111-2222-3333-4444-555555555555 "
              "--init --stop-timeout 30 --cpus 2 --memory 2048M "
              "--mount type=bind,source=/home/c/BuildContext,target=/var/lib/outershell/project "
              "--mount type=bind,source=/work/project,target=/src,readonly "
              "--mount type=volume,source=outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000008,target=/var/data "
              "--mount type=bind,source=/home/c/Persistent Data/00000000-0000-4000-8000-000000000009,target=/var/old "
              "--env A=b c --publish 127.0.0.1:8080:80/tcp "
              "outershell/managed-11111111-2222-3333-4444-555555555555:latest"
            : "create --name outershell-x --label org.outershell.container-id=11111111-2222-3333-4444-555555555555 "
              "--stop-timeout 30 --network host --restart unless-stopped --cpus 2 --memory 2048M "
              "--mount type=bind,source=/home/c/BuildContext,target=/var/lib/outershell/project "
              "--mount type=bind,source=/work/project,target=/src,readonly "
              "--mount type=volume,source=outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000008,target=/var/data "
              "--mount type=bind,source=/home/c/Persistent Data/00000000-0000-4000-8000-000000000009,target=/var/old "
              "--env A=b c "
              "outershell/managed-11111111-2222-3333-4444-555555555555:latest");
        expect_commands("volume preparation",
            "volume inspect outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000008\n"
            "volume create outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000008\n"
            "run --rm --network none --user 0 --mount type=volume,source=outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000008,target=/data "
            "--mount type=bind,source=/home/c/Volume Archives,target=/transfer,readonly --entrypoint /bin/tar alpine:3.22 "
            "-xpf /transfer/00000000-0000-4000-8000-000000000008.tar -C /data\n");
        expect(fake_file("/home/c/Volume Archives/00000000-0000-4000-8000-000000000008.tar") < 0, "a restored archive is removed");
        container_arguments_free(&args);
        orwv_free(configuration);
    }
}


static void rebuild_fixture(void) {
    fake_put("/home/c/BuildContext/Dockerfile", "FROM debian\nRUN true\n");
    fake_respond("image inspect outershell/managed", true, "[{\"Config\":{\"Volumes\":{\"/var/data\":{}},\"Labels\":null}}]");
    fake_respond("create", true, "0000000000000000000000000000000000000000000000000000000000000001\n");
}

static void test_rebuild(void) {
    ContainerHost host = fake_host(true);
    rebuild_fixture();
    ContainerSubject subject = fake_subject("old", true);
    ContainerResult result = {0};
    expect(container_rebuild(&host, &subject, &result), "a running container is rebuilt");
    expect(result.running && result.replaced, "the replacement runs");
    expect_text("new identifier", "", container_copy_text(result.runtime_id),
                "0000000000000000000000000000000000000000000000000000000000000001");
    expect_text("registered name", "", container_copy_text(fake.registered),
                "outershell-container-11111111-2222-3333-4444-555555555555");
    expect_commands("rebuild of a running container",
        "build --progress plain --tag outershell/managed-11111111-2222-3333-4444-555555555555:latest "
        "--file /home/c/Dockerfile.outershell /home/c/BuildContext\n"
        "image inspect outershell/managed-11111111-2222-3333-4444-555555555555:latest\n"
        "volume inspect outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000001\n"
        "create --name outershell-container-11111111-2222-3333-4444-555555555555 --label org.outershell.container-id=11111111-2222-3333-4444-555555555555 "
        "--init --stop-timeout 30 --cpus 2 --memory 2048M "
        "--mount type=bind,source=/home/c/BuildContext,target=/var/lib/outershell/project "
        "--mount type=volume,source=outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000001,target=/var/data "
        "outershell/managed-11111111-2222-3333-4444-555555555555:latest\n"
        "stop old\n"
        "start 0000000000000000000000000000000000000000000000000000000000000001\n"
        "rm --force old\n");
    OrwvValue *configuration = container_load_configuration(&host, subject.id);
    expect(!container_needs_rebuild(configuration, "FROM debian\nRUN true\n", &subject), "a rebuilt container is realized");
    expect(container_needs_rebuild(configuration, "FROM debian\n", &subject), "a changed Dockerfile needs a rebuild");
    ContainerSubject resized = subject;
    resized.cpus = 3;
    expect(container_needs_rebuild(configuration, "FROM debian\nRUN true\n", &resized), "changed resources need a rebuild");
    expect(orwv_count(orwv_dictionary_get(configuration, "persistentData")) == 1, "image volumes are recorded");
    orwv_free(configuration);
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    subject = fake_subject("", false);
    expect(container_rebuild(&host, &subject, &result) && result.running, "a missing container is started");
    expect(strstr(fake.commands.data, "\nstart 00") && !strstr(fake.commands.data, "\nstop ") && !strstr(fake.commands.data, "\nrm "),
           "a missing container is started without removing anything");
    container_result_free(&result);

    host = fake_host(false);
    rebuild_fixture();
    subject = fake_subject("old", false);
    expect(container_rebuild(&host, &subject, &result) && !result.running, "a stopped container stays stopped");
    expect(!strstr(fake.commands.data, "start ") && strstr(fake.commands.data, "remove --force old"),
           "a stopped container is replaced without starting");
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    fake_respond("start 00", false, "");
    subject = fake_subject("old", true);
    expect(!container_rebuild(&host, &subject, &result), "a replacement that cannot start fails");
    expect_text("start failure", "", container_copy_text(result.error),
                "The replacement container could not start. The previous container was retained.");
    expect(strstr(fake.commands.data, "rm --force 0000") && strstr(fake.commands.data, "start old") &&
           !strstr(fake.commands.data, "rm --force old"), "the previous container is restarted and kept");
    expect(!fake.registered[0], "a failed replacement is not registered");
    container_result_free(&result);

    const char *stable = "outershell-container-11111111-2222-3333-4444-555555555555";
    host = fake_host(true);
    rebuild_fixture();
    subject = fake_subject(stable, true);
    expect(container_rebuild(&host, &subject, &result) && result.running, "a container with its own name is rebuilt");
    expect_commands("rebuild that renames the previous container aside",
        "build --progress plain --tag outershell/managed-11111111-2222-3333-4444-555555555555:latest "
        "--file /home/c/Dockerfile.outershell /home/c/BuildContext\n"
        "image inspect outershell/managed-11111111-2222-3333-4444-555555555555:latest\n"
        "rename outershell-container-11111111-2222-3333-4444-555555555555 "
        "outershell-container-11111111-2222-3333-4444-555555555555-replaced-42\n"
        "volume inspect outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000001\n"
        "create --name outershell-container-11111111-2222-3333-4444-555555555555 --label org.outershell.container-id=11111111-2222-3333-4444-555555555555 "
        "--init --stop-timeout 30 --cpus 2 --memory 2048M "
        "--mount type=bind,source=/home/c/BuildContext,target=/var/lib/outershell/project "
        "--mount type=volume,source=outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000001,target=/var/data "
        "outershell/managed-11111111-2222-3333-4444-555555555555:latest\n"
        "stop outershell-container-11111111-2222-3333-4444-555555555555-replaced-42\n"
        "start 0000000000000000000000000000000000000000000000000000000000000001\n"
        "rm --force outershell-container-11111111-2222-3333-4444-555555555555-replaced-42\n");
    expect(!strcmp(fake.registered, stable), "the replacement keeps the container's name");
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    fake_respond("create", false, "no\n");
    subject = fake_subject(stable, true);
    expect(!container_rebuild(&host, &subject, &result), "a replacement that cannot be created fails");
    expect(strstr(fake.commands.data, "\nrename outershell-container-11111111-2222-3333-4444-555555555555-replaced-42 "
                                      "outershell-container-11111111-2222-3333-4444-555555555555\n") &&
           !strstr(fake.commands.data, "\nstop ") && !strstr(fake.commands.data, "\nrm ") && !fake.registered[0],
           "the previous container gets its name back, still running");
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    fake_respond("start 00", false, "");
    subject = fake_subject(stable, true);
    expect(!container_rebuild(&host, &subject, &result), "a renamed-aside replacement that cannot start fails");
    {
        const char *back = strstr(fake.commands.data, "\nrename outershell-container-11111111-2222-3333-4444-555555555555-replaced-42 "
                                                      "outershell-container-11111111-2222-3333-4444-555555555555\n");
        const char *restart = strstr(fake.commands.data, "\nstart outershell-container-11111111-2222-3333-4444-555555555555\n");
        expect(strstr(fake.commands.data, "\nrm --force 0000") && back && restart && back < restart,
               "the previous container gets its name back and runs again");
    }
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    subject = fake_subject(stable, false);
    expect(container_rebuild(&host, &subject, &result) && !result.running, "a stopped container with its own name stays stopped");
    expect(!strstr(fake.commands.data, "\nstart ") && !strstr(fake.commands.data, "\nstop ") &&
           strstr(fake.commands.data, "\nrm --force outershell-container-11111111-2222-3333-4444-555555555555-replaced-42\n"),
           "a stopped container is replaced without starting");
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    fake_respond("build", false, "boom\n");
    subject = fake_subject("old", true);
    expect(!container_rebuild(&host, &subject, &result), "a failed build fails");
    expect(!strstr(fake.commands.data, "\nstop ") && !strstr(fake.commands.data, "\ncreate "), "a failed build changes nothing");
    expect_text("failed build log", "", fake_contents("/home/c/build.log"), "boom\n");
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    fake_put("/home/c/BuildContext/Dockerfile", "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
                                                "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]\nUSER app\n");
    subject = fake_subject("old", true);
    expect(!container_rebuild(&host, &subject, &result), "a Dockerfile that cannot be completed fails");
    expect(result.error && strstr(result.error, "end of the Dockerfile:\nUSER root\n"), "the error names the missing lines");
    expect(!fake.commands.length, "an incomplete Dockerfile runs nothing");
    container_result_free(&result);

    host = fake_host(true);
    rebuild_fixture();
    fake.helpers = true;
    fake_put("/home/c/BuildContext/Dockerfile", "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /\n");
    fake_put("/bootstrap/Dockerfile", "FROM scratch");
    fake_put("/bootstrap/bin/outerctl", "binary");
    subject = fake_subject("", false);
    expect(container_rebuild(&host, &subject, &result), "a container without a runtime container is created");
    expect_text("completed Dockerfile", "", fake_contents("/home/c/BuildContext/Dockerfile"),
                "FROM a\nCOPY --from=outershell/support /outershell-rootfs/ /\n"
                "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]\n");
    char fingerprint[65];
    ContainerSupportContext support;
    fake_support_context(NULL, &support);
    expect(container_support_fingerprint(&host, &support, fingerprint), "the support context has a fingerprint");
    StringBuilder labeled = {0};
    sb_append(&labeled, "FROM scratch\nLABEL org.outershell.support-context=");
    sb_append(&labeled, fingerprint);
    sb_append(&labeled, "\n");
    expect_text("labeled support Dockerfile", "", fake_contents("/home/support.Dockerfile"), labeled.data);
    free(labeled.data);
    expect(strstr(fake.commands.data, "image inspect outershell/support\nbuild --progress plain --tag outershell/support "
                                      "--file /home/support.Dockerfile /bootstrap\n") != NULL, "the support image is built");
    expect(strstr(fake.commands.data, "--build-context outershell-helpers=/home/c/Helpers /home/c/BuildContext\n") != NULL,
           "helpers are added to the build");
    expect(strstr(fake.commands.data, "create --name outershell-") && strstr(fake.commands.data, "\nstart 00"),
           "the new container is created and started");
    container_result_free(&result);

    host = fake_host(true);
    fake_put("/bootstrap/Dockerfile", "FROM scratch\n");
    fake_put("/bootstrap/bin/outerctl", "binary");
    expect(container_support_fingerprint(&host, &support, fingerprint), "fingerprint");
    StringBuilder inspect = {0};
    sb_append(&inspect, "[{\"Config\":{\"Labels\":{\"org.outershell.support-context\":\"");
    sb_append(&inspect, fingerprint);
    sb_append(&inspect, "\"}}}]");
    fake_respond("image inspect outershell/support", true, inspect.data);
    bool built = true;
    StringBuilder log = {0};
    expect(container_ensure_support(&host, &built, &log) && !built, "a current support image is kept");
    expect_commands("current support image", "image inspect outershell/support\n");
    fake_put("/bootstrap/bin/outerctl", "changed");
    expect(container_ensure_support(&host, &built, &log) && built, "a changed support context is rebuilt");
    free(inspect.data);
    free(log.data);
}

// A host shaped like Apple container's: no --stop-timeout, --restart, host
// networking, or --network none, and `create` prints the container's name.
static ContainerHost apple_host(void) {
    ContainerHost host = fake_host(true);
    host.provider_id = "apple.container";
    host.remove_verb = "delete";
    host.supports_rename = false;
    host.supports_stop_timeout = host.supports_restart_policies = false;
    host.supports_host_network = host.supports_network_none = false;
    return host;
}

static void test_apple_runtime(void) {
    ContainerHost host = apple_host();
    OrwvValue *configuration = container_empty_configuration();
    container_set_text(configuration, "restartPolicy", "unless-stopped");
    expect_text("restart policy", "", container_copy_text(container_configuration_error(&host, configuration)),
                "This container runtime does not restart containers; set the restart policy to no.");
    container_set_text(configuration, "restartPolicy", "no");
    container_set_text(configuration, "networkMode", "host");
    expect_text("host networking", "", container_copy_text(container_configuration_error(&host, configuration)),
                "This container runtime does not support host networking.");
    orwv_free(configuration);

    rebuild_fixture();
    fake_respond("create", true, "outershell-container-11111111-2222-3333-4444-555555555555\n");
    fake_put("/home/c/Volume Archives/00000000-0000-4000-8000-000000000001.tar", "tar");
    fake_respond("volume inspect", false, "");
    ContainerSubject subject = fake_subject("old", false);
    ContainerResult result = {0};
    expect(container_rebuild(&host, &subject, &result), "an Apple container is rebuilt");
    expect_text("Apple container identifier", "", container_copy_text(result.runtime_id),
                "outershell-container-11111111-2222-3333-4444-555555555555");
    expect(!strstr(fake.commands.data, "--stop-timeout") && !strstr(fake.commands.data, "--network") &&
           strstr(fake.commands.data, "run --rm --user 0 ") && strstr(fake.commands.data, "\ndelete --force old\n"),
           "Apple container gets only the options it knows");
    container_result_free(&result);

    host = apple_host();
    rebuild_fixture();
    fake_respond("create", true, "outershell-container-11111111-2222-3333-4444-555555555555\n");
    fake_respond("volume inspect", false, "");
    subject = fake_subject("outershell-container-11111111-2222-3333-4444-555555555555", true);
    expect(container_rebuild(&host, &subject, &result) && result.running, "an Apple container with its own name is rebuilt");
    {
        const char *stopped = strstr(fake.commands.data, "\nstop outershell-container-11111111-2222-3333-4444-555555555555\n");
        const char *removed = strstr(fake.commands.data, "\ndelete --force outershell-container-11111111-2222-3333-4444-555555555555\n");
        const char *created = strstr(fake.commands.data, "\ncreate --name outershell-container-11111111-2222-3333-4444-555555555555 ");
        expect(stopped && removed && created && stopped < removed && removed < created &&
               !strstr(fake.commands.data, "\nrename "),
               "a runtime that can't rename stops the container, then removes it first");
    }
    container_result_free(&result);

    host = apple_host();
    rebuild_fixture();
    fake_respond("stop", false, "no\n");
    fake_respond("volume inspect", false, "");
    subject = fake_subject("outershell-container-11111111-2222-3333-4444-555555555555", true);
    expect(!container_rebuild(&host, &subject, &result) && !result.replaced &&
           !strstr(fake.commands.data, "\ndelete --force outershell-container-11111111-2222-3333-4444-555555555555\n"),
           "a container that can't be stopped for replacement is kept");
    expect_text("stop failure", "", container_copy_text(result.error), "Could not stop the existing container for replacement.");
    container_result_free(&result);

    host = apple_host();
    rebuild_fixture();
    fake_respond("create", true, "outershell-container-11111111-2222-3333-4444-555555555555\n");
    fake_respond("volume inspect", false, "");
    subject = fake_subject("outershell-container-11111111-2222-3333-4444-555555555555", false);
    expect(container_rebuild(&host, &subject, &result) && !strstr(fake.commands.data, "\nstop "),
           "a stopped container that can't be renamed is removed without stopping it");
    container_result_free(&result);

    host = apple_host();
    rebuild_fixture();
    fake_respond("create", false, "no\n");
    fake_respond("volume inspect", false, "");
    subject = fake_subject("outershell-container-11111111-2222-3333-4444-555555555555", true);
    expect(!container_rebuild(&host, &subject, &result) && result.replaced,
           "when a runtime that can't rename fails to create the replacement, the container is gone");
    container_result_free(&result);
}

static void test_change_runtime(void) {
    ContainerHost previous = fake_host(true), host = apple_host();
    rebuild_fixture();
    fake_respond("create", true, "outershell-container-11111111-2222-3333-4444-555555555555\n");
    fake_respond("volume inspect", false, "");
    // What the export writes, which the new runtime's volume is restored from.
    fake_put("/home/c/Volume Archives/00000000-0000-4000-8000-000000000001.tar", "tar");
    ContainerSubject subject = fake_subject("old", true);
    ContainerResult result = {0};
    expect(container_change_runtime(&host, &previous, &subject, &result), "a container moves to another runtime");
    expect(result.running && result.replaced && !strcmp(fake.registered, "outershell-container-11111111-2222-3333-4444-555555555555"),
           "the moved container runs and is registered");
    const char *commands = fake.commands.data;
    const char *stop = strstr(commands, "\nstop old\n"), *export = strstr(commands, " -cpf /transfer/");
    const char *create = strstr(commands, "\ncreate "), *restore = strstr(commands, " -xpf /transfer/");
    const char *removed = strstr(commands, "\nrm --force old\n");
    expect(stop && export && create && restore && removed && stop < export && export < restore && restore < create &&
           create < removed, "the data moves between stopping the old container and removing it");
    const char *volume = strstr(commands, "volume rm outershell-11111111-2222-3333-4444-555555555555-00000000-0000-4000-8000-000000000001");
    expect(volume && volume > removed, "the old runtime's volume is removed after its container");
    container_result_free(&result);

    previous = fake_host(true);
    host = apple_host();
    rebuild_fixture();
    fake_respond("create", true, "outershell-container-11111111-2222-3333-4444-555555555555\n");
    fake_respond("volume inspect", false, "");
    fake_respond("start outershell-", false, "");
    subject = fake_subject("old", true);
    expect(!container_change_runtime(&host, &previous, &subject, &result), "a moved container that cannot start fails");
    commands = fake.commands.data;
    expect(strstr(commands, "\ndelete --force outershell-container-11111111") && strstr(commands, "\nstart old\n") &&
           !strstr(commands, "\nrm --force old\n") && !fake.registered[0], "the old container is restarted and kept");
    container_result_free(&result);
}

static void test_addresses(void) {
    ContainerHost host = fake_host(true);
    expect(container_assign_address(&host, "abc", "org.example.app", "frontend", "tcp://127.0.0.1:8080", NULL), "assign");
    expect_commands("address assignment",
        "exec --user root abc /usr/bin/env -i HOME=/root USER=root LOGNAME=root XDG_RUNTIME_DIR=/run/user/0 "
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin OUTERSHELLD_API_SOCKET=/run/user/0/outershelld-api "
        "/usr/local/bin/outerctl app upsert --backend org.example.app --frontend-id frontend "
        "--external-socket-path tcp://127.0.0.1:8080\n");
    expect_text("published address", "", container_app_address(8080, "/relay"), "tcp://127.0.0.1:8080");
    expect_text("relay address", "", container_app_address(0, "/relay"), "/relay");
    char name[64];
    container_relay_socket_name("/run/user/0/app.sock", name);
    expect_text("relay socket", "", container_copy_text(name), "77d10a8c0828eb52.sock");
    unsigned char uid[4] = {0xe8, 0x03, 0, 0};
    expect(container_relay_pipe_name("docker", "11111111-2222-3333-4444-555555555555", uid, sizeof(uid),
                                     "/run/user/0/app.sock", name, sizeof(name)), "pipe name");
    expect_text("relay pipe", "", container_copy_text(name), "docker.76a99ff917c88bb80ffa0aa59a496a46");
    char id[37];
    expect(container_identity("docker", "abc", id), "identity");
    expect_text("identity", "", container_copy_text(id), "d21d57e1-4ce5-2094-e0d9-6e907a0306a1");
}

int main(void) {
    test_missing_support_lines();
    test_upgraded_dockerfile();
    test_completed_dockerfile();
    test_base_image();
    test_configure();
    test_create_arguments();
    test_rebuild();
    test_apple_runtime();
    test_change_runtime();
    test_addresses();
    fake_host(true);
    if (failures) {
        fprintf(stderr, "%d container core test(s) failed\n", failures);
        return 1;
    }
    puts("Container core tests passed.");
    return 0;
}
