// Container snapshots for Outer Shell's views, request dispatch, and environment discovery.

// What Outer Shell can do with a container. Apple container mounts folders only
// when a container is created, so its mounts change with a rebuild.
static OrwvValue *posix_capabilities(const PosixRuntime *runtime, bool owns) {
    return container_capability_flags(posix_platform(), owns, !runtime->apple);
}

static OrwvValue *posix_provider_dictionary(const PosixRuntime *runtime) {
    PosixReadiness readiness = posix_readiness(runtime, false);
    PosixLimits limits = posix_limits(runtime);
    OrwvValue *value = orwv_dictionary(), *capabilities = posix_capabilities(runtime, true);
    container_set_text(value, "id", runtime->id);
    container_set_text(value, "name", runtime->name);
    container_set_text(value, "detail", readiness.detail);
    container_set_text(value, "defaultBaseImage", container_default_base_image);
    if (limits.known) {
        OrwvValue *resources = orwv_dictionary();
        container_set_number(resources, "maxCPUs", limits.max_cpus);
        container_set_number(resources, "maxMemoryInMB", limits.max_memory_mb);
        container_set_number(resources, "defaultCPUs", limits.default_cpus);
        container_set_number(resources, "defaultMemoryInMB", limits.default_memory_mb);
        container_set(value, "resources", resources);
    }
    container_set_text(value, "isolationName", "");
    container_set_flag(value, "isAvailable", !strcmp(readiness.status, "ready"));
    container_set_text(value, "status", readiness.status);
    container_set_text(value, "setupURL", runtime->setup_url);
    container_set_flag(capabilities, "supportsStorageCleanup", true);
    container_set_flag(capabilities, "supportsResourceUpdates", true);
    container_set(value, "capabilities", capabilities);
    return value;
}

