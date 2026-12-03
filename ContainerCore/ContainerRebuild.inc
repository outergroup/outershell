// Building a container's image and replacing its runtime container. A rebuild
// keeps the previous container until the replacement has started, and leaves
// the replacement stopped only when the previous one was stopped.

typedef struct {
    // Why the operation failed, or NULL.
    const char *error;
    // Storage for an error that was put together for this failure.
    StringBuilder message;
    // The runtime's identifier for the new container.
    char runtime_id[65];
    bool running;
    // Whether the new container replaced the previous one.
    bool replaced;
} ContainerResult;

static void container_result_free(ContainerResult *result) {
    free(result->message.data);
    *result = (ContainerResult){0};
}

static char *container_read_text(const ContainerHost *host, const char *path) {
    StringBuilder data = {0};
    if (path && host->read_file(host->context, path, CONTAINER_FILE_LIMIT, &data) &&
        (data.data || sb_append(&data, "")) && !memchr(data.data, 0, data.length))
        return data.data;
    free(data.data);
    return NULL;
}

static bool container_write_text(const ContainerHost *host, const char *directory, const char *name, const char *text,
                                 size_t length) {
    char *path = container_join(host, directory, name);
    bool ok = path && host->write_file(host->context, path, text, length);
    free(path);
    return ok;
}

// Builds a container's image from its build context, into subject->image. Builds
// also copy the installed apps' container helpers into the image, in a final
// layer, when the platform provides them. The build's output goes to build.log.
static bool container_build(const ContainerHost *host, const ContainerSubject *subject, const char *dockerfile,
                            StringBuilder *output) {
    char *helpers = container_join(host, subject->directory, "Helpers");
    char *derived = container_join(host, subject->directory, "Dockerfile.outershell");
    StringBuilder text = {0}, source = {0}, substitute = {0};
    bool built_support = false, ok = helpers && derived;
    if (ok && strstr(dockerfile, container_support_image) && !container_ensure_support(host, &built_support, output)) {
        sb_append(output, "Could not prepare the Outer Shell support image from the installed container bootstrap.\n");
        ok = false;
    }
    char *staged = ok && host->stage_build_context ? host->stage_build_context(host->context, subject, output) : NULL;
    const char *context = host->stage_build_context ? staged : subject->build_context;
    ok = ok && context;
    bool baked = ok && host->prepare_helpers && host->prepare_helpers(host->context, helpers);
    ok = ok && sb_append(&text, dockerfile) &&
         (!baked || (sb_append(&text, "\nCOPY --from=outershell-helpers / /usr/local/lib/outershell/helpers/\n") &&
                     sb_append(&source, "outershell-helpers=") && sb_append(&source, helpers))) &&
         host->write_file(host->context, derived, text.data, text.length);
    ContainerArguments args = {0};
    char label[256];
    snprintf(label, sizeof(label), "%s", host->build_label ? host->build_label : "");
    ok = ok && container_argument(&args, "build") && (!host->build_label || container_argument_pair(&args, "--label", label)) &&
         container_argument_pair(&args, "--progress", "plain") && container_argument_pair(&args, "--tag", subject->image) &&
         container_argument_pair(&args, "--file", derived) &&
         (!baked || container_argument_pair(&args, "--build-context", source.data)) &&
         (!strcmp(container_support_tag(host), container_support_image) ||
          (sb_append(&substitute, container_support_image) && sb_append(&substitute, "=docker-image://") &&
           sb_append(&substitute, container_support_tag(host)) &&
           container_argument_pair(&args, "--build-context", substitute.data))) &&
         container_argument(&args, context) &&
         container_run(host, (const char *const *)args.values, output);
    if (output->data) container_write_text(host, subject->directory, "build.log", output->data, output->length);
    container_arguments_free(&args);
    free(staged);
    free(helpers); free(derived); free(text.data); free(source.data); free(substitute.data);
    return ok;
}

