// One container that Outer Shell owns.
typedef struct {
    // Lowercase UUID.
    const char *id;
    // The container's own folder: persistent data, volume archives, helpers, logs.
    const char *directory;
    // The folder that holds the Dockerfile.
    const char *build_context;
    // Whether the build context is a folder the user chose outside Outer Shell's own.
    bool external_build_context;
    // Whether the build context is mounted at /var/lib/outershell/project.
    bool mount_project;
    unsigned cpus, memory_mb;
    // The image that rebuilds tag, such as outershell/managed-<id>:latest.
    const char *image;
    // The current runtime container, or an empty string when there is none.
    const char *runtime_id;
    bool running;
} ContainerSubject;

// The build context of the outershell/support image: its folder, the paths of
// its files relative to it with / separators, and a scratch file outside it
// for its labeled Dockerfile.
typedef struct {
    const char *directory;
    const char *const *files;
    size_t file_count;
    const char *dockerfile;
} ContainerSupportContext;

// What a platform provides to the container core. Paths are UTF-8 in the
// platform's own syntax; the core builds them only with join.
typedef struct {
    void *context;
    // The runtime: "docker" or "wsl.container" on Windows, "docker" on Linux,
    // "docker" or "apple.container" on macOS.
    const char *provider_id;
    // The verb that removes containers and volumes: "rm", "remove" for wslc, or
    // "delete" for Apple container.
    const char *remove_verb;
    // Whether `rename OLD NEW` renames a container. Docker can; Apple container
    // can't.
    bool supports_rename;
    // Whether `create` accepts --init.
    bool supports_init;
    // Whether `create` accepts --stop-timeout.
    bool supports_stop_timeout;
    // Whether `create` accepts --restart, and --network host.
    bool supports_restart_policies, supports_host_network;
    // Whether `run` accepts --network none.
    bool supports_network_none;
    // Whether `create --publish` accepts a protocol suffix such as /tcp.
    bool publish_protocol;
    // A label that builds put on their images, or NULL.
    const char *build_label;
    // The image that builds use as outershell/support, or NULL for that image
    // itself. Tests set another so that they leave the real one alone; builds
    // then name it with --build-context, which Docker's BuildKit takes.
    const char *support_image;
    // The characters that separate path components.
    const char *path_separators;
    // Runs the runtime's command-line tool and collects what it prints.
    bool (*run)(void *context, const char *const *arguments, StringBuilder *output);
    bool (*exists)(void *context, const char *path);
    // Whether a path names an existing folder that can be mounted into a container.
    bool (*mount_source_valid)(void *context, const char *path);
    // Whether a path is, contains, or is inside Outer Shell's own folders.
    bool (*path_protected)(void *context, const char *path);
    char *(*join)(void *context, const char *directory, const char *name);
    // Creates a folder that only the current user can open.
    bool (*make_directory)(void *context, const char *path);
    bool (*read_file)(void *context, const char *path, size_t limit, StringBuilder *data);
    // Replaces a file atomically.
    bool (*write_file)(void *context, const char *path, const void *data, size_t length);
    bool (*remove_file)(void *context, const char *path);
    // A container's configuration (see ContainerConfiguration.inc), or NULL if it has none.
    OrwvValue *(*load_configuration)(void *context, const char *id);
    bool (*save_configuration)(void *context, const char *id, const OrwvValue *configuration);
    // A new lowercase UUID.
    bool (*new_identifier)(void *context, char id[37]);
    // Lays out the installed apps' container helpers in a folder. Returns false
    // when there are none, or when this runtime does not take them.
    bool (*prepare_helpers)(void *context, const char *directory);
    // Records that a container's runtime container is now the one with this name.
    bool (*register_replacement)(void *context, const char *id, const char *runtime_name);
    // Optional. A copy of a build context to build from, or NULL and an error.
    char *(*stage_build_context)(void *context, const ContainerSubject *subject, StringBuilder *error);
    // The build context of the outershell/support image, prepared for this
    // runtime when the core first needs it.
    bool (*support_context)(void *context, ContainerSupportContext *support);
    // Optional. The runtime configuration of an image, as a dictionary with
    // Labels and Volumes. Without it, the core reads Config from `image inspect`.
    OrwvValue *(*image_config)(void *context, const char *image);
    // Optional. Whether a container that was just started is running. On failure,
    // adds what it printed to detail.
    bool (*check_started)(void *context, const char *runtime_id, StringBuilder *detail);
    uint64_t (*milliseconds)(void *context);
    void (*log)(void *context, const char *message);
} ContainerHost;

static bool container_uuid(const char *id) {
    if (!id || strlen(id) != 36) return false;
    for (size_t i = 0; i < 36; i++)
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != '-') return false;
        } else if (!isxdigit((unsigned char)id[i])) return false;
    return true;
}

static char *container_copy_text(const char *text) {
    size_t length = strlen(text) + 1;
    char *copy = malloc(length);
    if (copy) memcpy(copy, text, length);
    return copy;
}

static void container_lowercase(char *text) {
    for (; text && *text; text++) *text = (char)tolower((unsigned char)*text);
}

static void container_log(const ContainerHost *host, const char *message) {
    if (host->log) host->log(host->context, message);
}

static bool container_run(const ContainerHost *host, const char *const *arguments, StringBuilder *output) {
    StringBuilder ignored = {0};
    bool ok = host->run(host->context, arguments, output ? output : &ignored);
    free(ignored.data);
    return ok;
}

static const char *container_support_tag(const ContainerHost *host) {
    return host->support_image && host->support_image[0] ? host->support_image : container_support_image;
}

// An image's runtime configuration (Labels, Volumes), or NULL.
static OrwvValue *container_image_config(const ContainerHost *host, const char *image) {
    if (host->image_config) return host->image_config(host->context, image);
    const char *inspect[] = {"image", "inspect", image, NULL};
    StringBuilder output = {0};
    OrwvValue *object = container_run(host, inspect, &output) ? container_inspected_object(&output) : NULL;
    free(output.data);
    OrwvValue *config = NULL;
    const OrwvValue *value = orwv_dictionary_get(object, "Config");
    if (value && value->type == ORWV_DICTIONARY) config = container_copy(value);
    orwv_free(object);
    return config;
}

static char *container_join(const ContainerHost *host, const char *directory, const char *name) {
    return directory && name ? host->join(host->context, directory, name) : NULL;
}

static bool container_exists(const ContainerHost *host, const char *path) {
    return path && host->exists(host->context, path);
}
