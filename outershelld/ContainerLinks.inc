// Links between outershelld's reactor and its running containers, over
// outershell-socket-bridge in each container: relays, which serve a host socket
// whose connections reach a socket in a container, and watchers, which long-poll
// a container's own outershelld for changes to its apps. The link engine in
// ContainerCore/ContainerLink.inc does the protocol; this drives it with poll().
// Request threads ask for links through a queue; only the reactor touches the
// links themselves.
//
// A container's app relays sleep while it is stopped, and keep listening. When
// a client connects to a sleeping relay, the reactor asks for the container to
// start, and the relays wake once it has started and its apps' sockets exist.
// The relay to the container's service manager never sleeps: Outer Shell uses
// it while it starts the container.

enum {
    LINK_MAX_LINKS = 256,
    LINK_POLL_CAPACITY = 2048,
    LINK_BACKSTOP_MS = 30000,
};

// A relay or a watcher: a link engine, the bridge process it asks for, and, for a
// relay, its listener and clients (whose engine handles are their descriptors + 1).
typedef struct {
    char id[37];
    const PosixRuntime *runtime;
    char *runtime_name, *inner, *published;
    int listener;
    pid_t process;
    int input, output;
    bool wake_requested;
    ContainerLink engine;
} PosixLink;

typedef struct {
    enum { LINK_ADD_RELAY, LINK_WATCH, LINK_UNWATCH, LINK_STOP, LINK_SLEEP, LINK_WAKE, LINK_WAKE_FAILED } kind;
    char id[37];
    const PosixRuntime *runtime;
    char *runtime_name, *inner, *published;
    int listener;
    bool dormant;
} LinkCommand;

// Starts a stopped container whose sleeping relays have clients waiting.
static void posix_relays_wanted(const char *id);

static pthread_mutex_t g_link_mutex = PTHREAD_MUTEX_INITIALIZER;
static char **g_link_served;
static size_t g_link_served_count;
static char **g_link_sleeping;
static size_t g_link_sleeping_count;
static LinkCommand *g_link_commands;
static size_t g_link_command_count;
static int g_link_wake[2] = {-1, -1};
static PosixLink *g_links[LINK_MAX_LINKS];
static size_t g_link_count;
static atomic_size_t g_link_active;
static int64_t g_link_backstop_at;

typedef struct {
    PosixLink *link;
    enum { LINK_SLOT_WAKE, LINK_SLOT_LISTENER, LINK_SLOT_OUTPUT, LINK_SLOT_INPUT, LINK_SLOT_CLIENT } kind;
    int fd;
} LinkSlot;

static LinkSlot g_link_slots[LINK_POLL_CAPACITY];

static bool link_queue(LinkCommand command) {
    pthread_mutex_lock(&g_link_mutex);
    if (g_link_wake[0] < 0 && !posix_pipe(g_link_wake, true)) g_link_wake[0] = g_link_wake[1] = -1;
    LinkCommand *grown = realloc(g_link_commands, (g_link_command_count + 1) * sizeof(*grown));
    bool ok = grown != NULL && g_link_wake[1] >= 0;
    if (ok) {
        g_link_commands = grown;
        g_link_commands[g_link_command_count++] = command;
        ssize_t written = write(g_link_wake[1], "x", 1);
        (void)written;
    }
    pthread_mutex_unlock(&g_link_mutex);
    return ok;
}

// Adds published to, or removes it from, a list of paths guarded by g_link_mutex.
static void link_set_listed(char ***list, size_t *count, const char *published, bool listed) {
    pthread_mutex_lock(&g_link_mutex);
    for (size_t i = 0; i < *count; i++)
        if (!strcmp((*list)[i], published)) {
            free((*list)[i]);
            (*list)[i--] = (*list)[--*count];
        }
    char **grown = listed ? realloc(*list, (*count + 1) * sizeof(*grown)) : NULL;
    if (grown) {
        *list = grown;
        (*list)[*count] = posix_copy(published);
        if ((*list)[*count]) ++*count;
    }
    pthread_mutex_unlock(&g_link_mutex);
}

static bool link_listed(char ***list, size_t *count, const char *published) {
    pthread_mutex_lock(&g_link_mutex);
    bool listed = false;
    for (size_t i = 0; i < *count; i++) listed = listed || !strcmp((*list)[i], published);
    pthread_mutex_unlock(&g_link_mutex);
    return listed;
}

