#define _GNU_SOURCE

#include "OuterService.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

enum {
    OUTER_SERVICE_MAX_LINE = 8192,
    OUTER_SERVICE_MAX_ITEMS = 128,
    OUTER_SERVICE_PROBE_INTERVAL_MS = 250,
    OUTER_SERVICE_PROBE_TIMEOUT_MS = 2000,
    OUTER_SERVICE_FORWARD_BUFFER = 65536,
    OUTER_SERVICE_MAX_FORWARDS = 128,
    OUTER_SERVICE_FORWARD_WAIT_MS = 120000,
};

typedef enum { START_MANUAL, START_EAGER, START_SOCKET } StartMode;
typedef enum { RESTART_NEVER, RESTART_ON_FAILURE, RESTART_ALWAYS } RestartMode;
typedef enum { SOCKET_UNIX, SOCKET_TCP } SocketType;
// How a service shows that it is ready: it answers an HTTP request with any
// status, or it accepts a connection.
typedef enum { READY_HTTP, READY_CONNECT } ReadyMode;
typedef enum { PROBE_IDLE, PROBE_CONNECTING, PROBE_READING } ProbePhase;

// A connection to a forwarded socket, and the connection to the server it is
// joined to. Until the server is ready, server is -1 and the connection waits.
typedef struct {
    int client, server;
    uint64_t accepted_ms;
    bool connected, client_done, server_done, client_shut, server_shut, pending;
    size_t to_server_length, to_server_sent, to_client_length, to_client_sent;
    char to_server[OUTER_SERVICE_FORWARD_BUFFER], to_client[OUTER_SERVICE_FORWARD_BUFFER];
} ServiceForward;

typedef struct {
    char *name;
    SocketType type;
    char *path;
    char *address;
    uint16_t port;
    mode_t mode;
    int backlog;
    int fd;
    bool saw_type;
    bool saw_path;
    bool saw_address;
    bool saw_port;
    bool saw_mode;
    bool saw_backlog;
} ServiceSocket;

typedef struct {
    char *id;
    char *source_path;
    char *name;
    char *executable;
    char *working_directory;
    char *log_path;
    char **arguments;
    size_t argument_count;
    char **environment;
    size_t environment_count;
    char **pass_environment;
    size_t pass_environment_count;
    bool inherit_environment;
    bool essential;
    bool needs_address;
    char *address;
    StartMode start_mode;
    RestartMode restart_mode;
    unsigned restart_delay_ms;
    unsigned stop_timeout_ms;
    ServiceSocket *sockets;
    size_t socket_count;
    // A server on 127.0.0.1:tcp_port or on its own ready_socket. When the
    // service has a forward_socket, outershelld listens there from the time the
    // service loads, starts the server on the first connection, and joins each
    // connection to the server once it is ready.
    unsigned tcp_port;
    char *forward_socket;
    char *ready_socket;
    ReadyMode ready_mode;

    pid_t pid;
    bool ready;
    ProbePhase probe_phase;
    int probe_fd;
    uint64_t probe_at_ms, probe_deadline_ms;
    char probe_reply[64];
    size_t probe_reply_length;
    int forward_listener;
    ServiceForward **forwards;
    size_t forward_count;
    bool desired_running;
    bool stopping;
    bool restart_after_stop;
    bool failed;
    int exit_status;
    uint64_t restart_at_ms;
    uint64_t stop_deadline_ms;
    const char *state;
} OuterService;

struct OuterServiceManager {
    char *services_directory;
    char *launcher_path;
    char *api_socket_path;
    OuterServiceEventCallback event_callback;
    void *event_context;
    OuterServiceEnvironmentCallback environment_callback;
    void *environment_context;
    OuterServiceAddressCallback address_callback;
    void *address_context;
    OuterService *services;
    size_t service_count;
    pthread_mutex_t mutex;
    pthread_t thread;
    bool thread_started;
    bool shutting_down;
    int exit_status;
    int wake_pipe[2];
    uint64_t configuration_version;
};

static uint64_t monotonic_ms(void) {
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) return 0;
    return (uint64_t)value.tv_sec * 1000u + (uint64_t)value.tv_nsec / 1000000u;
}

static char *duplicate_string(const char *value) {
    char *copy = strdup(value ? value : "");
    return copy;
}

static char *trim(char *value) {
    while (*value && isspace((unsigned char)*value)) value++;
    char *end = value + strlen(value);
    while (end > value && isspace((unsigned char)end[-1])) end--;
    *end = '\0';
    return value;
}

static bool valid_identifier(const char *value) {
    if (!value || !value[0]) return false;
    for (const unsigned char *cursor = (const unsigned char *)value; *cursor; cursor++) {
        if (!(isalnum(*cursor) || *cursor == '.' || *cursor == '_' || *cursor == '-')) return false;
    }
    return true;
}

static bool append_string(char ***items, size_t *count, const char *value) {
    if (*count >= OUTER_SERVICE_MAX_ITEMS) return false;
    char **resized = realloc(*items, (*count + 1) * sizeof(char *));
    if (!resized) return false;
    resized[*count] = duplicate_string(value);
    if (!resized[*count]) {
        *items = resized;
        return false;
    }
    *items = resized;
    (*count)++;
    return true;
}

static void free_strings(char **items, size_t count) {
    for (size_t index = 0; index < count; index++) free(items[index]);
    free(items);
}

static void free_null_terminated_strings(char **items) {
    size_t count = 0;
    if (items) while (items[count]) count++;
    free_strings(items, count);
}

static void close_service_sockets(OuterService *service, bool unlink_paths) {
    for (size_t index = 0; index < service->socket_count; index++) {
        ServiceSocket *socket_definition = &service->sockets[index];
        if (socket_definition->fd >= 0) close(socket_definition->fd);
        socket_definition->fd = -1;
        if (unlink_paths && socket_definition->type == SOCKET_UNIX && socket_definition->path) {
            unlink(socket_definition->path);
        }
    }
}

static bool service_checks_readiness(const OuterService *service) {
    return service->tcp_port || service->ready_socket;
}

static void close_forward(ServiceForward *forward) {
    if (forward->client >= 0) close(forward->client);
    if (forward->server >= 0) close(forward->server);
    free(forward);
}

// Stops probing a service's readiness.
static void stop_probing(OuterService *service) {
    if (service->probe_fd >= 0) close(service->probe_fd);
    service->probe_fd = -1;
    service->probe_phase = PROBE_IDLE;
    service->ready = false;
}

// Closes a service's forwarded connections, including those waiting for it to
// be ready, and stops probing its readiness. Its ForwardSocket keeps listening.
static void stop_forwarding(OuterService *service) {
    for (size_t index = 0; index < service->forward_count; index++) close_forward(service->forwards[index]);
    free(service->forwards);
    service->forwards = NULL;
    service->forward_count = 0;
    stop_probing(service);
}

static void close_forward_listener(OuterService *service) {
    if (service->forward_listener >= 0) {
        close(service->forward_listener);
        if (service->forward_socket) unlink(service->forward_socket);
    }
    service->forward_listener = -1;
}

static void free_service_definition(OuterService *service, bool unlink_paths) {
    if (!service) return;
    stop_forwarding(service);
    close_forward_listener(service);
    free(service->forward_socket);
    free(service->ready_socket);
    close_service_sockets(service, unlink_paths);
    free(service->id);
    free(service->source_path);
    free(service->name);
    free(service->executable);
    free(service->working_directory);
    free(service->log_path);
    free(service->address);
    free_strings(service->arguments, service->argument_count);
    free_strings(service->environment, service->environment_count);
    free_strings(service->pass_environment, service->pass_environment_count);
    for (size_t index = 0; index < service->socket_count; index++) {
        free(service->sockets[index].name);
        free(service->sockets[index].path);
        free(service->sockets[index].address);
    }
    free(service->sockets);
    memset(service, 0, sizeof(*service));
}

static void free_service(OuterService *service) {
    free_service_definition(service, true);
}

static bool parse_boolean(const char *value, bool *result) {
    if (strcasecmp(value, "true") == 0 || strcmp(value, "1") == 0) {
        *result = true;
        return true;
    }
    if (strcasecmp(value, "false") == 0 || strcmp(value, "0") == 0) {
        *result = false;
        return true;
    }
    return false;
}

static bool parse_unsigned(const char *value, unsigned maximum, unsigned *result) {
    if (!value || !value[0] || value[0] == '-') return false;
    char *end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(value, &end, 10);
    if (errno || !end || *end || parsed > maximum) return false;
    *result = (unsigned)parsed;
    return true;
}

static bool set_once(char **destination, const char *value) {
    if (*destination) return false;
    *destination = duplicate_string(value);
    return *destination != NULL;
}

