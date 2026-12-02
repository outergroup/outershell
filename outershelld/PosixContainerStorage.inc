// Image storage: what the runtimes keep for containers that Outer Shell made, and cleaning it up.

static bool posix_storage_image_owned(const char *reference) {
    static const char prefix[] = "outershell/container-", suffix[] = ":latest";
    size_t length = strlen(reference), prefix_length = strlen(prefix), suffix_length = strlen(suffix);
    if (length == prefix_length + 36 + suffix_length && !strncmp(reference, prefix, prefix_length) &&
        !strcmp(reference + length - suffix_length, suffix)) {
        char id[37];
        memcpy(id, reference + prefix_length, 36);
        id[36] = 0;
        return container_uuid(id);
    }
    return !strncmp(reference, "outershell/container-base:", 26);
}

// Whether an image reference names an image that Outer Shell created.
static bool posix_storage_owned_reference(const char *reference) {
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "outerloop/workspace-%ld:", (long)getuid());
    const char *numbered[] = {prefix, "outershell/container-base:"};
    for (size_t i = 0; i < 2; i++) {
        size_t length = strlen(numbered[i]);
        if (!strncmp(reference, numbered[i], length))
            return reference[length] && strspn(reference + length, "0123456789") == strlen(reference + length);
    }
    return posix_storage_image_owned(reference);
}

static bool posix_add_text(OrwvValue *array, const char *text) {
    return text && orwv_array_append(array, container_text_n(text, strlen(text)));
}

static bool posix_text_listed(const OrwvValue *array, const char *text) {
    for (size_t i = 0; text && i < orwv_count(array); i++) {
        char *value = orwv_copy_string(orwv_array_at(array, i));
        bool match = value && !strcmp(value, text);
        free(value);
        if (match) return true;
    }
    return false;
}

static bool posix_mentioned(const OrwvValue *files, const char *reference) {
    for (size_t i = 0; reference && reference[0] && i < orwv_count(files); i++) {
        char *text = orwv_copy_string(orwv_array_at(files, i));
        bool found = text && strstr(text, reference);
        free(text);
        if (found) return true;
    }
    return false;
}

// Whether a Dockerfile can name images through build arguments, which could be any local image.
static bool posix_dockerfile_unresolved(const char *text) {
    StringBuilder compact = {0};
    for (const char *p = text; *p; p++) if (*p != ' ') { char c = (char)tolower((unsigned char)*p); sb_append_n(&compact, &c, 1); }
    bool unresolved = compact.data && strstr(compact.data, "escape=`");
    free(compact.data);
    StringBuilder joined = {0};
    for (const char *p = text; *p; p++) {
        if (p[0] == '\\' && p[1] == '\n') { sb_append(&joined, " "); p++; }
        else sb_append_n(&joined, p, 1);
    }
    for (char *line = joined.data; !unresolved && line && *line;) {
        char *end = strchr(line, '\n');
        size_t length = end ? (size_t)(end - line) : strlen(line);
        char *start = line;
        while (start < line + length && isspace((unsigned char)*start)) start++;
        bool dollar = memchr(line, '$', length) != NULL;
        bool from_or_copy = !strncasecmp(start, "FROM", 4) || !strncasecmp(start, "COPY", 4);
        bool from_option = false;
        for (char *p = line; p + 5 <= line + length && !from_option; p++) from_option = !strncmp(p, "from=", 5);
        unresolved = dollar && (from_or_copy || from_option);
        line = end ? end + 1 : NULL;
    }
    free(joined.data);
    return unresolved;
}

// Adds a cleanup candidate, keeping the list sorted by reference.
static void posix_insert_candidate(OrwvValue *candidates, OrwvValue *candidate) {
    size_t index = orwv_count(candidates);
    orwv_array_append(candidates, candidate);
    while (index) {
        char *left = container_string(orwv_array_at(candidates, index - 1), "reference");
        char *right = container_string(orwv_array_at(candidates, index), "reference");
        bool swap = left && right && strcmp(left, right) > 0;
        free(left); free(right);
        if (!swap) break;
        OrwvValue **items = candidates->as.collection.items;
        OrwvValue *held = items[index - 1];
        items[index - 1] = items[index];
        items[index] = held;
        index--;
    }
}