// Brings a Dockerfile up to date and adds the lines that start Outer Shell's
// support, saving it if it changed. Returns the Dockerfile, or NULL and an error.
static char *container_prepared_dockerfile(const ContainerHost *host, const ContainerSubject *subject,
                                           const char *dockerfile, ContainerResult *result) {
    char *upgraded = container_upgraded_dockerfile(dockerfile);
    char *completed = upgraded ? container_completed_dockerfile(upgraded, subject->external_build_context, &result->message) : NULL;
    free(upgraded);
    if (!completed) {
        result->error = result->message.data ? result->message.data : "Outer Shell ran out of memory.";
        return NULL;
    }
    char *path = container_join(host, subject->build_context, "Dockerfile");
    if (strcmp(completed, dockerfile) && !(path && host->write_file(host->context, path, completed, strlen(completed)))) {
        result->error = "Could not update the Dockerfile to use the Outer Shell support image.";
        free(completed);
        completed = NULL;
    }
    free(path);
    return completed;
}

static bool container_command(const ContainerHost *host, const char *verb, const char *option, const char *target) {
    const char *with_option[] = {verb, option, target, NULL}, *plain[] = {verb, target, NULL};
    return container_run(host, option ? with_option : plain, NULL);
}

// Builds the image and brings the container's image volumes up to date.
// Returns false and sets result->error if either fails.
static bool container_build_image(const ContainerHost *host, const ContainerSubject *subject, const char *dockerfile,
                                  bool replacing, ContainerResult *result) {
    StringBuilder output = {0};
    result->error = replacing ? "The image build failed. The existing container was retained. See the container runtime log."
                              : "Could not build the container. Check the container build log.";
    bool ok = container_build(host, subject, dockerfile, &output);
    free(output.data);
    const char *volumes_error = ok ? container_reconcile_image_volumes(host, subject->id, subject->image) : NULL;
    if (volumes_error) {
        result->error = volumes_error;
        ok = false;
    }
    return ok;
}

// Creates a container from the built image under a name, into
// result->runtime_id. Returns false and sets result->error if it fails.
static bool container_create_named(const ContainerHost *host, const ContainerSubject *subject, const char *name,
                                   bool replacing, ContainerResult *result) {
    StringBuilder output = {0};
    ContainerArguments args = {0};
    OrwvValue *configuration = container_load_configuration(host, subject->id);
    result->error = replacing ? "Could not create the replacement container. The existing container was retained."
                              : "The container runtime could not create the container. Check the image name and the Outer Shell log.";
    bool ok = configuration && container_create_arguments(host, subject, name, configuration, &args) &&
              container_run(host, (const char *const *)args.values, &output) &&
              container_created_identifier(&output, name, result->runtime_id);
    orwv_free(configuration);
    container_arguments_free(&args);
    free(output.data);
    return ok;
}

// Starts a container, and checks that it runs if the platform can tell. On
// failure, sets result->error to failure, followed by what the container printed.
static bool container_start_checked(const ContainerHost *host, const char *runtime_id, const char *failure,
                                    ContainerResult *result) {
    StringBuilder detail = {0};
    bool ok = container_command(host, "start", NULL, runtime_id) &&
              (!host->check_started || host->check_started(host->context, runtime_id, &detail));
    result->error = failure;
    if (!ok && detail.length) {
        result->message.length = 0;
        if (sb_append(&result->message, failure) && sb_append(&result->message, "\n") &&
            sb_append_n(&result->message, detail.data, detail.length))
            result->error = result->message.data;
    }
    free(detail.data);
    return ok;
}

// The name of the runtime container of a container that Outer Shell owns. It
// stays the same across rebuilds, so `docker exec outershell-container-ID` works.
static void container_runtime_name(const char *id, char name[100]) {
    snprintf(name, 100, "outershell-container-%s", id);
}

static bool container_rename(const ContainerHost *host, const char *from, const char *to) {
    const char *arguments[] = {"rename", from, to, NULL};
    return container_run(host, arguments, NULL);
}