static OrwvValue *posix_support_status(const ContainerRecord *record, const char *state) {
    OrwvValue *value = orwv_dictionary();
    if (strcmp(state, "running")) {
        container_set_text(value, "status", "unknown");
        container_set_text(value, "detail", "Outer Shell support will be verified when the container starts.");
        return value;
    }
    const char *command[] = {"/bin/sh", "-c",
                             "if [ ! -x /usr/local/bin/outerctl ] || [ ! -x /usr/local/bin/outershelld ]; then printf missing; "
                             "elif [ -S /run/user/0/outershelld-api ]; then printf available; else printf inactive; fi", NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    const char *status = "missing";
    if (posix_exec(record, command, &process, &error) && process.status == 0) {
        if (!strcmp(process.out.data, "available")) status = "available";
        else if (!strcmp(process.out.data, "inactive")) status = "inactive";
    } else if (error.text.length) {
        status = NULL;
        StringBuilder detail = {0};
        sb_append(&detail, "Outer Shell support could not be inspected: ");
        sb_append_n(&detail, error.text.data, error.text.length);
        container_set_text(value, "status", "unknown");
        container_set_text(value, "detail", detail.data ? detail.data : "");
        free(detail.data);
    }
    posix_process_free(&process);
    free(error.text.data);
    if (status) {
        container_set_text(value, "status", status);
        container_set_text(value, "detail", !strcmp(status, "available") ? "Outer Shell support is available."
                                            : !strcmp(status, "inactive") ? "Outer Shell support is installed but its daemon is not running."
                                                                          : "Outer Shell support is not installed in this image.");
    }
    return value;
}

static void posix_runtime_description(const char *base, char *system, size_t system_size, char *version, size_t version_size) {
    char lower[512];
    snprintf(lower, sizeof(lower), "%s", base);
    for (char *p = lower; *p; p++) *p = (char)tolower((unsigned char)*p);
    const char *colon = strrchr(lower, ':');
    snprintf(version, version_size, "%s", "");
    if (strstr(lower, "debian")) {
        snprintf(system, system_size, "Debian GNU/Linux");
        const char *tag = colon ? colon + 1 : "";
        if (strstr(tag, "bookworm") || !strncmp(tag, "12", 2)) snprintf(version, version_size, "12 (bookworm)");
        else if (!*tag || strstr(tag, "trixie") || !strncmp(tag, "13", 2) || !strncmp(tag, "stable", 6) ||
                 !strcmp(tag, "latest"))
            snprintf(version, version_size, "13 (trixie)");
        else snprintf(version, version_size, "%s", tag);
    } else if (strstr(lower, "ubuntu")) {
        snprintf(system, system_size, "Ubuntu");
        if (colon) snprintf(version, version_size, "%s", colon + 1);
    } else if (strstr(lower, "alpine")) {
        snprintf(system, system_size, "Alpine Linux");
        if (colon) snprintf(version, version_size, "%s", colon + 1);
    } else {
        snprintf(system, system_size, "%s", base[0] ? base : "Linux");
    }
}

static OrwvValue *posix_runtime_dictionary(const PosixRuntime *provider, const char *system, const char *version) {
    struct utsname name;
    OrwvValue *runtime = orwv_dictionary();
    container_set_text(runtime, "providerID", provider->id);
    container_set_text(runtime, "providerName", provider->name);
    container_set_text(runtime, "isolationKind", "container");
    container_set_text(runtime, "isolationName", "");
    container_set_text(runtime, "operatingSystemName", system);
    container_set_text(runtime, "operatingSystemVersion", version);
    container_set_text(runtime, "architecture", uname(&name) == 0 ? name.machine : "");
    return runtime;
}

static char *posix_shell_command(const ContainerRecord *record, const char *shell) {
    char name[80];
    const char *arguments[] = {"exec", "-it", "--env", "TERM", "--env", "COLORTERM", "--env", "COLORFGBG",
                               posix_container_name(record, name), shell, NULL};
    return posix_interactive_command(posix_record_runtime(record), arguments);
}

static void posix_set_common(OrwvValue *value, const ContainerRecord *record, const char *state) {
    bool owns = container_owns(record);
    char name[80];
    container_set_text(value, "id", record->id);
    container_set_text(value, "name", record->name);
    container_set_text(value, "state", state);
    container_set_number(value, "cpus", record->cpus ? record->cpus : POSIX_DEFAULT_CPUS);
    container_set_number(value, "memoryInMB", record->memory_mb ? record->memory_mb : POSIX_DEFAULT_MEMORY_IN_MB);
    container_set_text(value, "runtimeKind", posix_record_runtime(record)->kind);
    container_set_text(value, "managementKind", owns ? "managed" : "attached");
    container_set_flag(value, "ownsContainer", owns);
    container_set_flag(value, "ownsBuildContext", owns && !record->build_context[0]);
    container_set_flag(value, "selfModifying", owns && (record->flags & CONTAINER_RECORD_SELF_MODIFYING));
    char *context = owns ? posix_build_context(record) : NULL;
    if (context) container_set_text(value, "buildContextPath", context);
    free(context);
    container_set_text(value, "runtimeName", posix_container_name(record, name));
    container_set_flag(value, "supportsLiveMounts", owns && !posix_record_runtime(record)->apple);
    container_set(value, "capabilities", posix_capabilities(posix_record_runtime(record), owns));
}

// Apps, with the icon that OuterSSH cached for their endpoint when the container has none.
// A container's apps with their icons. Apps of a stopped container keep only
// the addresses of the relays that sleep for it.
static OrwvValue *posix_apps_with_icons(const OrwvValue *apps, const char *id, bool running, bool sleeping) {
    OrwvValue *result = orwv_array();
    for (size_t i = 0; apps && apps->type == ORWV_ARRAY && i < orwv_count(apps); i++) {
        OrwvValue *app = container_copy(orwv_array_at(apps, i));
        if (!app || app->type != ORWV_DICTIONARY) { orwv_free(app); continue; }
        if (!orwv_dictionary_get(app, "iconData")) {
            OrwvValue *icon = posix_endpoint_icon(app, id);
            if (icon) container_set(app, "iconData", icon);
        }
        if (!running) {
            container_set_flag(app, "isRunning", false);
            char *relay = container_string(app, "externalSocketPath");
            if (!sleeping || !relay || !container_link_serves(relay)) orwv_dictionary_remove(app, "externalSocketPath");
            free(relay);
        }
        orwv_array_append(result, app);
    }
    return result;
}

static void posix_state_set_if_changed(const char *id, const OrwvValue *saved, const char *key, OrwvValue *value) {
    if (container_values_equal(orwv_dictionary_get(saved, key), value)) orwv_free(value);
    else posix_state_set(id, key, value);
}

// A container whose state or definition can't be read: its last known apps,
// and why in its support detail.
static OrwvValue *posix_unavailable_workspace(const ContainerRecord *record, const OrwvValue *saved, const char *state,
                                             const char *detail) {
    OrwvValue *value = orwv_dictionary();
    char *transient = container_string(saved, "transientState"), *shell = container_string(saved, "terminalShell");
    posix_set_common(value, record, transient && transient[0] ? transient : state);
    container_set(value, "runtime", posix_runtime_dictionary(posix_record_runtime(record), "Linux", ""));
    char *command = posix_shell_command(record, shell && shell[0] ? shell : "/bin/sh");
    container_set_text(value, "shellCommand", command ? command : "");
    container_set(value, "apps", posix_apps_with_icons(orwv_dictionary_get(saved, "cachedApps"), record->id, false, false));
    container_set(value, "commands", orwv_array());
    container_set(value, "mounts", orwv_array());
    container_set(value, "persistentData", orwv_array());
    OrwvValue *support = orwv_dictionary();
    container_set_text(support, "status", "unknown");
    container_set_text(support, "detail", detail);
    container_set(value, "outerShellSupport", support);
    free(command); free(transient); free(shell);
    return value;
}

static OrwvValue *posix_workspace(const ContainerRecord *record) {
    bool owns = container_owns(record);
    OrwvValue *saved = posix_state(record->id);
    char *transient = container_string(saved, "transientState");
    StringBuilder problem = {0};
    const char *runtime_state = posix_runtime_state_detail(record, NULL, &problem);
    const char *state = transient && transient[0] ? transient : runtime_state;
    if (!strcmp(runtime_state, "unavailable")) {
        StringBuilder detail = {0};
        sb_append(&detail, "Outer Shell could not reach this container's runtime: ");
        sb_append_n(&detail, problem.data ? problem.data : "", problem.length);
        OrwvValue *value = posix_unavailable_workspace(record, saved, "unavailable", detail.data ? detail.data : "");
        free(detail.data); free(problem.data); free(transient);
        orwv_free(saved);
        return value;
    }
    free(problem.data);
    OrwvValue *configuration = owns ? posix_configuration(record->id) : NULL;
    if (!configuration) configuration = container_empty_configuration();
    char *context = owns ? posix_build_context(record) : NULL;
    char *path = context ? posix_join(context, "Dockerfile") : NULL;
    StringBuilder dockerfile = {0};
    if (owns && !(path && posix_read_regular(path, CONTAINER_FILE_LIMIT, &dockerfile))) {
        OrwvValue *value = posix_unavailable_workspace(record, saved, "absent", "This container's saved definition could "
                                                                         "not be read: The Dockerfile could not be read.");
        orwv_free(saved); orwv_free(configuration);
        free(transient); free(context); free(path); free(dockerfile.data);
        return value;
    }
    OrwvValue *value = orwv_dictionary(), *support = posix_support_status(record, state);
    char *support_status = container_string(support, "status");
    OrwvValue *apps = container_copy_array(saved, "cachedApps"), *commands = container_copy_array(saved, "cachedCommands");
    bool running = !strcmp(state, "running");
    bool available = running && support_status && !strcmp(support_status, "available");
    bool sleeping = owns && !(transient && transient[0]) && !posix_waking(record->id) &&
                    (!strcmp(runtime_state, "stopped") || !strcmp(runtime_state, "absent"));
    char runtime_name[80];
    container_link_watch(record->id, posix_record_runtime(record), posix_container_name(record, runtime_name), available);
    if (available) {
        OrwvValue *discovered = posix_app_snapshots(record, configuration);
        if (discovered) {
            posix_state_set_if_changed(record->id, saved, "cachedApps", container_copy(discovered));
            posix_assign_addresses(record, discovered);
            for (size_t i = 0; i < orwv_count(discovered); i++) {
                OrwvValue *app = (OrwvValue *)orwv_array_at(discovered, i);
                char *socket = container_string(app, "socketPath"), *external = container_string(app, "externalSocketPath");
                char *relay = socket && socket[0] == '/' ? posix_relay_path(record->id, socket, NULL) : NULL;
                if (relay && !container_link_serves(relay)) {
                    free(relay);
                    const char *test[] = {"/usr/bin/test", "-S", socket, NULL};
                    ContainerError error = {0};
                    relay = posix_exec_succeeds(record, test) ? posix_ensure_relay(record, socket, &error) : NULL;
                    free(error.text.data);
                }
                if (relay || container_flag(app, "isRunning")) {
                    container_set_text(app, "externalSocketPath", relay ? relay : "");
                } else if (!external || external[0] != '/') {
                    container_set_text(app, "externalSocketPath", "");
                }
                free(relay); free(socket); free(external);
            }
            orwv_free(apps);
            apps = discovered;
        }
        orwv_free(commands);
        commands = posix_command_snapshots(record);
        posix_state_set_if_changed(record->id, saved, "cachedCommands", container_copy(commands));
    } else if (sleeping) {
        bool awake = false;
        for (size_t i = 0; i < orwv_count(apps); i++) {
            OrwvValue *app = (OrwvValue *)orwv_array_at(apps, i);
            char *socket = container_string(app, "socketPath");
            char *relay = socket && socket[0] == '/' ? posix_relay_path(record->id, socket, NULL) : NULL;
            awake = awake || (relay && container_link_serves(relay) && !container_link_sleeping(relay));
            free(relay);
            relay = socket && socket[0] == '/' ? posix_ensure_sleeping_relay(record, socket) : NULL;
            if (relay) container_set_text(app, "externalSocketPath", relay);
            free(relay); free(socket);
        }
        if (awake) posix_relays_sleep(record->id);
    }
    posix_set_common(value, record, state);
    char system[512], version[128];
    if (owns) {
        char *base = container_base_image(dockerfile.data);
        posix_runtime_description(base && base[0] ? base : container_default_base_image, system, sizeof(system), version, sizeof(version));
        free(base);
    } else {
        char name[80];
        const char *inspect[] = {"container", "inspect", "--format", "{{.Config.Image}}", posix_container_name(record, name), NULL};
        PosixProcess process = {0};
        ContainerError error = {0};
        snprintf(system, sizeof(system), "Linux");
        version[0] = 0;
        if (!posix_record_runtime(record)->apple && posix_run(posix_record_runtime(record), inspect, &process, &error) && process.status == 0) {
            process.out.data[strcspn(process.out.data, "\r\n")] = 0;
            if (process.out.data[0]) posix_runtime_description(process.out.data, system, sizeof(system), version, sizeof(version));
        }
        posix_process_free(&process);
        free(error.text.data);
    }
    container_set(value, "runtime", posix_runtime_dictionary(posix_record_runtime(record), system, version));
    char *shell = posix_terminal_shell(record, state, saved), *command = posix_shell_command(record, shell ? shell : "/bin/sh");
    container_set_text(value, "shellCommand", command ? command : "");
    free(shell); free(command);
    container_set(value, "apps", posix_apps_with_icons(apps, record->id, running, sleeping));
    container_set(value, "commands", commands);
    commands = NULL;
    container_set(value, "mounts", orwv_array());
    container_set(value, "persistentData", orwv_array());
    if (owns) container_definition_snapshot(posix_platform(), record, value);
    container_set(value, "outerShellSupport", support);
    orwv_free(apps); orwv_free(saved); orwv_free(configuration);
    free(transient); free(context); free(path); free(dockerfile.data); free(support_status);
    return value;
}

static char *posix_endpoint_layout_key(const char *id, const OrwvValue *app) {
    const char *keys[] = {"serviceID", "frontendID", "socketPath", "url"};
    StringBuilder key = {0};
    bool ok = endpoint_name_append_key_field(&key, "container") && endpoint_name_append_key_field(&key, id);
    for (size_t i = 0; ok && i < 4; i++) {
        char *text = container_string(app, keys[i]);
        ok = endpoint_name_append_key_field(&key, text ? text : "");
        free(text);
    }
    if (ok) return key.data;
    free(key.data);
    return NULL;
}

// Whether a connection to a container app's relay reaches it, though it isn't
// running: its socket is one the container's service manager serves, which
// starts it, and its relay reaches the running container or, for a stopped
// container that Outer Shell manages, sleeps and starts it.
static bool posix_app_starts_on_connect(const OrwvValue *app, bool container_running, bool container_sleeps) {
    char *inner = container_string(app, "socketPath"), *relay = container_string(app, "externalSocketPath");
    bool starts = inner && !strncmp(inner, "/run/user/0/outershell/", 23) && relay && relay[0] == '/' &&
                  container_link_serves(relay) && (container_running || container_sleeps);
    free(inner); free(relay);
    return starts;
}

// Publishes the names of container apps for OuterSSH, in endpoints.d beside its
// socket allowlist: those that are running, and those a connection starts.
static void posix_publish_endpoint_names(const OrwvValue *workspaces) {
    char directory[PATH_MAX];
    outerssh_http_unix_allowlist_path(false, directory, sizeof(directory));
    char *separator = strrchr(directory, '/');
    if (!separator) return;
    snprintf(separator, sizeof(directory) - (size_t)(separator - directory), "/endpoints.d");
    LayoutNames names;
    load_layout_endpoint_names(&names);
    StringBuilder text = {0};
    bool ok = sb_append(&text, "outerssh-endpoints-v2\n");
    for (size_t w = 0; ok && w < orwv_count(workspaces); w++) {
        const OrwvValue *workspace = orwv_array_at(workspaces, w);
        char *id = container_string(workspace, "id"), *workspace_name = container_string(workspace, "name");
        char *state = container_string(workspace, "state");
        bool container_running = state && !strcmp(state, "running");
        bool container_sleeps = container_flag(workspace, "ownsContainer") && state &&
                                (!strcmp(state, "stopped") || !strcmp(state, "absent"));
        free(state);
        const OrwvValue *apps = orwv_dictionary_get(workspace, "apps");
        for (size_t a = 0; ok && id && workspace_name && a < orwv_count(apps); a++) {
            const OrwvValue *app = orwv_array_at(apps, a);
            char *socket = container_string(app, "externalSocketPath"), *display = container_string(app, "displayName");
            char *service = container_string(app, "serviceID"), *key = posix_endpoint_layout_key(id, app);
            unsigned port = container_number(app, "publishedPort", 0);
            const char *layout = key ? layout_names_find(&names, key) : NULL;
            const char *label = layout ? layout : display && display[0] ? display : service ? service : "";
            bool running = container_flag(app, "isRunning");
            if (!label[0] || (!running && (port || !posix_app_starts_on_connect(app, container_running, container_sleeps)))) {
            } else if (port) {
                const char *hosts[] = {"localhost", "127.0.0.1", "::1"};
                for (size_t h = 0; ok && h < 3; h++) ok = endpoint_name_append(&text, "tcp", hosts[h], (int)port, workspace_name, label);
            } else if (socket && socket[0]) {
                ok = endpoint_name_append(&text, "unix", socket, 0, workspace_name, label);
            }
            free(socket); free(display); free(service); free(key);
        }
        free(id); free(workspace_name);
    }
    layout_names_free(&names);
    char *path = posix_join(directory, "outershell-containers");
    if (ok && path && text.length <= 65536 && mkdir_p(directory) && chmod(directory, 0700) == 0 &&
        !file_has_contents(path, text.data, text.length, 0600) && !posix_write_file(path, text.data, text.length, 0600))
        fprintf(stderr, "Could not publish OuterSSH endpoint names: %s\n", strerror(errno));
    else if (text.length > 65536)
        fprintf(stderr, "Could not publish OuterSSH endpoint names: they exceed the publication limit.\n");
    free(path);
    free(text.data);
}

static OrwvValue *posix_workspaces(void) {
    ContainerRecord *records = NULL;
    size_t count = 0;
    ContainerError error = {0};
    OrwvValue *workspaces = orwv_array();
    if (posix_records(&records, &count, &error))
        for (size_t i = 0; i < count; i++) orwv_array_append(workspaces, posix_workspace(&records[i]));
    container_records_free(records, count);
    free(error.text.data);
    posix_publish_endpoint_names(workspaces);
    return workspaces;
}

// Moves each icon of an overview snapshot to a file that the web views load by its hash.
static void posix_overview(OrwvValue *workspaces) {
    char home[PATH_MAX];
    posix_home(home);
    char *icons = posix_join(home, "web-icons");
    bool ready = icons && mkdir_p(icons) && chmod(icons, 0700) == 0;
    for (size_t w = 0; w < orwv_count(workspaces); w++) {
        OrwvValue *workspace = (OrwvValue *)orwv_array_at(workspaces, w);
        const char *removed[] = {"definition", "mounts", "persistentData"};
        for (size_t r = 0; r < 3; r++) orwv_dictionary_remove(workspace, removed[r]);
        const char *lists[] = {"apps", "commands"};
        for (size_t l = 0; l < 2; l++) {
            const OrwvValue *items = orwv_dictionary_get(workspace, lists[l]);
            for (size_t i = 0; i < orwv_count(items); i++) {
                OrwvValue *item = (OrwvValue *)orwv_array_at(items, i);
                const OrwvValue *data = orwv_dictionary_get(item, "iconData");
                if (!data || data->type != ORWV_DATA) { orwv_dictionary_remove(item, "iconData"); continue; }
                char key[65], name[80], url[100];
                container_helper_sha256(data->as.data.bytes, data->as.data.length, key);
                snprintf(name, sizeof(name), "%s.png", key);
                char *destination = ready ? posix_join(icons, name) : NULL;
                if (destination && !posix_exists(destination))
                    posix_write_file(destination, data->as.data.bytes, data->as.data.length, 0600);
                free(destination);
                snprintf(url, sizeof(url), "/api/icon?key=%s", key);
                orwv_dictionary_remove(item, "iconData");
                container_set_text(item, "iconURL", url);
            }
        }
    }
    free(icons);
}

static unsigned char *posix_response(const char *error, const OrwvValue *result, const OrwvValue *snapshot, size_t *length) {
    StringBuilder message = {0};
    if (!container_response(error, result, snapshot, &message)) {
        free(message.data);
        *length = 0;
        return NULL;
    }
    *length = message.length;
    return (unsigned char *)message.data;
}

// The operations that only this server runs: the snapshot, runtime checks, image
// storage, and publishing sockets.
static bool posix_operate(const ContainerRequest *request, OrwvValue *result, ContainerError *error) {
    const char *operation = request->operation;
    if (!strcmp(operation, "list")) return true;
    if (!strcmp(operation, "checkRuntimes")) { posix_check_runtimes(); return true; }
    if (!strcmp(operation, "containerStorage") || !strcmp(operation, "cleanContainerStorage") ||
        !strcmp(operation, "cleanContainerBuildCache"))
        return posix_operation_storage(request->arguments, operation, result, error);
    if (strcmp(operation, "publishSocket")) return container_fail(error, "This container operation is not supported on this server.");
    ContainerRecord record = {0};
    bool ok = request->has_workspace ? posix_record(request->workspace, &record, error)
                                     : container_fail(error, "The container identifier is invalid.");
    ok = ok && posix_operation_publish_socket(&record, request->arguments, result, error);
    container_record_free(&record);
    return ok;
}

static unsigned char *posix_container_message(const unsigned char *message, size_t length, size_t *response_length) {
    ContainerRequest request;
    ContainerError error = {0};
    if (!container_request_decode(message, length, &request, &error)) {
        unsigned char *reply = posix_response(error.text.data, NULL, NULL, response_length);
        orwv_free(request.arguments);
        free(error.text.data);
        return reply;
    }
    const char *operation = request.operation;
    bool include_state = strcmp(operation, "publishSocket") && strcmp(operation, "appLogs") && strcmp(operation, "supportImage") &&
                         strcmp(operation, "configure");
    OrwvValue *result = orwv_dictionary();
    bool handled = false;
    bool ok = container_operate(posix_platform(), &request, result, &error, &handled);
    if (!handled) ok = posix_operate(&request, result, &error);
    OrwvValue *snapshot = NULL;
    if (ok && !strcmp(operation, "list") && container_flag(request.arguments, "configurationOnly")) {
        snapshot = orwv_dictionary();
        include_state = false;
        if (!container_configuration_workspace(posix_platform(), request.has_workspace ? request.workspace : NULL, snapshot, &error))
            ok = false;
    }
#ifdef __APPLE__
    static const char *const visible[] = {"create", "duplicate", "changeRuntime", "rename", "start", "stop", "restart", "delete",
                                          "startApp", "stopApp", "restartApp", "rebuild", "finishImport"};
    for (size_t i = 0; ok && i < sizeof(visible) / sizeof(*visible); i++)
        if (!strcmp(operation, visible[i])) OuterShelldMarkBackendEventChanged();
#endif
    if (include_state) {
        snapshot = orwv_dictionary();
        OrwvValue *providers = orwv_array(), *workspaces = posix_workspaces();
        for (size_t i = 0; i < POSIX_RUNTIME_COUNT; i++) orwv_array_append(providers, posix_provider_dictionary(posix_runtimes[i]));
        if (ok && (request.flags & 0x01)) posix_overview(workspaces);
        container_set(snapshot, "providers", providers);
        container_set(snapshot, "workspaces", workspaces);
    }
    unsigned char *reply = posix_response(ok ? NULL : error.text.data ? error.text.data : "The container operation failed.",
                                          ok ? result : NULL, snapshot, response_length);
    orwv_free(request.arguments); orwv_free(result); orwv_free(snapshot);
    free(error.text.data);
    return reply;
}

typedef struct {
    char *fields[9];
} PosixEnvironmentRow;

static void *posix_resolve_environment(void *context) {
    PosixEnvironmentRow *row = context;
    const PosixRuntime *runtime = posix_runtime_named(row->fields[2]);
    if (!runtime) {
        free(row->fields[7]);
        row->fields[7] = posix_copy("This provider cannot resolve the registered runtime.");
        return NULL;
    }
#ifdef __APPLE__
    if (runtime->apple) {
        const char *state = posix_apple_state(row->fields[8], NULL, NULL);
        free(row->fields[4]);
        row->fields[4] = posix_copy(state);
        if (strcmp(state, "absent")) { free(row->fields[3]); row->fields[3] = posix_copy(row->fields[8]); }
        return NULL;
    }
#endif
    const char *inspect[] = {"container", "inspect", "--format", "{{.Id}}\t{{.State.Status}}\t{{.Config.Image}}", "--",
                             row->fields[8], NULL};
    PosixProcess process = {0};
    bool ran = posix_run_unchecked(runtime, inspect, 4000, false, NULL, NULL, &process);
    const char *problem = NULL;
    StringBuilder detail = {0};
    if (!ran || process.timed_out) {
        problem = "Container inspection failed.";
    } else if (process.status) {
        size_t end = process.err.length;
        while (end && isspace((unsigned char)process.err.data[end - 1])) end--;
        sb_append_n(&detail, process.err.data, end);
        char lower[512];
        snprintf(lower, sizeof(lower), "%s", detail.data ? detail.data : "");
        for (char *p = lower; *p; p++) *p = (char)tolower((unsigned char)*p);
        if (strstr(lower, "no such") || strstr(lower, "not found")) {
            free(row->fields[4]);
            row->fields[4] = posix_copy("absent");
        }
        problem = detail.length ? detail.data : "Container inspection failed.";
    } else {
        process.out.data[strcspn(process.out.data, "\n")] = 0;
        size_t count = 0;
        char **values = posix_split_tabs(process.out.data, strlen(process.out.data), false, &count);
        if (count != 3 || !values[0][0]) {
            problem = "Docker returned invalid container identity/state.";
        } else {
            for (size_t i = 0; i < 3; i++) { free(row->fields[3 + i]); row->fields[3 + i] = values[i]; values[i] = NULL; }
        }
        posix_names_free(values, count);
    }
    if (problem) { free(row->fields[7]); row->fields[7] = posix_copy(problem); }
    free(detail.data);
    if (ran) posix_process_free(&process);
    return NULL;
}

// The Docker endpoint that containers' environments report: on Linux the engine
// Outer Shell uses, on macOS the one the user's Docker configuration selects.
static void posix_docker_endpoint(char host[PATH_MAX + 16]) {
#ifdef __APPLE__
    const char *configured = getenv("DOCKER_HOST"), *context = getenv("DOCKER_CONTEXT");
    host[0] = 0;
    if (configured && configured[0] && (!context || !context[0])) {
        snprintf(host, PATH_MAX + 16, "%s", configured);
        return;
    }
    const char *inspect[] = {"context", "inspect", "--format", "{{.Endpoints.docker.Host}}", NULL};
    PosixProcess process = {0};
    if (posix_run_unchecked(&posix_docker, inspect, 4000, false, NULL, NULL, &process) && process.status == 0) {
        process.out.data[strcspn(process.out.data, "\r\n")] = 0;
        snprintf(host, PATH_MAX + 16, "%s", process.out.data);
    }
    posix_process_free(&process);
#else
    posix_docker_host(host);
#endif
}

// The runtime identity and state of each registered container, for outershelld's
// environment queries.
static unsigned char *posix_environment_response(size_t *response_length) {
    OuterShellRegistryContainer *rows = NULL;
    size_t count = 0;
    char message[512] = "";
    const char *error = OuterShellRegistryCopyContainers(&rows, &count, message, sizeof(message)) ? "" : message;
    PosixEnvironmentRow *environment = calloc(count ? count : 1, sizeof(*environment));
    char host[PATH_MAX + 16];
    posix_docker_endpoint(host);
    for (size_t i = 0; environment && i < count; i++) {
        const char *values[9] = {rows[i].identifier, rows[i].display_name, rows[i].provider_id, "", "unavailable", "",
                                 !strcmp(rows[i].provider_id, posix_docker.id) ? host : "", "", rows[i].runtime_name};
        for (size_t f = 0; f < 9; f++) environment[i].fields[f] = posix_copy(values[f]);
    }
    for (size_t start = 0; environment && start < count; start += 8) {
        pthread_t threads[8];
        bool started[8] = {false};
        for (size_t i = start; i < count && i < start + 8; i++)
            started[i - start] = posix_start_thread(&threads[i - start], posix_resolve_environment, &environment[i]) == 0;
        for (size_t i = start; i < count && i < start + 8; i++) {
            if (started[i - start]) pthread_join(threads[i - start], NULL);
            else posix_resolve_environment(&environment[i]);
        }
    }
    StringBuilder output = {0};
    size_t fixed = 48 + 72 * count;
    bool ok = binary_append_zero(&output, fixed);
    if (ok) {
        unsigned char *header = (unsigned char *)output.data;
        memcpy(header, "OSED", 4);
        write_uint32_le(header + 4, 1);
        write_uint32_le(header + 12, (uint32_t)count);
        write_uint32_le(header + 16, 72);
        write_uint32_le(header + 20, 48);
        write_uint32_le(header + 24, (uint32_t)fixed);
        write_uint32_le(header + 28, error[0] ? 1 : 0);
        ok = binary_append_data_ref_at(&output, 32, error, strlen(error));
    }
    for (size_t i = 0; ok && environment && i < count; i++)
        for (size_t f = 0; ok && f < 9; f++) {
            const char *value = environment[i].fields[f] ? environment[i].fields[f] : "";
            ok = output.length + strlen(value) <= 16 * 1024 * 1024 &&
                 binary_append_data_ref_at(&output, 48 + i * 72 + f * 8, value, strlen(value));
        }
    if (ok) write_uint32_le((unsigned char *)output.data + 8, (uint32_t)output.length);
    for (size_t i = 0; environment && i < count; i++)
        for (size_t f = 0; f < 9; f++) free(environment[i].fields[f]);
    free(environment);
    OuterShellRegistryFreeContainers(rows, count);
    if (!ok) { free(output.data); *response_length = 0; return NULL; }
    *response_length = output.length;
    return (unsigned char *)output.data;
}

// outershelld's in-process container provider on Linux.
static unsigned char *posix_container_request(const unsigned char *body, size_t length, size_t *response_length, int *status) {
    *status = 200;
    if (length == 8 && !memcmp(body, "OSED\x01\0\0\0", 8)) return posix_environment_response(response_length);
    if (length >= 4 && !memcmp(body, "OSCT", 4)) {
        StringBuilder reply = {0};
        container_transfer_chunk(posix_platform(), body, length, &reply);
        *response_length = reply.length;
        return (unsigned char *)reply.data;
    }
    return posix_container_message(body, length, response_length);
}