static void link_set_served(const char *published, bool served) {
    link_set_listed(&g_link_served, &g_link_served_count, published, served);
    if (!served) link_set_listed(&g_link_sleeping, &g_link_sleeping_count, published, false);
}

static void link_set_sleeping(const char *published, bool sleeping) {
    if (published) link_set_listed(&g_link_sleeping, &g_link_sleeping_count, published, sleeping);
}

// Whether a host socket is served by a relay of this outershelld.
static bool container_link_serves(const char *published) {
    return link_listed(&g_link_served, &g_link_served_count, published) && posix_exists(published);
}

// Serves published, a host socket, with a relay to inner in a container: a
// running one, or when dormant, a stopped one. Returns once the socket listens.
static bool container_link_relay(const char *id, const PosixRuntime *runtime, const char *runtime_name, const char *inner,
                                 const char *published, bool dormant) {
    int listener = posix_socket(true);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    bool ok = listener >= 0 && strlen(published) < sizeof(address.sun_path);
    if (ok) {
        snprintf(address.sun_path, sizeof(address.sun_path), "%s", published);
        unlink(published);
        mode_t previous = umask(0077);
        ok = bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0 && chmod(published, 0600) == 0 &&
             listen(listener, 64) == 0;
        umask(previous);
    }
    LinkCommand command = {.kind = LINK_ADD_RELAY, .listener = listener, .runtime = runtime, .runtime_name = posix_copy(runtime_name),
                           .inner = posix_copy(inner), .published = posix_copy(published), .dormant = dormant};
    snprintf(command.id, sizeof(command.id), "%s", id);
    ok = ok && command.runtime_name && command.inner && command.published && link_queue(command);
    if (!ok) {
        if (listener >= 0) { close(listener); unlink(published); }
        free(command.runtime_name); free(command.inner); free(command.published);
    }
    for (int i = 0; ok && i < 200 && !container_link_serves(published); i++) usleep(5000);
    return ok && container_link_serves(published);
}

// Watches, or stops watching, a running container's apps.
static void container_link_watch(const char *id, const PosixRuntime *runtime, const char *runtime_name, bool watch) {
    LinkCommand command = {.kind = watch ? LINK_WATCH : LINK_UNWATCH, .listener = -1, .runtime = runtime,
                           .runtime_name = watch ? posix_copy(runtime_name) : NULL};
    snprintf(command.id, sizeof(command.id), "%s", id);
    if (!link_queue(command)) free(command.runtime_name);
}

// Closes a container's relays and its watcher.
static void container_link_stop(const char *id) {
    LinkCommand command = {.kind = LINK_STOP, .listener = -1};
    snprintf(command.id, sizeof(command.id), "%s", id);
    link_queue(command);
}

// The container stopped: its relays keep listening, and its watcher closes.
static void posix_relays_sleep(const char *id) {
    LinkCommand command = {.kind = LINK_SLEEP, .listener = -1};
    snprintf(command.id, sizeof(command.id), "%s", id);
    link_queue(command);
}

// The container started, as runtime_name in runtime: its relays reach it there.
static void posix_relays_wake(const char *id, const PosixRuntime *runtime, const char *runtime_name) {
    LinkCommand command = {.kind = LINK_WAKE, .listener = -1, .runtime = runtime, .runtime_name = posix_copy(runtime_name)};
    snprintf(command.id, sizeof(command.id), "%s", id);
    if (!command.runtime_name || !link_queue(command)) free(command.runtime_name);
}

// The container could not start: clients waiting for it close.
static void posix_relays_wake_failed(const char *id) {
    LinkCommand command = {.kind = LINK_WAKE_FAILED, .listener = -1};
    snprintf(command.id, sizeof(command.id), "%s", id);
    link_queue(command);
}

// Whether a relay of this outershelld serves published while its container is stopped.
static bool container_link_sleeping(const char *published) {
    return link_listed(&g_link_sleeping, &g_link_sleeping_count, published);
}

static void link_stop_bridge(PosixLink *link) {
    if (link->input >= 0) close(link->input);
    if (link->output >= 0) close(link->output);
    if (link->process > 0) {
        kill(link->process, SIGTERM);
        for (int i = 0; i < 50 && waitpid(link->process, NULL, WNOHANG) == 0; i++) usleep(2000);
        if (waitpid(link->process, NULL, WNOHANG) == 0) {
            kill(link->process, SIGKILL);
            waitpid(link->process, NULL, 0);
        }
    }
    link->process = -1;
    link->input = link->output = -1;
    container_link_bridge_stopped(&link->engine, posix_now_ms());
}