static ServiceSocket *append_socket(OuterService *service, const char *name) {
    if (service->socket_count >= OUTER_SERVICE_MAX_ITEMS || !valid_identifier(name)) return NULL;
    for (size_t index = 0; index < service->socket_count; index++) {
        if (strcmp(service->sockets[index].name, name) == 0) return NULL;
    }
    ServiceSocket *resized = realloc(service->sockets,
                                     (service->socket_count + 1) * sizeof(ServiceSocket));
    if (!resized) return NULL;
    service->sockets = resized;
    ServiceSocket *result = &service->sockets[service->socket_count++];
    memset(result, 0, sizeof(*result));
    result->name = duplicate_string(name);
    result->type = SOCKET_UNIX;
    result->mode = 0600;
    result->backlog = 64;
    result->fd = -1;
    return result->name ? result : NULL;
}

static bool valid_environment_assignment(const char *value) {
    const char *equals = strchr(value, '=');
    if (!equals || equals == value) return false;
    for (const char *cursor = value; cursor < equals; cursor++) {
        if (cursor == value) {
            if (!(isalpha((unsigned char)*cursor) || *cursor == '_')) return false;
        } else if (!(isalnum((unsigned char)*cursor) || *cursor == '_')) {
            return false;
        }
    }
    return true;
}

static bool parse_service_file(const char *path,
                               const char *service_id,
                               OuterService *service,
                               char *error,
                               size_t error_size) {
    memset(service, 0, sizeof(*service));
    service->restart_delay_ms = 1000;
    service->stop_timeout_ms = 10000;
    service->start_mode = START_MANUAL;
    service->restart_mode = RESTART_ON_FAILURE;
    service->state = "stopped";
    service->probe_fd = -1;
    service->forward_listener = -1;
    service->id = duplicate_string(service_id);
    service->source_path = duplicate_string(path);
    if (!service->id || !service->source_path) goto allocation_error;

    FILE *file = fopen(path, "r");
    if (!file) {
        snprintf(error, error_size, "%s: %s", path, strerror(errno));
        free_service(service);
        return false;
    }

    enum { SECTION_NONE, SECTION_SERVICE, SECTION_SOCKET } section = SECTION_NONE;
    ServiceSocket *current_socket = NULL;
    bool saw_format = false;
    bool saw_needs_address = false;
    bool saw_environment_policy = false;
    bool saw_start = false;
    bool saw_restart = false;
    bool saw_restart_delay = false;
    bool saw_stop_timeout = false;
    bool saw_essential = false;
    bool saw_ready = false;
    char line[OUTER_SERVICE_MAX_LINE];
    unsigned line_number = 0;
    while (fgets(line, sizeof(line), file)) {
        line_number++;
        if (!strchr(line, '\n') && !feof(file)) {
            snprintf(error, error_size, "%s:%u: line is too long", path, line_number);
            goto parse_error;
        }
        char *text = trim(line);
        if (!text[0] || text[0] == '#' || text[0] == ';') continue;
        if (text[0] == '[') {
            size_t length = strlen(text);
            if (length < 3 || text[length - 1] != ']') {
                snprintf(error, error_size, "%s:%u: malformed section", path, line_number);
                goto parse_error;
            }
            text[length - 1] = '\0';
            const char *name = text + 1;
            if (strcmp(name, "Service") == 0) {
                section = SECTION_SERVICE;
                current_socket = NULL;
            } else if (strncmp(name, "Socket.", 7) == 0 && name[7]) {
                current_socket = append_socket(service, name + 7);
                if (!current_socket) {
                    snprintf(error, error_size, "%s:%u: invalid or duplicate socket section", path, line_number);
                    goto parse_error;
                }
                section = SECTION_SOCKET;
            } else {
                snprintf(error, error_size, "%s:%u: unknown section [%s]", path, line_number, name);
                goto parse_error;
            }
            continue;
        }

        char *equals = strchr(text, '=');
        if (!equals || section == SECTION_NONE) {
            snprintf(error, error_size, "%s:%u: expected Key=Value inside a section", path, line_number);
            goto parse_error;
        }
        *equals = '\0';
        char *key = trim(text);
        char *value = trim(equals + 1);
        if (!key[0]) {
            snprintf(error, error_size, "%s:%u: empty key", path, line_number);
            goto parse_error;
        }

        bool ok = false;
        if (section == SECTION_SERVICE) {
            if (strcmp(key, "Format") == 0) {
                ok = !saw_format && strcmp(value, "1") == 0;
                saw_format = ok;
            } else if (strcmp(key, "Name") == 0) {
                ok = value[0] && set_once(&service->name, value);
            } else if (strcmp(key, "Executable") == 0) {
                ok = value[0] == '/' && set_once(&service->executable, value);
            } else if (strcmp(key, "Argument") == 0) {
                ok = append_string(&service->arguments, &service->argument_count, value);
            } else if (strcmp(key, "WorkingDirectory") == 0) {
                ok = value[0] == '/' && set_once(&service->working_directory, value);
            } else if (strcmp(key, "Environment") == 0) {
                ok = valid_environment_assignment(value) &&
                     append_string(&service->environment, &service->environment_count, value);
            } else if (strcmp(key, "PassEnvironment") == 0) {
                ok = valid_identifier(value) && !strchr(value, '.') && !strchr(value, '-') &&
                     append_string(&service->pass_environment, &service->pass_environment_count, value);
            } else if (strcmp(key, "EnvironmentPolicy") == 0) {
                if (!saw_environment_policy && strcmp(value, "clean") == 0) ok = true;
                else if (!saw_environment_policy && strcmp(value, "inherit") == 0) {
                    service->inherit_environment = true;
                    ok = true;
                }
                saw_environment_policy = ok;
            } else if (strcmp(key, "Start") == 0) {
                if (!saw_start && strcmp(value, "manual") == 0) {
                    service->start_mode = START_MANUAL;
                    ok = true;
                } else if (!saw_start && strcmp(value, "eager") == 0) {
                    service->start_mode = START_EAGER;
                    ok = true;
                } else if (!saw_start && strcmp(value, "socket") == 0) {
                    service->start_mode = START_SOCKET;
                    ok = true;
                }
                saw_start = ok;
            } else if (strcmp(key, "Restart") == 0) {
                if (!saw_restart && strcmp(value, "never") == 0) {
                    service->restart_mode = RESTART_NEVER;
                    ok = true;
                } else if (!saw_restart && strcmp(value, "on-failure") == 0) {
                    service->restart_mode = RESTART_ON_FAILURE;
                    ok = true;
                } else if (!saw_restart && strcmp(value, "always") == 0) {
                    service->restart_mode = RESTART_ALWAYS;
                    ok = true;
                }
                saw_restart = ok;
            } else if (strcmp(key, "RestartDelayMilliseconds") == 0) {
                ok = !saw_restart_delay && parse_unsigned(value, 3600000, &service->restart_delay_ms);
                saw_restart_delay = ok;
            } else if (strcmp(key, "StopTimeoutMilliseconds") == 0) {
                ok = !saw_stop_timeout && parse_unsigned(value, 3600000, &service->stop_timeout_ms);
                saw_stop_timeout = ok;
            } else if (strcmp(key, "LogPath") == 0) {
                ok = value[0] == '/' && set_once(&service->log_path, value);
            } else if (strcmp(key, "Essential") == 0) {
                ok = !saw_essential && parse_boolean(value, &service->essential);
                saw_essential = ok;
            } else if (strcmp(key, "NeedsAddress") == 0) {
                ok = !saw_needs_address && parse_boolean(value, &service->needs_address);
                saw_needs_address = ok;
            } else if (strcmp(key, "TcpPort") == 0) {
                ok = !service->tcp_port && parse_unsigned(value, 65535, &service->tcp_port) && service->tcp_port > 0;
            } else if (strcmp(key, "ForwardSocket") == 0) {
                ok = value[0] == '/' && strlen(value) < sizeof(((struct sockaddr_un *)0)->sun_path) &&
                     set_once(&service->forward_socket, value);
            } else if (strcmp(key, "ReadySocket") == 0) {
                ok = value[0] == '/' && strlen(value) < sizeof(((struct sockaddr_un *)0)->sun_path) &&
                     set_once(&service->ready_socket, value);
            } else if (strcmp(key, "Ready") == 0) {
                if (!saw_ready && strcmp(value, "http") == 0) {
                    service->ready_mode = READY_HTTP;
                    ok = true;
                } else if (!saw_ready && strcmp(value, "connect") == 0) {
                    service->ready_mode = READY_CONNECT;
                    ok = true;
                }
                saw_ready = ok;
            }
        } else if (current_socket) {
            if (strcmp(key, "Type") == 0) {
                if (!current_socket->saw_type && strcmp(value, "unix") == 0) {
                    current_socket->type = SOCKET_UNIX;
                    ok = true;
                } else if (!current_socket->saw_type && strcmp(value, "tcp") == 0) {
                    current_socket->type = SOCKET_TCP;
                    ok = true;
                }
                current_socket->saw_type = ok;
            } else if (strcmp(key, "Path") == 0) {
                ok = !current_socket->saw_path && value[0] == '/' && set_once(&current_socket->path, value);
                current_socket->saw_path = ok;
            } else if (strcmp(key, "Address") == 0) {
                ok = !current_socket->saw_address && set_once(&current_socket->address, value);
                current_socket->saw_address = ok;
            } else if (strcmp(key, "Port") == 0) {
                unsigned port = 0;
                ok = !current_socket->saw_port && parse_unsigned(value, 65535, &port) && port > 0;
                current_socket->port = (uint16_t)port;
                current_socket->saw_port = ok;
            } else if (strcmp(key, "Mode") == 0) {
                char *end = NULL;
                errno = 0;
                unsigned long mode = strtoul(value, &end, 8);
                ok = !current_socket->saw_mode && !errno && end && !*end && mode <= 0777;
                current_socket->mode = (mode_t)mode;
                current_socket->saw_mode = ok;
            } else if (strcmp(key, "Backlog") == 0) {
                unsigned backlog = 0;
                ok = !current_socket->saw_backlog && parse_unsigned(value, 65535, &backlog) && backlog > 0;
                current_socket->backlog = (int)backlog;
                current_socket->saw_backlog = ok;
            }
        }
        if (!ok) {
            snprintf(error, error_size, "%s:%u: invalid, duplicate, or unknown key %s", path, line_number, key);
            goto parse_error;
        }
    }

    if (ferror(file)) {
        snprintf(error, error_size, "%s: read failed", path);
        goto parse_error;
    }
    fclose(file);
    if (!saw_format || !service->executable) {
        snprintf(error, error_size, "%s: [Service] requires Format=1 and Executable", path);
        free_service(service);
        return false;
    }
    if ((service->tcp_port && service->ready_socket) || (service->tcp_port && !service->forward_socket)) {
        snprintf(error, error_size, "%s: TcpPort needs ForwardSocket, and can't be combined with ReadySocket", path);
        free_service(service);
        return false;
    }
    if (service->forward_socket && !service->tcp_port && !service->ready_socket) {
        snprintf(error, error_size, "%s: ForwardSocket needs TcpPort or ReadySocket", path);
        free_service(service);
        return false;
    }
    if (service->forward_socket && service->ready_socket && strcmp(service->forward_socket, service->ready_socket) == 0) {
        snprintf(error, error_size, "%s: ForwardSocket and ReadySocket must be different paths", path);
        free_service(service);
        return false;
    }
    if (service->start_mode == START_SOCKET && service->socket_count == 0) {
        snprintf(error, error_size, "%s: Start=socket requires at least one [Socket.name] section", path);
        free_service(service);
        return false;
    }
    for (size_t index = 0; index < service->socket_count; index++) {
        ServiceSocket *socket_definition = &service->sockets[index];
        if ((socket_definition->type == SOCKET_UNIX && !socket_definition->path) ||
            (socket_definition->type == SOCKET_TCP && !socket_definition->port)) {
            snprintf(error, error_size, "%s: socket %s is missing its Path or Port", path, socket_definition->name);
            free_service(service);
            return false;
        }
        if (socket_definition->type == SOCKET_TCP && !socket_definition->address) {
            socket_definition->address = duplicate_string("127.0.0.1");
            if (!socket_definition->address) goto allocation_error;
        }
    }
    if (!service->name) service->name = duplicate_string(service_id);
    if (!service->name) goto allocation_error;
    return true;

parse_error:
    fclose(file);
    free_service(service);
    return false;
allocation_error:
    snprintf(error, error_size, "%s: out of memory", path);
    free_service(service);
    return false;
}

