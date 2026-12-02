// Command lines for the container runtimes, and the runtime volumes that hold
// persistent data.

static const char container_id_label[] = "org.outershell.container-id";
static const char container_stop_timeout[] = "30";

typedef struct { char **values; size_t count; } ContainerArguments;

static bool container_argument(ContainerArguments *args, const char *value) {
    if (!value || args->count >= 1024) return false;
    char **values = realloc(args->values, (args->count + 2) * sizeof(*values));
    if (!values) return false;
    args->values = values;
    args->values[args->count] = container_copy_text(value);
    if (!args->values[args->count]) return false;
    args->values[++args->count] = NULL;
    return true;
}

static bool container_argument_pair(ContainerArguments *args, const char *option, const char *value) {
    return container_argument(args, option) && container_argument(args, value);
}

static void container_arguments_free(ContainerArguments *args) {
    for (size_t i = 0; i < args->count; i++) free(args->values[i]);
    free(args->values);
    *args = (ContainerArguments){0};
}

static char *container_volume_name(const char *id, const char *item) {
    if (!container_uuid(id) || !container_uuid(item)) return NULL;
    StringBuilder name = {0};
    if (!sb_append(&name, "outershell-") || !sb_append(&name, id) || !sb_append(&name, "-") || !sb_append(&name, item)) {
        free(name.data);
        return NULL;
    }
    container_lowercase(name.data);
    return name.data;
}

// Data from before runtime volumes stays in a folder that is bind-mounted.
static char *container_legacy_persistent_folder(const ContainerHost *host, const char *directory, const char *item) {
    char *root = container_uuid(item) ? container_join(host, directory, "Persistent Data") : NULL;
    char *folder = container_join(host, root, item);
    free(root);
    return folder;
}

// The source half of a persistent data item's --mount option.
static char *container_volume_mount(const ContainerHost *host, const char *id, const char *directory, const char *item) {
    char *legacy = container_legacy_persistent_folder(host, directory, item);
    char *name = container_volume_name(id, item);
    bool bound = container_exists(host, legacy);
    StringBuilder mount = {0};
    bool ok = name && sb_append(&mount, bound ? "type=bind,source=" : "type=volume,source=") &&
              sb_append(&mount, bound ? legacy : name);
    free(legacy);
    free(name);
    if (ok) return mount.data;
    free(mount.data);
    return NULL;
}

static char *container_volume_archive(const ContainerHost *host, const char *directory, const char *item) {
    char *archives = container_join(host, directory, "Volume Archives");
    StringBuilder file = {0};
    char *archive = sb_append(&file, item) && sb_append(&file, ".tar") ? container_join(host, archives, file.data) : NULL;
    free(archives);
    free(file.data);
    return archive;
}

// Archives a persistent data item into <folder>/<item>.tar, or restores it from there.
static bool container_volume_transfer(const ContainerHost *host, const char *id, const char *directory, const char *item,
                                      const char *folder, bool restore) {
    char *source = container_volume_mount(host, id, directory, item);
    StringBuilder data = {0}, transfer = {0}, file = {0};
    bool ok = source && sb_append(&data, source) && sb_append(&data, restore ? ",target=/data" : ",target=/data,readonly") &&
              sb_append(&transfer, "type=bind,source=") && sb_append(&transfer, folder) &&
              sb_append(&transfer, restore ? ",target=/transfer,readonly" : ",target=/transfer") &&
              sb_append(&file, "/transfer/") && sb_append(&file, item) && sb_append(&file, ".tar") &&
              host->make_directory(host->context, folder);
    ContainerArguments args = {0};
    ok = ok && container_argument_pair(&args, "run", "--rm") &&
         (!host->supports_network_none || container_argument_pair(&args, "--network", "none")) &&
         container_argument_pair(&args, "--user", "0") && container_argument_pair(&args, "--mount", data.data) &&
         container_argument_pair(&args, "--mount", transfer.data) &&
         container_argument_pair(&args, "--entrypoint", "/bin/tar") && container_argument(&args, "alpine:3.22") &&
         container_argument_pair(&args, restore ? "-xpf" : "-cpf", file.data) &&
         container_argument_pair(&args, "-C", "/data") && (restore || container_argument(&args, "."));
    ok = ok && container_run(host, (const char *const *)args.values, NULL);
    container_arguments_free(&args);
    free(source); free(data.data); free(transfer.data); free(file.data);
    return ok;
}

