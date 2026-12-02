// A container's configuration is an ORWV dictionary that the platform keeps in
// its registry. The Dockerfile is a file in the build context.
//
//   mounts          [{id, name, hostPath, guestPath, isReadOnly}]  host folders, by host path
//   environment     [{name, value}]
//   publishedPorts  [{hostPort, containerPort}]                     bound to 127.0.0.1
//   persistentData  [{id, guestPath, isDeclared}]                   one runtime volume per path
//                                                                   that the image declares; kept,
//                                                                   undeclared, when it stops
//   networkMode     "bridge" (default) or "host"
//   useInit         true (default) or false
//   restartPolicy   "no" (default) or "unless-stopped"
//   realized        what the current runtime container was created from:
//                   {dockerfile, mounts, environment, publishedPorts, networkMode, useInit,
//                    restartPolicy, cpus, memoryInMB, buildContextPath, selfModifying}

static const char container_project_path[] = "/var/lib/outershell/project";

enum { CONTAINER_LIST_LIMIT = 128 };

typedef struct {
    const char *network_mode;
    bool use_init;
    const char *restart_policy;
} ContainerSettings;

static OrwvValue *container_empty_configuration(void) {
    OrwvValue *value = orwv_dictionary();
    container_set(value, "mounts", orwv_array());
    container_set(value, "environment", orwv_array());
    container_set(value, "publishedPorts", orwv_array());
    container_set(value, "persistentData", orwv_array());
    return value;
}

static OrwvValue *container_load_configuration(const ContainerHost *host, const char *id) {
    OrwvValue *value = host->load_configuration(host->context, id);
    return value ? value : container_empty_configuration();
}

static bool container_declared(const OrwvValue *item) {
    bool declared = true;
    const OrwvValue *value = orwv_dictionary_get(item, "isDeclared");
    return !value || (orwv_get_bool(value, &declared) && declared);
}

static bool container_guest_path_valid(const char *guest) {
    return guest && guest[0] == '/' && guest[1] && !strpbrk(guest, ",\r\n\"");
}