static bool ensure_parent_directory(const char *path, char *error, size_t error_size) {
    char *copy = duplicate_string(path);
    if (!copy) return false;
    char *slash = strrchr(copy, '/');
    if (!slash || slash == copy) {
        free(copy);
        return true;
    }
    *slash = '\0';
    for (char *cursor = copy + 1; ; cursor++) {
        if (*cursor == '/' || *cursor == '\0') {
            char saved = *cursor;
            *cursor = '\0';
            if (mkdir(copy, 0755) != 0 && errno != EEXIST) {
                snprintf(error, error_size, "mkdir %s: %s", copy, strerror(errno));
                free(copy);
                return false;
            }
            *cursor = saved;
            if (!saved) break;
        }
    }
    free(copy);
    return true;
}

static bool make_listener(ServiceSocket *definition, char *error, size_t error_size) {
    int fd = -1;
    if (definition->type == SOCKET_UNIX) {
        if (strlen(definition->path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
            snprintf(error, error_size, "Unix socket path is too long: %s", definition->path);
            return false;
        }
        if (!ensure_parent_directory(definition->path, error, error_size)) return false;
        struct stat existing;
        if (lstat(definition->path, &existing) == 0) {
            if (!S_ISSOCK(existing.st_mode)) {
                snprintf(error, error_size, "refusing to replace non-socket path %s", definition->path);
                return false;
            }
            if (unlink(definition->path) != 0) {
                snprintf(error, error_size, "unlink %s: %s", definition->path, strerror(errno));
                return false;
            }
        } else if (errno != ENOENT) {
            snprintf(error, error_size, "stat %s: %s", definition->path, strerror(errno));
            return false;
        }
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_un address;
            memset(&address, 0, sizeof(address));
            address.sun_family = AF_UNIX;
            snprintf(address.sun_path, sizeof(address.sun_path), "%s", definition->path);
            if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 ||
                chmod(definition->path, definition->mode) != 0) {
                snprintf(error, error_size, "bind %s: %s", definition->path, strerror(errno));
                close(fd);
                unlink(definition->path);
                return false;
            }
        }
    } else {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            int reuse = 1;
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            struct sockaddr_in address;
            memset(&address, 0, sizeof(address));
            address.sin_family = AF_INET;
            address.sin_port = htons(definition->port);
            if (inet_pton(AF_INET, definition->address, &address.sin_addr) != 1) {
                snprintf(error, error_size, "invalid IPv4 socket address %s", definition->address);
                close(fd);
                return false;
            }
            if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
                snprintf(error, error_size, "bind %s:%u: %s", definition->address,
                         (unsigned)definition->port, strerror(errno));
                close(fd);
                return false;
            }
        }
    }
    if (fd < 0) {
        snprintf(error, error_size, "socket: %s", strerror(errno));
        return false;
    }
    if (listen(fd, definition->backlog) != 0) {
        snprintf(error, error_size, "listen: %s", strerror(errno));
        close(fd);
        return false;
    }
    fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC);
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    definition->fd = fd;
    return true;
}

static void notify_service(OuterServiceManager *manager, OuterService *service) {
    if (manager->event_callback) manager->event_callback(manager->event_context, service->id);
}

static bool service_environment_defines(const OuterService *service, const char *name) {
    size_t name_length = strlen(name);
    for (size_t index = 0; index < service->environment_count; index++) {
        const char *entry = service->environment[index];
        if (strncmp(entry, name, name_length) == 0 && entry[name_length] == '=') return true;
    }
    return false;
}

static bool strings_define(char **entries, const char *name, size_t name_length) {
    for (size_t index = 0; entries && entries[index]; index++) {
        if (strncmp(entries[index], name, name_length) == 0 && entries[index][name_length] == '=') return true;
    }
    return false;
}

// Whether a variable of the manager's own environment is replaced by one that
// the service is given, or describes the manager's own socket activation.
static bool inherited_variable_replaced(const OuterServiceManager *manager,
                                        const OuterService *service,
                                        char **extra,
                                        const char *entry) {
    const char *separator = strchr(entry, '=');
    if (!separator || separator == entry) return true;
    size_t name_length = (size_t)(separator - entry);
    char name[256];
    if (name_length >= sizeof(name)) return false;
    memcpy(name, entry, name_length);
    name[name_length] = 0;
    static const char *const manager_variables[] = {"LISTEN_PID", "LISTEN_FDS", "LISTEN_FDNAMES", NULL};
    for (const char *const *variable = manager_variables; *variable; variable++) {
        if (strcmp(name, *variable) == 0) return true;
    }
    if (strcmp(name, "OUTERSHELLD_API_SOCKET") == 0 && manager->api_socket_path && manager->api_socket_path[0]) return true;
    return service_environment_defines(service, name) || strings_define(extra, name, name_length);
}

