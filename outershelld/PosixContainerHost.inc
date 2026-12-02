// The container runtimes of this server user, as the container core's host on
// Linux and macOS: running commands, finding and checking the runtimes,
// container records, and the state that requests share.

static const char posix_state_key[] = "containers/state";
static const char posix_managed_label[] = "org.outershell.managed=true";
enum {
    POSIX_DEFAULT_CPUS = 4,
    POSIX_DEFAULT_MEMORY_IN_MB = 8192,
    POSIX_MINIMUM_MEMORY_IN_MB = 128,
    POSIX_OUTPUT_LIMIT = 64 * 1024 * 1024,
    POSIX_LOG_LIMIT = 1024 * 1024,
};

static pthread_mutex_t g_posix_state_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_posix_storage_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_posix_readiness_mutex = PTHREAD_MUTEX_INITIALIZER;

// Starts a thread for container work. The container core's operations nest
// deeply, so the thread gets a stack of a known size rather than the C
// library's default, which is 128 KiB on musl.
static int posix_start_thread(pthread_t *thread, void *(*function)(void *), void *argument) {
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) != 0) return pthread_create(thread, NULL, function, argument);
    pthread_attr_setstacksize(&attributes, 4u * 1024u * 1024u);
    int result = pthread_create(thread, &attributes, function, argument);
    pthread_attr_destroy(&attributes);
    return result;
}

static int64_t posix_now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static uint64_t posix_wall_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
}

static char *posix_join(const char *directory, const char *name) {
    StringBuilder path = {0};
    bool slash = directory[0] && directory[strlen(directory) - 1] == '/';
    bool ok = sb_append(&path, directory) && (slash || sb_append(&path, "/")) && sb_append(&path, name);
    if (ok) return path.data;
    free(path.data);
    return NULL;
}

static char *posix_copy(const char *text) {
    return text ? container_copy_text(text) : NULL;
}

// $OUTERSHELL_HOME, or ~/.local/state/outershell on Linux and
// ~/Library/Application Support/outershell on macOS.
static void posix_home(char path[PATH_MAX]) {
#ifdef __APPLE__
    default_user_outershell_root(path, PATH_MAX);
    return;
#endif
    const char *configured = getenv("OUTERSHELL_HOME");
    if (configured && configured[0]) {
        expand_tilde_path(configured, path, PATH_MAX);
        return;
    }
    const char *home = getenv("HOME");
    struct passwd *entry = home && home[0] ? NULL : getpwuid(getuid());
    snprintf(path, PATH_MAX, "%s/.local/state/outershell", home && home[0] ? home : entry ? entry->pw_dir : "/tmp");
}

// The folder of containers' own folders: $OUTERSHELL_HOME/containers, or on
// macOS, ~/Library/Application Support/Outer Shell/Containers.
static char *posix_root(void) {
    char home[PATH_MAX];
    posix_home(home);
    char *root = posix_join(home, "containers");
#ifdef __APPLE__
    const char *configured = getenv("OUTERSHELL_HOME");
    if (!configured || !configured[0]) {
        free(root);
        snprintf(home, sizeof(home), "%s/Library/Application Support/Outer Shell", home_directory());
        root = mkdir_p(home) ? posix_join(home, "Containers") : NULL;
    }
#endif
    if (root && !mkdir_p(root)) { free(root); return NULL; }
    if (root) chmod(root, 0700);
    return root;
}

static char *posix_container_directory(const char *id) {
    char *root = posix_root();
    char *directory = root ? posix_join(root, id) : NULL;
    free(root);
    return directory;
}

#ifndef __APPLE__
static void posix_runtime_directory_path(char path[PATH_MAX]) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0]) snprintf(path, PATH_MAX, "%s", runtime);
    else snprintf(path, PATH_MAX, "/run/user/%ld", (long)getuid());
}
#endif

// The build context of the outershell/support image, installed next to
// outershelld, or in the resources of the app that runs it.
static char *posix_support_resources(void) {
    char executable[PATH_MAX];
    if (!current_executable_path(executable, sizeof(executable))) return NULL;
    char *slash = strrchr(executable, '/');
    if (!slash) return NULL;
    *slash = 0;
    char *beside = posix_join(executable, "container-bootstrap");
#ifdef __APPLE__
    struct stat status;
    if (beside && stat(beside, &status) == 0) return beside;
    free(beside);
    StringBuilder resources = {0};
    sb_append(&resources, executable);
    sb_append(&resources, "/../Resources/container-bootstrap");
    return resources.data;
#else
    return beside;
#endif
}

static bool posix_is_directory(const char *path) {
    struct stat status;
    return path && stat(path, &status) == 0 && S_ISDIR(status.st_mode);
}

static bool posix_exists(const char *path) {
    struct stat status;
    return path && lstat(path, &status) == 0;
}

static bool posix_is_real_directory(const char *path) {
    struct stat status;
    return path && lstat(path, &status) == 0 && S_ISDIR(status.st_mode);
}

static bool posix_is_real_file(const char *path) {
    struct stat status;
    return path && lstat(path, &status) == 0 && S_ISREG(status.st_mode);
}

static bool posix_remove_tree(const char *path, unsigned depth) {
    struct stat status;
    if (lstat(path, &status) != 0) return errno == ENOENT;
    if (!S_ISDIR(status.st_mode)) return unlink(path) == 0;
    if (depth > 64) return false;
    DIR *directory = opendir(path);
    bool ok = directory != NULL;
    for (struct dirent *entry; ok && (entry = readdir(directory));) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char *child = posix_join(path, entry->d_name);
        ok = child && posix_remove_tree(child, depth + 1);
        free(child);
    }
    if (directory) closedir(directory);
    return ok && rmdir(path) == 0;
}

static bool posix_read_regular(const char *path, size_t limit, StringBuilder *data) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat status;
    bool ok = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && (size_t)status.st_size <= limit;
    enum { POSIX_READ_CHUNK = 65536 };
    char *buffer = ok ? malloc(POSIX_READ_CHUNK) : NULL;
    ok = ok && buffer;
    while (ok) {
        ssize_t count = read(fd, buffer, POSIX_READ_CHUNK);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) ok = false;
        else if (count == 0) break;
        else ok = data->length + (size_t)count <= limit && sb_append_n(data, buffer, (size_t)count);
    }
    free(buffer);
    close(fd);
    if (ok && !data->data) ok = sb_append(data, "");
    return ok;
}

// Replaces a file atomically, with the given mode.
static bool posix_write_file(const char *path, const void *data, size_t length, mode_t mode) {
    char temporary[PATH_MAX];
    const char *slash = strrchr(path, '/');
    if (!slash || snprintf(temporary, sizeof(temporary), "%.*s/.%s.XXXXXX", (int)(slash - path), path, slash + 1) >=
                      (int)sizeof(temporary)) return false;
    int fd = mkstemp(temporary);
    if (fd < 0) return false;
    const unsigned char *bytes = data;
    bool ok = fchmod(fd, mode) == 0;
    while (ok && length) {
        ssize_t count = write(fd, bytes, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) ok = false;
        else { bytes += count; length -= (size_t)count; }
    }
    if (close(fd) != 0) ok = false;
    if (ok && rename(temporary, path) != 0) ok = false;
    if (!ok) unlink(temporary);
    return ok;
}

// Copies a file or folder. Links are copied as links; other special files are refused.
static bool posix_copy_tree(const char *source, const char *destination, unsigned depth, ContainerError *error) {
    struct stat status;
    if (depth > 64 || lstat(source, &status) != 0) return container_fail(error, "Could not read %s.", source);
    if (S_ISLNK(status.st_mode)) {
        char target[PATH_MAX];
        ssize_t length = readlink(source, target, sizeof(target) - 1);
        if (length < 0) return container_fail(error, "Could not read the link %s.", source);
        target[length] = 0;
        return symlink(target, destination) == 0 || container_fail(error, "Could not copy the link %s.", source);
    }
    if (S_ISREG(status.st_mode)) {
        StringBuilder data = {0};
        bool ok = posix_read_regular(source, (size_t)status.st_size + 1, &data) &&
                  posix_write_file(destination, data.data, data.length, status.st_mode & 0777);
        free(data.data);
        return ok || container_fail(error, "Could not copy %s.", source);
    }
    if (!S_ISDIR(status.st_mode)) {
        const char *name = strrchr(source, '/');
        return container_fail(error, "The container definition contains a special file: %s", name ? name + 1 : source);
    }
    if (mkdir(destination, 0700) != 0 && errno != EEXIST) return container_fail(error, "Could not create %s.", destination);
    DIR *directory = opendir(source);
    bool ok = directory != NULL || container_fail(error, "Could not read %s.", source);
    for (struct dirent *entry; ok && directory && (entry = readdir(directory));) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char *from = posix_join(source, entry->d_name), *to = posix_join(destination, entry->d_name);
        ok = from && to && posix_copy_tree(from, to, depth + 1, error);
        free(from); free(to);
    }
    if (directory) closedir(directory);
    if (ok) chmod(destination, status.st_mode & 0777);
    return ok;
}