static bool link_start_bridge(PosixLink *link) {
    const char *command[] = {"/usr/local/bin/outershell-socket-bridge", "bridge", "--socket", link->inner, NULL};
    ContainerArguments exec = {0}, args = {0};
    char program[PATH_MAX], variable[POSIX_VARIABLE_SIZE];
    bool ok = posix_find_program(link->runtime->program, program);
    char **environment = ok ? posix_runtime_environment(link->runtime, program, variable) : NULL;
    ok = environment && container_exec_arguments(link->runtime_name, command, &exec) &&
         container_argument(&args, program) && container_argument_pair(&args, "exec", "--interactive");
    for (size_t i = 1; ok && i < exec.count; i++) ok = container_argument(&args, exec.values[i]);
    container_arguments_free(&exec);
    int input[2] = {-1, -1}, output[2] = {-1, -1};
    ok = ok && posix_pipe(input, false) && posix_pipe(output, false);
    if (ok) {
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO);
        posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        ok = posix_start(&link->process, program, &actions, args.values, environment) == 0;
        posix_spawn_file_actions_destroy(&actions);
    }
    if (input[0] >= 0) close(input[0]);
    if (output[1] >= 0) close(output[1]);
    link->input = input[1];
    link->output = output[0];
    container_arguments_free(&args);
    free(environment);
    if (!ok) {
        link->process = -1;
        link_stop_bridge(link);
        return false;
    }
    set_fd_nonblocking(link->input, true);
    set_fd_nonblocking(link->output, true);
    container_link_bridge_started(&link->engine, posix_now_ms());
    return true;
}

static void link_close_client(PosixLink *link, uint64_t client) {
    close((int)(client - 1));
    container_link_client_closed(&link->engine, client, posix_now_ms());
}

// Does what the engine asks for: runs or stops the bridge, writes to it and to
// the clients, and shuts down or closes clients.
static void link_service(PosixLink *link) {
    ContainerLink *engine = &link->engine;
    int64_t now = posix_now_ms();
    container_link_tick(engine, now);
    if (!link->wake_requested && container_link_wants_wake(engine)) {
        link->wake_requested = true;
        posix_relays_wanted(link->id);
    }
    bool wanted = container_link_bridge_wanted(engine, now);
    if (link->process > 0 && !wanted) link_stop_bridge(link);
    else if (link->process <= 0 && wanted) link_start_bridge(link);
    for (size_t i = container_link_stream_count(engine); i-- > 0;) {
        ContainerLinkClient client;
        if (!container_link_client_at(engine, i, &client)) continue;
        int fd = (int)(client.client - 1);
        if (client.output_length) {
            ssize_t count = write(fd, client.output, client.output_length);
            if (count > 0) container_link_client_wrote(engine, client.client, (size_t)count);
            else if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                link_close_client(link, client.client);
                continue;
            }
            container_link_client_at(engine, i, &client);
        }
        if (client.close) link_close_client(link, client.client);
        else if (client.shutdown) shutdown(fd, SHUT_WR);
    }
    size_t length;
    const char *output = container_link_bridge_output(engine, &length);
    if (link->input >= 0 && length) {
        ssize_t count = write(link->input, output, length);
        if (count > 0) container_link_bridge_wrote(engine, (size_t)count);
        else if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) link_stop_bridge(link);
    }
    if (link->process > 0 && !container_link_bridge_wanted(engine, now)) link_stop_bridge(link);
}

static void link_free(PosixLink *link) {
    if (link->process > 0) link_stop_bridge(link);
    for (size_t i = container_link_stream_count(&link->engine); i-- > 0;) {
        ContainerLinkClient client;
        if (container_link_client_at(&link->engine, i, &client)) link_close_client(link, client.client);
    }
    container_link_free(&link->engine);
    if (link->listener >= 0) {
        close(link->listener);
        if (link->published) {
            unlink(link->published);
            link_set_served(link->published, false);
        }
    }
    free(link->runtime_name); free(link->inner); free(link->published);
    free(link);
}

static void link_remove(size_t index) {
    link_free(g_links[index]);
    g_links[index] = g_links[--g_link_count];
}

