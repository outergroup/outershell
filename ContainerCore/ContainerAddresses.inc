// The addresses that a container's apps are reached at on the host, and the
// commands that tell the container about them.

// `exec` as root, with the environment that Outer Shell's support in a container
// expects, running command.
static bool container_exec_arguments(const char *runtime_id, const char *const *command, ContainerArguments *args) {
    const char *prefix[] = {"exec", "--user", "root", runtime_id, "/usr/bin/env", "-i", "HOME=/root", "USER=root",
                            "LOGNAME=root", "XDG_RUNTIME_DIR=/run/user/0",
                            "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                            "OUTERSHELLD_API_SOCKET=/run/user/0/outershelld-api"};
    bool ok = true;
    for (size_t i = 0; ok && i < sizeof(prefix) / sizeof(*prefix); i++) ok = container_argument(args, prefix[i]);
    for (size_t i = 0; ok && command[i]; i++) ok = container_argument(args, command[i]);
    return ok;
}

// Tells a container that an app is reached at address: a host socket path, a
// Windows named pipe, or tcp://127.0.0.1:<port>.
static bool container_assign_address(const ContainerHost *host, const char *runtime_id, const char *service,
                                     const char *frontend, const char *address, StringBuilder *output) {
    const char *command[] = {"/usr/local/bin/outerctl", "app", "upsert", "--backend", service, "--frontend-id", frontend,
                             "--external-socket-path", address, NULL};
    ContainerArguments args = {0};
    bool ok = container_exec_arguments(runtime_id, command, &args) && container_run(host, (const char *const *)args.values, output);
    container_arguments_free(&args);
    return ok;
}

// An app with a published port is reached through it; others through a relay.
static char *container_app_address(unsigned published_port, const char *relay) {
    char address[64];
    if (!published_port) return container_copy_text(relay);
    snprintf(address, sizeof(address), "tcp://127.0.0.1:%u", published_port);
    return container_copy_text(address);
}

// The file name of the host socket that relays to a socket in a container, in
// the container's relay folder: FNV-1a 64 of the socket path.
static void container_relay_socket_name(const char *socket, char name[22]) {
    uint64_t digest = 14695981039346656037ull;
    for (const unsigned char *p = (const unsigned char *)socket; *p; p++) digest = (digest ^ *p) * 1099511628211ull;
    snprintf(name, 22, "%016llx.sock", (unsigned long long)digest);
}

// The name of the named pipe that relays to a socket in a container on Windows:
// <kind>.<first 16 bytes of SHA-256 of the container identifier, a zero byte,
// the user's identity in the container, and the socket path>.
static bool container_relay_pipe_name(const char *kind, const char *id, const void *user, size_t user_length,
                                      const char *socket, char *name, size_t capacity) {
    StringBuilder identity = {0};
    unsigned char digest[32];
    bool ok = sb_append_n(&identity, id, strlen(id) + 1) && sb_append_n(&identity, user, user_length) &&
              sb_append(&identity, socket);
    if (ok) container_sha256(identity.data, identity.length, digest);
    free(identity.data);
    if (!ok || capacity < strlen(kind) + 34) return false;
    int written = snprintf(name, capacity, "%s.", kind);
    for (size_t i = 0; i < 16; i++) snprintf(name + written + i * 2, 3, "%02x", digest[i]);
    return true;
}

// A stable container identifier for a runtime container that Outer Shell did not
// create: a UUID from the SHA-256 of "<provider>:<runtime identifier>".
static bool container_identity(const char *provider_id, const char *runtime_id, char id[37]) {
    StringBuilder input = {0};
    unsigned char hash[32];
    bool ok = sb_append(&input, provider_id) && sb_append(&input, ":") && sb_append(&input, runtime_id);
    if (ok) container_sha256(input.data, input.length, hash);
    free(input.data);
    if (ok)
        snprintf(id, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 hash[0], hash[1], hash[2], hash[3], hash[4], hash[5], hash[6], hash[7],
                 hash[8], hash[9], hash[10], hash[11], hash[12], hash[13], hash[14], hash[15]);
    return ok;
}
