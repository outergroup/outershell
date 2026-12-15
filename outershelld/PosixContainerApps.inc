// A running container's apps and commands, the host sockets that relay to them,
// and the addresses the container learns for them.

static const char posix_bridge_version[] = "outershell-socket-bridge 1";
static const char posix_container_api[] = "/run/user/0/outershelld-api";

static bool posix_exec(const ContainerRecord *record, const char *const *command, PosixProcess *process, ContainerError *error) {
    char name[80];
    ContainerArguments args = {0};
    bool ok = container_exec_arguments(posix_container_name(record, name), command, &args) &&
              posix_run(posix_record_runtime(record), (const char *const *)args.values, process, error);
    container_arguments_free(&args);
    if (!ok && !error->text.length) container_fail(error, "Out of memory.");
    return ok;
}

static bool posix_exec_succeeds(const ContainerRecord *record, const char *const *command) {
    PosixProcess process = {0};
    ContainerError error = {0};
    bool ok = posix_exec(record, command, &process, &error) && process.status == 0;
    posix_process_free(&process);
    free(error.text.data);
    return ok;
}

static bool posix_exec_checked(const ContainerRecord *record, const char *const *command, PosixProcess *process, ContainerError *error) {
    return posix_exec(record, command, process, error) &&
           (process->status == 0 || posix_process_error(posix_record_runtime(record)->program, process, error));
}

// Quotes text for a POSIX shell, as Python's shlex.quote does.
static bool posix_shell_quote(StringBuilder *out, const char *text) {
    if (!text[0]) return sb_append(out, "''");
    bool safe = true;
    for (const char *p = text; *p; p++) safe = safe && (isalnum((unsigned char)*p) || strchr("@%+=:,./-_", *p));
    if (safe) return sb_append(out, text);
    bool ok = sb_append(out, "'");
    for (const char *p = text; ok && *p; p++) ok = *p == '\'' ? sb_append(out, "'\"'\"'") : sb_append_n(out, p, 1);
    return ok && sb_append(out, "'");
}

// A command for a terminal on the host: the runtime's tool, on Linux with the
// engine named, and the terminal's own settings passed on.
static char *posix_interactive_command(const PosixRuntime *runtime, const char *const *arguments) {
    StringBuilder text = {0};
    bool ok = sb_append(&text, "TERM=${TERM:-xterm-256color} COLORTERM=${COLORTERM:-truecolor} COLORFGBG=${COLORFGBG:-} ") &&
              sb_append(&text, runtime->program);
#ifndef __APPLE__
    char host[PATH_MAX + 16];
    posix_docker_host(host);
    ok = ok && sb_append(&text, " --host ") && posix_shell_quote(&text, host);
#endif
    for (size_t i = 0; ok && arguments[i]; i++) ok = sb_append(&text, " ") && posix_shell_quote(&text, arguments[i]);
    if (ok) return text.data;
    free(text.data);
    return NULL;
}

static char *posix_percent_decode(const char *text, size_t length) {
    StringBuilder out = {0};
    bool ok = true;
    for (size_t i = 0; ok && i < length; i++) {
        if (text[i] == '%' && i + 2 < length + 0 && isxdigit((unsigned char)text[i + 1]) && isxdigit((unsigned char)text[i + 2])) {
            char hex[3] = {text[i + 1], text[i + 2], 0};
            char byte = (char)strtol(hex, NULL, 16);
            ok = sb_append_n(&out, &byte, 1);
            i += 2;
        } else {
            ok = sb_append_n(&out, text + i, 1);
        }
    }
    if (ok && !out.data) ok = sb_append(&out, "");
    if (ok) return out.data;
    free(out.data);
    return NULL;
}

// Splits a line at tabs. Free with posix_names_free.
static char **posix_split_tabs(const char *line, size_t length, bool decode, size_t *count) {
    *count = 0;
    char **fields = NULL;
    for (size_t start = 0; start <= length;) {
        size_t end = start;
        while (end < length && line[end] != '\t') end++;
        char **grown = realloc(fields, (*count + 1) * sizeof(*fields));
        if (!grown) break;
        fields = grown;
        if (decode) fields[*count] = posix_percent_decode(line + start, end - start);
        else {
            StringBuilder field = {0};
            sb_append_n(&field, line + start, end - start);
            if (!field.data) sb_append(&field, "");
            fields[*count] = field.data;
        }
        if (!fields[*count]) break;
        (*count)++;
        start = end + 1;
    }
    return fields;
}

static OrwvValue *posix_file_data(const char *path, size_t limit) {
    StringBuilder data = {0};
    OrwvValue *value = NULL;
    if (posix_read_regular(path, limit, &data) && data.length && data.length <= limit)
        value = orwv_data(data.data, data.length);
    free(data.data);
    return value;
}