// Docker's images that Outer Shell created and nothing uses, which storage cleanup may remove.
static bool posix_docker_inventory(const PosixRuntime *runtime, const char *excluding, OrwvValue **candidates, ContainerError *error) {
    *candidates = orwv_array();
    const char *list[] = {"image", "ls", "--all", "--quiet", "--no-trunc", NULL};
    PosixProcess process = {0};
    if (!posix_run_checked(runtime, list, &process, error)) { posix_process_free(&process); return false; }
    OrwvValue *images = orwv_array(), *protected_references = orwv_array(), *files = orwv_array(), *seen = orwv_array();
    bool ok = true;
    for (char *id = strtok(process.out.data, " \t\r\n"); ok && id; id = strtok(NULL, " \t\r\n")) {
        if (posix_text_listed(seen, id)) continue;
        posix_add_text(seen, id);
        const char *inspect[] = {"image", "inspect", id, NULL};
        PosixProcess detail = {0};
        ok = posix_run_checked(runtime, inspect, &detail, error);
        OrwvValue *image = ok ? container_inspected_object(&detail.out) : NULL;
        char *image_id = container_string(image, "Id");
        if (ok && !image_id) ok = container_fail(error, "Docker returned invalid image metadata.");
        if (ok) orwv_array_append(images, image);
        else orwv_free(image);
        free(image_id);
        posix_process_free(&detail);
    }
    posix_process_free(&process);
    posix_add_text(protected_references, container_support_image);
    posix_add_text(protected_references, "outershell/support:latest");
    ContainerRecord *records = NULL;
    size_t count = 0;
    ok = ok && posix_records(&records, &count, error);
    for (size_t i = 0; ok && i < count; i++) {
        if ((excluding && !strcmp(records[i].id, excluding)) || !container_owns(&records[i])) continue;
        char image[100];
        posix_image_name(records[i].id, image);
        if (posix_record_runtime(&records[i]) == runtime) posix_add_text(protected_references, image);
        char *context = posix_build_context(&records[i]), *path = context ? posix_join(context, "Dockerfile") : NULL;
        StringBuilder text = {0};
        if (path && posix_read_regular(path, CONTAINER_FILE_LIMIT, &text)) {
            posix_add_text(files, text.data);
            char *base = container_base_image(text.data);
            posix_add_text(protected_references, base && base[0] ? base : container_default_base_image);
            free(base);
        }
        free(text.data); free(path); free(context);
        OrwvValue *configuration = posix_configuration(records[i].id);
        char *realized = container_string(orwv_dictionary_get(configuration, "realized"), "dockerfile");
        if (realized) posix_add_text(files, realized);
        free(realized);
        orwv_free(configuration);
    }
    container_records_free(records, count);
    const char *containers[] = {"ps", "--all", "--quiet", "--no-trunc", NULL};
    ok = ok && posix_run_checked(runtime, containers, &process, error);
    for (char *id = ok ? strtok(process.out.data, " \t\r\n") : NULL; ok && id; id = strtok(NULL, " \t\r\n")) {
        const char *inspect[] = {"inspect", id, NULL};
        PosixProcess detail = {0};
        ok = posix_run_checked(runtime, inspect, &detail, error);
        OrwvValue *container = ok ? container_inspected_object(&detail.out) : NULL;
        char *image = container_string(container, "Image");
        if (ok && !image) ok = container_fail(error, "Docker returned invalid container metadata.");
        if (ok) posix_add_text(protected_references, image);
        free(image);
        orwv_free(container);
        posix_process_free(&detail);
    }
    posix_process_free(&process);
    bool unresolved = false;
    for (size_t i = 0; ok && i < orwv_count(files); i++) {
        char *text = orwv_copy_string(orwv_array_at(files, i));
        unresolved = unresolved || (text && posix_dockerfile_unresolved(text));
        free(text);
    }
    for (size_t i = 0; ok && !unresolved && i < orwv_count(images); i++) {
        const OrwvValue *image = orwv_array_at(images, i);
        char *id = container_string(image, "Id");
        const OrwvValue *tags = orwv_dictionary_get(image, "RepoTags"), *digests = orwv_dictionary_get(image, "RepoDigests");
        bool used = posix_text_listed(protected_references, id) || posix_mentioned(files, id);
        for (size_t t = 0; !used && t < orwv_count(tags); t++) {
            char *tag = orwv_copy_string(orwv_array_at(tags, t));
            used = posix_text_listed(protected_references, tag) || posix_mentioned(files, tag);
            free(tag);
        }
        for (size_t d = 0; !used && d < orwv_count(digests); d++) {
            char *digest = orwv_copy_string(orwv_array_at(digests, d));
            const char *at = digest ? strrchr(digest, '@') : NULL;
            used = posix_text_listed(protected_references, digest) || posix_mentioned(files, digest) ||
                   (at && (posix_text_listed(protected_references, at + 1) || posix_mentioned(files, at + 1)));
            free(digest);
        }
        if (used) posix_add_text(protected_references, id);
        free(id);
    }
    for (size_t i = 0; ok && !unresolved && i < orwv_count(images); i++) {
        const OrwvValue *image = orwv_array_at(images, i);
        char *id = container_string(image, "Id");
        if (!posix_text_listed(protected_references, id)) {
            const OrwvValue *tags = orwv_dictionary_get(image, "RepoTags");
            OrwvValue *references = orwv_array();
            size_t tag_count = 0;
            for (size_t t = 0; t < orwv_count(tags); t++) {
                char *tag = orwv_copy_string(orwv_array_at(tags, t));
                if (tag && strcmp(tag, "<none>:<none>")) {
                    tag_count++;
                    if (posix_storage_owned_reference(tag)) posix_add_text(references, tag);
                }
                free(tag);
            }
            char *managed = container_string(orwv_dictionary_get(orwv_dictionary_get(image, "Config"), "Labels"), "org.outershell.managed");
            if (!tag_count && managed && !strcmp(managed, "true")) posix_add_text(references, id);
            free(managed);
            double size = 0;
            orwv_get_double(orwv_dictionary_get(image, "Size"), &size);
            for (size_t r = 0; r < orwv_count(references); r++) {
                OrwvValue *candidate = orwv_dictionary();
                container_set(candidate, "reference", container_copy(orwv_array_at(references, r)));
                container_set_number(candidate, "imageBytes", (int64_t)size);
                posix_insert_candidate(*candidates, candidate);
            }
            orwv_free(references);
        }
        free(id);
    }
    orwv_free(images); orwv_free(protected_references); orwv_free(files); orwv_free(seen);
    if (!ok || unresolved) {
        orwv_free(*candidates);
        *candidates = orwv_array();
    }
    return ok;
}