static int posix_compare_names(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

// The names in a folder, sorted, or NULL.
static char **posix_list_directory(const char *path, size_t *count) {
    *count = 0;
    DIR *directory = opendir(path);
    if (!directory) return NULL;
    char **names = NULL;
    size_t capacity = 0;
    for (struct dirent *entry; (entry = readdir(directory));) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (*count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            char **grown = realloc(names, capacity * sizeof(*names));
            if (!grown) break;
            names = grown;
        }
        char *name = posix_copy(entry->d_name);
        if (name) names[(*count)++] = name;
    }
    closedir(directory);
    if (names) qsort(names, *count, sizeof(*names), posix_compare_names);
    return names;
}

static void posix_names_free(char **names, size_t count) {
    for (size_t i = 0; i < count; i++) free(names[i]);
    free(names);
}

// Descriptors that programs started later do not inherit. macOS has no pipe2 or
// accept4, so there the flags are set after; programs are started with
// POSIX_SPAWN_CLOEXEC_DEFAULT, which closes any descriptor that slips through.
static bool posix_descriptor_flags(int fd, bool nonblocking) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && (!nonblocking || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) == 0);
}

static bool posix_pipe(int fds[2], bool nonblocking) {
#ifdef __APPLE__
    if (pipe(fds) != 0) return false;
    if (posix_descriptor_flags(fds[0], nonblocking) && posix_descriptor_flags(fds[1], nonblocking)) return true;
    close(fds[0]);
    close(fds[1]);
    fds[0] = fds[1] = -1;
    return false;
#else
    return pipe2(fds, O_CLOEXEC | (nonblocking ? O_NONBLOCK : 0)) == 0;
#endif
}

static int posix_socket(bool nonblocking) {
#ifdef __APPLE__
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && !posix_descriptor_flags(fd, nonblocking)) { close(fd); fd = -1; }
    return fd;
#else
    return socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0), 0);
#endif
}

static int posix_accept(int listener) {
#ifdef __APPLE__
    int fd = accept(listener, NULL, NULL);
    if (fd >= 0 && !posix_descriptor_flags(fd, true)) { close(fd); fd = -1; }
    return fd;
#else
    return accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
#endif
}

// Starts a program with the given file actions. On macOS it inherits only the
// descriptors that the actions give it.
static int posix_start(pid_t *child, const char *path, const posix_spawn_file_actions_t *actions, char *const arguments[],
                       char *const environment[]) {
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
#ifdef __APPLE__
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
    int result = posix_spawnp(child, path, actions, &attributes, arguments, environment);
    posix_spawnattr_destroy(&attributes);
    return result;
}

// Process output, and how the process ended.
typedef struct {
    StringBuilder out, err;
    int status;
    bool timed_out;
} PosixProcess;

static void posix_process_free(PosixProcess *process) {
    free(process->out.data);
    free(process->err.data);
    *process = (PosixProcess){0};
}

typedef void (*PosixOutputCallback)(void *context, const StringBuilder *output);

