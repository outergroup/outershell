#include "../outershelld/OuterService.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define EXPECT(condition) expect((condition), #condition, __LINE__)
static void expect(bool ok, const char *text, int line) {
    if (ok) return;
    failures++;
    fprintf(stderr, "FAIL line %d: %s\n", line, text);
}

static void pause_milliseconds(long milliseconds) {
    struct timespec delay = {.tv_sec = milliseconds / 1000, .tv_nsec = (milliseconds % 1000) * 1000000};
    nanosleep(&delay, NULL);
}

static uint64_t now_ms(void) {
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC, &value);
    return (uint64_t)value.tv_sec * 1000u + (uint64_t)value.tv_nsec / 1000000u;
}

static int listen_tcp(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 64) != 0) exit(40);
    return fd;
}

static int listen_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 64) != 0) exit(41);
    return fd;
}

static bool write_all(int fd, const char *data, size_t length) {
    while (length) {
        ssize_t count = write(fd, data, length);
        if (count <= 0) return false;
        data += count;
        length -= (size_t)count;
    }
    return true;
}

static const size_t big_length = 3 * 1024 * 1024;

static char pattern(size_t index) {
    return (char)('a' + index * 7 % 26);
}

// Answers one HTTP request: / with "ready", /big with a large body, /echo with
// what it was sent, /exit by exiting the server with a failure, and /quit by
// exiting it cleanly.
static void *answer(void *argument) {
    int fd = (int)(intptr_t)argument;
    char request[65536] = {0};
    size_t length = 0;
    while (length < sizeof(request) - 1 && !strstr(request, "\r\n\r\n")) {
        ssize_t count = read(fd, request + length, sizeof(request) - 1 - length);
        if (count <= 0) break;
        length += (size_t)count;
        request[length] = 0;
    }
    char header[256];
    if (!strncmp(request, "GET /exit ", 10)) exit(1);
    if (!strncmp(request, "GET /quit ", 10)) exit(0);
    if (!strncmp(request, "GET /big ", 9)) {
        char *body = malloc(big_length);
        for (size_t i = 0; i < big_length; i++) body[i] = pattern(i);
        int n = snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", big_length);
        write_all(fd, header, (size_t)n) && write_all(fd, body, big_length);
        free(body);
    } else if (!strncmp(request, "POST /echo ", 11)) {
        const char *at = strstr(request, "Content-Length: ");
        size_t size = at ? strtoul(at + 16, NULL, 10) : 0, have = length - (size_t)(strstr(request, "\r\n\r\n") + 4 - request);
        char *body = malloc(size + 1);
        memcpy(body, strstr(request, "\r\n\r\n") + 4, have);
        while (have < size) {
            ssize_t count = read(fd, body + have, size - have);
            if (count <= 0) break;
            have += (size_t)count;
        }
        int n = snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", have);
        write_all(fd, header, (size_t)n) && write_all(fd, body, have);
        free(body);
    } else {
        const char reply[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 5\r\nConnection: close\r\n\r\nready";
        write_all(fd, reply, sizeof(reply) - 1);
    }
    close(fd);
    return NULL;
}

// An HTTP server that listens at once, but holds every connection without an
// answer until DELAY milliseconds have passed.
static int slow_http(int fd, long delay) {
    uint64_t answer_at = now_ms() + (uint64_t)delay;
    int held[256];
    size_t held_count = 0;
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        int client = accept(fd, NULL, NULL);
        if (client < 0) continue;
        if (now_ms() < answer_at && held_count < 256) {
            held[held_count++] = client;
            continue;
        }
        for (size_t i = 0; i < held_count; i++) close(held[i]);
        held_count = 0;
        pthread_t thread;
        pthread_create(&thread, NULL, answer, (void *)(intptr_t)client);
        pthread_detach(thread);
    }
}

// A server that echoes what it is sent, and never speaks HTTP.
static int echo_server(int fd) {
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        int client = accept(fd, NULL, NULL);
        if (client < 0) continue;
        if (fork() == 0) {
            char buffer[4096];
            ssize_t count;
            while ((count = read(client, buffer, sizeof(buffer))) > 0) write_all(client, buffer, (size_t)count);
            _exit(0);
        }
        close(client);
    }
}

static int connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        close(fd);
        return -1;
    }
    struct timeval timeout = {.tv_sec = 10};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    return fd;
}