static PosixLink *link_new(const LinkCommand *command, bool watcher) {
    PosixLink *link = g_link_count < LINK_MAX_LINKS ? calloc(1, sizeof(*link)) : NULL;
    if (!link) return NULL;
    snprintf(link->id, sizeof(link->id), "%s", command->id);
    link->runtime = command->runtime;
    link->runtime_name = posix_copy(command->runtime_name);
    link->inner = posix_copy(watcher ? container_link_api_socket : command->inner);
    link->published = command->published ? posix_copy(command->published) : NULL;
    link->listener = command->listener;
    link->process = -1;
    link->input = link->output = -1;
    container_link_init(&link->engine, watcher);
    container_link_set_dormant(&link->engine, command->dormant, posix_now_ms());
    g_links[g_link_count++] = link;
    return link;
}

static void link_apply_commands(void) {
    pthread_mutex_lock(&g_link_mutex);
    if (g_link_wake[0] < 0 && !posix_pipe(g_link_wake, true)) g_link_wake[0] = g_link_wake[1] = -1;
    LinkCommand *commands = g_link_commands;
    size_t count = g_link_command_count;
    g_link_commands = NULL;
    g_link_command_count = 0;
    if (g_link_wake[0] >= 0) {
        char drain[64];
        while (read(g_link_wake[0], drain, sizeof(drain)) > 0) {}
    }
    pthread_mutex_unlock(&g_link_mutex);
    for (size_t c = 0; c < count; c++) {
        LinkCommand *command = &commands[c];
        if (command->kind == LINK_SLEEP || command->kind == LINK_WAKE || command->kind == LINK_WAKE_FAILED) {
            int64_t now = posix_now_ms();
            for (size_t i = g_link_count; i-- > 0;) {
                PosixLink *link = g_links[i];
                if (strcmp(link->id, command->id)) continue;
                if (link->engine.watcher) {
                    if (command->kind == LINK_SLEEP) link_remove(i);
                    continue;
                }
                if (!strcmp(link->inner, container_link_api_socket)) continue;
                link->wake_requested = false;
                if (command->kind == LINK_SLEEP) {
                    container_link_set_dormant(&link->engine, true, now);
                    link_set_sleeping(link->published, true);
                } else if (command->kind == LINK_WAKE) {
                    if (link->engine.dormant && command->runtime_name && strcmp(link->runtime_name, command->runtime_name)) {
                        char *name = posix_copy(command->runtime_name);
                        if (name) { free(link->runtime_name); link->runtime_name = name; }
                    }
                    if (link->engine.dormant && command->runtime) link->runtime = command->runtime;
                    container_link_set_dormant(&link->engine, false, now);
                    link_set_sleeping(link->published, false);
                } else {
                    container_link_wake_failed(&link->engine);
                }
            }
            free(command->runtime_name); free(command->inner); free(command->published);
            continue;
        }
        bool keep_watcher = false;
        for (size_t i = g_link_count; i-- > 0;) {
            PosixLink *link = g_links[i];
            if (strcmp(link->id, command->id)) continue;
            bool watcher = link->engine.watcher;
            bool same_relay = command->kind == LINK_ADD_RELAY && !watcher && !strcmp(link->published, command->published);
            bool same_watch = command->kind == LINK_WATCH && watcher;
            bool replaced_watch = same_watch && (link->runtime != command->runtime || strcmp(link->runtime_name, command->runtime_name));
            if (same_relay) {
                free(link->published);
                link->published = NULL;
            }
            if (command->kind == LINK_STOP || (command->kind == LINK_UNWATCH && watcher) || same_relay || replaced_watch)
                link_remove(i);
            else if (same_watch) keep_watcher = true;
        }
        if (command->kind == LINK_ADD_RELAY) {
            PosixLink *link = link_new(command, false);
            if (link) {
                command->listener = -1;
                link_set_served(command->published, true);
                link_set_sleeping(command->published, command->dormant);
            }
            else { close(command->listener); unlink(command->published); }
        } else if (command->kind == LINK_WATCH && !keep_watcher) {
            link_new(command, true);
        }
        free(command->runtime_name); free(command->inner); free(command->published);
    }
    free(commands);
    atomic_store(&g_link_active, g_link_count);
}

// Whether outershelld has links to running containers, which keep it running.
static bool container_links_active(void) {
    return atomic_load(&g_link_active) > 0;
}