// Rebuilds the image of a container that Outer Shell owns and replaces its
// runtime container, the way Docker Compose recreates a service: the image is
// built while the container keeps running, the container is renamed aside, the
// replacement is created under the container's name and started, and the
// previous container is removed. If the replacement can't be created or
// started, the previous container gets its name back and runs again if it ran.
// A runtime that can't rename removes the previous container before creating
// the replacement under the same name; if that fails, the container has no
// runtime container until the next rebuild, and its data is kept. A container
// with no runtime container is started.
static bool container_rebuild(const ContainerHost *host, const ContainerSubject *subject, ContainerResult *result) {
    char *path = container_join(host, subject->build_context, "Dockerfile");
    char *dockerfile = container_read_text(host, path);
    OrwvValue *configuration = container_load_configuration(host, subject->id);
    const char *invalid = container_configuration_error(host, configuration);
    char *prepared = NULL;
    result->error = invalid ? invalid : "The container configuration is invalid.";
    if (dockerfile && *dockerfile && !invalid) prepared = container_prepared_dockerfile(host, subject, dockerfile, result);
    char name[100], aside[160];
    container_runtime_name(subject->id, name);
    snprintf(aside, sizeof(aside), "%s-replaced-%llu", name, (unsigned long long)host->milliseconds(host->context));
    const bool previous = *subject->runtime_id, same_name = previous && !strcmp(subject->runtime_id, name);
    const bool start = subject->running || !previous;
    const char *previous_name = subject->runtime_id;
    bool ok = prepared && container_build_image(host, subject, prepared, true, result);
    bool renamed = false, removed = false, stopped = false, created = false;
    if (ok && same_name && host->supports_rename) {
        result->error = "Could not rename the existing container for replacement.";
        ok = renamed = container_rename(host, name, aside);
        if (renamed) previous_name = aside;
    } else if (ok && same_name) {
        if (subject->running) {
            result->error = "Could not stop the existing container for replacement.";
            ok = stopped = container_command(host, "stop", NULL, name);
        }
        if (ok) result->error = "Could not remove the existing container for replacement.";
        ok = ok && (removed = container_command(host, host->remove_verb, "--force", name));
    }
    ok = ok && (created = container_create_named(host, subject, name, true, result));
    if (ok && subject->running && !removed) {
        result->error = "Could not stop the existing container for replacement.";
        ok = stopped = container_command(host, "stop", NULL, previous_name);
    }
    if (ok && start) {
        ok = container_start_checked(host, result->runtime_id,
                                     removed ? "The replacement container could not start."
                                             : "The replacement container could not start. The previous container was retained.",
                                     result);
    }
    if (ok) {
        result->error = "The replacement container could not be registered. The previous container was retained.";
        ok = host->register_replacement(host->context, subject->id, name);
    }
    if (ok) {
        if (previous && !removed && !container_command(host, host->remove_verb, "--force", previous_name)) {
            StringBuilder message = {0};
            sb_append(&message, "Could not remove replaced container ");
            sb_append(&message, previous_name);
            container_log(host, message.data ? message.data : "Could not remove a replaced container");
            free(message.data);
        }
        result->running = start;
        result->replaced = true;
        orwv_free(configuration);
        configuration = container_load_configuration(host, subject->id);
        result->error = container_mark_realized(host, configuration, prepared, subject)
                            ? NULL : "The container was rebuilt, but its saved build state could not be updated.";
    } else {
        if (created) container_command(host, host->remove_verb, "--force", result->runtime_id);
        if (renamed && !container_rename(host, aside, name))
            result->error = "The replacement failed, and the previous container could not get its name back. Its data was retained.";
        else if (stopped && !container_command(host, "start", NULL, renamed ? name : previous_name))
            result->error = "The replacement failed, and the previous container could not restart. Its data was retained.";
        result->replaced = removed;
        result->runtime_id[0] = 0;
    }
    free(path); free(dockerfile); free(prepared);
    orwv_free(configuration);
    return result->error == NULL;
}