// Runs a program without a shell. Standard error is collected separately unless
// merge is set. A zero timeout waits for as long as the program runs.
static bool posix_spawn_process(char *const arguments[], char *const environment[], int timeout_ms, bool merge,
                        PosixOutputCallback callback, void *callback_context, PosixProcess *process) {
    *process = (PosixProcess){.status = -1};
    int out[2] = {-1, -1}, err[2] = {-1, -1};
    if (!posix_pipe(out, false) || (!merge && !posix_pipe(err, false))) {
        if (out[0] >= 0) { close(out[0]); close(out[1]); }
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, merge ? out[1] : err[1], STDERR_FILENO);
    pid_t child = -1;
    int spawn_error = posix_start(&child, arguments[0], &actions, arguments, environment ? environment : environ);
    posix_spawn_file_actions_destroy(&actions);
    close(out[1]);
    if (!merge) close(err[1]);
    if (spawn_error) {
        close(out[0]);
        if (!merge) close(err[0]);
        return false;
    }
    int64_t deadline = timeout_ms > 0 ? posix_now_ms() + timeout_ms : 0;
    struct pollfd descriptors[2] = {{.fd = out[0], .events = POLLIN}, {.fd = merge ? -1 : err[0], .events = POLLIN}};
    bool ok = true;
    while (descriptors[0].fd >= 0 || descriptors[1].fd >= 0) {
        int wait = deadline ? (int)(deadline - posix_now_ms()) : -1;
        if (deadline && wait <= 0) { process->timed_out = true; break; }
        int ready = poll(descriptors, 2, wait);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) { ok = false; break; }
        for (int i = 0; ok && i < 2; i++) {
            if (descriptors[i].fd < 0 || !(descriptors[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buffer[65536];
            ssize_t count = read(descriptors[i].fd, buffer, sizeof(buffer));
            if (count < 0 && errno == EINTR) continue;
            StringBuilder *target = i ? &process->err : &process->out;
            if (count <= 0) {
                close(descriptors[i].fd);
                descriptors[i].fd = -1;
            } else if (target->length + (size_t)count > POSIX_OUTPUT_LIMIT || !sb_append_n(target, buffer, (size_t)count)) {
                ok = false;
            } else if (!i && callback) {
                callback(callback_context, target);
            }
        }
        if (!ok) break;
    }
    for (int i = 0; i < 2; i++) if (descriptors[i].fd >= 0) close(descriptors[i].fd);
    if (process->timed_out || !ok) kill(child, SIGKILL);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    process->status = !process->timed_out && ok && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (!process->out.data) sb_append(&process->out, "");
    if (!process->err.data) sb_append(&process->err, "");
    return true;
}

// A container runtime's command-line tool. Linux has Docker; macOS has Apple
// container and Docker.
typedef struct {
    const char *id, *name, *program, *remove_verb, *kind, *setup_url;
    bool apple;
} PosixRuntime;

#ifdef __APPLE__
static const PosixRuntime posix_docker = {"docker", "Docker", "docker", "rm", "docker",
                                          "https://docs.docker.com/desktop/setup/install/mac-install/", false};
static const PosixRuntime posix_apple = {"apple.container", "Apple container", "container", "delete", "appleContainer",
                                         "https://github.com/apple/container#readme", true};
static const PosixRuntime *const posix_runtimes[] = {&posix_apple, &posix_docker};
#else
static const PosixRuntime posix_docker = {"docker", "Docker", "docker", "rm", "docker",
                                          "https://docs.docker.com/engine/security/rootless/", false};
static const PosixRuntime *const posix_runtimes[] = {&posix_docker};
#endif
enum { POSIX_RUNTIME_COUNT = sizeof(posix_runtimes) / sizeof(*posix_runtimes) };

static const PosixRuntime *posix_runtime_named(const char *id) {
    for (size_t i = 0; id && i < POSIX_RUNTIME_COUNT; i++)
        if (!strcmp(posix_runtimes[i]->id, id)) return posix_runtimes[i];
    return NULL;
}

static size_t posix_runtime_index(const PosixRuntime *runtime) {
    for (size_t i = 0; i < POSIX_RUNTIME_COUNT; i++)
        if (posix_runtimes[i] == runtime) return i;
    return 0;
}

// The folders searched for runtime tools: PATH, then, on macOS, where Docker
// Desktop and package managers install them, since the agent's PATH is short.
static void posix_search_path(StringBuilder *search) {
    const char *path = getenv("PATH");
    sb_append(search, path && path[0] ? path : "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin");
#ifdef __APPLE__
    const char *home = getenv("HOME");
    struct passwd *entry = home && home[0] ? NULL : getpwuid(getuid());
    sb_append(search, ":");
    sb_append(search, home && home[0] ? home : entry ? entry->pw_dir : "/var/empty");
    sb_append(search, "/.docker/bin:/usr/local/bin:/opt/homebrew/bin:/Applications/Docker.app/Contents/Resources/bin");
#endif
}

static bool posix_find_program(const char *name, char path[PATH_MAX]) {
    StringBuilder search = {0};
    posix_search_path(&search);
    bool found = false;
    for (const char *p = search.data ? search.data : ""; *p && !found;) {
        size_t length = strcspn(p, ":");
        found = length && snprintf(path, PATH_MAX, "%.*s/%s", (int)length, p, name) < PATH_MAX && access(path, X_OK) == 0 &&
                !posix_is_directory(path);
        p += length + (p[length] == ':');
    }
    free(search.data);
    return found;
}

#ifndef __APPLE__
// OUTER_SHELL_DOCKER_HOST, or this user's rootless Docker socket.
static void posix_docker_host(char host[PATH_MAX + 16]) {
    const char *configured = getenv("OUTER_SHELL_DOCKER_HOST");
    if (configured && configured[0]) {
        snprintf(host, PATH_MAX + 16, "%s", configured);
        return;
    }
    char runtime[PATH_MAX];
    posix_runtime_directory_path(runtime);
    snprintf(host, PATH_MAX + 16, "unix://%.*s/docker.sock", PATH_MAX - 32, runtime);
}
#endif

enum { POSIX_VARIABLE_SIZE = 4 * PATH_MAX + 64 };

// The environment for a runtime tool. On Linux, Docker uses the engine above,
// never a Docker context, and BuildKit, which Docker 18.09 to 22 uses only when
// asked. On macOS, Docker uses the user's own configuration, with the tool's
// folder and Docker Desktop's in PATH for its credential helpers. Free the
// result, but not its strings.
static char **posix_runtime_environment(const PosixRuntime *runtime, const char *program, char variable[POSIX_VARIABLE_SIZE]) {
    size_t count = 0;
    while (environ[count]) count++;
    char **environment = calloc(count + 3, sizeof(*environment));
    if (!environment) return NULL;
    size_t used = 0;
#ifdef __APPLE__
    bool docker = !runtime->apple;
    for (size_t i = 0; i < count; i++)
        if (!docker || strncmp(environ[i], "PATH=", 5)) environment[used++] = environ[i];
    if (docker) {
        char resolved[PATH_MAX], folder[PATH_MAX];
        StringBuilder path = {0}, search = {0};
        sb_append(&path, "PATH=");
        if (realpath(program, resolved)) {
            char *slash = strrchr(resolved, '/');
            if (slash) { *slash = 0; sb_append(&path, resolved); sb_append(&path, ":"); }
        }
        snprintf(folder, sizeof(folder), "%s", program);
        char *slash = strrchr(folder, '/');
        if (slash) { *slash = 0; sb_append(&path, folder); sb_append(&path, ":"); }
        posix_search_path(&search);
        sb_append(&path, search.data ? search.data : "");
        sb_append(&path, ":/usr/bin:/bin:/usr/sbin:/sbin");
        snprintf(variable, POSIX_VARIABLE_SIZE, "%s", path.data ? path.data : "PATH=/usr/bin:/bin");
        environment[used++] = variable;
        free(path.data);
        free(search.data);
    }
#else
    (void)runtime;
    (void)program;
    for (size_t i = 0; i < count; i++)
        if (strncmp(environ[i], "DOCKER_CONTEXT=", 15) && strncmp(environ[i], "DOCKER_HOST=", 12) &&
            strncmp(environ[i], "DOCKER_BUILDKIT=", 16)) environment[used++] = environ[i];
    char host[PATH_MAX + 16];
    posix_docker_host(host);
    snprintf(variable, POSIX_VARIABLE_SIZE, "DOCKER_HOST=%s", host);
    environment[used++] = variable;
    environment[used++] = "DOCKER_BUILDKIT=1";
#endif
    return environment;
}

static bool posix_spawn_runtime(const PosixRuntime *runtime, const char *const *arguments, int timeout_ms, bool merge,
                                PosixOutputCallback callback, void *callback_context, PosixProcess *process) {
    char program[PATH_MAX], variable[POSIX_VARIABLE_SIZE];
    size_t count = 0;
    while (arguments[count]) count++;
    char **argv = calloc(count + 2, sizeof(*argv));
    bool ok = argv && posix_find_program(runtime->program, program);
    char **environment = ok ? posix_runtime_environment(runtime, program, variable) : NULL;
    ok = ok && environment;
    if (ok) {
        argv[0] = program;
        for (size_t i = 0; i < count; i++) argv[i + 1] = (char *)arguments[i];
        ok = posix_spawn_process(argv, environment, timeout_ms, merge, callback, callback_context, process);
    }
    free(argv);
    free(environment);
    if (!ok) *process = (PosixProcess){.status = -1};
    return ok;
}

#ifdef __APPLE__
static pthread_mutex_t g_posix_apple_recovery_mutex = PTHREAD_MUTEX_INITIALIZER;

// Whether Apple container failed because its services are not running.
static bool posix_apple_unavailable(const PosixProcess *process) {
    if (process->status == 0) return false;
    const StringBuilder *texts[] = {&process->err, &process->out};
    for (size_t i = 0; i < 2; i++) {
        const char *text = texts[i]->data ? texts[i]->data : "";
        if (strstr(text, "container system start") || strstr(text, "XPC connection error") || strstr(text, "Connection invalid"))
            return true;
    }
    return false;
}
#endif

// Runs a runtime tool. Apple container starts its services when a command finds
// them stopped, then runs the command again.
static bool posix_run_unchecked(const PosixRuntime *runtime, const char *const *arguments, int timeout_ms, bool merge,
                                PosixOutputCallback callback, void *callback_context, PosixProcess *process) {
    bool ok = posix_spawn_runtime(runtime, arguments, timeout_ms, merge, callback, callback_context, process);
#ifdef __APPLE__
    if (!ok || !runtime->apple || !posix_apple_unavailable(process) || !strcmp(arguments[0], "system")) return ok;
    pthread_mutex_lock(&g_posix_apple_recovery_mutex);
    posix_process_free(process);
    ok = posix_spawn_runtime(runtime, arguments, timeout_ms, merge, callback, callback_context, process);
    if (ok && posix_apple_unavailable(process)) {
        const char *start[] = {"system", "start", "--enable-kernel-install", "--timeout", "30", NULL};
        PosixProcess started = {0};
        bool running = posix_spawn_runtime(runtime, start, 60000, true, NULL, NULL, &started) && started.status == 0;
        if (running) {
            posix_process_free(process);
            ok = posix_spawn_runtime(runtime, arguments, timeout_ms, merge, callback, callback_context, process);
        } else {
            posix_process_free(process);
            *process = started;
            started = (PosixProcess){0};
            if (process->timed_out) {
                sb_append(&process->err, "The container runtime did not finish starting within 60 seconds. Run container system "
                                         "start on this server, then try again.");
                process->timed_out = false;
                process->status = 1;
            }
        }
        posix_process_free(&started);
    }
    pthread_mutex_unlock(&g_posix_apple_recovery_mutex);
#endif
    return ok;
}

typedef struct {
    int64_t checked_ms;
    char status[16];
    char detail[1024];
    int64_t cpus, memory_bytes;
} PosixReadiness;

static PosixReadiness g_posix_readiness[POSIX_RUNTIME_COUNT];

#define POSIX_READY(state, ...) do { snprintf(readiness->status, sizeof(readiness->status), "%s", state); \
    snprintf(readiness->detail, sizeof(readiness->detail), __VA_ARGS__); return; } while (0)

// What a failed probe printed, trimmed to 400 bytes, and whether it says the
// runtime is stopped.
static bool posix_probe_message(PosixProcess *process, char message[401]) {
    const StringBuilder *text = process->err.length ? &process->err : &process->out;
    size_t start = 0, end = text->length;
    while (start < end && isspace((unsigned char)text->data[start])) start++;
    while (end > start && isspace((unsigned char)text->data[end - 1])) end--;
    snprintf(message, 401, "%.*s", (int)(end - start), text->data + start);
    char lower[401];
    for (size_t i = 0; i < sizeof(lower); i++) lower[i] = (char)tolower((unsigned char)message[i]);
    return strstr(lower, "cannot connect") || strstr(lower, "connection refused") || strstr(lower, "is not running") ||
           strstr(lower, "not started") || strstr(lower, "container system start") || strstr(lower, "xpc connection error") ||
           strstr(lower, "connection invalid") || strstr(lower, "no such file");
}

#ifdef __APPLE__
static void posix_host_resources(PosixReadiness *readiness) {
    int cpus = 0;
    int64_t memory = 0;
    size_t size = sizeof(cpus);
    if (sysctlbyname("hw.ncpu", &cpus, &size, NULL, 0) == 0) readiness->cpus = cpus;
    size = sizeof(memory);
    if (sysctlbyname("hw.memsize", &memory, &size, NULL, 0) == 0) readiness->memory_bytes = memory;
}

// Apple container runs on Apple silicon with macOS 26 or later.
static bool posix_apple_supported(void) {
#if defined(__arm64__) || defined(__aarch64__)
    char version[32] = "";
    size_t size = sizeof(version);
    return sysctlbyname("kern.osproductversion", version, &size, NULL, 0) == 0 && atoi(version) >= 26;
#else
    return false;
#endif
}

static void posix_probe_apple(PosixReadiness *readiness) {
    char program[PATH_MAX], message[401];
    posix_host_resources(readiness);
    if (!posix_apple_supported())
        POSIX_READY("unsupported", "Apple container requires Apple Silicon and macOS 26 or later on this server. Use Docker on "
                    "other Macs.");
    if (!posix_find_program("container", program))
        POSIX_READY("notInstalled", "Install Apple container on this server, then choose Check again.");
    const char *status[] = {"system", "status", NULL};
    PosixProcess process = {0};
    if (!posix_spawn_runtime(&posix_apple, status, 3000, false, NULL, NULL, &process))
        POSIX_READY("failed", "Runtime check failed: container could not be started. Choose Check again after fixing the "
                    "runtime on this server.");
    if (process.timed_out) {
        posix_process_free(&process);
        POSIX_READY("failed", "Apple container is not ready. Run container system start on this server, then choose Check "
                    "again. The runtime did not respond within 3 seconds.");
    }
    bool ready = process.status == 0, stopped = !ready && posix_probe_message(&process, message);
    posix_process_free(&process);
    if (ready) POSIX_READY("ready", "Apple container is ready on this server.");
    if (stopped)
        POSIX_READY("stopped", "Apple container is installed but stopped. Creating a container will start it and download its "
                    "kernel if needed. You can also run container system start on this server, then choose Check again.");
    POSIX_READY("failed", "Apple container is not ready. Run container system start on this server, then choose Check again. %s",
                message);
}

static void posix_probe_docker(PosixReadiness *readiness) {
    char program[PATH_MAX], message[401];
    if (!posix_find_program("docker", program))
        POSIX_READY("notInstalled", "Install and open Docker Desktop on this server, finish its setup, then choose Check again.");
    const char *info[] = {"info", "--format", "{\"cpus\":{{json .NCPU}},\"memoryBytes\":{{json .MemTotal}}}", NULL};
    PosixProcess process = {0};
    if (!posix_spawn_runtime(&posix_docker, info, 3000, false, NULL, NULL, &process))
        POSIX_READY("failed", "Runtime check failed: docker could not be started. Choose Check again after fixing the runtime "
                    "on this server.");
    if (process.timed_out) {
        posix_process_free(&process);
        POSIX_READY("failed", "Docker is not ready. Open Docker Desktop on this server and check that docker info succeeds, "
                    "then choose Check again. The runtime did not respond within 3 seconds.");
    }
    if (process.status == 0) {
        OrwvValue *value = container_runtime_object(process.out.data, process.out.length);
        posix_process_free(&process);
        int64_t cpus = 0, memory = 0;
        if (orwv_get_int(orwv_dictionary_get(value, "cpus"), &cpus) &&
            orwv_get_int(orwv_dictionary_get(value, "memoryBytes"), &memory)) {
            readiness->cpus = cpus;
            readiness->memory_bytes = memory;
        }
        orwv_free(value);
        POSIX_READY("ready", "Docker is ready using this server user's configured Docker endpoint.");
    }
    bool stopped = posix_probe_message(&process, message);
    posix_process_free(&process);
    POSIX_READY(stopped ? "stopped" : "failed", "Docker is not ready. Open Docker Desktop on this server and check that docker "
                "info succeeds, then choose Check again. %s", message);
}
#else
static const char *posix_buildkit_problem(char *problem, size_t size) {
    const char *version[] = {"version", "--format", "{{.Client.Version}}", NULL};
    PosixProcess process = {0};
    posix_run_unchecked(&posix_docker, version, 3000, false, NULL, NULL, &process);
    char text[64];
    snprintf(text, sizeof(text), "%s", process.out.data ? process.out.data : "");
    text[strcspn(text, "\r\n")] = 0;
    int major = isdigit((unsigned char)text[0]) ? atoi(text) : 0;
    bool needed = process.status == 0 && strchr(text, '.') && major >= 23;
    posix_process_free(&process);
    if (!needed) return NULL;
    const char *buildx[] = {"buildx", "version", NULL};
    posix_run_unchecked(&posix_docker, buildx, 3000, false, NULL, NULL, &process);
    bool present = process.status == 0;
    posix_process_free(&process);
    if (present) return NULL;
    snprintf(problem, size, "Docker %s needs the Buildx plugin to build containers. Install it (docker-buildx-plugin from "
             "Docker's apt repository, or docker-buildx from your distribution), then choose Check again.", text);
    return problem;
}

static void posix_probe_docker(PosixReadiness *readiness) {
    char docker[PATH_MAX], host[PATH_MAX + 16], message[401];
    if (!posix_find_program("docker", docker))
        POSIX_READY("notInstalled", "Install Docker Engine with rootless support on this server, then configure it for this "
                    "user and choose Check again.");
    posix_docker_host(host);
    struct stat status;
    if (!strncmp(host, "unix://", 7) && (stat(host + 7, &status) != 0 || !S_ISSOCK(status.st_mode)))
        POSIX_READY("stopped", "Rootless Docker is not running at %.512s. Run dockerd-rootless-setuptool.sh install, or "
                    "systemctl --user start docker if already configured, then choose Check again.", host);
    const char *info[] = {"info", "--format",
                          "{\"securityOptions\":{{json .SecurityOptions}},\"cpus\":{{json .NCPU}},\"memoryBytes\":{{json .MemTotal}}}",
                          NULL};
    PosixProcess process = {0};
    if (!posix_run_unchecked(&posix_docker, info, 3000, false, NULL, NULL, &process))
        POSIX_READY("failed", "Could not check rootless Docker: docker could not be started.");
    if (process.timed_out) {
        posix_process_free(&process);
        POSIX_READY("failed", "Rootless Docker did not respond within 3 seconds. Check its user service, then choose Check again.");
    }
    if (process.status == 0) {
        OrwvValue *value = container_runtime_object(process.out.data, process.out.length);
        posix_process_free(&process);
        const OrwvValue *options = orwv_dictionary_get(value, "securityOptions");
        bool rootless = false;
        for (size_t i = 0; options && options->type == ORWV_ARRAY && i < orwv_count(options); i++) {
            char *option = orwv_copy_string(orwv_array_at(options, i));
            rootless = rootless || (option && strstr(option, "rootless"));
            free(option);
        }
        int64_t cpus = 0, memory = 0;
        bool resources = orwv_get_int(orwv_dictionary_get(value, "cpus"), &cpus) &&
                         orwv_get_int(orwv_dictionary_get(value, "memoryBytes"), &memory);
        orwv_free(value);
        if (!rootless)
            POSIX_READY("failed", "The selected Docker engine is not rootless. Configure rootless Docker for this user; "
                        "Outer Shell does not use the host-root daemon.");
        char problem[512];
        if (posix_buildkit_problem(problem, sizeof(problem))) POSIX_READY("failed", "%s", problem);
        if (resources) { readiness->cpus = cpus; readiness->memory_bytes = memory; }
        POSIX_READY("ready", "Rootless Docker is ready for this server user.");
    }
    posix_probe_message(&process, message);
    posix_process_free(&process);
    char lower[401];
    for (size_t i = 0; i < sizeof(lower); i++) lower[i] = (char)tolower((unsigned char)message[i]);
    bool stopped = strstr(lower, "cannot connect") || strstr(lower, "connection refused") || strstr(lower, "is not running");
    POSIX_READY(stopped ? "stopped" : "failed", "Rootless Docker is not ready. Check docker info against %.512s. %s", host, message);
}
#endif

#undef POSIX_READY

// A runtime's readiness, checked at most every 15 seconds.
static PosixReadiness posix_readiness(const PosixRuntime *runtime, bool recheck) {
    pthread_mutex_lock(&g_posix_readiness_mutex);
    PosixReadiness *cached = &g_posix_readiness[posix_runtime_index(runtime)];
    if (recheck || !cached->checked_ms || posix_now_ms() - cached->checked_ms >= 15000) {
        *cached = (PosixReadiness){.checked_ms = posix_now_ms()};
#ifdef __APPLE__
        if (runtime->apple) posix_probe_apple(cached);
        else
#endif
            posix_probe_docker(cached);
    }
    PosixReadiness readiness = *cached;
    pthread_mutex_unlock(&g_posix_readiness_mutex);
    return readiness;
}

static void posix_check_runtimes(void) {
    for (size_t i = 0; i < POSIX_RUNTIME_COUNT; i++) posix_readiness(posix_runtimes[i], true);
}

// Whether a runtime can run commands: it is ready, or it is Apple container,
// which starts when a command needs it.
static bool posix_runtime_usable(const PosixReadiness *readiness, const PosixRuntime *runtime) {
    return !strcmp(readiness->status, "ready") || (runtime->apple && !strcmp(readiness->status, "stopped"));
}

typedef struct {
    bool known;
    int64_t max_cpus, max_memory_mb, default_cpus, default_memory_mb;
} PosixLimits;

static PosixLimits posix_limits(const PosixRuntime *runtime) {
    PosixReadiness readiness = posix_readiness(runtime, false);
    if (!readiness.cpus || !readiness.memory_bytes) return (PosixLimits){0};
    PosixLimits limits = {.known = true, .max_cpus = readiness.cpus > 1 ? readiness.cpus : 1};
    limits.max_memory_mb = readiness.memory_bytes / (1024 * 1024);
    if (limits.max_memory_mb < POSIX_MINIMUM_MEMORY_IN_MB) limits.max_memory_mb = POSIX_MINIMUM_MEMORY_IN_MB;
    limits.default_cpus = limits.max_cpus < POSIX_DEFAULT_CPUS ? limits.max_cpus : POSIX_DEFAULT_CPUS;
    limits.default_memory_mb = limits.max_memory_mb < POSIX_DEFAULT_MEMORY_IN_MB ? limits.max_memory_mb : POSIX_DEFAULT_MEMORY_IN_MB;
    return limits;
}

// Runs a runtime tool against a usable runtime. Fails with the reason the runtime
// is not ready.
static bool posix_run_streaming(const PosixRuntime *runtime, const char *const *arguments, int timeout_ms, bool merge,
                                PosixOutputCallback callback, void *callback_context, PosixProcess *process, ContainerError *error) {
    char program[PATH_MAX];
    *process = (PosixProcess){.status = -1};
    if (!posix_find_program(runtime->program, program))
        return container_fail(error, "%s is not installed or is not available in PATH.", runtime->name);
    PosixReadiness readiness = posix_readiness(runtime, false);
    if (!posix_runtime_usable(&readiness, runtime)) return container_fail(error, "%s", readiness.detail);
    if (!posix_run_unchecked(runtime, arguments, timeout_ms, merge, callback, callback_context, process))
        return container_fail(error, "Could not run %s.", runtime->program);
    return true;
}

static bool posix_run(const PosixRuntime *runtime, const char *const *arguments, PosixProcess *process, ContainerError *error) {
    return posix_run_streaming(runtime, arguments, 0, false, NULL, NULL, process, error);
}

static bool posix_process_error(const char *program, const PosixProcess *process, ContainerError *error) {
    const StringBuilder *text = process->err.length ? &process->err : &process->out;
    bool blank = true;
    for (size_t i = 0; i < text->length; i++) blank = blank && isspace((unsigned char)text->data[i]);
    if (blank) return container_fail(error, "%s exited with status %d.", program, process->status);
    return container_fail_text(error, text->data, text->length);
}

// Runs a runtime tool and fails with what it printed unless it succeeds.
static bool posix_run_checked(const PosixRuntime *runtime, const char *const *arguments, PosixProcess *process,
                              ContainerError *error) {
    if (!posix_run(runtime, arguments, process, error)) return false;
    return process->status == 0 || posix_process_error(runtime->program, process, error);
}

static bool posix_run_succeeds(const PosixRuntime *runtime, const char *const *arguments) {
    PosixProcess process = {0};
    ContainerError error = {0};
    bool ok = posix_run(runtime, arguments, &process, &error) && process.status == 0;
    posix_process_free(&process);
    free(error.text.data);
    return ok;
}

// Runs a runtime tool for its effect, failing with what it printed.
static bool posix_run_do(const PosixRuntime *runtime, const char *const *arguments, ContainerError *error) {
    PosixProcess process = {0};
    bool ok = posix_run_checked(runtime, arguments, &process, error);
    posix_process_free(&process);
    return ok;
}

static const ContainerPlatform *posix_platform(void);

// The runtime of a container that the registry records.
static const PosixRuntime *posix_record_runtime(const ContainerRecord *record) {
    return posix_runtime_named(record->provider_id);
}

// The containers that the registry records for this server's runtimes, oldest first.
static bool posix_records(ContainerRecord **records, size_t *count, ContainerError *error) {
    OuterShellRegistryContainer *rows = NULL;
    size_t row_count = 0;
    char message[512] = "";
    *records = NULL;
    *count = 0;
    if (!OuterShellRegistryCopyContainers(&rows, &row_count, message, sizeof(message)))
        return container_fail(error, "%s", message[0] ? message : "Could not read the container registry.");
    ContainerRecord *values = calloc(row_count ? row_count : 1, sizeof(*values));
    bool ok = values != NULL;
    for (size_t i = 0; ok && i < row_count; i++) {
        ContainerRecord record = {0};
        const PosixRuntime *runtime = posix_runtime_named(rows[i].provider_id);
        if (!runtime || !container_canonical_id(rows[i].identifier, record.id)) continue;
        record.provider_id = posix_copy(runtime->id);
        record.name = posix_copy(rows[i].display_name[0] ? rows[i].display_name : "Container");
        record.runtime_name = posix_copy(rows[i].runtime_name);
        record.build_context = posix_copy(rows[i].build_context_path);
        record.created_ms = rows[i].created_at_milliseconds;
        record.cpus = rows[i].cpus;
        record.memory_mb = rows[i].memory_in_mb;
        record.flags = rows[i].flags;
        ok = record.provider_id && record.name && record.runtime_name && record.build_context;
        size_t index = (*count)++;
        while (index && values[index - 1].created_ms > record.created_ms) { values[index] = values[index - 1]; index--; }
        values[index] = record;
    }
    OuterShellRegistryFreeContainers(rows, row_count);
    if (!ok) {
        container_records_free(values, *count);
        *count = 0;
        return container_fail(error, "Out of memory.");
    }
    *records = values;
    return true;
}

static bool posix_record(const char *id, ContainerRecord *record, ContainerError *error) {
    char canonical[37];
    if (!container_canonical_id(id, canonical)) return container_fail(error, "The container identifier is invalid.");
    return container_record(posix_platform(), canonical, record, error);
}

static bool posix_record_save(const ContainerRecord *record, ContainerError *error) {
    OuterShellRegistryContainer row = {
        .identifier = (char *)record->id,
        .display_name = record->name,
        .provider_id = record->provider_id,
        .runtime_name = record->runtime_name,
        .build_context_path = record->build_context,
        .created_at_milliseconds = record->created_ms,
        .cpus = record->cpus,
        .memory_in_mb = record->memory_mb,
        .flags = record->flags,
    };
    char message[512] = "";
    return OuterShellRegistryUpsertContainer(&row, message, sizeof(message)) ||
           container_fail(error, "%s", message[0] ? message : "Could not save the container record.");
}

static const char *posix_container_name(const ContainerRecord *record, char name[80]) {
    return container_record_name(posix_platform(), record, name);
}

static void posix_image_name(const char *id, char image[100]) {
    snprintf(image, 100, "outershell/container-%s:latest", id);
}

static char *posix_build_context(const ContainerRecord *record) {
    if (record->build_context && record->build_context[0]) return posix_copy(record->build_context);
    char *directory = posix_container_directory(record->id);
    char *context = directory ? posix_join(directory, "BuildContext") : NULL;
    free(directory);
    return context;
}

// Why a runtime could not report a container's state: what it printed, or why it
// could not run.
static void posix_state_problem(const PosixProcess *process, const ContainerError *error, StringBuilder *problem) {
    if (!problem) return;
    const StringBuilder *text = error->text.length ? &error->text : process->err.length ? &process->err : &process->out;
    size_t start = 0, end = text->length;
    while (start < end && isspace((unsigned char)text->data[start])) start++;
    while (end > start && isspace((unsigned char)text->data[end - 1])) end--;
    if (end > start) sb_append_n(problem, text->data + start, end - start);
    else sb_append(problem, "The container runtime did not report the container's state.");
}

#ifdef __APPLE__
// The state that Apple container's list reports for a container, or unavailable.
static const char *posix_apple_state(const char *name, bool *restarting, StringBuilder *problem) {
    const char *list[] = {"list", "--all", "--format", "json", NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    const char *state = "unavailable";
    OrwvValue *containers = posix_run(&posix_apple, list, &process, &error) && process.status == 0
                                ? container_runtime_array(process.out.data, process.out.length) : NULL;
    if (containers) state = "absent";
    else posix_state_problem(&process, &error, problem);
    for (size_t i = 0; containers && i < orwv_count(containers); i++) {
        const OrwvValue *item = orwv_array_at(containers, i);
        char *id = container_string(item, "id");
        if (!id) id = container_string(orwv_dictionary_get(item, "configuration"), "id");
        if (id && !strcmp(id, name)) {
            const OrwvValue *status = orwv_dictionary_get(item, "status");
            char *text = status && status->type == ORWV_DICTIONARY ? container_string(status, "state")
                                                                    : orwv_copy_string(status);
            state = text && !strcmp(text, "running") ? "running" : "stopped";
            if (restarting) *restarting = text && !strcmp(text, "restarting");
            free(text);
        }
        free(id);
    }
    orwv_free(containers);
    posix_process_free(&process);
    free(error.text.data);
    return state;
}
#endif

// Whether a failed command says the object it named does not exist.
static bool posix_object_missing(const PosixProcess *process) {
    const StringBuilder *texts[] = {&process->err, &process->out};
    for (size_t i = 0; i < 2; i++) {
        char lower[1024];
        snprintf(lower, sizeof(lower), "%s", texts[i]->data ? texts[i]->data : "");
        for (char *p = lower; *p; p++) *p = (char)tolower((unsigned char)*p);
        if (strstr(lower, "no such") || strstr(lower, "not found")) return true;
    }
    return false;
}

// The state the runtime reports for a container: running, stopped, or absent,
// or unavailable, with why, when the runtime can't say.
static const char *posix_runtime_state_detail(const ContainerRecord *record, bool *restarting, StringBuilder *problem) {
    char name[80];
    if (restarting) *restarting = false;
#ifdef __APPLE__
    if (posix_record_runtime(record)->apple) return posix_apple_state(posix_container_name(record, name), restarting, problem);
#endif
    const char *inspect[] = {"container", "inspect", "--format", "{{.State.Status}}", posix_container_name(record, name), NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    bool ran = posix_run(posix_record_runtime(record), inspect, &process, &error);
    const char *state = "unavailable";
    if (ran && process.status == 0) {
        process.out.data[strcspn(process.out.data, "\r\n")] = 0;
        state = !strcmp(process.out.data, "running") ? "running" : "stopped";
        if (restarting) *restarting = !strcmp(process.out.data, "restarting");
    } else if (ran && posix_object_missing(&process)) {
        state = "absent";
    } else {
        posix_state_problem(&process, &error, problem);
    }
    posix_process_free(&process);
    free(error.text.data);
    return state;
}

static const char *posix_runtime_state(const ContainerRecord *record, bool *restarting) {
    return posix_runtime_state_detail(record, restarting, NULL);
}

static char *posix_configuration_key(const char *id) {
    StringBuilder key = {0};
    bool ok = sb_append(&key, "containers/") && sb_append(&key, id) && sb_append(&key, "/configuration");
    if (ok) return key.data;
    free(key.data);
    return NULL;
}

static OrwvValue *posix_resource(const char *key) {
    unsigned char *data = NULL;
    size_t length = 0;
    char message[512];
    if (!key || !OuterShellRegistryCopyResource(key, &data, &length, message, sizeof(message)) || !data) return NULL;
    OrwvValue *value = orwv_decode(data, length);
    free(data);
    if (value && value->type == ORWV_DICTIONARY) return value;
    orwv_free(value);
    return NULL;
}

static bool posix_resource_set(const char *key, const OrwvValue *value) {
    StringBuilder encoded = {0};
    char message[512];
    bool ok = key && container_value_encode(value, &encoded) &&
              OuterShellRegistrySetResource(key, (const unsigned char *)encoded.data, encoded.length, message, sizeof(message));
    free(encoded.data);
    return ok;
}

static OrwvValue *posix_configuration(const char *id) {
    char *key = posix_configuration_key(id);
    OrwvValue *value = posix_resource(key);
    free(key);
    return value;
}

static bool posix_save_configuration(const char *id, const OrwvValue *configuration) {
    char *key = posix_configuration_key(id);
    bool ok = posix_resource_set(key, configuration);
    free(key);
    return ok;
}

static void posix_remove_configuration(const char *id) {
    char *key = posix_configuration_key(id);
    char message[512];
    if (key) OuterShellRegistryRemoveResource(key, message, sizeof(message));
    free(key);
}

// What requests record about a container between them: transientState,
// lastError, buildProgress, cachedApps, cachedCommands, and terminalShell.
static OrwvValue *posix_state(const char *id) {
    pthread_mutex_lock(&g_posix_state_mutex);
    OrwvValue *all = posix_resource(posix_state_key);
    OrwvValue *state = container_copy(orwv_dictionary_get(all, id));
    pthread_mutex_unlock(&g_posix_state_mutex);
    orwv_free(all);
    if (state && state->type == ORWV_DICTIONARY) return state;
    orwv_free(state);
    return orwv_dictionary();
}

// Sets a key of a container's state; a NULL value removes the key, and a NULL key
// removes the container's state.
static void posix_state_set(const char *id, const char *key, OrwvValue *value) {
    pthread_mutex_lock(&g_posix_state_mutex);
    OrwvValue *all = posix_resource(posix_state_key);
    if (!all) all = orwv_dictionary();
    OrwvValue *state = (OrwvValue *)orwv_dictionary_get(all, id);
    if (key && (!state || state->type != ORWV_DICTIONARY)) {
        container_set(all, id, orwv_dictionary());
        state = (OrwvValue *)orwv_dictionary_get(all, id);
    }
    if (!key) orwv_dictionary_remove(all, id);
    else if (value) container_set(state, key, value);
    else orwv_dictionary_remove(state, key);
    if (key && state && !orwv_count(state)) orwv_dictionary_remove(all, id);
    if (!posix_resource_set(posix_state_key, all)) fprintf(stderr, "Could not save the state of container %s.\n", id);
    pthread_mutex_unlock(&g_posix_state_mutex);
    orwv_free(all);
}

// The core's view of this server, for one container or none.
typedef struct {
    const PosixRuntime *runtime;
    char id[37];
    bool report_progress;
    int64_t progress_ms;
    char architecture[32];
    char *support_directory, *support_dockerfile;
    char **support_files;
    size_t support_count;
} PosixHost;

static ContainerHost posix_container_host(PosixHost *storage, const PosixRuntime *runtime, const char *id, bool report_progress);
static void posix_container_host_free(PosixHost *host);

static void posix_build_output(void *context, const StringBuilder *output) {
    PosixHost *host = context;
    int64_t now = posix_now_ms();
    if (!host->report_progress || now - host->progress_ms < 500) return;
    host->progress_ms = now;
    PosixHost storage;
    ContainerHost reader = posix_container_host(&storage, host->runtime, host->id, false);
    container_build_output(posix_platform(), &reader, host->id, output);
    posix_container_host_free(&storage);
}

static bool posix_host_run(void *context, const char *const *arguments, StringBuilder *output) {
    PosixHost *host = context;
    bool build = !strcmp(arguments[0], "build");
    PosixProcess process = {0};
    ContainerError error = {0};
    bool ok = posix_run_streaming(host->runtime, arguments, 0, build, build ? posix_build_output : NULL, host, &process, &error);
    if (ok) sb_append_n(output, process.out.data, process.out.length);
    if (ok && process.status != 0 && !build) sb_append_n(output, process.err.data, process.err.length);
    if (!ok) sb_append_n(output, error.text.data ? error.text.data : "", error.text.length);
    ok = ok && process.status == 0;
    posix_process_free(&process);
    free(error.text.data);
    return ok;
}

static bool posix_host_exists(void *context, const char *path) {
    (void)context;
    return posix_exists(path);
}

static bool posix_host_mount_source_valid(void *context, const char *path) {
    (void)context;
    return path[0] == '/' && posix_is_directory(path);
}

static bool posix_paths_overlap(const char *path, const char *other) {
    size_t a = strlen(path), b = strlen(other), shorter = a < b ? a : b;
    if (!shorter || strncmp(path, other, shorter)) return false;
    if (a == b) return true;
    const char *longer = a < b ? other : path;
    return longer[shorter] == '/' || longer[shorter - 1] == '/';
}

static bool posix_host_path_protected(void *context, const char *path) {
    (void)context;
    char resolved[PATH_MAX], protected_paths[8][PATH_MAX], home[PATH_MAX];
    if (!realpath(path, resolved)) snprintf(resolved, sizeof(resolved), "%s", path);
    size_t count = container_protected_paths(protected_paths, 7);
    posix_home(home);
    if (!realpath(home, protected_paths[count])) snprintf(protected_paths[count], PATH_MAX, "%s", home);
    count++;
    for (size_t i = 0; i < count; i++)
        if (protected_paths[i][0] && posix_paths_overlap(resolved, protected_paths[i])) return true;
    return false;
}

static char *posix_host_join(void *context, const char *directory, const char *name) {
    (void)context;
    return posix_join(directory, name);
}

static bool posix_host_make_directory(void *context, const char *path) {
    (void)context;
    if (!mkdir_p(path)) return false;
    chmod(path, 0700);
    return true;
}

static bool posix_host_read_file(void *context, const char *path, size_t limit, StringBuilder *data) {
    (void)context;
    return posix_read_regular(path, limit, data);
}

static bool posix_host_write_file(void *context, const char *path, const void *data, size_t length) {
    (void)context;
    const char *name = strrchr(path, '/');
    return posix_write_file(path, data, length, name && !strcmp(name, "/Dockerfile") ? 0644 : 0600);
}

static bool posix_host_remove_file(void *context, const char *path) {
    (void)context;
    return unlink(path) == 0;
}

static OrwvValue *posix_host_load_configuration(void *context, const char *id) {
    (void)context;
    return posix_configuration(id);
}

static bool posix_host_save_configuration(void *context, const char *id, const OrwvValue *configuration) {
    (void)context;
    return posix_save_configuration(id, configuration);
}

static bool posix_new_identifier(char id[37]) {
    unsigned char bytes[16];
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    bool ok = fd >= 0 && read(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes);
    if (fd >= 0) close(fd);
    if (!ok) return false;
    bytes[6] = (unsigned char)((bytes[6] & 0x0f) | 0x40);
    bytes[8] = (unsigned char)((bytes[8] & 0x3f) | 0x80);
    snprintf(id, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
             bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
    return true;
}

static bool posix_host_new_identifier(void *context, char id[37]) {
    (void)context;
    return posix_new_identifier(id);
}

// The Linux architecture that the runtime's containers run, as helpers and
// support binaries name it: Docker's engine's, or for Apple container, this Mac's.
static const char *posix_engine_architecture(PosixHost *host) {
    if (host->architecture[0]) return host->architecture;
#ifdef __APPLE__
    if (host->runtime->apple) {
        struct utsname name;
        if (uname(&name) == 0)
            snprintf(host->architecture, sizeof(host->architecture), "%s", !strcmp(name.machine, "arm64") ? "aarch64" : name.machine);
        return host->architecture[0] ? host->architecture : NULL;
    }
#endif
    const char *info[] = {"info", "--format", "{{.Architecture}}", NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    if (posix_run(host->runtime, info, &process, &error) && process.status == 0) {
        process.out.data[strcspn(process.out.data, "\r\n")] = 0;
        const char *name = !strcmp(process.out.data, "amd64") ? "x86_64"
                         : !strcmp(process.out.data, "arm64") ? "aarch64" : process.out.data;
        snprintf(host->architecture, sizeof(host->architecture), "%s", name);
    }
    posix_process_free(&process);
    free(error.text.data);
    return host->architecture[0] && !strchr(host->architecture, '/') && strcmp(host->architecture, "..")
               ? host->architecture : NULL;
}

typedef struct {
    char *app, *name, *source;
} PosixHelper;

static void posix_add_helpers(const char *directory, const char *app, PosixHelper **helpers, size_t *count) {
    if (!posix_is_real_directory(directory)) return;
    size_t names_count = 0;
    char **names = posix_list_directory(directory, &names_count);
    for (size_t i = 0; i < names_count; i++) {
        char *source = posix_join(directory, names[i]);
        bool known = false;
        for (size_t j = 0; j < *count; j++) known = known || (!strcmp((*helpers)[j].app, app) && !strcmp((*helpers)[j].name, names[i]));
        PosixHelper *grown = source && !known && posix_is_real_file(source) ? realloc(*helpers, (*count + 1) * sizeof(**helpers)) : NULL;
        if (grown) {
            *helpers = grown;
            (*helpers)[(*count)++] = (PosixHelper){posix_copy(app), posix_copy(names[i]), source};
        } else {
            free(source);
        }
    }
    posix_names_free(names, names_count);
}

// Lays out the installed apps' helpers for the engine's architecture at their
// content-addressed paths (see Resources/ContainerHelper.h). Returns false when
// there are none.
static bool posix_host_prepare_helpers(void *context, const char *directory) {
    PosixHost *host = context;
    if (host->runtime->apple) return false;
    const char *architecture = posix_engine_architecture(host);
    if (!architecture) return false;
    char home[PATH_MAX], suffix[64];
    posix_home(home);
    snprintf(suffix, sizeof(suffix), "linux-%s", architecture);
    char *apps_root = posix_join(home, "apps");
    const char *roots[] = {apps_root, "/opt/outershell"};
    PosixHelper *helpers = NULL;
    size_t count = 0;
    for (size_t r = 0; r < 2; r++) {
        if (!roots[r] || !posix_is_directory(roots[r])) continue;
        size_t app_count = 0;
        char **apps = posix_list_directory(roots[r], &app_count);
        for (size_t a = 0; a < app_count; a++) {
            char *app = posix_join(roots[r], apps[a]);
            char *base = app ? posix_join(app, "helpers") : NULL;
            char *helper_directory = base ? posix_join(base, suffix) : NULL;
            if (helper_directory) posix_add_helpers(helper_directory, apps[a], &helpers, &count);
            free(base); free(helper_directory);
            size_t bundle_count = 0;
            char **bundles = app ? posix_list_directory(app, &bundle_count) : NULL;
            for (size_t b = 0; b < bundle_count; b++) {
                size_t length = strlen(bundles[b]);
                if (length < 5 || strcmp(bundles[b] + length - 4, ".app")) continue;
                StringBuilder path = {0};
                if (sb_append(&path, app) && sb_append(&path, "/") && sb_append(&path, bundles[b]) &&
                    sb_append(&path, "/Contents/Resources/helpers/") && sb_append(&path, suffix))
                    posix_add_helpers(path.data, apps[a], &helpers, &count);
                free(path.data);
            }
            posix_names_free(bundles, bundle_count);
            free(app);
        }
        posix_names_free(apps, app_count);
    }
    free(apps_root);
    posix_remove_tree(directory, 0);
    bool found = false;
    for (size_t i = 0; i < count; i++) {
        StringBuilder data = {0};
        char hash[65];
        if (posix_read_regular(helpers[i].source, POSIX_OUTPUT_LIMIT, &data)) {
            container_helper_sha256((const unsigned char *)data.data, data.length, hash);
            char *app = posix_join(directory, helpers[i].app), *hashed = app ? posix_join(app, hash) : NULL;
            char *target = hashed ? posix_join(hashed, helpers[i].name) : NULL;
            if (target && mkdir_p(hashed) && posix_write_file(target, data.data, data.length, 0755)) found = true;
            free(app); free(hashed); free(target);
        }
        free(data.data);
        free(helpers[i].app); free(helpers[i].name); free(helpers[i].source);
    }
    free(helpers);
    return found;
}

// Records the container's new runtime container, and its runtime, which changes
// when a container moves to another runtime.
static bool posix_host_register_replacement(void *context, const char *id, const char *runtime_name) {
    PosixHost *host = context;
    ContainerRecord record = {0};
    ContainerError error = {0};
    bool ok = posix_record(id, &record, &error);
    if (ok) {
        free(record.provider_id);
        record.provider_id = posix_copy(host->runtime->id);
        free(record.runtime_name);
        record.runtime_name = posix_copy(runtime_name);
        ok = record.provider_id && record.runtime_name && posix_record_save(&record, &error);
    }
    container_record_free(&record);
    free(error.text.data);
    return ok;
}

// Builds from a copy of the build context, so a build sees one version of it. A
// registered folder must be a real folder, and one that is mounted writable
// into the container must not hold Outer Shell's own folders.
static char *posix_host_stage_build_context(void *context, const ContainerSubject *subject, StringBuilder *output) {
    (void)context;
    ContainerError error = {0};
    if (subject->external_build_context) {
        struct stat status;
        char resolved[PATH_MAX];
        if (lstat(subject->build_context, &status) != 0 || !S_ISDIR(status.st_mode) ||
            !realpath(subject->build_context, resolved) || strcmp(resolved, subject->build_context))
            container_fail(&error, "The registered build context must be an existing folder that is not a link.");
        else if (subject->mount_project && posix_host_path_protected(NULL, subject->build_context))
            container_fail(&error, "A self-modifying build context cannot include or be inside Outer Shell's own folders.");
    }
    char *runtime = error.text.length ? NULL : posix_join(subject->directory, "Runtime");
    char *staged = runtime ? posix_join(runtime, "StagedBuildContext") : NULL;
    bool ok = staged && mkdir_p(runtime) && posix_remove_tree(staged, 0) &&
              posix_copy_tree(subject->build_context, staged, 0, &error);
    if (!ok && error.text.length) {
        sb_append_n(output, error.text.data, error.text.length);
        sb_append(output, "\n");
    }
    free(runtime);
    free(error.text.data);
    if (ok) return staged;
    free(staged);
    return NULL;
}

// Whether a container that was just started runs, and when its entrypoint is
// Outer Shell's, whether Outer Shell's support in it started. Apple container
// does not report the entrypoint, so only whether the container runs is checked.
static bool posix_host_check_started(void *context, const char *runtime_id, StringBuilder *detail) {
    PosixHost *host = context;
    const PosixRuntime *runtime = host->runtime;
    PosixProcess process = {0};
    ContainerError error = {0};
    bool running = false, init = false;
#ifdef __APPLE__
    if (runtime->apple) running = !strcmp(posix_apple_state(runtime_id, NULL, NULL), "running");
#endif
    if (!runtime->apple) {
        const char *inspect[] = {"inspect", "--format", "{{.State.Status}} {{.Path}}", runtime_id, NULL};
        if (posix_run_checked(runtime, inspect, &process, &error)) {
            process.out.data[strcspn(process.out.data, "\r\n")] = 0;
            char *space = strchr(process.out.data, ' ');
            if (space) *space = 0;
            running = !strcmp(process.out.data, "running");
            init = space && !strcmp(space + 1, container_init_path);
        }
        posix_process_free(&process);
        free(error.text.data);
        error = (ContainerError){0};
    }
    if (running && !init) return true;
    if (running) {
        const char *probe[] = {"exec", "--user", "0", runtime_id, "/bin/sh", "-c",
                               "i=0; while [ \"$i\" -lt 150 ]; do i=$((i + 1)); [ -S /run/user/0/outershelld-api ] && exit 0; "
                               "sleep 0.1; done; exit 1", NULL};
        if (posix_run_succeeds(runtime, probe)) return true;
    }
    const char *docker_logs[] = {"logs", "--tail", "40", runtime_id, NULL}, *apple_logs[] = {"logs", "-n", "40", runtime_id, NULL};
    sb_append(detail, "Container startup failed.");
    if (posix_run(runtime, runtime->apple ? apple_logs : docker_logs, &process, &error)) {
        StringBuilder text = {0};
        sb_append_n(&text, process.out.data, process.out.length);
        sb_append_n(&text, process.err.data, process.err.length);
        size_t start = 0, end = text.length;
        while (start < end && isspace((unsigned char)text.data[start])) start++;
        while (end > start && isspace((unsigned char)text.data[end - 1])) end--;
        if (end > start) { sb_append(detail, "\n"); sb_append_n(detail, text.data + start, end - start); }
        free(text.data);
    }
    posix_process_free(&process);
    free(error.text.data);
    return false;
}

#ifdef __APPLE__
// Adds to an image configuration's Volumes the paths that VOLUME instructions in
// its history declare, which Apple container's builder records only there:
// VOLUME ["/a", "/b"], VOLUME [/a], or VOLUME /a /b.
static void posix_apple_history_volumes(const OrwvValue *history, OrwvValue *config) {
    OrwvValue *volumes = (OrwvValue *)orwv_dictionary_get(config, "Volumes");
    for (size_t i = 0; history && history->type == ORWV_ARRAY && i < orwv_count(history); i++) {
        char *instruction = container_string(orwv_array_at(history, i), "created_by");
        const char *p = instruction ? instruction : "";
        while (isspace((unsigned char)*p)) p++;
        if (strncasecmp(p, "VOLUME", 6) || !isspace((unsigned char)p[6])) { free(instruction); continue; }
        for (p += 6; *p;) {
            while (*p && (isspace((unsigned char)*p) || strchr("[],\"'", *p))) p++;
            size_t length = strcspn(p, " \t\r\n[],\"'");
            char path[PATH_MAX];
            snprintf(path, sizeof(path), "%.*s", (int)length, p);
            p += length;
            size_t end = strlen(path);
            while (end > 1 && path[end - 1] == '/') path[--end] = 0;
            if (path[0] != '/' || !path[1] || strchr(path, '$')) continue;
            if (!volumes || volumes->type != ORWV_DICTIONARY) {
                container_set(config, "Volumes", orwv_dictionary());
                volumes = (OrwvValue *)orwv_dictionary_get(config, "Volumes");
            }
            if (!orwv_dictionary_get(volumes, path)) container_set(volumes, path, orwv_dictionary());
        }
        free(instruction);
    }
}

// The runtime configuration of an image for Apple container: the config of the
// variant for this Mac's architecture, or of the first variant.
static OrwvValue *posix_apple_image_config(void *context, const char *image) {
    (void)context;
    const char *inspect[] = {"image", "inspect", image, NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    OrwvValue *images = posix_run(&posix_apple, inspect, &process, &error) && process.status == 0
                            ? container_runtime_array(process.out.data, process.out.length) : NULL;
    posix_process_free(&process);
    free(error.text.data);
    const OrwvValue *variants = orwv_dictionary_get(orwv_array_at(images, 0), "variants"), *chosen = NULL;
    struct utsname name;
    const char *architecture = uname(&name) == 0 && !strcmp(name.machine, "x86_64") ? "amd64" : "arm64";
    for (size_t i = 0; variants && variants->type == ORWV_ARRAY && i < orwv_count(variants); i++) {
        const OrwvValue *platform = orwv_dictionary_get(orwv_array_at(variants, i), "platform");
        char *cpu = container_string(platform, "architecture"), *os = container_string(platform, "os");
        if (!chosen && cpu && os && !strcmp(cpu, architecture) && !strcmp(os, "linux")) chosen = orwv_array_at(variants, i);
        free(cpu); free(os);
    }
    if (!chosen && variants && variants->type == ORWV_ARRAY) chosen = orwv_array_at(variants, 0);
    const OrwvValue *image_config = orwv_dictionary_get(chosen, "config");
    const OrwvValue *config = orwv_dictionary_get(image_config, "config");
    OrwvValue *copy = config && config->type == ORWV_DICTIONARY ? container_copy(config)
                      : chosen ? orwv_dictionary() : NULL;
    if (copy) posix_apple_history_volumes(orwv_dictionary_get(image_config, "history"), copy);
    orwv_free(images);
    return copy;
}
#endif

static void posix_collect_files(const char *root, const char *relative, unsigned depth, PosixHost *host) {
    char *path = relative[0] ? posix_join(root, relative) : posix_copy(root);
    size_t count = 0;
    char **names = path && depth < 16 ? posix_list_directory(path, &count) : NULL;
    for (size_t i = 0; i < count; i++) {
        char *child = relative[0] ? posix_join(relative, names[i]) : posix_copy(names[i]);
        char *full = child ? posix_join(root, child) : NULL;
        if (full && posix_is_real_directory(full)) {
            posix_collect_files(root, child, depth + 1, host);
        } else if (full && posix_is_real_file(full)) {
            char **grown = realloc(host->support_files, (host->support_count + 1) * sizeof(*grown));
            if (grown) {
                host->support_files = grown;
                host->support_files[host->support_count++] = child;
                child = NULL;
            }
        }
        free(child); free(full);
    }
    posix_names_free(names, count);
    free(path);
}

// Lays out the support image's build context: the installed files, with the
// binaries for the engine's architecture.
static bool posix_host_support_context(void *context, ContainerSupportContext *support) {
    PosixHost *host = context;
    if (!host->support_directory) {
        const char *architecture = posix_engine_architecture(host);
        char *resources = posix_support_resources(), *root = posix_root();
        char *support = root ? posix_join(root, "Support") : NULL;
        char *staged = support && mkdir_p(support) ? posix_join(support, host->runtime->id) : NULL;
        char *dockerfile = resources ? posix_join(resources, "Dockerfile") : NULL;
        char *binaries = resources ? posix_join(resources, "bin") : NULL;
        char *architecture_binaries = binaries && architecture ? posix_join(binaries, architecture) : NULL;
        char *staged_binaries = staged ? posix_join(staged, "bin") : NULL;
        ContainerError error = {0};
        bool ok = staged && posix_is_real_file(dockerfile) && posix_is_directory(architecture_binaries) &&
                  posix_remove_tree(staged, 0) && mkdir_p(staged_binaries);
        const char *tools[] = {"outershelld", "outerctl", "outershell-socket-bridge"};
        for (size_t i = 0; ok && i < 3; i++) {
            char *from = posix_join(architecture_binaries, tools[i]), *to = posix_join(staged_binaries, tools[i]);
            ok = from && to && posix_copy_tree(from, to, 0, &error);
            free(from); free(to);
        }
        const char *files[] = {"Dockerfile", "outershell-container-init", "share"};
        for (size_t i = 0; ok && i < 3; i++) {
            char *from = posix_join(resources, files[i]), *to = posix_join(staged, files[i]);
            ok = from && to && posix_copy_tree(from, to, 0, &error);
            free(from); free(to);
        }
        if (ok) {
            host->support_directory = staged;
            StringBuilder name = {0};
            sb_append(&name, host->runtime->id);
            sb_append(&name, ".Dockerfile");
            host->support_dockerfile = name.data ? posix_join(support, name.data) : NULL;
            free(name.data);
            posix_collect_files(staged, "", 0, host);
            staged = NULL;
        }
        free(resources); free(root); free(support); free(staged); free(dockerfile); free(binaries); free(architecture_binaries);
        free(staged_binaries); free(error.text.data);
    }
    *support = (ContainerSupportContext){host->support_directory, (const char *const *)host->support_files,
                                         host->support_count, host->support_dockerfile};
    return host->support_directory && host->support_dockerfile;
}

static uint64_t posix_host_milliseconds(void *context) {
    (void)context;
    return posix_wall_ms();
}

static void posix_host_log(void *context, const char *message) {
    (void)context;
    fprintf(stderr, "%s\n", message);
}

static ContainerHost posix_container_host(PosixHost *storage, const PosixRuntime *runtime, const char *id,
                                          bool report_progress) {
    *storage = (PosixHost){.runtime = runtime, .report_progress = report_progress};
    if (id) snprintf(storage->id, sizeof(storage->id), "%s", id);
    return (ContainerHost){
        .context = storage,
        .provider_id = runtime->id,
        .remove_verb = runtime->remove_verb,
        .supports_rename = !strcmp(runtime->id, "docker"),
        .supports_init = true,
        .supports_stop_timeout = !runtime->apple,
        .supports_restart_policies = !runtime->apple,
        .supports_host_network = !runtime->apple,
        .supports_network_none = !runtime->apple,
        .publish_protocol = true,
        .build_label = runtime->apple ? NULL : posix_managed_label,
        .support_image = runtime->apple ? NULL : getenv("OUTER_SHELL_CONTAINER_SUPPORT_IMAGE"),
#ifdef __APPLE__
        .image_config = runtime->apple ? posix_apple_image_config : NULL,
#endif
        .path_separators = "/",
        .run = posix_host_run,
        .exists = posix_host_exists,
        .mount_source_valid = posix_host_mount_source_valid,
        .path_protected = posix_host_path_protected,
        .join = posix_host_join,
        .make_directory = posix_host_make_directory,
        .read_file = posix_host_read_file,
        .write_file = posix_host_write_file,
        .remove_file = posix_host_remove_file,
        .load_configuration = posix_host_load_configuration,
        .save_configuration = posix_host_save_configuration,
        .new_identifier = posix_host_new_identifier,
        .prepare_helpers = posix_host_prepare_helpers,
        .register_replacement = posix_host_register_replacement,
        .stage_build_context = posix_host_stage_build_context,
        .support_context = posix_host_support_context,
        .check_started = posix_host_check_started,
        .milliseconds = posix_host_milliseconds,
        .log = posix_host_log,
    };
}

static void posix_container_host_free(PosixHost *host) {
    free(host->support_directory);
    free(host->support_dockerfile);
    posix_names_free(host->support_files, host->support_count);
}