// Creates an item's runtime volume, filling it from a pending imported archive.
static bool container_volume_prepare(const ContainerHost *host, const char *id, const char *directory, const char *item) {
    char *legacy = container_legacy_persistent_folder(host, directory, item);
    bool bound = container_exists(host, legacy);
    free(legacy);
    if (bound) return true;
    char *name = container_volume_name(id, item), *archive = container_volume_archive(host, directory, item);
    char *archives = container_join(host, directory, "Volume Archives");
    const char *inspect[] = {"volume", "inspect", name, NULL};
    bool exists = name && container_run(host, inspect, NULL);
    bool pending = container_exists(host, archive), ok = name && archive && !(exists && pending);
    if (ok && !exists) {
        const char *create[] = {"volume", "create", name, NULL};
        ok = container_run(host, create, NULL);
        if (ok && pending) {
            ok = container_volume_transfer(host, id, directory, item, archives, true);
            if (ok) {
                ok = host->remove_file(host->context, archive);
            } else {
                const char *remove[] = {"volume", host->remove_verb, name, NULL};
                container_run(host, remove, NULL);
            }
        }
    }
    free(name); free(archive); free(archives);
    return ok;
}

static bool container_volumes_remove(const ContainerHost *host, const char *id, const OrwvValue *configuration) {
    const OrwvValue *items = orwv_dictionary_get(configuration, "persistentData");
    bool ok = true;
    for (size_t i = 0; ok && i < orwv_count(items); i++) {
        char *item = container_string(orwv_array_at(items, i), "id");
        container_lowercase(item);
        char *name = container_volume_name(id, item);
        const char *inspect[] = {"volume", "inspect", name, NULL};
        ok = name != NULL;
        if (ok && container_run(host, inspect, NULL)) {
            const char *remove[] = {"volume", host->remove_verb, name, NULL};
            ok = container_run(host, remove, NULL);
        }
        free(item); free(name);
    }
    return ok;
}

static bool container_mount_argument(ContainerArguments *args, const char *source, const char *target, bool read_only) {
    StringBuilder option = {0};
    bool ok = sb_append(&option, source) && sb_append(&option, ",target=") && sb_append(&option, target) &&
              (!read_only || sb_append(&option, ",readonly")) && container_argument_pair(args, "--mount", option.data);
    free(option.data);
    return ok;
}

static bool container_bind_argument(ContainerArguments *args, const char *folder, const char *target, bool read_only) {
    StringBuilder source = {0};
    bool ok = sb_append(&source, "type=bind,source=") && sb_append(&source, folder) &&
              container_mount_argument(args, source.data, target, read_only);
    free(source.data);
    return ok;
}