// The response to a request sent through a forwarded socket, or NULL.
static char *exchange(const char *path, const char *request, size_t request_length, size_t *length) {
    int fd = connect_unix(path);
    if (fd < 0) return NULL;
    size_t capacity = big_length + 4096, used = 0;
    char *response = malloc(capacity + 1);
    bool ok = write_all(fd, request, request_length);
    while (ok && used < capacity) {
        ssize_t count = read(fd, response + used, capacity - used);
        if (count <= 0) break;
        used += (size_t)count;
    }
    close(fd);
    response[used] = 0;
    *length = used;
    return response;
}

static bool exists(const char *path) {
    struct stat status;
    return lstat(path, &status) == 0;
}

static bool wait_for(bool (*condition)(void *), void *argument, long milliseconds) {
    uint64_t deadline = now_ms() + (uint64_t)milliseconds;
    while (now_ms() < deadline) {
        if (condition(argument)) return true;
        pause_milliseconds(25);
    }
    return condition(argument);
}

static bool socket_exists(void *path) {
    return exists(path);
}

static bool socket_gone(void *path) {
    return !exists(path);
}

static OuterServiceManager *manager;

static bool service_running(void *id) {
    OuterServiceStatus status = {0};
    return outer_service_manager_status(manager, id, &status) && status.running;
}

static bool service_not_running(void *id) {
    return !service_running(id);
}

static bool write_file(const char *path, const char *contents) {
    FILE *file = fopen(path, "w");
    if (!file) return false;
    bool ok = fputs(contents, file) >= 0;
    return fclose(file) == 0 && ok;
}

static bool load(const char *services, const char *id, const char *contents) {
    char path[4096], error[1024] = "";
    snprintf(path, sizeof(path), "%s/%s.outerservice", services, id);
    bool ok = write_file(path, contents) && outer_service_manager_load_service(manager, id, error, sizeof(error));
    if (!ok) fprintf(stderr, "load %s: %s\n", id, error);
    return ok;
}

typedef struct {
    const char *path;
    bool ok;
} Concurrent;