// Adds the links' descriptors to a poll set, and shortens the timeout for their timers.
static size_t container_links_fill(struct pollfd *descriptors, size_t capacity, int *timeout_ms) {
    link_apply_commands();
    size_t count = 0;
    int64_t now = posix_now_ms();
#define LINK_ADD(fd_value, event_mask, link_value, slot_kind) do { \
        if (count < capacity && count < LINK_POLL_CAPACITY) { \
            descriptors[count] = (struct pollfd){.fd = (fd_value), .events = (short)(event_mask)}; \
            g_link_slots[count++] = (LinkSlot){(link_value), (slot_kind), (fd_value)}; } } while (0)
    if (g_link_wake[0] >= 0) LINK_ADD(g_link_wake[0], POLLIN, NULL, LINK_SLOT_WAKE);
    for (size_t l = 0; l < g_link_count; l++) {
        PosixLink *link = g_links[l];
        ContainerLink *engine = &link->engine;
        link_service(link);
        size_t pending;
        container_link_bridge_output(engine, &pending);
        if (link->listener >= 0) LINK_ADD(link->listener, POLLIN, link, LINK_SLOT_LISTENER);
        if (link->output >= 0) LINK_ADD(link->output, POLLIN, link, LINK_SLOT_OUTPUT);
        if (link->input >= 0 && pending) LINK_ADD(link->input, POLLOUT, link, LINK_SLOT_INPUT);
        for (size_t i = 0; i < container_link_stream_count(engine); i++) {
            ContainerLinkClient client;
            if (!container_link_client_at(engine, i, &client)) continue;
            short events = (short)((client.read ? POLLIN : 0) | (client.output_length ? POLLOUT : 0));
            LINK_ADD((int)(client.client - 1), events, link, LINK_SLOT_CLIENT);
        }
        int64_t wake = container_link_wake_at(engine);
        if (wake != LINK_NEVER && wake - now < *timeout_ms) *timeout_ms = wake > now ? (int)(wake - now) : 0;
    }
#undef LINK_ADD
    if (g_link_count && g_link_backstop_at - now < *timeout_ms) *timeout_ms = g_link_backstop_at > now ? (int)(g_link_backstop_at - now) : 0;
    return count;
}

static void link_read_bridge(PosixLink *link) {
    char buffer[65536];
    for (;;) {
        ssize_t count = read(link->output, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (count <= 0) {
            link_stop_bridge(link);
            return;
        }
        container_link_bridge_data(&link->engine, buffer, (size_t)count, posix_now_ms());
    }
}

static void link_read_client(PosixLink *link, int fd) {
    char buffer[65536];
    uint64_t client = (uint64_t)fd + 1;
    ssize_t count = read(fd, buffer, sizeof(buffer));
    if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return;
    if (count < 0) link_close_client(link, client);
    else if (count == 0) container_link_client_eof(&link->engine, client);
    else container_link_client_data(&link->engine, client, buffer, (size_t)count);
}

// Handles the links' ready descriptors and timers. Returns true when a watched
// container changed, or the periodic backstop is due, so the snapshot should refresh.
static bool container_links_dispatch(const struct pollfd *descriptors, size_t count) {
    for (size_t i = 0; i < count; i++) {
        short revents = descriptors[i].revents;
        LinkSlot slot = g_link_slots[i];
        if (!revents || slot.kind == LINK_SLOT_WAKE) continue;
        PosixLink *link = slot.link;
        bool known = false;
        for (size_t l = 0; l < g_link_count; l++) known = known || g_links[l] == link;
        if (!known) continue;
        if (slot.kind == LINK_SLOT_LISTENER) {
            int client = posix_accept(link->listener);
            if (client >= 0 && !container_link_client_connected(&link->engine, (uint64_t)client + 1, posix_now_ms()))
                close(client);
        } else if (slot.kind == LINK_SLOT_OUTPUT) {
            if (link->output == slot.fd) link_read_bridge(link);
        } else if (slot.kind == LINK_SLOT_CLIENT) {
            ContainerLinkClient client;
            bool present = false;
            for (size_t s = 0; s < container_link_stream_count(&link->engine) && !present; s++)
                present = container_link_client_at(&link->engine, s, &client) && client.client == (uint64_t)slot.fd + 1;
            if (present && (revents & POLLIN) && client.read) link_read_client(link, slot.fd);
            else if (present && (revents & (POLLHUP | POLLERR | POLLNVAL))) link_close_client(link, client.client);
        }
    }
    bool refresh = false;
    for (size_t l = 0; l < g_link_count; l++) {
        link_service(g_links[l]);
        refresh = container_link_take_changed(&g_links[l]->engine) || refresh;
    }
    int64_t now = posix_now_ms();
    if (g_link_count && now >= g_link_backstop_at) {
        g_link_backstop_at = now + LINK_BACKSTOP_MS;
        refresh = true;
    }
    return refresh;
}