// Moves a container that Outer Shell owns from the runtime previous to host's: it
// builds the image with host, stops the previous container, moves the data of
// the persistent data items that the image declares, then creates and starts the
// replacement with host, and stops it again if the previous one was stopped.
// The previous container and its volumes are removed only once the replacement
// is registered; on failure the previous container is restarted if it ran.
static bool container_change_runtime(const ContainerHost *host, const ContainerHost *previous, const ContainerSubject *subject,
                                     ContainerResult *result) {
    char *path = container_join(host, subject->build_context, "Dockerfile");
    char *dockerfile = container_read_text(host, path);
    OrwvValue *configuration = container_load_configuration(host, subject->id);
    const char *invalid = container_configuration_error(host, configuration);
    char *prepared = NULL;
    result->error = invalid ? invalid : "The container configuration is invalid.";
    if (dockerfile && *dockerfile && !invalid) prepared = container_prepared_dockerfile(host, subject, dockerfile, result);
    StringBuilder output = {0};
    bool ok = prepared != NULL;
    if (ok) {
        result->error = "The image build failed. The existing container was retained. See the container runtime log.";
        ok = container_build(host, subject, prepared, &output);
    }
    const char *volumes_error = ok ? container_reconcile_image_volumes(host, subject->id, subject->image) : NULL;
    if (volumes_error) {
        result->error = volumes_error;
        ok = false;
    }
    bool stopped = false, created = false;
    if (ok && subject->running) {
        result->error = "Could not stop the existing container to move its data.";
        ok = stopped = container_command(previous, "stop", NULL, subject->runtime_id);
    }
    orwv_free(configuration);
    configuration = ok ? container_load_configuration(host, subject->id) : NULL;
    const OrwvValue *items = orwv_dictionary_get(configuration, "persistentData");
    char *archives = container_join(host, subject->directory, "Volume Archives");
    bool *moved = calloc(orwv_count(items) + 1, sizeof(*moved));
    ok = ok && archives && moved;
    for (size_t i = 0; ok && i < orwv_count(items); i++) {
        const OrwvValue *entry = orwv_array_at(items, i);
        char *item = container_string(entry, "id");
        container_lowercase(item);
        char *legacy = container_legacy_persistent_folder(host, subject->directory, item);
        char *name = container_volume_name(subject->id, item);
        if (item && name && container_declared(entry) && !container_exists(host, legacy)) {
            result->error = "Could not move the container's persistent data.";
            const char *inspect[] = {"volume", "inspect", name, NULL}, *remove[] = {"volume", host->remove_verb, name, NULL};
            ok = container_volume_transfer(previous, subject->id, subject->directory, item, archives, false) &&
                 (!container_run(host, inspect, NULL) || container_run(host, remove, NULL));
            moved[i] = true;
        }
        free(item); free(legacy); free(name);
    }
    char name[100];
    container_runtime_name(subject->id, name);
    ContainerArguments args = {0};
    output.length = 0;
    if (ok) {
        result->error = "The new container runtime could not create the container. The existing container was retained.";
        ok = created = container_create_arguments(host, subject, name, configuration, &args) &&
                       container_run(host, (const char *const *)args.values, &output) &&
                       container_created_identifier(&output, name, result->runtime_id);
    }
    if (ok) ok = container_start_checked(host, result->runtime_id, "The converted container did not start. The existing "
                                         "container was retained.", result);
    if (ok && !subject->running) {
        result->error = "Could not restore the container's stopped state.";
        ok = container_command(host, "stop", NULL, result->runtime_id);
    }
    if (ok) {
        result->error = "The converted container could not be registered. The existing container was retained.";
        ok = host->register_replacement(host->context, subject->id, name);
    }
    if (ok) {
        if (*subject->runtime_id && !container_command(previous, previous->remove_verb, "--force", subject->runtime_id))
            container_log(host, "Could not remove the container from its previous runtime.");
        result->running = subject->running;
        result->replaced = true;
        result->error = container_mark_realized(host, configuration, prepared, subject)
                            ? NULL : "The container was converted, but its saved build state could not be updated.";
    } else {
        if (created) container_command(host, host->remove_verb, "--force", result->runtime_id);
        if (stopped && !container_command(previous, "start", NULL, subject->runtime_id))
            result->error = "The conversion failed, and the previous container could not restart. Its data was retained.";
        result->runtime_id[0] = 0;
    }
    // The previous runtime's volumes go once its container is gone; the new
    // runtime's go when the move failed.
    for (size_t i = 0; i < orwv_count(items); i++) {
        if (!moved || !moved[i]) continue;
        char *item = container_string(orwv_array_at(items, i), "id");
        container_lowercase(item);
        char *volume = container_volume_name(subject->id, item), *archive = container_volume_archive(host, subject->directory, item);
        const char *remove_previous[] = {"volume", previous->remove_verb, volume, NULL};
        const char *remove_new[] = {"volume", host->remove_verb, volume, NULL};
        if (ok) container_run(previous, remove_previous, NULL);
        else container_run(host, remove_new, NULL);
        if (archive && container_exists(host, archive)) host->remove_file(host->context, archive);
        free(item); free(volume); free(archive);
    }
    container_arguments_free(&args);
    free(moved); free(archives); free(output.data);
    free(path); free(dockerfile); free(prepared);
    orwv_free(configuration);
    return result->error == NULL;
}