static void *download_big(void *argument) {
    Concurrent *task = argument;
    size_t length = 0;
    char *response = exchange(task->path, "GET /big HTTP/1.1\r\nHost: x\r\n\r\n", 30, &length);
    char *body = response ? strstr(response, "\r\n\r\n") : NULL;
    task->ok = body && (size_t)(response + length - body - 4) == big_length;
    for (size_t i = 0; task->ok && i < big_length; i++) task->ok = body[4 + i] == pattern(i);
    free(response);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--outerservice-exec") == 0) return outer_service_exec_child(argc, argv);
    if (argc == 4 && !strcmp(argv[1], "--slow-http")) return slow_http(listen_tcp(atoi(argv[2])), atol(argv[3]));
    if (argc == 4 && !strcmp(argv[1], "--slow-unix-http")) return slow_http(listen_unix(argv[2]), atol(argv[3]));
    if (argc == 3 && !strcmp(argv[1], "--echo")) return echo_server(listen_tcp(atoi(argv[2])));
    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: %s /absolute/test-root\n", argv[0]);
        return 2;
    }
    char services[4096], forward[4096], echo_http[4096], echo_connect[4096], unix_server[4096], contents[16384];
    char lazy[4096], lazy_unix[4096], lazy_unix_server[4096];
    snprintf(services, sizeof(services), "%s/services", argv[1]);
    snprintf(forward, sizeof(forward), "%s/run/forward.sock", argv[1]);
    snprintf(echo_http, sizeof(echo_http), "%s/run/echo-http.sock", argv[1]);
    snprintf(echo_connect, sizeof(echo_connect), "%s/run/echo-connect.sock", argv[1]);
    snprintf(unix_server, sizeof(unix_server), "%s/unix-server.sock", argv[1]);
    snprintf(lazy, sizeof(lazy), "%s/run/lazy.sock", argv[1]);
    snprintf(lazy_unix, sizeof(lazy_unix), "%s/run/lazy-unix.sock", argv[1]);
    snprintf(lazy_unix_server, sizeof(lazy_unix_server), "%s/lazy-unix-server.sock", argv[1]);
    mkdir(argv[1], 0755);
    mkdir(services, 0755);
    int base = 20000 + (int)(getpid() % 20000);
    OuterServiceManagerOptions options = {.services_directory = services, .launcher_path = argv[0]};
    char error[1024] = "";
    manager = outer_service_manager_create(&options, error, sizeof(error));
    if (!manager) {
        fprintf(stderr, "create: %s\n", error);
        return 3;
    }

    snprintf(contents, sizeof(contents),
             "[Service]\nFormat=1\nExecutable=%s\nArgument=--slow-http\nArgument=%d\nArgument=1500\n"
             "Start=eager\nRestart=on-failure\nRestartDelayMilliseconds=100\nStopTimeoutMilliseconds=500\n"
             "TcpPort=%d\nForwardSocket=%s\n",
             argv[0], base, base, forward);
    EXPECT(load(services, "slow", contents));
    pause_milliseconds(900);
    OuterServiceStatus status = {0};
    EXPECT(outer_service_manager_status(manager, "slow", &status) && !status.running && status.state &&
           !strcmp(status.state, "starting"));
    EXPECT(exists(forward));
    EXPECT(wait_for(service_running, "slow", 5000));
    struct stat mode;
    EXPECT(lstat(forward, &mode) == 0 && S_ISSOCK(mode.st_mode) && (mode.st_mode & 0777) == 0600);
    size_t length = 0;
    char *response = exchange(forward, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, &length);
    EXPECT(response && !strncmp(response, "HTTP/1.1 404", 12) && strstr(response, "ready"));
    free(response);
    Concurrent tasks[6];
    pthread_t threads[6];
    for (int i = 0; i < 6; i++) {
        tasks[i] = (Concurrent){forward, false};
        pthread_create(&threads[i], NULL, download_big, &tasks[i]);
    }
    for (int i = 0; i < 6; i++) {
        pthread_join(threads[i], NULL);
        EXPECT(tasks[i].ok);
    }
    size_t upload_length = 2 * 1024 * 1024;
    char *upload = malloc(upload_length + 128);
    int header = snprintf(upload, 128, "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n\r\n", upload_length);
    for (size_t i = 0; i < upload_length; i++) upload[header + i] = pattern(i + 3);
    response = exchange(forward, upload, (size_t)header + upload_length, &length);
    char *body = response ? strstr(response, "\r\n\r\n") : NULL;
    EXPECT(body && (size_t)(response + length - body - 4) == upload_length && !memcmp(body + 4, upload + header, upload_length));
    free(response);
    free(upload);

    int left_open = connect_unix(forward);
    response = exchange(forward, "GET /exit HTTP/1.1\r\nHost: x\r\n\r\n", 31, &length);
    free(response);
    char ended;
    EXPECT(left_open >= 0 && read(left_open, &ended, 1) <= 0);
    if (left_open >= 0) close(left_open);
    EXPECT(wait_for(service_not_running, "slow", 1000));
    EXPECT(exists(forward));
    EXPECT(wait_for(service_running, "slow", 5000));
    response = exchange(forward, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, &length);
    EXPECT(response && strstr(response, "ready"));
    free(response);

    snprintf(contents, sizeof(contents),
             "[Service]\nFormat=1\nExecutable=%s\nArgument=--echo\nArgument=%d\nStart=eager\nStopTimeoutMilliseconds=500\n"
             "TcpPort=%d\nForwardSocket=%s\n",
             argv[0], base + 1, base + 1, echo_http);
    EXPECT(load(services, "echo-http", contents));
    snprintf(contents, sizeof(contents),
             "[Service]\nFormat=1\nExecutable=%s\nArgument=--echo\nArgument=%d\nStart=eager\nStopTimeoutMilliseconds=500\n"
             "TcpPort=%d\nForwardSocket=%s\nReady=connect\n",
             argv[0], base + 2, base + 2, echo_connect);
    EXPECT(load(services, "echo-connect", contents));
    EXPECT(exists(echo_connect) && wait_for(service_running, "echo-connect", 5000));
    response = exchange(echo_connect, "no http here", 12, &length);
    EXPECT(response && length == 12 && !memcmp(response, "no http here", 12));
    free(response);
    EXPECT(exists(echo_http) && !service_running("echo-http"));

    snprintf(contents, sizeof(contents),
             "[Service]\nFormat=1\nExecutable=%s\nArgument=--slow-unix-http\nArgument=%s\nArgument=1200\n"
             "Start=eager\nStopTimeoutMilliseconds=500\nReadySocket=%s\n",
             argv[0], unix_server, unix_server);
    EXPECT(load(services, "unix", contents));
    EXPECT(wait_for(socket_exists, unix_server, 3000) && !service_running("unix"));
    EXPECT(wait_for(service_running, "unix", 5000));

    // Manual services with a ForwardSocket start on their first connection, which
    // waits until the server is ready.
    snprintf(contents, sizeof(contents),
             "[Service]\nFormat=1\nExecutable=%s\nArgument=--slow-http\nArgument=%d\nArgument=800\n"
             "Start=manual\nRestart=on-failure\nStopTimeoutMilliseconds=500\nTcpPort=%d\nForwardSocket=%s\n",
             argv[0], base + 3, base + 3, lazy);
    EXPECT(load(services, "lazy", contents));
    pause_milliseconds(300);
    EXPECT(exists(lazy) && outer_service_manager_status(manager, "lazy", &status) && !status.running && status.available &&
           status.state && !strcmp(status.state, "stopped"));
    response = exchange(lazy, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, &length);
    EXPECT(response && strstr(response, "ready"));
    free(response);
    EXPECT(service_running("lazy"));
    response = exchange(lazy, "GET /quit HTTP/1.1\r\nHost: x\r\n\r\n", 31, &length);
    free(response);
    pause_milliseconds(600);
    EXPECT(outer_service_manager_status(manager, "lazy", &status) && !status.running && !status.failed &&
           status.state && !strcmp(status.state, "stopped") && exists(lazy));
    response = exchange(lazy, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, &length);
    EXPECT(response && strstr(response, "ready"));
    free(response);

    snprintf(contents, sizeof(contents),
             "[Service]\nFormat=1\nExecutable=%s\nArgument=--slow-unix-http\nArgument=%s\nArgument=600\n"
             "Start=manual\nStopTimeoutMilliseconds=500\nReadySocket=%s\nForwardSocket=%s\n",
             argv[0], lazy_unix_server, lazy_unix_server, lazy_unix);
    EXPECT(load(services, "lazy-unix", contents));
    EXPECT(exists(lazy_unix) && !exists(lazy_unix_server) && !service_running("lazy-unix"));
    response = exchange(lazy_unix, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, &length);
    EXPECT(response && strstr(response, "ready"));
    free(response);
    EXPECT(service_running("lazy-unix"));
    EXPECT(outer_service_manager_operate(manager, "lazy-unix", "stop", error, sizeof(error)));
    EXPECT(wait_for(socket_exists, lazy_unix, 2000) && !service_running("lazy-unix"));
    pause_milliseconds(700);
    response = exchange(lazy_unix, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 27, &length);
    EXPECT(response && strstr(response, "ready"));
    free(response);

    char bad[4096];
    snprintf(bad, sizeof(bad), "%s/bad.outerservice", services);
    write_file(bad, "[Service]\nFormat=1\nExecutable=/bin/true\nTcpPort=80\n");
    EXPECT(!outer_service_manager_load_service(manager, "bad", error, sizeof(error)) && strstr(error, "ForwardSocket"));
    write_file(bad, "[Service]\nFormat=1\nExecutable=/bin/true\nForwardSocket=/tmp/x.sock\n");
    EXPECT(!outer_service_manager_load_service(manager, "bad", error, sizeof(error)) && strstr(error, "ReadySocket"));
    write_file(bad, "[Service]\nFormat=1\nExecutable=/bin/true\nForwardSocket=/tmp/x.sock\nReadySocket=/tmp/x.sock\n");
    EXPECT(!outer_service_manager_load_service(manager, "bad", error, sizeof(error)) && strstr(error, "different"));
    write_file(bad, "[Service]\nFormat=1\nExecutable=/bin/true\nReady=maybe\n");
    EXPECT(!outer_service_manager_load_service(manager, "bad", error, sizeof(error)));
    unlink(bad);

    EXPECT(outer_service_manager_unload_service(manager, "slow", error, sizeof(error)) && !exists(forward));
    outer_service_manager_destroy(manager);
    EXPECT(!exists(echo_connect) && !exists(lazy) && !exists(lazy_unix));
    if (failures) {
        fprintf(stderr, "%d forwarding checks failed\n", failures);
        return 1;
    }
    puts("outerservice readiness and forwarding tests passed");
    return 0;
}