static char **build_environment(const OuterServiceManager *manager,
                                const OuterService *service,
                                size_t socket_count) {
    size_t inherited_count = 0;
    if (service->inherit_environment) while (environ[inherited_count]) inherited_count++;
    char **extra = manager->environment_callback
        ? manager->environment_callback(manager->environment_context, service->id)
        : NULL;
    size_t extra_count = 0;
    while (extra && extra[extra_count]) extra_count++;
    size_t capacity = inherited_count + service->pass_environment_count +
                      service->environment_count + extra_count + 7;
    char **result = calloc(capacity, sizeof(char *));
    if (!result) {
        free_strings(extra, extra_count);
        return NULL;
    }
    size_t count = 0;
    if (service->inherit_environment) {
        for (size_t index = 0; index < inherited_count; index++) {
            if (inherited_variable_replaced(manager, service, extra, environ[index])) continue;
            result[count++] = duplicate_string(environ[index]);
        }
    } else {
        const char *path = getenv("PATH");
        char buffer[4096];
        snprintf(buffer, sizeof(buffer), "PATH=%s", path ? path : "/usr/local/bin:/usr/bin:/bin");
        result[count++] = duplicate_string(buffer);
        for (size_t index = 0; index < service->pass_environment_count; index++) {
            const char *value = getenv(service->pass_environment[index]);
            if (!value) continue;
            size_t length = strlen(service->pass_environment[index]) + strlen(value) + 2;
            result[count] = malloc(length);
            if (result[count]) snprintf(result[count++], length, "%s=%s", service->pass_environment[index], value);
        }
    }
    if (manager->api_socket_path && manager->api_socket_path[0] &&
        !service_environment_defines(service, "OUTERSHELLD_API_SOCKET")) {
        size_t length = strlen("OUTERSHELLD_API_SOCKET=") + strlen(manager->api_socket_path) + 1;
        result[count] = malloc(length);
        if (result[count]) {
            snprintf(result[count++], length, "OUTERSHELLD_API_SOCKET=%s", manager->api_socket_path);
        }
    }
    for (size_t index = 0; index < extra_count; index++) {
        const char *separator = strchr(extra[index], '=');
        if (!separator) continue;
        char name[256];
        size_t name_length = (size_t)(separator - extra[index]);
        if (name_length == 0 || name_length >= sizeof(name)) continue;
        memcpy(name, extra[index], name_length);
        name[name_length] = 0;
        if (!service_environment_defines(service, name)) result[count++] = duplicate_string(extra[index]);
    }
    free_strings(extra, extra_count);
    for (size_t index = 0; index < service->environment_count; index++) {
        result[count++] = duplicate_string(service->environment[index]);
    }
    if (socket_count) {
        char fds[64];
        snprintf(fds, sizeof(fds), "LISTEN_FDS=%zu", socket_count);
        result[count++] = duplicate_string(fds);
        size_t names_length = strlen("LISTEN_FDNAMES=") + 1;
        for (size_t index = 0; index < service->socket_count; index++) {
            names_length += strlen(service->sockets[index].name) + 1;
        }
        char *names = malloc(names_length);
        if (names) {
            snprintf(names, names_length, "LISTEN_FDNAMES=");
            for (size_t index = 0; index < service->socket_count; index++) {
                if (index) strcat(names, ":");
                strcat(names, service->sockets[index].name);
            }
            result[count++] = names;
        }
    }
    for (size_t index = 0; index < count; index++) {
        if (!result[index]) {
            free_strings(result, count);
            return NULL;
        }
    }
    return result;
}

static bool spawn_service(OuterServiceManager *manager,
                          OuterService *service,
                          char *error,
                          size_t error_size) {
    size_t argc = 3 + service->argument_count;
    char **argv = calloc(argc + 1, sizeof(char *));
    if (!argv) goto allocation_error;
    argv[0] = manager->launcher_path;
    argv[1] = "--outerservice-exec";
    argv[2] = service->executable;
    for (size_t index = 0; index < service->argument_count; index++) argv[3 + index] = service->arguments[index];

    char **environment = build_environment(manager, service, service->socket_count);
    if (!environment) {
        free(argv);
        goto allocation_error;
    }
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);

    int *copies = calloc(service->socket_count, sizeof(int));
    if (service->socket_count && !copies) {
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attributes);
        free_null_terminated_strings(environment);
        free(argv);
        goto allocation_error;
    }
    for (size_t index = 0; index < service->socket_count; index++) copies[index] = -1;
    bool actions_ok = true;
    int log_fd = -1;
    for (size_t index = 0; index < service->socket_count; index++) {
        copies[index] = fcntl(service->sockets[index].fd, F_DUPFD_CLOEXEC, 64);
        if (copies[index] < 0 || posix_spawn_file_actions_adddup2(&actions, copies[index], 3 + (int)index) != 0) {
            actions_ok = false;
            break;
        }
        posix_spawn_file_actions_addclose(&actions, copies[index]);
    }
    if (service->working_directory) {
        /* The child helper applies this portably before exec. */
        size_t length = strlen(service->working_directory) + 25;
        char *entry = malloc(length);
        if (!entry) actions_ok = false;
        else {
            snprintf(entry, length, "OUTERSERVICE_CHDIR=%s", service->working_directory);
            size_t count = 0;
            while (environment[count]) count++;
            environment[count] = entry;
        }
    }
    if (service->log_path && actions_ok) {
        if (!ensure_parent_directory(service->log_path, error, error_size)) actions_ok = false;
        else {
            log_fd = open(service->log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (log_fd < 0) {
                snprintf(error, error_size, "open %s: %s", service->log_path, strerror(errno));
                actions_ok = false;
            } else {
                int action_result = posix_spawn_file_actions_adddup2(&actions, log_fd, STDOUT_FILENO);
                if (action_result == 0) {
                    action_result = posix_spawn_file_actions_adddup2(&actions, log_fd, STDERR_FILENO);
                }
                if (action_result == 0) {
                    action_result = posix_spawn_file_actions_addclose(&actions, log_fd);
                }
                if (action_result != 0) {
                    snprintf(error, error_size, "redirect %s: %s",
                             service->log_path, strerror(action_result));
                    actions_ok = false;
                }
            }
        }
    }
    short flags = POSIX_SPAWN_SETPGROUP;
    posix_spawnattr_setflags(&attributes, flags);
    posix_spawnattr_setpgroup(&attributes, 0);

    pid_t pid = 0;
    int spawn_result = actions_ok ? posix_spawn(&pid, manager->launcher_path, &actions,
                                                &attributes, argv, environment) : EINVAL;
    for (size_t index = 0; index < service->socket_count; index++) {
        if (copies[index] >= 0) close(copies[index]);
    }
    if (log_fd >= 0) close(log_fd);
    free(copies);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    free_null_terminated_strings(environment);
    free(argv);
    if (spawn_result != 0) {
        if (!error[0]) snprintf(error, error_size, "start %s: %s", service->id, strerror(spawn_result));
        return false;
    }
    service->pid = pid;
    service->stopping = false;
    service->failed = false;
    stop_probing(service);
    service->probe_at_ms = monotonic_ms();
    service->state = service_checks_readiness(service) ? "starting" : "running";
    notify_service(manager, service);
    return true;

allocation_error:
    snprintf(error, error_size, "start %s: out of memory", service->id);
    return false;
}

static void request_stop(OuterServiceManager *manager, OuterService *service, bool restart) {
    service->desired_running = restart;
    service->restart_after_stop = restart;
    if (service->pid > 0 && !service->stopping) {
        stop_forwarding(service);
        kill(-service->pid, SIGTERM);
        service->stopping = true;
        service->stop_deadline_ms = monotonic_ms() + service->stop_timeout_ms;
        service->state = "stopping";
        notify_service(manager, service);
    } else if (service->pid <= 0) {
        service->state = restart ? "starting" : "stopped";
        service->restart_at_ms = monotonic_ms();
    }
}

static void handle_exit(OuterServiceManager *manager, OuterService *service, int wait_status) {
    stop_forwarding(service);
    bool clean = WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0;
    service->exit_status = WIFEXITED(wait_status) ? WEXITSTATUS(wait_status) :
                           (WIFSIGNALED(wait_status) ? 128 + WTERMSIG(wait_status) : 1);
    service->pid = 0;
    bool explicitly_stopped = service->stopping && !service->restart_after_stop;
    bool should_restart = service->restart_after_stop ||
                          (!explicitly_stopped && service->restart_mode == RESTART_ALWAYS) ||
                          (!explicitly_stopped && service->restart_mode == RESTART_ON_FAILURE && !clean);
    bool activation_backoff = !explicitly_stopped && !clean &&
                              (service->start_mode == START_SOCKET || service->forward_socket);
    service->stopping = false;
    service->restart_after_stop = false;
    service->desired_running = should_restart;
    service->failed = !clean && !should_restart;
    service->restart_at_ms = monotonic_ms() +
                             ((should_restart || activation_backoff) ? service->restart_delay_ms : 0);
    service->state = should_restart ? "waiting-to-restart" : (service->failed ? "failed" : "stopped");
    notify_service(manager, service);
    if (service->essential && !manager->shutting_down && !should_restart) {
        manager->exit_status = service->exit_status ? service->exit_status : 1;
        manager->shutting_down = true;
    }
}