#ifdef __APPLE__
// Apple container keeps its images' unpacked snapshots here.
static void posix_apple_storage_root(char path[PATH_MAX]) {
    snprintf(path, PATH_MAX, "%s/Library/Application Support/com.apple.container", home_directory());
}

static bool posix_apple_digest_name(const char *digest, char name[65]) {
    if (!digest) return false;
    if (!strncmp(digest, "sha256:", 7)) digest += 7;
    if (strlen(digest) != 64 || strspn(digest, "0123456789abcdefABCDEF") != 64) return false;
    memcpy(name, digest, 65);
    return true;
}

// The space that a snapshot file takes on disk, or 0.
static int64_t posix_apple_snapshot_bytes(const char *root, const char *name) {
    char path[PATH_MAX];
    struct stat status;
    snprintf(path, sizeof(path), "%s/snapshots/%s/snapshot", root, name);
    return lstat(path, &status) == 0 && S_ISREG(status.st_mode) ? (int64_t)status.st_blocks * 512 : 0;
}

// What Apple container's JSON listing prints, or NULL and an error.
static OrwvValue *posix_apple_listing(const char *const *arguments, const char *action, ContainerError *error) {
    PosixProcess process = {0};
    OrwvValue *value = posix_run_checked(&posix_apple, arguments, &process, error)
                           ? container_runtime_array(process.out.data, process.out.length) : NULL;
    if (!value && !error->text.length) container_fail(error, "Apple container returned an invalid %s.", action);
    posix_process_free(&process);
    return value;
}

// An image name as Dockerfiles and Outer Shell write it: Apple container names
// images on Docker Hub in full, such as docker.io/library/alpine:3.22.
static const char *posix_apple_short_reference(const char *reference) {
    if (!strncmp(reference, "docker.io/library/", 18)) return reference + 18;
    if (!strncmp(reference, "docker.io/", 10)) return reference + 10;
    return reference;
}

