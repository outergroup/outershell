typedef struct StorageImage {
    struct StorageImage *next;
    char *reference, *digest;
    bool protected;
} StorageImage;

static void storage_images_free(StorageImage *images) {
    while (images) {
        StorageImage *next = images->next;
        free(images->reference); free(images->digest); free(images); images = next;
    }
}

static bool storage_owned_reference(const char *reference) {
    const char *prefix = "outershell/managed-";
    size_t length = strlen(prefix);
    if (!strncmp(reference, prefix, length) && strlen(reference) == length + 36 + strlen(":latest")) {
        char id[37]; memcpy(id, reference + length, 36); id[36] = 0;
        return container_uuid(id) && !strcmp(reference + length + 36, ":latest");
    }
    prefix = "outershell/container-base:"; length = strlen(prefix);
    return !strncmp(reference, prefix, length) && reference[length] &&
           strspn(reference + length, "0123456789") == strlen(reference + length);
}

static OrwvValue *storage_next_object(const unsigned char **cursor, const unsigned char *end) {
    json_space(cursor, end);
    if (*cursor < end && (**cursor == '[' || **cursor == ',')) { (*cursor)++; json_space(cursor, end); }
    if (*cursor == end || **cursor != '{') return NULL;
    bool absent = false;
    return container_runtime_value(cursor, end, 0, &absent);
}

static bool storage_json_finished(const unsigned char *cursor, const unsigned char *end) {
    json_space(&cursor, end);
    if (cursor < end && *cursor == ']') { cursor++; json_space(&cursor, end); }
    return cursor == end;
}

static bool storage_saved_definitions(StringBuilder *definitions, const char *excluding) {
    char *local = win_folder(CSIDL_LOCAL_APPDATA);
    char *home = local ? win_join(local, "OuterShell") : NULL;
    char *root = home ? win_join(home, "containers") : NULL;
    char *pattern = root ? win_join(root, "*") : NULL;
    wchar_t *wide = pattern ? win_wide(pattern) : NULL;
    WIN32_FIND_DATAW entry;
    HANDLE search = wide ? FindFirstFileW(wide, &entry) : INVALID_HANDLE_VALUE;
    bool ok = wide && (search != INVALID_HANDLE_VALUE || GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            char *id = win_utf8(entry.cFileName);
            if (id && container_uuid(id) && (!excluding || _stricmp(id, excluding))) {
                if (container_registered(id)) {
                    append(definitions, "\noutershell/managed-"); append(definitions, id); append(definitions, ":latest\n");
                }
                const char *names[] = {"Dockerfile", "Dockerfile.realized"};
                for (size_t i = 0; ok && i < 2; i++) {
                    char *path = container_file(id, names[i]);
                    if (!path) { ok = false; break; }
                    if (container_path_exists(path)) {
                        StringBuilder file = {0};
                        ok = win_read_file(path, WSL_LIMIT, &file);
                        if (ok && file.data) { append(definitions, "\n"); bytes(definitions, file.data, file.length); }
                        free(file.data);
                    }
                    free(path);
                }
            }
            free(id);
        } while (ok && FindNextFileW(search, &entry));
        if (ok && GetLastError() != ERROR_NO_MORE_FILES) ok = false;
        FindClose(search);
    }
    free(wide); free(pattern); free(root); free(home); free(local);
    return ok;
}

static bool storage_inventory(Wsl *w, ContainerRuntime runtime, const char *excluding, StorageImage **images) {
    StringBuilder listing = {0}, definitions = {0}, containers = {0};
    const char *list[] = {"image", "list", "--no-trunc", "--format", runtime == RUNTIME_DOCKER ? "{{json .}}" : "json", NULL};
    bool ok = capture_runtime(w, list, &listing, runtime) && storage_saved_definitions(&definitions, excluding);
    const unsigned char *p = (const unsigned char *)(listing.data ? listing.data : ""), *end = p + listing.length;
    while (ok) {
        OrwvValue *object = storage_next_object(&p, end);
        if (!object) { ok = storage_json_finished(p, end); break; }
        char *repository = container_string(object, "Repository");
        char *tag = container_string(object, "Tag");
        char *digest = container_string(object, "ID");
        if (!digest) digest = container_string(object, "Id");
        ok = repository && tag && digest && *digest;
        if (ok && strcmp(repository, "<none>") && strcmp(tag, "<none>")) {
            StringBuilder reference = {0}; append(&reference, repository); append(&reference, ":"); append(&reference, tag);
            StorageImage *image = win_alloc(sizeof(*image));
            image->reference = reference.data; image->digest = digest; digest = NULL;
            image->protected = !strcmp(image->reference, "outershell/support:latest") ||
                (definitions.data && (strstr(definitions.data, image->reference) || strstr(definitions.data, image->digest) || strchr(definitions.data, '$') || strstr(definitions.data, "@sha256:")));
            image->next = *images; *images = image;
        }
        free(repository); free(tag); free(digest); orwv_free(object);
    }
    const char *list_containers[] = {runtime == RUNTIME_DOCKER ? "ps" : "list", "--all", "--no-trunc", "--format", runtime == RUNTIME_DOCKER ? "{{json .}}" : "json", NULL};
    ok = ok && capture_runtime(w, list_containers, &containers, runtime);
    p = (const unsigned char *)(containers.data ? containers.data : ""); end = p + containers.length;
    while (ok) {
        StringBuilder inspection = {0};
        OrwvValue *object = storage_next_object(&p, end);
        if (!object) { ok = storage_json_finished(p, end); break; }
        char *id = container_string(object, "ID");
        const char *inspect[] = {"inspect", id, NULL};
        ok = id && *id && capture_runtime(w, inspect, &inspection, runtime);
        if (ok) {
            const unsigned char *q = (const unsigned char *)(inspection.data ? inspection.data : ""), *limit = q + inspection.length;
            OrwvValue *config = storage_next_object(&q, limit);
            char *image = container_string(config, "Image");
            ok = image && *image;
            for (StorageImage *item = *images; ok && item; item = item->next) {
                if (!strcmp(item->digest, image) || !strcmp(item->reference, image) ||
                    (!strncmp(image, "sha256:", 7) && !strcmp(item->digest, image + 7))) item->protected = true;
            }
            free(image); orwv_free(config);
        }
        free(id); orwv_free(object); free(inspection.data);
    }
    for (StorageImage *item = *images; item; item = item->next)
        for (StorageImage *other = *images; other; other = other->next)
            if (other->protected && !strcmp(other->digest, item->digest)) item->protected = true;
    free(listing.data); free(containers.data); free(definitions.data);
    if (!ok) { storage_images_free(*images); *images = NULL; }
    return ok;
}