/* Returns whether a service may start now. One that needs an address it doesn't
 * have waits for outer_service_manager_address_changed. */
static bool resolve_address(OuterServiceManager *manager, OuterService *service) {
    if (!service->needs_address || !manager->address_callback) return true;
    free(service->address);
    service->address = manager->address_callback(manager->address_context, service->id);
    if (service->address) return true;
    service->restart_at_ms = UINT64_MAX;
    service->state = "waiting-for-address";
    notify_service(manager, service);
    return false;
}

// Readiness and forwarding. A service with TcpPort or ReadySocket counts as
// running once its server answers: any HTTP status line, or with Ready=connect,
// an accepted connection, checked every quarter second while the server runs.
// A ForwardSocket listens for as long as its service is loaded. A connection to
// it starts a stopped service, waits until the server is ready, and is then
// joined to a connection to the server's port or socket.

static int nonblocking_socket(int domain) {
    int fd = socket(domain, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) != 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Starts connecting to the server: its port, or its own socket.
static int connect_server(const OuterService *service) {
    int fd;
    int result;
    if (service->tcp_port) {
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)service->tcp_port)};
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        fd = nonblocking_socket(AF_INET);
        result = fd >= 0 ? connect(fd, (struct sockaddr *)&address, sizeof(address)) : -1;
    } else {
        struct sockaddr_un address = {.sun_family = AF_UNIX};
        snprintf(address.sun_path, sizeof(address.sun_path), "%s", service->ready_socket);
        fd = nonblocking_socket(AF_UNIX);
        result = fd >= 0 ? connect(fd, (struct sockaddr *)&address, sizeof(address)) : -1;
    }
    if (fd >= 0 && result != 0 && errno != EINPROGRESS) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static void probe_retry(OuterService *service, uint64_t now) {
    if (service->probe_fd >= 0) close(service->probe_fd);
    service->probe_fd = -1;
    service->probe_phase = PROBE_IDLE;
    service->probe_at_ms = now + OUTER_SERVICE_PROBE_INTERVAL_MS;
}

// Serves the forwarded socket, readable and writable only by root.
static int make_forward_listener(const char *path) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    struct stat existing;
    if (strlen(path) >= sizeof(address.sun_path)) return -1;
    if (lstat(path, &existing) == 0 && !S_ISSOCK(existing.st_mode)) return -1;
    unlink(path);
    char parent[sizeof(address.sun_path)];
    snprintf(parent, sizeof(parent), "%s", path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        mkdir(parent, 0700);
    }
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
    int fd = nonblocking_socket(AF_UNIX);
    mode_t previous = umask(0177);
    bool ok = fd >= 0 && bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0;
    umask(previous);
    ok = ok && chmod(path, 0600) == 0 && listen(fd, 128) == 0;
    if (!ok && fd >= 0) {
        close(fd);
        unlink(path);
        fd = -1;
    }
    return fd;
}

static bool open_forward_listener(OuterService *service, char *error, size_t error_size) {
    if (!service->forward_socket) return true;
    service->forward_listener = make_forward_listener(service->forward_socket);
    if (service->forward_listener >= 0) return true;
    snprintf(error, error_size, "cannot serve %s for %s: %s", service->forward_socket, service->id, strerror(errno));
    return false;
}

static void remove_forward(OuterService *service, size_t index) {
    close_forward(service->forwards[index]);
    service->forwards[index] = service->forwards[--service->forward_count];
}

static void probe_ready(OuterServiceManager *manager, OuterService *service) {
    if (service->probe_fd >= 0) close(service->probe_fd);
    service->probe_fd = -1;
    service->probe_phase = PROBE_IDLE;
    service->ready = true;
    service->state = "running";
    for (size_t index = service->forward_count; index-- > 0;) {
        ServiceForward *forward = service->forwards[index];
        if (forward->server >= 0) continue;
        forward->server = connect_server(service);
        if (forward->server < 0) remove_forward(service, index);
    }
    notify_service(manager, service);
}

// Whether the reply so far begins with an HTTP status line.
static bool probe_answered(const OuterService *service, bool *complete) {
    const char *reply = service->probe_reply;
    size_t length = service->probe_reply_length;
    *complete = length >= 12 || memchr(reply, '\n', length);
    if (length < 12 || memcmp(reply, "HTTP/", 5)) return false;
    const char *space = memchr(reply, ' ', length);
    return space && (size_t)(space - reply) + 4 <= length && isdigit((unsigned char)space[1]) &&
           isdigit((unsigned char)space[2]) && isdigit((unsigned char)space[3]);
}

static void probe_progress(OuterServiceManager *manager, OuterService *service, short revents, uint64_t now) {
    if (service->probe_phase == PROBE_CONNECTING && (revents & (POLLOUT | POLLERR | POLLHUP))) {
        int problem = 0;
        socklen_t size = sizeof(problem);
        if (getsockopt(service->probe_fd, SOL_SOCKET, SO_ERROR, &problem, &size) != 0 || problem) {
            probe_retry(service, now);
        } else if (service->ready_mode == READY_CONNECT) {
            probe_ready(manager, service);
        } else {
            char request[160];
            int length = snprintf(request, sizeof(request), "GET / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                                  service->tcp_port ? "127.0.0.1" : "localhost");
            if (send(service->probe_fd, request, (size_t)length, MSG_NOSIGNAL) != length) {
                probe_retry(service, now);
            } else {
                service->probe_phase = PROBE_READING;
                service->probe_reply_length = 0;
            }
        }
    } else if (service->probe_phase == PROBE_READING && (revents & (POLLIN | POLLERR | POLLHUP))) {
        ssize_t count = recv(service->probe_fd, service->probe_reply + service->probe_reply_length,
                             sizeof(service->probe_reply) - 1 - service->probe_reply_length, 0);
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        if (count > 0) service->probe_reply_length += (size_t)count;
        bool complete = false;
        if (probe_answered(service, &complete)) probe_ready(manager, service);
        else if (count <= 0 || complete) probe_retry(service, now);
    }
}

static void probe_start(OuterService *service, uint64_t now) {
    if (service->pid <= 0 || service->stopping || service->ready || !service_checks_readiness(service) ||
        service->probe_phase != PROBE_IDLE || now < service->probe_at_ms)
        return;
    service->probe_fd = connect_server(service);
    if (service->probe_fd < 0) {
        probe_retry(service, now);
        return;
    }
    service->probe_phase = PROBE_CONNECTING;
    service->probe_deadline_ms = now + OUTER_SERVICE_PROBE_TIMEOUT_MS;
}

// Starts a stopped service for a connection to its ForwardSocket, after any
// backoff from a failed start.
static void activate_for_connection(OuterServiceManager *manager, OuterService *service, uint64_t now) {
    if (service->pid > 0 || service->desired_running) return;
    service->desired_running = true;
    service->failed = false;
    if (service->restart_at_ms <= now) {
        service->restart_at_ms = now;
        service->state = "starting";
    } else {
        service->state = "waiting-to-restart";
    }
    notify_service(manager, service);
}

static void forward_accept(OuterServiceManager *manager, OuterService *service, uint64_t now) {
    for (;;) {
        int client = accept(service->forward_listener, NULL, NULL);
        if (client < 0) return;
        ServiceForward *forward = NULL;
        ServiceForward **grown = NULL;
        bool ok = !service->stopping && !manager->shutting_down &&
                  fcntl(client, F_SETFL, fcntl(client, F_GETFL) | O_NONBLOCK) == 0 &&
                  fcntl(client, F_SETFD, FD_CLOEXEC) == 0 && service->forward_count < OUTER_SERVICE_MAX_FORWARDS &&
                  (forward = calloc(1, sizeof(*forward))) &&
                  (grown = realloc(service->forwards, (service->forward_count + 1) * sizeof(*grown)));
        if (grown) service->forwards = grown;
        if (forward) {
            forward->client = client;
            forward->server = -1;
            forward->accepted_ms = now;
            if (ok && service->ready) {
                forward->server = connect_server(service);
                ok = forward->server >= 0;
            }
        }
        if (!ok) {
            if (forward) close_forward(forward);
            else close(client);
            continue;
        }
        service->forwards[service->forward_count++] = forward;
        if (!service->ready) activate_for_connection(manager, service, now);
    }
}

// Closes a connection that is waiting for its server when its client hangs up,
// or when it has waited too long. Returns whether the connection remains.
static bool forward_keep_waiting(ServiceForward *forward, uint64_t now) {
    if (now >= forward->accepted_ms + OUTER_SERVICE_FORWARD_WAIT_MS) return false;
    char byte;
    ssize_t count = recv(forward->client, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    return count > 0 || (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR));
}

// Moves what each side sent to the other. Returns false once both sides are
// done, or on an error.
static bool forward_pump(ServiceForward *forward) {
    if (!forward->connected) {
        int problem = 0;
        socklen_t size = sizeof(problem);
        struct pollfd check = {.fd = forward->server, .events = POLLOUT};
        if (poll(&check, 1, 0) <= 0) return true;
        if (getsockopt(forward->server, SOL_SOCKET, SO_ERROR, &problem, &size) != 0 || problem) return false;
        forward->connected = true;
    }
    struct {
        int from, to;
        char *buffer;
        size_t *length, *sent;
        bool *done, *shut;
    } directions[] = {
        {forward->client, forward->server, forward->to_server, &forward->to_server_length, &forward->to_server_sent,
         &forward->client_done, &forward->server_shut},
        {forward->server, forward->client, forward->to_client, &forward->to_client_length, &forward->to_client_sent,
         &forward->server_done, &forward->client_shut},
    };
    for (size_t index = 0; index < 2; index++) {
        __typeof__(directions[0]) *direction = &directions[index];
        for (;;) {
            if (*direction->sent == *direction->length && !*direction->done) {
                ssize_t count = recv(direction->from, direction->buffer, OUTER_SERVICE_FORWARD_BUFFER, 0);
                if (count == 0) *direction->done = true;
                else if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
                else if (count > 0) {
                    *direction->length = (size_t)count;
                    *direction->sent = 0;
                }
            }
            if (*direction->sent == *direction->length) break;
            ssize_t count = send(direction->to, direction->buffer + *direction->sent, *direction->length - *direction->sent,
                                 MSG_NOSIGNAL);
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) break;
            if (count <= 0) return false;
            *direction->sent += (size_t)count;
            if (*direction->sent == *direction->length) *direction->sent = *direction->length = 0;
        }
        if (*direction->done && !*direction->length && !*direction->shut) {
            shutdown(direction->to, SHUT_WR);
            *direction->shut = true;
        }
    }
    return !(forward->client_shut && forward->server_shut);
}