// Apple container's images that Outer Shell created and nothing uses, with the
// space their snapshots take.
static bool posix_apple_inventory(const char *excluding, OrwvValue **candidates, ContainerError *error) {
    *candidates = orwv_array();
    const char *image_list[] = {"image", "list", "--format", "json", NULL};
    const char *container_list[] = {"list", "--all", "--format", "json", NULL};
    OrwvValue *images = posix_apple_listing(image_list, "image list", error);
    OrwvValue *containers = images ? posix_apple_listing(container_list, "container list", error) : NULL;
    OrwvValue *keep = orwv_array(), *files = orwv_array(), *in_use = orwv_array();
    bool ok = images && containers;
    const char *support[] = {"outershell/support", "outershell/support:latest", "docker.io/outershell/support:latest"};
    for (size_t i = 0; i < 3; i++) posix_add_text(keep, support[i]);
    ContainerRecord *records = NULL;
    size_t count = 0;
    ok = ok && posix_records(&records, &count, error);
    for (size_t i = 0; ok && i < count; i++) {
        if ((excluding && !strcmp(records[i].id, excluding)) || !container_owns(&records[i])) continue;
        char image[100];
        posix_image_name(records[i].id, image);
        if (posix_record_runtime(&records[i])->apple) posix_add_text(keep, image);
        char *context = posix_build_context(&records[i]), *path = context ? posix_join(context, "Dockerfile") : NULL;
        StringBuilder text = {0};
        if (path && posix_read_regular(path, CONTAINER_FILE_LIMIT, &text)) {
            posix_add_text(files, text.data);
            char *base = container_base_image(text.data);
            posix_add_text(keep, base && base[0] ? base : container_default_base_image);
            free(base);
        }
        free(text.data); free(path); free(context);
        OrwvValue *configuration = posix_configuration(records[i].id);
        char *realized = container_string(orwv_dictionary_get(configuration, "realized"), "dockerfile");
        if (realized) {
            posix_add_text(files, realized);
            char *base = container_base_image(realized);
            if (base && base[0]) posix_add_text(keep, base);
            free(base);
        }
        free(realized);
        orwv_free(configuration);
    }
    container_records_free(records, count);
    for (size_t i = 0; ok && i < orwv_count(containers); i++) {
        const OrwvValue *image = orwv_dictionary_get(orwv_dictionary_get(orwv_array_at(containers, i), "configuration"), "image");
        char *reference = container_string(image, "reference");
        char *digest = container_string(orwv_dictionary_get(image, "descriptor"), "digest");
        if (!reference || !digest) ok = container_fail(error, "Apple container returned an invalid container list.");
        posix_add_text(keep, reference);
        posix_add_text(keep, digest);
        posix_add_text(in_use, reference);
        posix_add_text(in_use, digest);
        free(reference); free(digest);
    }
    bool unresolved = false;
    for (size_t i = 0; ok && i < orwv_count(files); i++) {
        char *text = orwv_copy_string(orwv_array_at(files, i));
        unresolved = unresolved || (text && posix_dockerfile_unresolved(text));
        free(text);
    }
    // Each image's reference and digests: its own, and those of its variants' snapshots.
    size_t image_count = ok ? orwv_count(images) : 0;
    OrwvValue **digests = calloc(image_count + 1, sizeof(*digests));
    char **references = calloc(image_count + 1, sizeof(*references));
    ok = ok && digests && references;
    for (size_t i = 0; ok && i < image_count; i++) {
        const OrwvValue *image = orwv_array_at(images, i), *configuration = orwv_dictionary_get(image, "configuration");
        const OrwvValue *variants = orwv_dictionary_get(image, "variants");
        references[i] = container_string(configuration, "name");
        char *digest = container_string(orwv_dictionary_get(configuration, "descriptor"), "digest");
        digests[i] = orwv_array();
        if (!references[i] || !digest || !variants || variants->type != ORWV_ARRAY)
            ok = container_fail(error, "Apple container returned an invalid image list.");
        posix_add_text(digests[i], digest);
        free(digest);
        for (size_t v = 0; ok && v < orwv_count(variants); v++) {
            char *snapshot = container_string(orwv_array_at(variants, v), "digest");
            if (!snapshot) ok = container_fail(error, "Apple container returned an invalid image list.");
            posix_add_text(digests[i], snapshot);
            free(snapshot);
        }
    }
    for (size_t i = 0; ok && !unresolved && i < image_count; i++) {
        bool used = posix_mentioned(files, references[i]) || posix_mentioned(files, posix_apple_short_reference(references[i]));
        for (size_t d = 0; !used && d < orwv_count(digests[i]); d++) {
            char *digest = orwv_copy_string(orwv_array_at(digests[i], d));
            used = posix_mentioned(files, digest);
            free(digest);
        }
        if (used) posix_add_text(keep, references[i]);
    }
    for (size_t i = 0; ok && !unresolved && i < image_count; i++) {
        bool kept = posix_text_listed(keep, references[i]) || posix_text_listed(keep, posix_apple_short_reference(references[i]));
        for (size_t d = 0; !kept && d < orwv_count(digests[i]); d++) {
            char *digest = orwv_copy_string(orwv_array_at(digests[i], d));
            kept = posix_text_listed(keep, digest);
            free(digest);
        }
        if (!kept) continue;
        for (size_t d = 0; d < orwv_count(digests[i]); d++) {
            char *digest = orwv_copy_string(orwv_array_at(digests[i], d));
            posix_add_text(keep, digest);
            free(digest);
        }
    }
    char root[PATH_MAX];
    posix_apple_storage_root(root);
    for (size_t i = 0; ok && !unresolved && i < image_count; i++) {
        // Deleting a container's own tag only untags content that another tag
        // shares, so its tag is kept by name, or by a container that uses
        // content no other tag holds.
        const char *short_reference = posix_apple_short_reference(references[i]);
        bool tag = posix_storage_image_owned(short_reference) && strncmp(short_reference, "outershell/container-base:", 26);
        bool kept = posix_text_listed(keep, references[i]) || posix_text_listed(keep, short_reference);
        for (size_t d = 0; !kept && d < orwv_count(digests[i]); d++) {
            char *digest = orwv_copy_string(orwv_array_at(digests[i], d));
            bool shared = false;
            for (size_t j = 0; tag && !shared && j < image_count; j++)
                shared = j != i && posix_text_listed(digests[j], digest);
            kept = posix_text_listed(tag ? in_use : keep, digest) && !shared;
            free(digest);
        }
        if (kept || !posix_storage_owned_reference(short_reference)) continue;
        OrwvValue *candidate = orwv_dictionary();
        container_set_text(candidate, "reference", posix_apple_short_reference(references[i]));
        int64_t bytes = 0;
        for (size_t d = 1; d < orwv_count(digests[i]); d++) {
            char *digest = orwv_copy_string(orwv_array_at(digests[i], d)), name[65];
            if (posix_apple_digest_name(digest, name)) bytes += posix_apple_snapshot_bytes(root, name);
            free(digest);
        }
        container_set_number(candidate, "snapshotBytes", bytes);
        posix_insert_candidate(*candidates, candidate);
    }
    for (size_t i = 0; i < image_count; i++) {
        if (digests) orwv_free(digests[i]);
        if (references) free(references[i]);
    }
    free(digests); free(references);
    orwv_free(images); orwv_free(containers); orwv_free(keep); orwv_free(files); orwv_free(in_use);
    if (!ok || unresolved) {
        orwv_free(*candidates);
        *candidates = orwv_array();
    }
    return ok;
}

