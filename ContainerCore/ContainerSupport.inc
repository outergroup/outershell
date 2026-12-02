// The outershell/support image, built from the build context that comes with
// Outer Shell. The image carries a label with a fingerprint of that context, so
// it is rebuilt only when the context changes.

static const char container_support_label[] = "org.outershell.support-context";

enum { CONTAINER_FILE_LIMIT = 64u * 1024u * 1024u };

static void container_sha256(const void *data, size_t length, unsigned char digest[32]) {
    char hex[65];
    container_helper_sha256((const unsigned char *)(data ? data : ""), length, hex);
    for (size_t i = 0; i < 32; i++) {
        unsigned value = 0;
        sscanf(hex + i * 2, "%2x", &value);
        digest[i] = (unsigned char)value;
    }
}

static int container_compare_text(const void *left, const void *right) {
    return strcmp(*(const char *const *)left, *(const char *const *)right);
}

// A path relative to a folder, with / separators, joined component by component.
static char *container_join_relative(const ContainerHost *host, const char *directory, const char *relative) {
    char *path = container_copy_text(directory);
    for (const char *component = relative; path && *component;) {
        size_t length = strcspn(component, "/");
        StringBuilder name = {0};
        char *next = length && sb_append_n(&name, component, length) ? container_join(host, path, name.data) : NULL;
        free(name.data);
        free(path);
        path = next;
        component += length + (component[length] == '/');
    }
    return path;
}

// SHA-256 over each file's relative path, a zero byte, and the SHA-256 of its
// contents, in path order.
static bool container_support_fingerprint(const ContainerHost *host, const ContainerSupportContext *support,
                                          char fingerprint[65]) {
    const char **files = malloc((support->file_count + 1) * sizeof(*files));
    if (!files) return false;
    memcpy(files, support->files, support->file_count * sizeof(*files));
    qsort(files, support->file_count, sizeof(*files), container_compare_text);
    StringBuilder input = {0};
    bool ok = support->directory != NULL;
    for (size_t i = 0; ok && i < support->file_count; i++) {
        char *path = container_join_relative(host, support->directory, files[i]);
        StringBuilder data = {0};
        unsigned char digest[32];
        ok = path && host->read_file(host->context, path, CONTAINER_FILE_LIMIT, &data);
        container_sha256(data.data, data.length, digest);
        ok = ok && sb_append_n(&input, files[i], strlen(files[i]) + 1) && sb_append_n(&input, (const char *)digest, 32);
        free(path);
        free(data.data);
    }
    if (ok) container_helper_sha256((const unsigned char *)(input.data ? input.data : ""), input.length, fingerprint);
    free(input.data);
    free(files);
    return ok;
}

static bool container_support_current(const ContainerHost *host, const char *fingerprint) {
    OrwvValue *config = container_image_config(host, container_support_tag(host));
    char *label = container_string(orwv_dictionary_get(config, "Labels"), container_support_label);
    bool current = label && !strcmp(label, fingerprint);
    free(label);
    orwv_free(config);
    return current;
}

// Builds the support image unless the runtime already has the current build of
// it. On failure, the build's output is added to the log.
static bool container_ensure_support(const ContainerHost *host, bool *built, StringBuilder *log) {
    *built = false;
    char fingerprint[65];
    ContainerSupportContext context = {0}, *support = &context;
    if (!host->support_context(host->context, support) || !container_support_fingerprint(host, support, fingerprint)) {
        sb_append(log, "Outer Shell's container support resources are missing.\n");
        return false;
    }
    if (container_support_current(host, fingerprint)) return true;
    char *source = container_join(host, support->directory, "Dockerfile");
    StringBuilder dockerfile = {0}, output = {0};
    bool ok = source && support->dockerfile && host->read_file(host->context, source, CONTAINER_FILE_LIMIT, &dockerfile) &&
              (!dockerfile.length || dockerfile.data[dockerfile.length - 1] == '\n' || sb_append(&dockerfile, "\n")) &&
              sb_append(&dockerfile, "LABEL ") && sb_append(&dockerfile, container_support_label) &&
              sb_append(&dockerfile, "=") && sb_append(&dockerfile, fingerprint) && sb_append(&dockerfile, "\n") &&
              host->write_file(host->context, support->dockerfile, dockerfile.data, dockerfile.length);
    const char *build[] = {"build", "--progress", "plain", "--tag", container_support_tag(host),
                           "--file", support->dockerfile, support->directory, NULL};
    ok = ok && container_run(host, build, &output);
    *built = ok;
    if (!ok && output.data) sb_append_n(log, output.data, output.length);
    free(source);
    free(dockerfile.data);
    free(output.data);
    return ok;
}