static short forward_events(const ServiceForward *forward, bool client) {
    if (forward->server < 0) return 0;
    if (!forward->connected) return client ? 0 : POLLOUT;
    if (client)
        return (short)((!forward->client_done && !forward->to_server_length ? POLLIN : 0) | (forward->to_client_length ? POLLOUT : 0));
    return (short)((!forward->server_done && !forward->to_client_length ? POLLIN : 0) | (forward->to_server_length ? POLLOUT : 0));
}

typedef struct {
    size_t service;
    enum { WATCH_ACTIVATION, WATCH_PROBE, WATCH_LISTENER, WATCH_FORWARD } kind;
    ServiceForward *forward;
} SupervisorWatch;

static void *supervisor_thread(void *context) {
    OuterServiceManager *manager = context;
    for (;;) {
        pthread_mutex_lock(&manager->mutex);
        size_t socket_count = 0;
        bool any_children = false;
        for (size_t index = 0; index < manager->service_count; index++) {
            OuterService *service = &manager->services[index];
            if (service->pid > 0) any_children = true;
            if (!service->desired_running && service->pid == 0 && service->start_mode == START_SOCKET) {
                socket_count += service->socket_count;
            }
        }
        size_t watch_capacity = socket_count;
        for (size_t index = 0; index < manager->service_count; index++)
            watch_capacity += 2 + 2 * manager->services[index].forward_count;
        struct pollfd *poll_fds = calloc(watch_capacity + 1, sizeof(struct pollfd));
        SupervisorWatch *owners = calloc(watch_capacity + 1, sizeof(SupervisorWatch));
        poll_fds[0].fd = manager->wake_pipe[0];
        poll_fds[0].events = POLLIN;
        size_t cursor = 1;
        uint64_t next_probe = UINT64_MAX;
        for (size_t index = 0; index < manager->service_count; index++) {
            OuterService *service = &manager->services[index];
            if (!service->desired_running && service->pid == 0 && service->start_mode == START_SOCKET) {
                for (size_t socket_index = 0; socket_index < service->socket_count; socket_index++) {
                    poll_fds[cursor] = (struct pollfd){.fd = service->sockets[socket_index].fd, .events = POLLIN};
                    owners[cursor++] = (SupervisorWatch){index, WATCH_ACTIVATION, NULL};
                }
            }
            if (service->probe_fd >= 0) {
                poll_fds[cursor] = (struct pollfd){.fd = service->probe_fd,
                                                   .events = service->probe_phase == PROBE_CONNECTING ? POLLOUT : POLLIN};
                owners[cursor++] = (SupervisorWatch){index, WATCH_PROBE, NULL};
                if (service->probe_deadline_ms < next_probe) next_probe = service->probe_deadline_ms;
            } else if (service->pid > 0 && !service->ready && service_checks_readiness(service) &&
                       service->probe_at_ms < next_probe) {
                next_probe = service->probe_at_ms;
            }
            if (service->forward_listener >= 0) {
                poll_fds[cursor] = (struct pollfd){.fd = service->forward_listener, .events = POLLIN};
                owners[cursor++] = (SupervisorWatch){index, WATCH_LISTENER, NULL};
            }
            for (size_t forward_index = 0; forward_index < service->forward_count; forward_index++) {
                ServiceForward *forward = service->forwards[forward_index];
                poll_fds[cursor] = (struct pollfd){.fd = forward->client, .events = forward_events(forward, true)};
                owners[cursor++] = (SupervisorWatch){index, WATCH_FORWARD, forward};
                poll_fds[cursor] = (struct pollfd){.fd = forward->server, .events = forward_events(forward, false)};
                owners[cursor++] = (SupervisorWatch){index, WATCH_FORWARD, forward};
            }
        }
        size_t watch_count = cursor - 1;
        uint64_t poll_now = monotonic_ms();
        int poll_timeout = 200;
        if (next_probe != UINT64_MAX) poll_timeout = next_probe <= poll_now ? 0 : next_probe - poll_now < 200 ? (int)(next_probe - poll_now) : 200;
        uint64_t configuration_version = manager->configuration_version;
        bool shutting_down = manager->shutting_down;
        if (shutting_down) {
            for (size_t index = 0; index < manager->service_count; index++) {
                OuterService *service = &manager->services[index];
                if (service->pid > 0 && !service->stopping) request_stop(manager, service, false);
            }
        }
        pthread_mutex_unlock(&manager->mutex);

        if (shutting_down && !any_children) {
            free(poll_fds);
            free(owners);
            break;
        }
        int poll_result = poll(poll_fds, (nfds_t)(watch_count + 1), poll_timeout);
        pthread_mutex_lock(&manager->mutex);
        if (poll_result > 0 && (poll_fds[0].revents & POLLIN)) {
            char discard[64];
            while (read(manager->wake_pipe[0], discard, sizeof(discard)) > 0) {}
        }
        uint64_t dispatch_now = monotonic_ms();
        if (poll_result > 0 && configuration_version == manager->configuration_version) {
            for (size_t index = 1; index <= watch_count; index++) {
                SupervisorWatch watch = owners[index];
                short revents = poll_fds[index].revents;
                if (!revents || watch.service >= manager->service_count) continue;
                OuterService *service = &manager->services[watch.service];
                if (watch.kind == WATCH_ACTIVATION && !manager->shutting_down && (revents & POLLIN) && service->pid == 0) {
                    uint64_t activation_time = monotonic_ms();
                    service->desired_running = true;
                    if (service->restart_at_ms <= activation_time) {
                        service->restart_at_ms = activation_time;
                        service->state = "starting";
                    } else {
                        service->state = "waiting-to-restart";
                    }
                } else if (watch.kind == WATCH_PROBE && service->probe_fd == poll_fds[index].fd) {
                    probe_progress(manager, service, revents, dispatch_now);
                } else if (watch.kind == WATCH_LISTENER && service->forward_listener == poll_fds[index].fd) {
                    forward_accept(manager, service, dispatch_now);
                } else if (watch.kind == WATCH_FORWARD) {
                    for (size_t forward_index = 0; forward_index < service->forward_count; forward_index++)
                        if (service->forwards[forward_index] == watch.forward) watch.forward->pending = true;
                }
            }
        }
        if (configuration_version == manager->configuration_version) {
            for (size_t index = 0; index < manager->service_count; index++) {
                OuterService *service = &manager->services[index];
                for (size_t forward_index = service->forward_count; forward_index-- > 0;) {
                    ServiceForward *forward = service->forwards[forward_index];
                    if (forward->server < 0) {
                        bool hung_up = forward->pending;
                        forward->pending = false;
                        if ((hung_up || dispatch_now >= forward->accepted_ms + OUTER_SERVICE_FORWARD_WAIT_MS) &&
                            !forward_keep_waiting(forward, dispatch_now))
                            remove_forward(service, forward_index);
                        continue;
                    }
                    if (!forward->pending) continue;
                    forward->pending = false;
                    if (!forward_pump(forward)) remove_forward(service, forward_index);
                }
                if (service->probe_fd >= 0 && dispatch_now >= service->probe_deadline_ms) probe_retry(service, dispatch_now);
                probe_start(service, dispatch_now);
            }
        }
        free(poll_fds);
        free(owners);

        uint64_t now = monotonic_ms();
        for (size_t index = 0; index < manager->service_count; index++) {
            OuterService *service = &manager->services[index];
            if (service->pid > 0) {
                int wait_status = 0;
                pid_t waited = waitpid(service->pid, &wait_status, WNOHANG);
                if (waited == service->pid) handle_exit(manager, service, wait_status);
                else if (service->stopping && now >= service->stop_deadline_ms) {
                    kill(-service->pid, SIGKILL);
                    service->stop_deadline_ms = UINT64_MAX;
                }
            }
            if (!manager->shutting_down && service->desired_running && service->pid == 0 && now >= service->restart_at_ms &&
                resolve_address(manager, service)) {
                char error[512] = {0};
                if (!spawn_service(manager, service, error, sizeof(error))) {
                    fprintf(stderr, "outershelld: %s\n", error);
                    service->failed = true;
                    service->state = "failed";
                    service->exit_status = 127;
                    service->desired_running = service->restart_mode != RESTART_NEVER;
                    service->restart_at_ms = now + service->restart_delay_ms;
                    notify_service(manager, service);
                }
            }
        }
        pthread_mutex_unlock(&manager->mutex);
    }
    return NULL;
}