static OrwvValue *posix_apple_file_object(const char *path) {
    StringBuilder data = {0};
    OrwvValue *value = posix_read_regular(path, POSIX_OUTPUT_LIMIT, &data) ? container_runtime_object(data.data, data.length) : NULL;
    free(data.data);
    return value;
}

// The space that snapshots no image refers to take: snapshots whose digests no
// image index in Apple container's content store names.
static bool posix_apple_orphan_snapshot_bytes(int64_t *bytes) {
    char root[PATH_MAX], path[PATH_MAX];
    posix_apple_storage_root(root);
    snprintf(path, sizeof(path), "%s/state.json", root);
    OrwvValue *state = posix_apple_file_object(path), *retained = orwv_array();
    bool ok = state != NULL;
    for (size_t i = 0; ok && i < orwv_count(state); i++) {
        const OrwvValue *descriptor = state->as.collection.entries[i].value;
        char *digest = container_string(descriptor, "digest"), name[65];
        ok = posix_apple_digest_name(digest, name);
        free(digest);
        if (!ok) break;
        snprintf(path, sizeof(path), "%s/content/blobs/sha256/%s", root, name);
        OrwvValue *index = posix_apple_file_object(path);
        const OrwvValue *manifests = orwv_dictionary_get(index, "manifests");
        ok = index != NULL;
        size_t count = manifests && manifests->type == ORWV_ARRAY ? orwv_count(manifests) : 1;
        for (size_t m = 0; ok && m < count; m++) {
            const OrwvValue *manifest = manifests && manifests->type == ORWV_ARRAY ? orwv_array_at(manifests, m) : descriptor;
            char *text = container_string(manifest, "digest"), retained_name[65];
            ok = posix_apple_digest_name(text, retained_name) && posix_add_text(retained, retained_name);
            free(text);
        }
        orwv_free(index);
    }
    snprintf(path, sizeof(path), "%s/snapshots", root);
    size_t count = 0;
    char **names = ok ? posix_list_directory(path, &count) : NULL;
    ok = ok && names;
    *bytes = 0;
    for (size_t i = 0; ok && i < count; i++)
        if (strlen(names[i]) == 64 && !posix_text_listed(retained, names[i])) *bytes += posix_apple_snapshot_bytes(root, names[i]);
    posix_names_free(names, count);
    orwv_free(state);
    orwv_free(retained);
    return ok;
}
#endif