// Copies an icon out of a container into the container's icon cache, and returns its data.
static OrwvValue *posix_copy_icon(const ContainerRecord *record, const char *source, const char *cache_name) {
    if (!source || source[0] != '/') return NULL;
    char *directory = posix_container_directory(record->id), *runtime = directory ? posix_join(directory, "Runtime") : NULL;
    char *cache = runtime ? posix_join(runtime, "Icons") : NULL, hash[65], name[80];
    container_helper_sha256((const unsigned char *)cache_name, strlen(cache_name), hash);
    char *destination = cache && mkdir_p(cache) ? posix_join(cache, hash) : NULL;
    StringBuilder from = {0};
    sb_append(&from, posix_container_name(record, name));
    sb_append(&from, ":");
    sb_append(&from, source);
    const char *copy[] = {"cp", from.data, destination, NULL};
    OrwvValue *data = destination && from.data && posix_run_succeeds(posix_record_runtime(record), copy) ? posix_file_data(destination, 512 * 1024) : NULL;
    free(directory); free(runtime); free(cache); free(destination); free(from.data);
    return data;
}

static OrwvValue *posix_command_snapshots(const ContainerRecord *record) {
    const char *list[] = {"/usr/local/bin/outerctl", "image", "list-commands", NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    OrwvValue *commands = orwv_array();
    char name[80];
    if (posix_exec(record, list, &process, &error) && process.status == 0) {
        for (char *line = process.out.data; line && *line;) {
            char *end = strchr(line, '\n');
            size_t length = end ? (size_t)(end - line) : strlen(line), count = 0;
            char **fields = posix_split_tabs(line, length, true, &count);
            line = end ? end + 1 : NULL;
            if (count >= 7 && !strcmp(fields[0], "1")) {
                StringBuilder invocation = {0};
                bool ok = sb_append(&invocation, "cd ") && posix_shell_quote(&invocation, fields[3]) &&
                          sb_append(&invocation, " && exec");
                for (size_t i = 6; ok && i < count; i++) ok = sb_append(&invocation, " ") && posix_shell_quote(&invocation, fields[i]);
                const char *host_command[] = {"exec", "-it", "--env", "TERM", "--env", "COLORTERM", "--env", "COLORFGBG",
                                              "--user", fields[4], posix_container_name(record, name), "/bin/sh", "-lc",
                                              invocation.data, NULL};
                char *shell = ok ? posix_interactive_command(posix_record_runtime(record), host_command) : NULL;
                if (shell) {
                    OrwvValue *command = orwv_dictionary();
                    container_set_text(command, "id", fields[1]);
                    container_set_text(command, "displayName", fields[2]);
                    container_set_text(command, "shellCommand", shell);
                    container_set_text(command, "containerCommand", shell);
                    container_set_text(command, "internalCommand", invocation.data);
                    container_set_text(command, "iconPath", fields[5]);
                    StringBuilder cache = {0};
                    sb_append(&cache, "command-");
                    sb_append(&cache, fields[1]);
                    OrwvValue *icon = cache.data ? posix_copy_icon(record, fields[5], cache.data) : NULL;
                    if (icon) container_set(command, "iconData", icon);
                    free(cache.data);
                    orwv_array_append(commands, command);
                }
                free(shell);
                free(invocation.data);
            }
            posix_names_free(fields, count);
        }
    }
    posix_process_free(&process);
    free(error.text.data);
    return commands;
}

// The shell for a container's terminal: its user's login shell, or the first
// shell it has. A container that is not running gets /bin/sh until it runs.
static char *posix_terminal_shell(const ContainerRecord *record, const char *state, const OrwvValue *saved) {
    char *cached = container_string(saved, "terminalShell");
    if (cached && cached[0] == '/') return cached;
    free(cached);
    if (strcmp(state, "running")) return posix_copy("/bin/sh");
    static const char script[] =
        "uid=$(id -u 2>/dev/null || /usr/bin/id -u)\n"
        "shell=$(awk -F: -v uid=\"$uid\" '$3 == uid { print $7; exit }' /etc/passwd 2>/dev/null || true)\n"
        "case \"$shell\" in\n"
        "    \"\"|*/false|*/nologin) ;;\n"
        "    *) if [ -x \"$shell\" ]; then printf '%s\\n' \"$shell\"; exit 0; fi ;;\n"
        "esac\n"
        "for shell in /bin/bash /usr/bin/bash /bin/zsh /usr/bin/zsh /bin/ash /usr/bin/ash /bin/sh /usr/bin/sh; do\n"
        "    if [ -x \"$shell\" ]; then printf '%s\\n' \"$shell\"; exit 0; fi\n"
        "done\n"
        "printf '%s\\n' /bin/sh";
    char name[80];
    const char *command[] = {"exec", posix_container_name(record, name), "/bin/sh", "-c", script, NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    char *shell = NULL;
    if (posix_run(posix_record_runtime(record), command, &process, &error) && process.status == 0) {
        size_t start = 0, end = process.out.length;
        while (start < end && isspace((unsigned char)process.out.data[start])) start++;
        while (end > start && isspace((unsigned char)process.out.data[end - 1])) end--;
        bool valid = end > start && process.out.data[start] == '/' && end - start <= 512;
        for (size_t i = start; valid && i < end; i++) valid = !isspace((unsigned char)process.out.data[i]);
        if (valid) {
            StringBuilder text = {0};
            sb_append_n(&text, process.out.data + start, end - start);
            shell = text.data;
        }
    }
    posix_process_free(&process);
    free(error.text.data);
    if (!shell) shell = posix_copy("/bin/sh");
    if (shell) posix_state_set(record->id, "terminalShell", container_text_n(shell, strlen(shell)));
    return shell;
}

typedef struct {
    char service[256];
    unsigned port;
    char socket[512];
} PosixDeclaredEndpoint;

// Apps that an image declares with a TCP port: the port, and the socket the app
// is reached at.
static PosixDeclaredEndpoint *posix_declared_endpoints(const ContainerRecord *record, size_t *count) {
    static const char script[] =
        "for path in /opt/outershell/image-apps/*/start; do\n"
        "    [ -f \"${path}\" ] || continue\n"
        "    service=${path%/start}\n"
        "    service=${service##*/}\n"
        "    port=$(/usr/bin/awk -F= '$1 == \"port\" && $2 ~ /^[0-9]+$/ { print $2; exit }' \"${path}\")\n"
        "    socket=$(/usr/bin/awk '$0 ~ /^socket=/ { print substr($0, 8); exit }' \"${path}\")\n"
        "    [ -n \"${port}\" ] && /usr/bin/printf '%s\\t%s\\t%s\\n' \"${service}\" \"${port}\" \"${socket}\"\n"
        "done";
    const char *command[] = {"/bin/sh", "-c", script, NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    PosixDeclaredEndpoint *endpoints = NULL;
    *count = 0;
    if (posix_exec(record, command, &process, &error) && process.status == 0) {
        for (char *line = process.out.data; line && *line;) {
            char *end = strchr(line, '\n');
            size_t length = end ? (size_t)(end - line) : strlen(line), field_count = 0;
            char **fields = posix_split_tabs(line, length, false, &field_count);
            line = end ? end + 1 : NULL;
            char *socket = field_count == 3 ? fields[2] : NULL;
            size_t socket_length = socket ? strlen(socket) : 0;
            if (socket_length >= 2 && (socket[0] == '\'' || socket[0] == '"') && socket[socket_length - 1] == socket[0]) {
                socket[socket_length - 1] = 0;
                socket++;
            }
            bool valid = socket && socket[0] == '/' && strspn(fields[1], "0123456789") == strlen(fields[1]) && fields[1][0];
            for (const char *p = socket; valid && *p; p++) valid = !isspace((unsigned char)*p) && *p != '\'' && *p != '"';
            unsigned port = valid ? (unsigned)strtoul(fields[1], NULL, 10) : 0;
            PosixDeclaredEndpoint *grown = port >= 1 && port <= 65535 ? realloc(endpoints, (*count + 1) * sizeof(*grown)) : NULL;
            if (grown) {
                endpoints = grown;
                PosixDeclaredEndpoint *endpoint = &endpoints[(*count)++];
                snprintf(endpoint->service, sizeof(endpoint->service), "%s", fields[0]);
                endpoint->port = port;
                snprintf(endpoint->socket, sizeof(endpoint->socket), "%s", socket);
            }
            posix_names_free(fields, field_count);
        }
    }
    posix_process_free(&process);
    free(error.text.data);
    return endpoints;
}

// The host port that each container port is published at, as Docker reports
// them and as the configuration asks.
static unsigned posix_published_port(const ContainerRecord *record, const OrwvValue *configuration, unsigned container_port,
                                     const StringBuilder *docker_ports) {
    const OrwvValue *ports = orwv_dictionary_get(configuration, "publishedPorts");
    for (size_t i = 0; i < orwv_count(ports); i++)
        if (container_number(orwv_array_at(ports, i), "containerPort", 0) == container_port)
            return container_number(orwv_array_at(ports, i), "hostPort", 0);
    (void)record;
    for (const char *line = docker_ports->data; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t length = end ? (size_t)(end - line) : strlen(line);
        char text[256];
        snprintf(text, sizeof(text), "%.*s", (int)(length < sizeof(text) - 1 ? length : sizeof(text) - 1), line);
        line = end ? end + 1 : NULL;
        char *arrow = strstr(text, " -> "), *colon = arrow ? strrchr(arrow, ':') : NULL;
        if (!colon || (unsigned)strtoul(text, NULL, 10) != container_port) continue;
        unsigned host = (unsigned)strtoul(colon + 1, NULL, 10);
        if (host) return host;
    }
    return 0;
}

// Sends a request to the service manager of Outer Shell's support in a container,
// through a host relay, and returns the response's status and body.
static bool posix_container_ui(const ContainerRecord *record, uint16_t route, const char *query, const char *body, size_t body_length,
                               uint32_t *status, StringBuilder *response, ContainerError *error);

// The services that the container's service manager runs now, and in known,
// all those it manages; both NULL if they could not be read.
static OrwvValue *posix_running_services(const ContainerRecord *record, OrwvValue **known) {
    uint32_t status = 0;
    StringBuilder body = {0};
    ContainerError error = {0};
    OrwvValue *services = NULL;
    *known = NULL;
    if (posix_container_ui(record, 1, "", "", 0, &status, &body, &error) && status == 200 && body.length >= 12) {
        services = orwv_array();
        *known = orwv_array();
        uint32_t count = read_uint32_le((const unsigned char *)body.data + 8);
        for (uint32_t i = 0; count <= 100000 && 12 + (size_t)count * 8 <= body.length && i < count; i++) {
            StringBuilder parent = body;
            uint32_t offset = read_uint32_le((const unsigned char *)parent.data + 12 + i * 8);
            uint32_t length = read_uint32_le((const unsigned char *)parent.data + 16 + i * 8);
            if (offset > body.length || length > body.length - offset || length < 48) continue;
            const unsigned char *backend = (const unsigned char *)body.data + offset;
            uint32_t id_offset = read_uint32_le(backend), id_length = read_uint32_le(backend + 4);
            uint32_t state_offset = read_uint32_le(backend + 40), state_length = read_uint32_le(backend + 44);
            if (id_offset > length || id_length > length - id_offset || state_offset > length || state_length > length - state_offset)
                continue;
            orwv_array_append(*known, container_text_n((const char *)backend + id_offset, id_length));
            if (state_length == 7 && !memcmp(backend + state_offset, "running", 7))
                orwv_array_append(services, container_text_n((const char *)backend + id_offset, id_length));
        }
    }
    free(body.data);
    free(error.text.data);
    return services;
}

static bool posix_service_listed(const OrwvValue *services, const char *service) {
    for (size_t i = 0; i < orwv_count(services); i++) {
        char *value = orwv_copy_string(orwv_array_at(services, i));
        bool match = value && !strcmp(value, service);
        free(value);
        if (match) return true;
    }
    return false;
}

static const char *posix_column(char **headers, size_t header_count, char **fields, size_t field_count, const char *name) {
    for (size_t i = 0; i < header_count && i < field_count; i++)
        if (!strcmp(headers[i], name)) return fields[i];
    return "";
}

// The apps that a running container registered, or NULL if they could not be read.
static OrwvValue *posix_app_snapshots(const ContainerRecord *record, const OrwvValue *configuration) {
    const char *list[] = {"/usr/local/bin/outerctl", "app", "list", NULL};
    PosixProcess process = {0};
    ContainerError error = {0};
    if (!posix_exec(record, list, &process, &error) || process.status != 0) {
        posix_process_free(&process);
        free(error.text.data);
        return NULL;
    }
    OrwvValue *known = NULL, *running = posix_running_services(record, &known);
    size_t endpoint_count = 0;
    PosixDeclaredEndpoint *endpoints = posix_declared_endpoints(record, &endpoint_count);
    char name[80];
    const char *port_command[] = {"port", posix_container_name(record, name), NULL};
    PosixProcess ports = {0};
    ContainerError port_error = {0};
    if (posix_record_runtime(record)->apple || !posix_run(posix_record_runtime(record), port_command, &ports, &port_error) || ports.status != 0) {
        ports.out.length = 0;
        if (ports.out.data) ports.out.data[0] = 0;
    }
    OrwvValue *apps = orwv_array();
    char **headers = NULL;
    size_t header_count = 0;
    for (char *line = process.out.data; line && *line;) {
        char *end = strchr(line, '\n');
        size_t length = end ? (size_t)(end - line) : strlen(line), count = 0;
        char *current = line;
        line = end ? end + 1 : NULL;
        if (!length) continue;
        if (!headers) {
            headers = posix_split_tabs(current, length, false, &header_count);
            continue;
        }
        char **fields = posix_split_tabs(current, length, false, &count);
#define POSIX_FIELD(key) posix_column(headers, header_count, fields, count, key)
        const char *service = POSIX_FIELD("service_id");
        const char *socket = POSIX_FIELD("socket_path");
        const PosixDeclaredEndpoint *declared = NULL;
        for (size_t i = 0; i < endpoint_count; i++) if (!strcmp(endpoints[i].service, service)) declared = &endpoints[i];
        char declared_port[16] = "";
        if (declared) snprintf(declared_port, sizeof(declared_port), "%u", declared->port);
        const char *host = POSIX_FIELD("host");
        if (!socket[0] && !strcmp(POSIX_FIELD("endpoint_kind"), "1") && !strcmp(POSIX_FIELD("scheme"), "1") && declared &&
            (!strcmp(host, "localhost") || !strcmp(host, "127.0.0.1") || !strcmp(host, "::1")) &&
            !strcmp(POSIX_FIELD("port"), declared_port))
            socket = declared->socket;
        if (service[0] && socket[0]) {
            bool is_running = running && posix_service_listed(running, service);
            if (!is_running && socket[0] == '/' && !(known && posix_service_listed(known, service))) {
                const char *test[] = {"/usr/bin/test", "-S", socket, NULL};
                is_running = posix_exec_succeeds(record, test);
            }
            const char *display = POSIX_FIELD("display_name");
            OrwvValue *app = orwv_dictionary();
            container_set_text(app, "frontendID", POSIX_FIELD("frontend_id"));
            container_set_text(app, "serviceID", service);
            container_set_text(app, "displayName", display[0] ? display : service);
            container_set_text(app, "socketPath", socket);
            container_set_text(app, "externalSocketPath", POSIX_FIELD("external_socket_path"));
            container_set_text(app, "url", POSIX_FIELD("url"));
            container_set_text(app, "iconPath", POSIX_FIELD("icon_path"));
            container_set_flag(app, "isRunning", is_running);
            container_set_number(app, "publishedPort",
                                 declared ? posix_published_port(record, configuration, declared->port, &ports.out) : 0);
            StringBuilder cache = {0};
            sb_append(&cache, "app-");
            sb_append(&cache, service);
            OrwvValue *icon = cache.data ? posix_copy_icon(record, POSIX_FIELD("icon_path"), cache.data) : NULL;
            if (icon) container_set(app, "iconData", icon);
            free(cache.data);
            orwv_array_append(apps, app);
        }
#undef POSIX_FIELD
        posix_names_free(fields, count);
    }
    posix_names_free(headers, header_count);
    posix_process_free(&process);
    posix_process_free(&ports);
    free(error.text.data);
    free(port_error.text.data);
    free(endpoints);
    orwv_free(running);
    orwv_free(known);
    return apps;
}

// The host relay folder for a container's sockets: in the user's runtime folder
// on Linux, and on macOS in /private/tmp, whose paths are short enough for sockets.
static char *posix_relay_directory(const char *id) {
    char runtime[PATH_MAX], name[48];
#ifdef __APPLE__
    snprintf(runtime, sizeof(runtime), "/private/tmp/outershell-%ld", (long)getuid());
    if (mkdir(runtime, 0700) != 0 && errno != EEXIST) return NULL;
    snprintf(name, sizeof(name), "container-relays/%.8s", id);
#else
    posix_runtime_directory_path(runtime);
    snprintf(name, sizeof(name), "outershell-relays/%.8s", id);
#endif
    return posix_join(runtime, name);
}

static char *posix_relay_path(const char *id, const char *inner, const char *suffix) {
    char name[32], *directory = posix_relay_directory(id);
    container_relay_socket_name(inner, name);
    char *extension = strrchr(name, '.');
    if (suffix && extension) snprintf(extension, sizeof(name) - (size_t)(extension - name), "%s", suffix);
    char *path = directory ? posix_join(directory, name) : NULL;
    free(directory);
    return path;
}

static void posix_stop_relays(const char *id) {
    container_link_stop(id);
}

static bool posix_authorize_host_socket(const char *path) {
    char error[512] = "";
    bool ok = append_outerssh_http_unix_allowlist_entry(path, false, error, sizeof(error));
    if (!ok) fprintf(stderr, "Could not allow %s: %s\n", path, error);
    return ok;
}

// Lets clients of Outer Shell's support in the container use a socket in it.
static bool posix_authorize_container_socket(const ContainerRecord *record, const char *socket, ContainerError *error) {
    if (socket[0] != '/') return container_fail(error, "Container socket path must be absolute.");
    const char *owner_command[] = {"/bin/sh", "-c", "exec stat -c %u -- \"$1\"", "sh", socket, NULL};
    PosixProcess process = {0};
    if (!posix_exec_checked(record, owner_command, &process, error)) {
        posix_process_free(&process);
        return false;
    }
    process.out.data[strcspn(process.out.data, "\r\n \t")] = 0;
    bool user_socket = !strcmp(process.out.data, "0") && !strncmp(socket, "/run/user/0/", 12);
    posix_process_free(&process);
    const char *directory = user_socket ? "/root/.config/outerssh" : "/etc/outerssh";
    StringBuilder script = {0}, allowlist = {0};
    sb_append(&allowlist, directory);
    sb_append(&allowlist, "/http-unix.allow");
    bool ok = sb_append(&script, "set -e; mkdir -p ") && posix_shell_quote(&script, directory) &&
              sb_append(&script, "; touch ") && posix_shell_quote(&script, allowlist.data) &&
              sb_append(&script, "; if ! grep -Fxq -- ") && posix_shell_quote(&script, socket) && sb_append(&script, " ") &&
              posix_shell_quote(&script, allowlist.data) && sb_append(&script, "; then printf '%s\\n' ") &&
              posix_shell_quote(&script, socket) && sb_append(&script, " >> ") && posix_shell_quote(&script, allowlist.data) &&
              sb_append(&script, "; fi; chmod 0600 ") && posix_shell_quote(&script, allowlist.data);
    const char *command[] = {"/bin/sh", "-c", script.data, NULL};
    ok = ok && posix_exec_checked(record, command, &process, error);
    posix_process_free(&process);
    free(script.data);
    free(allowlist.data);
    return ok;
}

// Installs the socket bridge in a container that does not have this version of it.
static bool posix_ensure_socket_bridge(const ContainerRecord *record, ContainerError *error) {
    const char *version[] = {"/usr/local/bin/outershell-socket-bridge", "--version", NULL};
    PosixProcess process = {0};
    ContainerError ignored = {0};
    bool current = posix_exec(record, version, &process, &ignored) && process.status == 0;
    if (current) {
        size_t end = process.out.length;
        while (end && isspace((unsigned char)process.out.data[end - 1])) end--;
        current = end == strlen(posix_bridge_version) && !memcmp(process.out.data, posix_bridge_version, end);
    }
    posix_process_free(&process);
    free(ignored.text.data);
    if (current) return true;
    const char *platform_command[] = {"/bin/sh", "-c",
        "architecture=$(/bin/uname -m)\n"
        "case \"$architecture\" in\n"
        "    aarch64|arm64) architecture=aarch64 ;;\n"
        "    x86_64|amd64) architecture=x86_64 ;;\n"
        "    *) exit 1 ;;\n"
        "esac\n"
        "/usr/bin/printf '%s' \"$architecture\"\n", NULL};
    if (!posix_exec_checked(record, platform_command, &process, error)) {
        posix_process_free(&process);
        return false;
    }
    char platform[32];
    snprintf(platform, sizeof(platform), "%s", process.out.data);
    platform[strcspn(platform, "\r\n \t")] = 0;
    posix_process_free(&process);
    if (!platform[0] || strstr(platform, "..") || strchr(platform, '/'))
        return container_fail(error, "Outer Shell could not identify the container platform.");
    char *resources = posix_support_resources(), *bin = resources ? posix_join(resources, "bin") : NULL;
    char *directory = bin ? posix_join(bin, platform) : NULL;
    char *source = directory ? posix_join(directory, "outershell-socket-bridge") : NULL;
    bool ok = posix_is_real_file(source) ||
              container_fail(error, "Outer Shell does not include a socket bridge for this container platform.");
    char name[80];
    StringBuilder target = {0};
    sb_append(&target, posix_container_name(record, name));
    sb_append(&target, ":/tmp/outershell-socket-bridge");
    const char *copy[] = {"cp", source, target.data, NULL};
    const char *install[] = {"/bin/sh", "-c",
                             "install -d -m 0755 /usr/local/bin && install -m 0755 /tmp/outershell-socket-bridge "
                             "/usr/local/bin/outershell-socket-bridge && rm -f /tmp/outershell-socket-bridge", NULL};
    ok = ok && posix_run_do(posix_record_runtime(record), copy, error) && posix_exec_checked(record, install, &process, error);
    posix_process_free(&process);
    ok = ok && posix_exec_checked(record, version, &process, error);
    posix_process_free(&process);
    free(resources); free(bin); free(directory); free(source); free(target.data);
    return ok;
}

// The host socket that relays to a socket in a container, served by outershelld's reactor.
static char *posix_ensure_relay(const ContainerRecord *record, const char *inner, ContainerError *error) {
    char *published = posix_relay_path(record->id, inner, NULL), *directory = posix_relay_directory(record->id);
    char name[80];
    bool ok = published && directory;
    if (ok && container_link_serves(published)) {
        posix_authorize_host_socket(published);
        free(directory);
        return published;
    }
    ok = ok && posix_ensure_socket_bridge(record, error) && mkdir_p(directory) && chmod(directory, 0700) == 0 &&
         posix_authorize_container_socket(record, inner, error);
    if (ok && !container_link_relay(record->id, posix_record_runtime(record), posix_container_name(record, name), inner, published,
                                    false))
        ok = container_fail(error, "The container socket relay did not start.");
    if (ok) posix_authorize_host_socket(published);
    free(directory);
    if (ok) return published;
    free(published);
    return NULL;
}

// A relay for a stopped container's socket, which starts the container when a
// client connects. The socket was authorized in the container when it last ran.
static char *posix_ensure_sleeping_relay(const ContainerRecord *record, const char *inner) {
    char *published = posix_relay_path(record->id, inner, NULL), *directory = posix_relay_directory(record->id);
    char name[80];
    bool ok = published && directory;
    if (ok && !container_link_serves(published))
        ok = mkdir_p(directory) && chmod(directory, 0700) == 0 &&
             container_link_relay(record->id, posix_record_runtime(record), posix_container_name(record, name), inner, published,
                                  true);
    if (ok) posix_authorize_host_socket(published);
    free(directory);
    if (ok) return published;
    free(published);
    return NULL;
}

// The containers being started for clients of their sleeping relays.
static pthread_mutex_t g_waking_mutex = PTHREAD_MUTEX_INITIALIZER;
static char **g_waking;
static size_t g_waking_count;

static bool posix_set_waking(const char *id, bool waking) {
    pthread_mutex_lock(&g_waking_mutex);
    bool found = false;
    for (size_t i = 0; i < g_waking_count; i++)
        if (!strcmp(g_waking[i], id)) {
            found = true;
            if (!waking) {
                free(g_waking[i]);
                g_waking[i--] = g_waking[--g_waking_count];
            }
        }
    char **grown = waking && !found ? realloc(g_waking, (g_waking_count + 1) * sizeof(*grown)) : NULL;
    if (grown) {
        g_waking = grown;
        g_waking[g_waking_count] = posix_copy(id);
        if (g_waking[g_waking_count]) g_waking_count++;
    }
    pthread_mutex_unlock(&g_waking_mutex);
    return found;
}

static bool posix_waking(const char *id) {
    pthread_mutex_lock(&g_waking_mutex);
    bool found = false;
    for (size_t i = 0; i < g_waking_count; i++) found = found || !strcmp(g_waking[i], id);
    pthread_mutex_unlock(&g_waking_mutex);
    return found;
}

// Starts a container for clients of its sleeping relays. Once it has started,
// posix_platform_started wakes the relays.
static void posix_wake_container(void *argument) {
    char *id = argument;
    ContainerRequest request = {.operation = "start", .has_workspace = true};
    snprintf(request.workspace, sizeof(request.workspace), "%s", id);
    OrwvValue *result = orwv_dictionary();
    ContainerError error = {0};
    bool handled = false;
    bool ok = container_operate(posix_platform(), &request, result, &error, &handled) && handled;
#ifdef __APPLE__
    if (ok) OuterShelldMarkBackendEventChanged();
#endif
    if (!ok) {
        fprintf(stderr, "Could not start container %s for a connection: %s\n", id, error.text.data ? error.text.data : "");
        posix_relays_wake_failed(id);
    }
    posix_set_waking(id, false);
    orwv_free(result);
    free(error.text.data);
    free(id);
}

static bool posix_platform_background(void *context, void (*function)(void *argument), void *argument);

static void posix_relays_wanted(const char *id) {
    if (posix_set_waking(id, true)) return;
    char *copy = posix_copy(id);
    if (!copy || !posix_platform_background(NULL, posix_wake_container, copy)) {
        free(copy);
        posix_set_waking(id, false);
        posix_relays_wake_failed(id);
    }
}

// Waits, for at most 15 seconds, until the sockets that the container's service
// manager serves for its apps exist, so that relays opened then reach them.
static void posix_wait_for_app_sockets(const ContainerRecord *record) {
    OrwvValue *configuration = posix_configuration(record->id);
    OrwvValue *apps = posix_app_snapshots(record, configuration);
    const char *command[64] = {"/bin/sh", "-c",
                               "i=0; while [ $i -lt 60 ]; do ready=1; for socket; do [ -S \"$socket\" ] || ready=0; done; "
                               "[ $ready = 1 ] && exit 0; sleep 0.25; i=$((i + 1)); done", "sh"};
    size_t count = 4;
    char *sockets[60] = {0};
    for (size_t i = 0; i < orwv_count(apps) && count < 63; i++) {
        char *socket = container_string(orwv_array_at(apps, i), "socketPath");
        if (socket && !strncmp(socket, "/run/user/0/outershell/", 23)) {
            sockets[count - 4] = socket;
            command[count++] = socket;
        } else {
            free(socket);
        }
    }
    command[count] = NULL;
    PosixProcess process = {0};
    ContainerError error = {0};
    if (count > 4) posix_exec(record, command, &process, &error);
    posix_process_free(&process);
    free(error.text.data);
    for (size_t i = 0; i < count - 4; i++) free(sockets[i]);
    orwv_free(apps);
    orwv_free(configuration);
}

static bool posix_read_all(int fd, void *buffer, size_t length) {
    unsigned char *bytes = buffer;
    while (length) {
        ssize_t count = read(fd, bytes, length);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        bytes += count;
        length -= (size_t)count;
    }
    return true;
}

static bool posix_container_ui(const ContainerRecord *record, uint16_t route, const char *query, const char *body, size_t body_length,
                               uint32_t *status, StringBuilder *response, ContainerError *error) {
    size_t query_length = strlen(query);
    StringBuilder message = {0};
    bool ok = binary_append_zero(&message, 28) && sb_append_n(&message, query, query_length) &&
              sb_append_n(&message, body, body_length);
    if (!ok) return container_fail(error, "Out of memory.");
    unsigned char *bytes = (unsigned char *)message.data;
    write_uint32_le(bytes, (uint32_t)(message.length - 4));
    write_uint16_le(bytes + 4, 26);
    write_uint16_le(bytes + 6, route);
    write_uint32_le(bytes + 12, 24);
    write_uint32_le(bytes + 16, (uint32_t)query_length);
    write_uint32_le(bytes + 20, (uint32_t)(24 + query_length));
    write_uint32_le(bytes + 24, (uint32_t)body_length);
    char *control = posix_ensure_relay(record, posix_container_api, error);
    int fd = control ? posix_socket(false) : -1;
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    ok = fd >= 0 && strlen(control) < sizeof(address.sun_path);
    if (ok) {
        snprintf(address.sun_path, sizeof(address.sun_path), "%s", control);
        struct timeval timeout = {.tv_sec = 15};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        ok = connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0 && queue_all(fd, message.data, message.length);
    }
    unsigned char length_bytes[4];
    uint32_t length = 0;
    ok = ok && posix_read_all(fd, length_bytes, 4) && (length = read_uint32_le(length_bytes)) >= 24 &&
         length <= 16 * 1024 * 1024 && sb_reserve(response, length);
    if (ok) {
        StringBuilder reply = {0};
        ok = sb_reserve(&reply, length) && posix_read_all(fd, reply.data, length);
        if (ok) reply.length = length;
        const unsigned char *data = (const unsigned char *)reply.data;
        uint32_t offset = ok ? read_uint32_le(data + 16) : 0, size = ok ? read_uint32_le(data + 20) : 0;
        ok = ok && read_uint16_le(data) == 107 && offset <= length && size <= length - offset;
        if (ok) {
            *status = read_uint32_le(data + 2);
            sb_append_n(response, reply.data + offset, size);
        }
        free(reply.data);
    }
    if (fd >= 0) close(fd);
    free(control);
    free(message.data);
    return ok || container_fail(error, "The container service manager returned an invalid response.");
}

// Tells a container the address of each app, so that the apps know it when they start.
static void posix_assign_addresses(const ContainerRecord *record, const OrwvValue *apps) {
    char name[80];
    for (size_t i = 0; i < orwv_count(apps); i++) {
        const OrwvValue *app = orwv_array_at(apps, i);
        char *socket = container_string(app, "socketPath"), *current = container_string(app, "externalSocketPath");
        char *service = container_string(app, "serviceID"), *frontend = container_string(app, "frontendID");
        char *relay = socket ? posix_relay_path(record->id, socket, NULL) : NULL;
        char *address = relay ? container_app_address(container_number(app, "publishedPort", 0), relay) : NULL;
        if (address && service && frontend && (!current || strcmp(current, address))) {
            PosixHost storage;
            ContainerHost host = posix_container_host(&storage, posix_record_runtime(record), record->id, false);
            StringBuilder output = {0};
            if (!container_assign_address(&host, posix_container_name(record, name), service, frontend, address, &output))
                fprintf(stderr, "Could not assign an address to %s: %.*s\n", service, (int)output.length, output.data ? output.data : "");
            free(output.data);
            posix_container_host_free(&storage);
        }
        free(socket); free(current); free(service); free(frontend); free(relay); free(address);
    }
}

// Assigns addresses once a container that just started has registered the apps in its image.
static void posix_assign_addresses_after_start(const ContainerRecord *record) {
    OrwvValue *configuration = posix_configuration(record->id);
    const char *list[] = {"/bin/sh", "-c",
                          "cd /etc/outershell/apps.d 2>/dev/null && /bin/ls; "
                          "cd /etc/outershell/registrations.d 2>/dev/null && "
                          "grep -l -x -e Argument=endpoint -e Argument=app -- *.outerregistration 2>/dev/null; true",
                          NULL};
    for (int attempt = 0; attempt < 20; attempt++) {
        PosixProcess process = {0};
        ContainerError error = {0};
        bool listed = posix_exec(record, list, &process, &error);
        OrwvValue *apps = posix_app_snapshots(record, configuration);
        if (apps) posix_assign_addresses(record, apps);
        bool complete = true;
        for (char *name = listed ? strtok(process.out.data, " \t\r\n") : NULL; name; name = strtok(NULL, " \t\r\n")) {
            size_t length = strlen(name);
            if (length > 3 && !strcmp(name + length - 3, ".sh")) name[length - 3] = 0;
            else if (length > 18 && !strcmp(name + length - 18, ".outerregistration")) name[length - 18] = 0;
            else continue;
            complete = complete && apps && container_item(apps, "serviceID", name);
        }
        posix_process_free(&process);
        free(error.text.data);
        orwv_free(apps);
        if (complete) break;
        usleep(250000);
    }
    orwv_free(configuration);
}

static OrwvValue *posix_endpoint_icon(const OrwvValue *app, const char *id) {
    char *socket = container_string(app, "externalSocketPath"), *inner = container_string(app, "socketPath");
    unsigned port = container_number(app, "publishedPort", 0);
    if ((!socket || !socket[0]) && inner && inner[0] == '/') {
        free(socket);
        socket = posix_relay_path(id, inner, NULL);
    }
    char path[PATH_MAX];
    OrwvValue *data = NULL;
    if (endpoint_icon_cached_path(port ? NULL : socket, "localhost", port > 65535 ? 0 : (int)port, path, sizeof(path)))
        data = posix_file_data(path, ENDPOINT_ICON_MAXIMUM_BYTES);
    free(socket); free(inner);
    return data;
}

static bool posix_operation_publish_socket(const ContainerRecord *record, const OrwvValue *request, OrwvValue *result, ContainerError *error) {
    char *path = container_string(request, "socketPath");
    bool ok = (path && !strncmp(path, "/run/user/", 10)) || container_fail(error, "The container returned an invalid socket path.");
    char *published = ok ? posix_ensure_relay(record, path, error) : NULL;
    if (published) container_set_text(result, "publishedSocketPath", published);
    free(path);
    free(published);
    return published != NULL;
}