static int compare_names(const void *left, const void *right) {
    const char *const *a = left;
    const char *const *b = right;
    return strcmp(*a, *b);
}

static bool load_services(OuterServiceManager *manager, char *error, size_t error_size) {
    DIR *directory = opendir(manager->services_directory);
    if (!directory) {
        if (errno == ENOENT) {
            if (mkdir(manager->services_directory, 0755) == 0) directory = opendir(manager->services_directory);
        }
        if (!directory) {
            snprintf(error, error_size, "open services directory %s: %s",
                     manager->services_directory, strerror(errno));
            return false;
        }
    }
    char **names = NULL;
    size_t name_count = 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        size_t length = strlen(entry->d_name);
        const char *suffix = ".outerservice";
        size_t suffix_length = strlen(suffix);
        if (length <= suffix_length || strcmp(entry->d_name + length - suffix_length, suffix) != 0) continue;
        char id[256];
        size_t id_length = length - suffix_length;
        if (id_length >= sizeof(id)) continue;
        memcpy(id, entry->d_name, id_length);
        id[id_length] = '\0';
        if (!valid_identifier(id) || !append_string(&names, &name_count, entry->d_name)) {
            snprintf(error, error_size, "invalid service filename %s", entry->d_name);
            closedir(directory);
            free_strings(names, name_count);
            return false;
        }
    }
    closedir(directory);
    qsort(names, name_count, sizeof(char *), compare_names);

    OuterService *services = calloc(name_count, sizeof(OuterService));
    if (name_count && !services) {
        free_strings(names, name_count);
        snprintf(error, error_size, "out of memory");
        return false;
    }
    for (size_t index = 0; index < name_count; index++) {
        size_t length = strlen(names[index]);
        char id[256];
        size_t id_length = length - strlen(".outerservice");
        memcpy(id, names[index], id_length);
        id[id_length] = '\0';
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", manager->services_directory, names[index]);
        if (!parse_service_file(path, id, &services[index], error, error_size)) {
            for (size_t free_index = 0; free_index < index; free_index++) free_service(&services[free_index]);
            free(services);
            free_strings(names, name_count);
            return false;
        }
        bool listening = true;
        for (size_t socket_index = 0; listening && socket_index < services[index].socket_count; socket_index++) {
            listening = make_listener(&services[index].sockets[socket_index], error, error_size);
        }
        if (!listening || !open_forward_listener(&services[index], error, error_size)) {
            for (size_t free_index = 0; free_index <= index; free_index++) free_service(&services[free_index]);
            free(services);
            free_strings(names, name_count);
            return false;
        }
        services[index].desired_running = services[index].start_mode == START_EAGER;
        services[index].state = services[index].desired_running ? "starting" : "stopped";
    }
    free_strings(names, name_count);
    manager->services = services;
    manager->service_count = name_count;
    return true;
}

OuterServiceManager *outer_service_manager_create(const OuterServiceManagerOptions *options,
                                                  char *error,
                                                  size_t error_size) {
    if (!options || !options->services_directory || !options->launcher_path) {
        snprintf(error, error_size, "internal service manager requires services_directory and launcher_path");
        return NULL;
    }
    OuterServiceManager *manager = calloc(1, sizeof(*manager));
    if (!manager) return NULL;
    manager->services_directory = duplicate_string(options->services_directory);
    manager->launcher_path = duplicate_string(options->launcher_path);
    manager->api_socket_path = duplicate_string(options->api_socket_path);
    manager->event_callback = options->event_callback;
    manager->event_context = options->event_context;
    manager->environment_callback = options->environment_callback;
    manager->address_callback = options->address_callback;
    manager->address_context = options->address_context;
    manager->environment_context = options->environment_context;
    manager->wake_pipe[0] = manager->wake_pipe[1] = -1;
    pthread_mutex_init(&manager->mutex, NULL);
    if (!manager->services_directory || !manager->launcher_path || !manager->api_socket_path ||
        pipe(manager->wake_pipe) != 0) {
        snprintf(error, error_size, "initialize internal service manager: %s", strerror(errno));
        outer_service_manager_destroy(manager);
        return NULL;
    }
    for (size_t index = 0; index < 2; index++) {
        fcntl(manager->wake_pipe[index], F_SETFD, fcntl(manager->wake_pipe[index], F_GETFD) | FD_CLOEXEC);
        fcntl(manager->wake_pipe[index], F_SETFL, fcntl(manager->wake_pipe[index], F_GETFL) | O_NONBLOCK);
    }
    if (!load_services(manager, error, error_size)) {
        outer_service_manager_destroy(manager);
        return NULL;
    }
    if (pthread_create(&manager->thread, NULL, supervisor_thread, manager) != 0) {
        snprintf(error, error_size, "start internal service supervisor thread");
        outer_service_manager_destroy(manager);
        return NULL;
    }
    manager->thread_started = true;
    return manager;
}

void outer_service_manager_shutdown(OuterServiceManager *manager) {
    if (!manager || !manager->thread_started) return;
    pthread_mutex_lock(&manager->mutex);
    manager->shutting_down = true;
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);
    pthread_join(manager->thread, NULL);
    manager->thread_started = false;
}

void outer_service_manager_destroy(OuterServiceManager *manager) {
    if (!manager) return;
    outer_service_manager_shutdown(manager);
    for (size_t index = 0; index < manager->service_count; index++) free_service(&manager->services[index]);
    free(manager->services);
    if (manager->wake_pipe[0] >= 0) close(manager->wake_pipe[0]);
    if (manager->wake_pipe[1] >= 0) close(manager->wake_pipe[1]);
    pthread_mutex_destroy(&manager->mutex);
    free(manager->services_directory);
    free(manager->launcher_path);
    free(manager->api_socket_path);
    free(manager);
}

bool outer_service_manager_exit_requested(OuterServiceManager *manager) {
    if (!manager) return false;
    pthread_mutex_lock(&manager->mutex);
    bool requested = manager->shutting_down && manager->exit_status != 0;
    pthread_mutex_unlock(&manager->mutex);
    return requested;
}

int outer_service_manager_exit_status(OuterServiceManager *manager) {
    if (!manager) return 0;
    pthread_mutex_lock(&manager->mutex);
    int status = manager->exit_status;
    pthread_mutex_unlock(&manager->mutex);
    return status;
}