// Removes image snapshots that Apple container keeps after images are deleted
// or replaced, unless an untagged image might still need them. Docker needs no
// such cleanup.
static bool posix_clean_image_cache(const PosixRuntime *runtime, ContainerError *error) {
#ifdef __APPLE__
    if (!runtime->apple) return true;
    const char *list[] = {"image", "list", "--format", "json", NULL};
    OrwvValue *images = posix_apple_listing(list, "image list", error);
    bool tagged = images != NULL;
    for (size_t i = 0; tagged && i < orwv_count(images); i++) {
        char *reference = container_string(orwv_dictionary_get(orwv_array_at(images, i), "configuration"), "name");
        const char *slash = reference ? strrchr(reference, '/') : NULL;
        tagged = reference && !strchr(reference, '@') && strchr(slash ? slash : reference, ':');
        free(reference);
    }
    orwv_free(images);
    if (!tagged && !error->text.length)
        return container_fail(error, "Cache cleanup skipped because untagged images may still be needed. Review them using the "
                                 "container CLI.");
    const char *prune[] = {"image", "prune", NULL};
    return tagged && posix_run_do(&posix_apple, prune, error);
#else
    (void)runtime;
    (void)error;
    return true;
#endif
}

static void posix_prune_image_cache(const PosixRuntime *runtime) {
    ContainerError error = {0};
    if (!posix_clean_image_cache(runtime, &error) && error.text.length)
        fprintf(stderr, "Container image cache cleanup failed: %s\n", error.text.data);
    free(error.text.data);
}

static bool posix_storage_inventory(const PosixRuntime *runtime, const char *excluding, OrwvValue **candidates, ContainerError *error) {
#ifdef __APPLE__
    if (runtime->apple) return posix_apple_inventory(excluding, candidates, error);
#endif
    return posix_docker_inventory(runtime, excluding, candidates, error);
}

// Bytes from a size that Docker printed, such as 1.5GB or 12kB (3 MB reclaimable).
static bool posix_storage_bytes(const char *text, int64_t *bytes) {
    while (isspace((unsigned char)*text)) text++;
    char *end = NULL;
    if (!isdigit((unsigned char)*text)) return false;
    double number = strtod(text, &end);
    while (isspace((unsigned char)*end)) end++;
    static const struct { const char *unit; double scale; } units[] = {
        {"KiB", 1024.0}, {"MiB", 1048576.0}, {"GiB", 1073741824.0}, {"TiB", 1099511627776.0},
        {"kB", 1e3}, {"KB", 1e3}, {"MB", 1e6}, {"GB", 1e9}, {"TB", 1e12}, {"B", 1.0}};
    for (size_t i = 0; i < sizeof(units) / sizeof(*units); i++) {
        size_t length = strlen(units[i].unit);
        if (strncmp(end, units[i].unit, length)) continue;
        const char *rest = end + length;
        while (isspace((unsigned char)*rest)) rest++;
        if (*rest && *rest != '(') return false;
        if (*rest == '(' && !strchr(rest, ')')) return false;
        *bytes = (int64_t)llround(number * units[i].scale);
        return true;
    }
    return false;
}