// The options of `create` that come from a valid configuration: folder mounts,
// persistent data volumes (prepared here), environment, and published ports.
static bool container_configuration_arguments(const ContainerHost *host, const ContainerSubject *subject,
                                              const OrwvValue *configuration, ContainerArguments *args) {
    const OrwvValue *mounts = orwv_dictionary_get(configuration, "mounts");
    bool ok = true;
    for (size_t i = 0; ok && i < orwv_count(mounts); i++) {
        const OrwvValue *mount = orwv_array_at(mounts, i);
        char *source = container_string(mount, "hostPath"), *guest = container_string(mount, "guestPath");
        ok = source && guest && container_bind_argument(args, source, guest, container_flag(mount, "isReadOnly"));
        free(source); free(guest);
    }
    const OrwvValue *items = orwv_dictionary_get(configuration, "persistentData");
    for (size_t i = 0; ok && i < orwv_count(items); i++) {
        const OrwvValue *entry = orwv_array_at(items, i);
        char *item = container_string(entry, "id"), *guest = container_string(entry, "guestPath");
        container_lowercase(item);
        if (container_declared(entry) && guest && !container_item(mounts, "guestPath", guest)) {
            char *source = NULL;
            ok = container_volume_prepare(host, subject->id, subject->directory, item) &&
                 (source = container_volume_mount(host, subject->id, subject->directory, item)) &&
                 container_mount_argument(args, source, guest, false);
            free(source);
        }
        free(item); free(guest);
    }
    const OrwvValue *environment = orwv_dictionary_get(configuration, "environment");
    for (size_t i = 0; ok && i < orwv_count(environment); i++) {
        char *name = container_string(orwv_array_at(environment, i), "name");
        char *value = container_string(orwv_array_at(environment, i), "value");
        StringBuilder option = {0};
        ok = name && value && sb_append(&option, name) && sb_append(&option, "=") && sb_append(&option, value) &&
             container_argument_pair(args, "--env", option.data);
        free(name); free(value); free(option.data);
    }
    const OrwvValue *ports = orwv_dictionary_get(configuration, "publishedPorts");
    for (size_t i = 0; ok && i < orwv_count(ports); i++) {
        char port[64];
        snprintf(port, sizeof(port), "127.0.0.1:%u:%u%s", container_number(orwv_array_at(ports, i), "hostPort", 0),
                 container_number(orwv_array_at(ports, i), "containerPort", 0), host->publish_protocol ? "/tcp" : "");
        ok = container_argument_pair(args, "--publish", port);
    }
    return ok;
}

// `create` for a container that Outer Shell owns. Options whose values are the
// runtime's defaults are left out, which keeps them working with runtimes that
// do not know them.
static bool container_create_arguments(const ContainerHost *host, const ContainerSubject *subject, const char *name,
                                       const OrwvValue *configuration, ContainerArguments *args) {
    ContainerSettings settings;
    char label[128], cpus[16], memory[16];
    snprintf(label, sizeof(label), "%s=%s", container_id_label, subject->id);
    snprintf(cpus, sizeof(cpus), "%u", subject->cpus);
    snprintf(memory, sizeof(memory), "%uM", subject->memory_mb);
    bool ok = !container_settings(configuration, &settings) && !container_settings_unsupported(host, &settings) &&
              container_argument(args, "create") &&
              container_argument_pair(args, "--name", name) && container_argument_pair(args, "--label", label) &&
              (!settings.use_init || !host->supports_init || container_argument(args, "--init")) &&
              (!host->supports_stop_timeout || container_argument_pair(args, "--stop-timeout", container_stop_timeout)) &&
              (!strcmp(settings.network_mode, "bridge") || container_argument_pair(args, "--network", settings.network_mode)) &&
              (!strcmp(settings.restart_policy, "no") || container_argument_pair(args, "--restart", settings.restart_policy)) &&
              container_argument_pair(args, "--cpus", cpus) && container_argument_pair(args, "--memory", memory) &&
              (!subject->mount_project || container_bind_argument(args, subject->build_context, container_project_path, false)) &&
              container_configuration_arguments(host, subject, configuration, args) && container_argument(args, subject->image);
    return ok;
}

// The runtime's identifier for the container that `create` printed: Docker's
// 64-digit identifier, or the name, which Apple container prints instead.
static bool container_created_identifier(const StringBuilder *output, const char *name, char identifier[65]) {
    size_t name_length = strlen(name);
    for (const char *line = output->data; line && *line;) {
        size_t length = strcspn(line, "\r\n");
        if (length == 64 && strspn(line, "0123456789abcdef") == 64) {
            memcpy(identifier, line, 64);
            identifier[64] = 0;
            return true;
        }
        if (length == name_length && name_length < 65 && !memcmp(line, name, length)) {
            memcpy(identifier, name, name_length + 1);
            return true;
        }
        line += length;
        line += strspn(line, "\r\n");
    }
    return false;
}