static OuterService *find_service(OuterServiceManager *manager, const char *service_id);

bool outer_service_manager_reload(OuterServiceManager *manager, char *error, size_t error_size) {
    if (!manager) return false;
    pthread_mutex_lock(&manager->mutex);
    for (size_t index = 0; index < manager->service_count; index++) {
        if (manager->services[index].pid > 0) {
            snprintf(error, error_size, "cannot reload services while %s is running", manager->services[index].id);
            pthread_mutex_unlock(&manager->mutex);
            return false;
        }
    }
    manager->configuration_version++;
    for (size_t index = 0; index < manager->service_count; index++) free_service(&manager->services[index]);
    free(manager->services);
    manager->services = NULL;
    manager->service_count = 0;
    bool ok = load_services(manager, error, error_size);
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);
    return ok;
}

bool outer_service_manager_unload_service(OuterServiceManager *manager,
                                          const char *service_id,
                                          char *error,
                                          size_t error_size) {
    if (!manager || !valid_identifier(service_id)) {
        snprintf(error, error_size, "invalid service identifier");
        return false;
    }

    uint64_t deadline = 0;
    pthread_mutex_lock(&manager->mutex);
    OuterService *service = find_service(manager, service_id);
    if (!service) {
        pthread_mutex_unlock(&manager->mutex);
        return true;
    }
    if (service->pid > 0) {
        deadline = monotonic_ms() + service->stop_timeout_ms + 1000;
        request_stop(manager, service, false);
    }
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);

    while (deadline) {
        struct timespec delay = {.tv_sec = 0, .tv_nsec = 20000000};
        nanosleep(&delay, NULL);
        pthread_mutex_lock(&manager->mutex);
        service = find_service(manager, service_id);
        bool stopped = !service || service->pid == 0;
        pthread_mutex_unlock(&manager->mutex);
        if (stopped) break;
        if (monotonic_ms() >= deadline) {
            snprintf(error, error_size, "timed out stopping service %s", service_id);
            return false;
        }
    }

    pthread_mutex_lock(&manager->mutex);
    size_t index = 0;
    while (index < manager->service_count &&
           strcmp(manager->services[index].id, service_id) != 0) index++;
    if (index < manager->service_count) {
        manager->configuration_version++;
        notify_service(manager, &manager->services[index]);
        free_service(&manager->services[index]);
        if (index + 1 < manager->service_count) {
            memmove(&manager->services[index],
                    &manager->services[index + 1],
                    (manager->service_count - index - 1) * sizeof(OuterService));
        }
        manager->service_count--;
    }
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);
    return true;
}

bool outer_service_manager_load_service(OuterServiceManager *manager,
                                        const char *service_id,
                                        char *error,
                                        size_t error_size) {
    if (!manager || !valid_identifier(service_id)) {
        snprintf(error, error_size, "invalid service identifier");
        return false;
    }

    char path[4096];
    snprintf(path, sizeof(path), "%s/%s.outerservice", manager->services_directory, service_id);
    OuterService loaded;
    if (!parse_service_file(path, service_id, &loaded, error, error_size)) return false;

    pthread_mutex_lock(&manager->mutex);
    OuterService *existing = find_service(manager, service_id);
    bool was_running = existing && (existing->desired_running || existing->pid > 0);
    pthread_mutex_unlock(&manager->mutex);
    if (existing && !outer_service_manager_unload_service(manager, service_id, error, error_size)) {
        free_service(&loaded);
        return false;
    }

    pthread_mutex_lock(&manager->mutex);
    bool listening = true;
    for (size_t socket_index = 0; listening && socket_index < loaded.socket_count; socket_index++) {
        listening = make_listener(&loaded.sockets[socket_index], error, error_size);
    }
    if (!listening || !open_forward_listener(&loaded, error, error_size)) {
        free_service(&loaded);
        pthread_mutex_unlock(&manager->mutex);
        return false;
    }
    loaded.desired_running = loaded.start_mode == START_EAGER || was_running;
    loaded.state = loaded.desired_running ? "starting" : "stopped";
    loaded.restart_at_ms = monotonic_ms();
    OuterService *services = realloc(manager->services,
                                     (manager->service_count + 1) * sizeof(OuterService));
    if (!services) {
        free_service(&loaded);
        pthread_mutex_unlock(&manager->mutex);
        snprintf(error, error_size, "out of memory");
        return false;
    }
    manager->services = services;
    manager->services[manager->service_count++] = loaded;
    manager->configuration_version++;
    notify_service(manager, &manager->services[manager->service_count - 1]);
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);
    return true;
}

static OuterService *find_service(OuterServiceManager *manager, const char *service_id) {
    for (size_t index = 0; index < manager->service_count; index++) {
        if (strcmp(manager->services[index].id, service_id) == 0) return &manager->services[index];
    }
    return NULL;
}

bool outer_service_manager_has_service(OuterServiceManager *manager, const char *service_id) {
    if (!manager || !service_id) return false;
    pthread_mutex_lock(&manager->mutex);
    bool found = find_service(manager, service_id) != NULL;
    pthread_mutex_unlock(&manager->mutex);
    return found;
}

bool outer_service_manager_status(OuterServiceManager *manager,
                                  const char *service_id,
                                  OuterServiceStatus *status) {
    if (!manager || !service_id || !status) return false;
    pthread_mutex_lock(&manager->mutex);
    OuterService *service = find_service(manager, service_id);
    if (service) {
        status->available = service->socket_count > 0 || service->forward_listener >= 0;
        status->running = service->pid > 0 && !service->stopping && (service->ready || !service_checks_readiness(service));
        status->failed = service->failed;
        status->exit_status = service->exit_status;
        status->state = service->state;
    }
    pthread_mutex_unlock(&manager->mutex);
    return service != NULL;
}

bool outer_service_manager_operate(OuterServiceManager *manager,
                                   const char *service_id,
                                   const char *operation,
                                   char *error,
                                   size_t error_size) {
    if (!manager || !service_id || !operation) return false;
    pthread_mutex_lock(&manager->mutex);
    OuterService *service = find_service(manager, service_id);
    if (!service) {
        snprintf(error, error_size, "service %s is not loaded", service_id);
        pthread_mutex_unlock(&manager->mutex);
        return false;
    }
    if (strcmp(operation, "start") == 0) {
        service->desired_running = true;
        service->failed = false;
        service->restart_at_ms = monotonic_ms();
        if (service->pid == 0) service->state = "starting";
    } else if (strcmp(operation, "stop") == 0) {
        request_stop(manager, service, false);
    } else if (strcmp(operation, "restart") == 0) {
        if (service->pid > 0) request_stop(manager, service, true);
        else {
            service->desired_running = true;
            service->failed = false;
            service->restart_at_ms = monotonic_ms();
            service->state = "starting";
        }
    } else {
        snprintf(error, error_size, "unsupported service operation %s", operation);
        pthread_mutex_unlock(&manager->mutex);
        return false;
    }
    notify_service(manager, service);
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);
    return true;
}

void outer_service_manager_address_changed(OuterServiceManager *manager, const char *service_id) {
    if (!manager || !service_id) return;
    pthread_mutex_lock(&manager->mutex);
    OuterService *service = find_service(manager, service_id);
    if (service && service->needs_address && service->desired_running && manager->address_callback) {
        if (service->pid == 0 && service->restart_at_ms == UINT64_MAX) {
            service->restart_at_ms = monotonic_ms();
            service->state = "starting";
        } else if (service->pid > 0 && !service->stopping) {
            char *address = manager->address_callback(manager->address_context, service_id);
            if (address && (!service->address || strcmp(address, service->address) != 0)) {
                request_stop(manager, service, true);
            }
            free(address);
        }
    }
    pthread_mutex_unlock(&manager->mutex);
    (void)write(manager->wake_pipe[1], "x", 1);
}

int outer_service_exec_child(int argc, char **argv) {
    if (argc < 3 || !argv[2] || argv[2][0] != '/') {
        fprintf(stderr, "outershelld: --outerservice-exec requires an absolute executable path\n");
        return 126;
    }
    char pid[64];
    snprintf(pid, sizeof(pid), "%ld", (long)getpid());
    setenv("LISTEN_PID", pid, 1);
    const char *directory = getenv("OUTERSERVICE_CHDIR");
    if (directory && chdir(directory) != 0) {
        fprintf(stderr, "outershelld: chdir %s: %s\n", directory, strerror(errno));
        return 126;
    }
    unsetenv("OUTERSERVICE_CHDIR");
    execve(argv[2], &argv[2], environ);
    fprintf(stderr, "outershelld: exec %s: %s\n", argv[2], strerror(errno));
    return errno == ENOENT ? 127 : 126;
}