static OrwvValue *posix_build_cache_usage(const PosixRuntime *runtime) {
    const char *usage[] = {"system", "df", "--format", "{{json .}}", NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    OrwvValue *result = orwv_dictionary();
    bool found = false;
    if (posix_run_checked(runtime, usage, &process, &error)) {
        for (char *line = strtok(process.out.data, "\r\n"); !found && line; line = strtok(NULL, "\r\n")) {
            OrwvValue *row = container_runtime_object(line, strlen(line));
            char *type = container_string(row, "Type"), *size = container_string(row, "Size");
            char *reclaimable = container_string(row, "Reclaimable");
            if (type && !strcmp(type, "Build Cache")) {
                found = true;
                int64_t total = 0, free_bytes = 0;
                if (size && reclaimable && posix_storage_bytes(size, &total) && posix_storage_bytes(reclaimable, &free_bytes)) {
                    container_set_number(result, "totalBytes", total);
                    container_set_number(result, "reclaimableBytes", free_bytes);
                } else {
                    container_set_text(result, "error", "Docker returned an unrecognized storage size.");
                }
            }
            free(type); free(size); free(reclaimable);
            orwv_free(row);
        }
        if (!found) container_fail(&error, "Docker did not report build-cache usage.");
    }
    if (error.text.length) container_set_text(result, "error", error.text.data);
    posix_process_free(&process);
    free(error.text.data);
    return result;
}

// Removes the selected cleanup candidates, checking each again just before.
static void posix_delete_candidates(const PosixRuntime *runtime, const OrwvValue *sorted, OrwvValue *deleted, OrwvValue *failures) {
    for (size_t i = 0; i < orwv_count(sorted); i++) {
        char *reference = orwv_copy_string(orwv_array_at(sorted, i));
        OrwvValue *current = NULL;
        ContainerError failure = {0};
        if (!posix_storage_inventory(runtime, NULL, &current, &failure)) {
        } else if (!container_item(current, "reference", reference)) {
            container_fail(&failure, "Image is now in use.");
        } else {
            const char *remove[] = {"image", runtime->remove_verb, reference, NULL};
            if (posix_run_do(runtime, remove, &failure)) posix_add_text(deleted, reference);
        }
        if (failure.text.length) {
            StringBuilder line = {0};
            sb_append(&line, reference);
            sb_append(&line, ": ");
            sb_append_n(&line, failure.text.data, failure.text.length);
            posix_add_text(failures, line.data);
            free(line.data);
        }
        orwv_free(current);
        free(failure.text.data);
        free(reference);
    }
}

static bool posix_builds_running(void) {
    ContainerRecord *records = NULL;
    size_t count = 0;
    ContainerError ignored = {0};
    bool running = false;
    if (posix_records(&records, &count, &ignored))
        for (size_t i = 0; !running && i < count; i++) {
            OrwvValue *state = posix_state(records[i].id);
            char *transient = container_string(state, "transientState");
            running = transient && transient[0];
            free(transient);
            orwv_free(state);
        }
    container_records_free(records, count);
    free(ignored.text.data);
    return running;
}

static bool posix_operation_storage(const OrwvValue *request, const char *operation, OrwvValue *result, ContainerError *error) {
    const PosixRuntime *runtime = posix_runtime_named(container_requested_runtime(posix_platform(), request, error));
    bool ok = runtime && (!runtime->apple || strcmp(operation, "cleanContainerBuildCache") ||
                          container_fail(error, "Apple container has no separate build cache to clean."));
    ok = ok && (!strcmp(operation, "containerStorage") || !posix_builds_running() ||
                container_fail(error, "Wait for container builds to finish, then try cleanup again."));
    if (!ok) return false;
    pthread_mutex_lock(&g_posix_storage_mutex);
    OrwvValue *deleted = orwv_array(), *failures = orwv_array(), *cleanup = NULL;
    if (!strcmp(operation, "cleanContainerBuildCache")) {
        char *mode = container_string(request, "buildCacheMode");
        const char *chosen = mode ? mode : "old";
        ok = !strcmp(chosen, "old") || !strcmp(chosen, "all-unused") || container_fail(error, "Choose old cache or all unused build cache.");
        const char *all[] = {"builder", "prune", "--force", "--all", NULL};
        const char *old[] = {"builder", "prune", "--force", "--filter", "until=168h", "--keep-storage", "10GB", NULL};
        PosixProcess process = {0};
        ok = ok && posix_run_checked(runtime, strcmp(chosen, "old") ? all : old, &process, error);
        if (ok) {
            cleanup = orwv_dictionary();
            container_set_text(cleanup, "mode", chosen);
            for (char *line = strtok(process.out.data, "\r\n"); line; line = strtok(NULL, "\r\n")) {
                while (isspace((unsigned char)*line)) line++;
                int64_t bytes = 0;
                if (!strncmp(line, "Total reclaimed space:", 22) && posix_storage_bytes(line + 22, &bytes))
                    container_set_number(cleanup, "reclaimedBytes", bytes);
            }
        }
        posix_process_free(&process);
        free(mode);
    } else if (!strcmp(operation, "cleanContainerStorage")) {
        const OrwvValue *selected = orwv_dictionary_get(request, "images");
        ok = selected && selected->type == ORWV_ARRAY;
        for (size_t i = 0; ok && i < orwv_count(selected); i++) ok = orwv_array_at(selected, i)->type == ORWV_STRING;
        if (!ok) container_fail(error, "Select images to remove.");
        OrwvValue *candidates = NULL, *sorted = orwv_array();
        ok = ok && posix_storage_inventory(runtime, NULL, &candidates, error);
        for (size_t i = 0; ok && i < orwv_count(selected); i++) {
            char *reference = orwv_copy_string(orwv_array_at(selected, i));
            if (!container_item(candidates, "reference", reference)) ok = container_fail(error, "Image references changed. Refresh storage before cleaning up.");
            else if (!posix_text_listed(sorted, reference)) posix_add_text(sorted, reference);
            free(reference);
        }
        orwv_free(candidates);
        if (ok) posix_delete_candidates(runtime, sorted, deleted, failures);
        orwv_free(sorted);
        ContainerError cache = {0};
        if (ok && !posix_clean_image_cache(runtime, &cache) && cache.text.length) posix_add_text(failures, cache.text.data);
        free(cache.text.data);
    }
    OrwvValue *images = NULL;
    ok = ok && posix_storage_inventory(runtime, NULL, &images, error);
    if (ok) {
        OrwvValue *storage = orwv_dictionary();
        container_set(storage, "images", images);
        images = NULL;
        container_set(storage, "deleted", deleted);
        container_set(storage, "failures", failures);
        deleted = failures = NULL;
#ifdef __APPLE__
        int64_t orphans = 0;
        if (runtime->apple && posix_apple_orphan_snapshot_bytes(&orphans)) container_set_number(storage, "orphanSnapshotBytes", orphans);
#endif
        if (!runtime->apple) {
            OrwvValue *engine = orwv_dictionary();
            container_set_flag(storage, "supportsBuildCacheCleanup", true);
            container_set_flag(storage, "supportsAllUnusedBuildCacheCleanup", true);
#ifdef __APPLE__
            container_set_text(engine, "name", "Docker for this Mac user");
            container_set_text(engine, "endpoint", "");
            container_set_text(engine, "scope", "Only the Docker engine that this user's Docker configuration selects is included.");
#else
            char host[PATH_MAX + 16];
            posix_docker_host(host);
            container_set_text(engine, "name", "Docker for this server user");
            container_set_text(engine, "endpoint", host);
            container_set_text(engine, "scope", "Only this engine is included. Other users’ Docker engines and the host-root "
                                                "Docker daemon are outside this view.");
#endif
            container_set(storage, "engine", engine);
            container_set(storage, "buildCache", posix_build_cache_usage(runtime));
            if (cleanup) { container_set(storage, "buildCacheCleanup", cleanup); cleanup = NULL; }
        }
        container_set(result, "storage", storage);
    }
    orwv_free(images); orwv_free(deleted); orwv_free(failures); orwv_free(cleanup);
    pthread_mutex_unlock(&g_posix_storage_mutex);
    return ok;
}