static bool storage_candidate(StorageImage *images, const char *reference) {
    for (; images; images = images->next)
        if (!strcmp(images->reference, reference)) return !images->protected && storage_owned_reference(reference);
    return false;
}

static bool storage_remove_container_image(Distribution *d) {
    StorageImage *images = NULL;
    if (!storage_inventory(d->owner, d->container, d->id, &images)) return false;
    char reference[100]; snprintf(reference, sizeof(reference), "outershell/managed-%s:latest", d->id);
    bool remove = storage_candidate(images, reference);
    storage_images_free(images);
    if (!remove) return true;
    StringBuilder output = {0};
    const char *args[] = {"image", d->container == RUNTIME_DOCKER ? "rm" : "delete", reference, NULL};
    bool ok = capture_runtime(d->owner, args, &output, d->container);
    if (!ok && output.data) fprintf(stderr, "Image deletion failed: %s\n", output.data);
    free(output.data); return ok;
}

static bool storage_request(Wsl *w, const OrwvValue *request, const char *operation, OrwvValue *result) {
    char *provider = container_string(request, "runtimeProviderID");
    ContainerRuntime runtime = provider && !strcmp(provider, "docker") ? RUNTIME_DOCKER : RUNTIME_WSLC;
    bool ok = provider && (!strcmp(provider, "docker") || !strcmp(provider, "wsl.container"));
    free(provider);
    StorageImage *images = NULL;
    if (!ok || !storage_inventory(w, runtime, NULL, &images)) return false;
    OrwvValue *deleted = orwv_array(), *failures = orwv_array();
    if (!strcmp(operation, "cleanContainerBuildCache")) {
        const char *prune[] = {"builder", "prune", "--force", "--filter", "until=168h", "--keep-storage", "10GB", NULL};
        StringBuilder output = {0};
        ok = runtime == RUNTIME_DOCKER && capture_runtime(w, prune, &output, runtime);
        free(output.data);
    } else if (!strcmp(operation, "cleanContainerStorage")) {
        const OrwvValue *selected = orwv_dictionary_get(request, "images");
        ContainerArguments references = {0};
        ok = selected && selected->type == ORWV_ARRAY;
        for (size_t i = 0; ok && i < orwv_count(selected); i++) {
            char *reference = orwv_copy_string(orwv_array_at(selected, i));
            ok = reference && storage_candidate(images, reference) && container_argument(&references, reference);
            free(reference);
        }
        for (size_t i = 0; ok && i < references.count; i++) {
            const char *reference = references.values[i];
            bool duplicate = false;
            for (size_t j = 0; j < i; j++) if (!strcmp(references.values[j], reference)) duplicate = true;
            if (duplicate) continue;
            storage_images_free(images); images = NULL;
            bool removed = storage_inventory(w, runtime, NULL, &images) && storage_candidate(images, reference);
            const char *remove[] = {"image", runtime == RUNTIME_DOCKER ? "rm" : "delete", reference, NULL};
            StringBuilder output = {0};
            removed = removed && capture_runtime(w, remove, &output, runtime);
            if (removed) orwv_array_append(deleted, container_text_n(reference, strlen(reference)));
            else {
                StringBuilder message = {0}; append(&message, reference); append(&message, ": image is now in use or deletion failed. Refresh storage and retry.");
                orwv_array_append(failures, container_text_n(message.data, message.length)); free(message.data);
            }
            free(output.data);
        }
        container_arguments_free(&references);
    }
    storage_images_free(images); images = NULL;
    ok = ok && storage_inventory(w, runtime, NULL, &images);
    if (ok) {
        OrwvValue *storage = orwv_dictionary(), *candidates = orwv_array();
        for (StorageImage *image = images; image; image = image->next) if (storage_candidate(images, image->reference)) {
            OrwvValue *candidate = orwv_dictionary();
            container_set_text(candidate, "reference", image->reference);
            orwv_array_append(candidates, candidate);
        }
        container_set(storage, "images", candidates);
        container_set(storage, "deleted", deleted);
        container_set(storage, "failures", failures);
        container_set_flag(storage, "supportsBuildCacheCleanup", runtime == RUNTIME_DOCKER);
        container_set(result, "storage", storage);
    } else {
        orwv_free(deleted); orwv_free(failures);
    }
    storage_images_free(images); return ok;
}