static bool container_environment_name_valid(const char *name) {
    if (!name || !(isalpha((unsigned char)*name) || *name == '_')) return false;
    for (const char *p = name; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_') return false;
    return true;
}

static const char *container_settings(const OrwvValue *configuration, ContainerSettings *settings) {
    static const char *const modes[] = {"bridge", "host"}, *const policies[] = {"no", "unless-stopped"};
    *settings = (ContainerSettings){modes[0], true, policies[0]};
    const OrwvValue *mode = orwv_dictionary_get(configuration, "networkMode");
    const OrwvValue *init = orwv_dictionary_get(configuration, "useInit");
    const OrwvValue *restart = orwv_dictionary_get(configuration, "restartPolicy");
    char *text = mode ? orwv_copy_string(mode) : NULL;
    bool valid = !mode || (text && (!strcmp(text, modes[0]) || !strcmp(text, modes[1])));
    if (valid && text) settings->network_mode = !strcmp(text, modes[0]) ? modes[0] : modes[1];
    free(text);
    if (!valid) return "Network mode must be bridge or host.";
    if (init && !orwv_get_bool(init, &settings->use_init)) return "Use init must be a boolean.";
    text = restart ? orwv_copy_string(restart) : NULL;
    valid = !restart || (text && (!strcmp(text, policies[0]) || !strcmp(text, policies[1])));
    if (valid && text) settings->restart_policy = !strcmp(text, policies[0]) ? policies[0] : policies[1];
    free(text);
    if (!valid) return "Restart policy must be no or unless-stopped.";
    if (!strcmp(settings->network_mode, "host") && orwv_count(orwv_dictionary_get(configuration, "publishedPorts")))
        return "Host networking uses server ports directly; remove published port mappings.";
    return NULL;
}

// Why the runtime cannot apply these settings, or NULL.
static const char *container_settings_unsupported(const ContainerHost *host, const ContainerSettings *settings) {
    if (!host->supports_host_network && !strcmp(settings->network_mode, "host"))
        return "This container runtime does not support host networking.";
    if (!host->supports_restart_policies && strcmp(settings->restart_policy, "no"))
        return "This container runtime does not restart containers; set the restart policy to no.";
    return NULL;
}

static bool container_list_valid(const OrwvValue *list) {
    if (!list || list->type != ORWV_ARRAY || orwv_count(list) > CONTAINER_LIST_LIMIT) return false;
    for (size_t i = 0; i < orwv_count(list); i++)
        if (orwv_array_at(list, i)->type != ORWV_DICTIONARY) return false;
    return true;
}

static const char *container_mounts_error(const ContainerHost *host, const OrwvValue *mounts) {
    static const char invalid[] = "Each mounted folder needs an existing local folder and a unique absolute container path.";
    if (!container_list_valid(mounts)) return invalid;
    const char *error = NULL;
    for (size_t i = 0; !error && i < orwv_count(mounts); i++) {
        const OrwvValue *mount = orwv_array_at(mounts, i);
        char *id = container_string(mount, "id"), *name = container_string(mount, "name");
        char *source = container_string(mount, "hostPath"), *guest = container_string(mount, "guestPath");
        bool read_only = false;
        if (!container_uuid(id) || !name || !source || strpbrk(source, ",\r\n\"") ||
            !host->mount_source_valid(host->context, source) || !container_guest_path_valid(guest) ||
            strchr(guest, ':') || !strcmp(guest, container_project_path) ||
            !orwv_get_bool(orwv_dictionary_get(mount, "isReadOnly"), &read_only))
            error = invalid;
        for (size_t j = 0; !error && j < i; j++) {
            char *other = container_string(orwv_array_at(mounts, j), "guestPath");
            if (other && !strcmp(other, guest)) error = invalid;
            free(other);
        }
        if (!error && !read_only && host->path_protected(host->context, source))
            error = "A writable folder mount cannot include or be inside Outer Shell's own folders.";
        free(id); free(name); free(source); free(guest);
    }
    return error;
}

static const char *container_environment_error(const OrwvValue *environment) {
    static const char invalid[] = "Environment variable names must be unique shell identifiers.";
    if (!container_list_valid(environment)) return invalid;
    const char *error = NULL;
    for (size_t i = 0; !error && i < orwv_count(environment); i++) {
        const OrwvValue *variable = orwv_array_at(environment, i);
        char *name = container_string(variable, "name"), *value = container_string(variable, "value");
        if (!container_environment_name_valid(name) || !value) error = invalid;
        if (!error && container_item(environment, "name", name) != variable) error = invalid;
        free(name); free(value);
    }
    return error;
}

static const char *container_ports_error(const OrwvValue *ports) {
    static const char invalid[] = "Published ports need a unique host port and values from 1 through 65535.";
    if (!container_list_valid(ports)) return invalid;
    for (size_t i = 0; i < orwv_count(ports); i++) {
        const OrwvValue *port = orwv_array_at(ports, i);
        unsigned host = container_number(port, "hostPort", 0), guest = container_number(port, "containerPort", 0);
        if (!host || host > 65535 || !guest || guest > 65535) return invalid;
        for (size_t j = 0; j < i; j++)
            if (container_number(orwv_array_at(ports, j), "hostPort", 0) == host) return invalid;
    }
    return NULL;
}

static const char *container_persistent_data_error(const OrwvValue *items) {
    static const char invalid[] = "The container's persistent data list is invalid.";
    if (!items) return NULL;
    if (!container_list_valid(items)) return invalid;
    const char *error = NULL;
    for (size_t i = 0; !error && i < orwv_count(items); i++) {
        char *id = container_string(orwv_array_at(items, i), "id");
        char *guest = container_string(orwv_array_at(items, i), "guestPath");
        if (!container_uuid(id) || !container_guest_path_valid(guest)) error = invalid;
        free(id); free(guest);
    }
    return error;
}

// Why a saved configuration cannot create a container, or NULL.
static const char *container_configuration_error(const ContainerHost *host, const OrwvValue *configuration) {
    ContainerSettings settings;
    const char *error = !configuration || configuration->type != ORWV_DICTIONARY
                            ? "The container configuration is invalid." : NULL;
    if (!error) error = container_mounts_error(host, orwv_dictionary_get(configuration, "mounts"));
    if (!error) error = container_environment_error(orwv_dictionary_get(configuration, "environment"));
    if (!error) error = container_ports_error(orwv_dictionary_get(configuration, "publishedPorts"));
    if (!error) error = container_persistent_data_error(orwv_dictionary_get(configuration, "persistentData"));
    if (!error) error = container_settings(configuration, &settings);
    if (!error) error = container_settings_unsupported(host, &settings);
    return error;
}

static const char *container_last_component(const ContainerHost *host, const char *path) {
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (strchr(host->path_separators, *p) && p[1]) name = p + 1;
    return *name && !strchr(host->path_separators, *name) ? name : NULL;
}

static void container_copy_settings(OrwvValue *configuration, const OrwvValue *request) {
    const char *keys[] = {"networkMode", "useInit", "restartPolicy"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
        const OrwvValue *value = orwv_dictionary_get(request, keys[i]);
        if (value) container_set(configuration, keys[i], container_copy(value));
    }
}

// Replaces the lists and settings that the request includes. Mounts are given by
// host and guest path; a mount keeps its identifier while its guest path stays,
// and its name while its host folder also stays. Returns an error, or NULL.
static const char *container_configure(const ContainerHost *host, OrwvValue *configuration, const OrwvValue *request) {
    const OrwvValue *requested = orwv_dictionary_get(request, "mounts");
    if (requested) {
        if (!container_list_valid(requested))
            return "Each mounted folder needs an existing local folder and a unique absolute container path.";
        const OrwvValue *previous = orwv_dictionary_get(configuration, "mounts");
        OrwvValue *mounts = orwv_array();
        bool ok = true;
        for (size_t i = 0; ok && i < orwv_count(requested); i++) {
            const OrwvValue *item = orwv_array_at(requested, i);
            char *source = container_string(item, "hostPath"), *guest = container_string(item, "guestPath");
            const OrwvValue *read_only = orwv_dictionary_get(item, "isReadOnly");
            const OrwvValue *existing = container_item(previous, "guestPath", guest);
            char *previous_source = existing ? container_string(existing, "hostPath") : NULL;
            char *mount_id = existing ? container_string(existing, "id") : NULL;
            char *name = previous_source && source && !strcmp(previous_source, source) ? container_string(existing, "name") : NULL;
            char generated[37];
            if (!container_uuid(mount_id)) {
                free(mount_id);
                mount_id = host->new_identifier(host->context, generated) ? container_copy_text(generated) : NULL;
            }
            const char *last = source ? container_last_component(host, source) : NULL;
            OrwvValue *mount = orwv_dictionary();
            container_set_text(mount, "id", mount_id ? mount_id : "");
            container_set_text(mount, "name", name ? name : last ? last : "Folder");
            container_set_text(mount, "hostPath", source ? source : "");
            container_set_text(mount, "guestPath", guest ? guest : "");
            container_set(mount, "isReadOnly", read_only ? container_copy(read_only) : orwv_int(0));
            ok = mount_id && orwv_array_append(mounts, mount);
            free(source); free(guest); free(previous_source); free(mount_id); free(name);
        }
        container_set(configuration, "mounts", mounts);
        if (!ok) return "The container configuration could not be saved.";
    }
    const char *lists[] = {"environment", "publishedPorts"};
    for (size_t i = 0; i < sizeof(lists) / sizeof(*lists); i++)
        if (orwv_dictionary_get(request, lists[i])) container_set(configuration, lists[i], container_copy_array(request, lists[i]));
    container_copy_settings(configuration, request);
    return container_configuration_error(host, configuration);
}

// Replaces every list but persistent data with the request's, as given.
static const char *container_update_configuration(const ContainerHost *host, OrwvValue *configuration, const OrwvValue *request) {
    const char *keys[] = {"mounts", "environment", "publishedPorts"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++)
        container_set(configuration, keys[i], container_copy_array(request, keys[i]));
    container_copy_settings(configuration, request);
    return container_configuration_error(host, configuration);
}

static OrwvValue *container_realized_state(const OrwvValue *configuration, const char *dockerfile,
                                           const ContainerSubject *subject) {
    ContainerSettings settings;
    container_settings(configuration, &settings);
    OrwvValue *state = orwv_dictionary();
    container_set_text(state, "dockerfile", dockerfile);
    const char *lists[] = {"mounts", "environment", "publishedPorts"};
    for (size_t i = 0; i < sizeof(lists) / sizeof(*lists); i++)
        container_set(state, lists[i], container_copy_array(configuration, lists[i]));
    container_set_text(state, "networkMode", settings.network_mode);
    container_set_flag(state, "useInit", settings.use_init);
    container_set_text(state, "restartPolicy", settings.restart_policy);
    container_set_number(state, "cpus", subject->cpus);
    container_set_number(state, "memoryInMB", subject->memory_mb);
    container_set_text(state, "buildContextPath", subject->build_context ? subject->build_context : "");
    container_set_flag(state, "selfModifying", subject->mount_project);
    return state;
}

// Whether the container was created from something other than what it would be
// created from now.
static bool container_needs_rebuild(const OrwvValue *configuration, const char *dockerfile, const ContainerSubject *subject) {
    OrwvValue *current = container_realized_state(configuration, dockerfile, subject);
    bool needed = !container_values_equal(orwv_dictionary_get(configuration, "realized"), current);
    orwv_free(current);
    return needed;
}

static bool container_mark_realized(const ContainerHost *host, OrwvValue *configuration, const char *dockerfile,
                                    const ContainerSubject *subject) {
    container_set(configuration, "realized", container_realized_state(configuration, dockerfile, subject));
    return host->save_configuration(host->context, subject->id, configuration);
}

// Adds an item for each volume that an image declares, and marks which items the
// image still declares. Returns an error, or NULL.
static const char *container_reconcile_image_volumes(const ContainerHost *host, const char *id, const char *image) {
    OrwvValue *image_config = container_image_config(host, image);
    const OrwvValue *volumes = orwv_dictionary_get(image_config, "Volumes");
    const char *error = image_config ? NULL : "Could not prepare persistent image volumes.";
    OrwvValue *configuration = error ? NULL : container_load_configuration(host, id);
    OrwvValue *items = configuration ? container_copy_array(configuration, "persistentData") : NULL;
    if (volumes && volumes->type != ORWV_DICTIONARY) volumes = NULL;
    for (size_t i = 0; !error && volumes && i < orwv_count(volumes); i++) {
        const OrwvEntry *volume = &volumes->as.collection.entries[i];
        StringBuilder guest = {0};
        if (!sb_append_n(&guest, volume->key, volume->key_length) || !container_guest_path_valid(guest.data)) {
            error = "The image declares a volume path that Outer Shell cannot mount.";
        } else if (!container_item(items, "guestPath", guest.data)) {
            char item_id[37];
            OrwvValue *item = orwv_dictionary();
            if (!host->new_identifier(host->context, item_id)) error = "Could not prepare persistent image volumes.";
            container_set_text(item, "id", item_id);
            container_set_text(item, "guestPath", guest.data);
            if (error || !orwv_array_append(items, item)) {
                if (!error) error = "Could not prepare persistent image volumes.";
                else orwv_free(item);
            }
        }
        free(guest.data);
    }
    for (size_t i = 0; !error && i < orwv_count(items); i++) {
        OrwvValue *item = (OrwvValue *)orwv_array_at(items, i);
        char *guest = container_string(item, "guestPath");
        bool declared = false;
        for (size_t j = 0; guest && volumes && j < orwv_count(volumes); j++) {
            const OrwvEntry *volume = &volumes->as.collection.entries[j];
            declared = declared || (volume->key_length == strlen(guest) && !memcmp(volume->key, guest, volume->key_length));
        }
        container_set_flag(item, "isDeclared", declared);
        free(guest);
    }
    if (!error) {
        container_set(configuration, "persistentData", items);
        items = NULL;
        if (!host->save_configuration(host->context, id, configuration)) error = "Could not prepare persistent image volumes.";
    }
    orwv_free(items);
    orwv_free(configuration);
    orwv_free(image_config);
    return error;
}
