// Links to a running container through outershell-socket-bridge in it. A relay
// carries each connection to a socket in the container as a stream of one
// bridge, and a watcher long-polls the container's service manager for changes
// to its apps.
//
// The link engine does no I/O and keeps no clock. A platform drives each link:
// it reports what happened, with the time in milliseconds, then does what the
// link's state asks for. It runs a bridge while container_link_bridge_wanted,
// writes container_link_bridge_output to the bridge, serves each client as
// container_link_client_at describes, and calls container_link_tick again at
// container_link_wake_at. Calls into one link must not overlap.
//
// The bridge speaks frames of a 16-byte header (magic, version, type, stream,
// length) and data.
//
// A relay is dormant while its container is stopped: it wants no bridge, and
// its clients wait, for at most LINK_WAKE_MS, while container_link_wants_wake
// asks the platform to start the container. container_link_set_dormant(false)
// opens their streams, and container_link_wake_failed closes them.

enum {
    LINK_MAGIC = 0x3142524F,
    LINK_HELLO = 1, LINK_OPEN = 2, LINK_OPEN_OK = 3, LINK_OPEN_ERROR = 4, LINK_DATA = 5, LINK_EOF = 6,
    LINK_CLOSE = 7, LINK_PING = 8, LINK_PONG = 9, LINK_SOCKET_STATE = 10,
    LINK_HEADER = 16,
    LINK_MAX_FRAME = 1024 * 1024,
    LINK_CHUNK = 65536,
    LINK_MAX_STREAMS = 256,
    LINK_BUFFER_LIMIT = 64 * 1024 * 1024,
    LINK_READ_LIMIT = 4 * 1024 * 1024,
    LINK_REPLY_LIMIT = 4 * 1024 * 1024,
    LINK_PING_MS = 15000,
    LINK_OPEN_MS = 10000,
    LINK_WAKE_MS = 120000,
    LINK_LINGER_MS = 30000,
    LINK_WATCH_RETRY_MS = 5000,
};
#define LINK_NEVER INT64_MAX

static const char container_link_api_socket[] = "/run/user/0/outershelld-api";

typedef struct {
    uint64_t client;
    uint32_t id;
    bool sent_open, attached, opened, remote_open, local_open, finished, closing;
    int64_t deadline;
    StringBuilder output, early;
    size_t written;
} LinkStream;

typedef struct {
    bool watcher, running, broken, dormant;
    StringBuilder incoming, outgoing;
    size_t written;
    LinkStream *streams;
    size_t stream_count;
    uint32_t next_stream;
    int64_t ping_at, idle_since, retry_at;
    StringBuilder reply;
    uint64_t version;
    bool baseline, changed;
} ContainerLink;

// What the platform does for one client of a relay: write OUTPUT to it, read
// from it while READ, shut its write side once OUTPUT is written when SHUTDOWN
// (or close it, where a connection cannot be half closed), and close it when
// CLOSE. Then it reports container_link_client_closed.
typedef struct {
    uint64_t client;
    const char *output;
    size_t output_length;
    bool read, shutdown, close;
} ContainerLinkClient;

// A request to the service manager of Outer Shell's support in a container.
static StringBuilder container_service_message(uint16_t route, const char *query, const char *form) {
    size_t query_length = strlen(query), form_length = strlen(form);
    StringBuilder message = {0};
    unsigned char header[28] = {0};
    write_uint32_le(header, (uint32_t)(24 + query_length + form_length));
    write_uint16_le(header + 4, 26);
    write_uint16_le(header + 6, route);
    write_uint32_le(header + 12, 24);
    write_uint32_le(header + 16, (uint32_t)query_length);
    write_uint32_le(header + 20, (uint32_t)(24 + query_length));
    write_uint32_le(header + 24, (uint32_t)form_length);
    if (!sb_append_n(&message, (const char *)header, sizeof(header)) || !sb_append_n(&message, query, query_length) ||
        !sb_append_n(&message, form, form_length)) {
        free(message.data);
        message = (StringBuilder){0};
    }
    return message;
}

// The length of a service manager reply that begins with these bytes, 0 while
// too few bytes have arrived to tell, or SIZE_MAX when the reply is invalid.
static size_t container_service_reply_length(const char *data, size_t length) {
    if (length < 4) return 0;
    size_t expected = (size_t)read_uint32_le((const unsigned char *)data) + 4;
    return expected < 28 || expected > LINK_REPLY_LIMIT ? SIZE_MAX : expected;
}

// The status and body of a complete service manager reply, or false.
static bool container_service_reply(const char *data, size_t length, uint32_t *status, const char **body, size_t *body_length) {
    if (length < 28 || container_service_reply_length(data, length) != length) return false;
    const unsigned char *packet = (const unsigned char *)data + 4;
    size_t size = length - 4;
    uint32_t offset = read_uint32_le(packet + 16), count = read_uint32_le(packet + 20);
    if (read_uint16_le(packet) != 107 || offset > size || count > size - offset) return false;
    *status = read_uint32_le(packet + 2);
    *body = (const char *)packet + offset;
    *body_length = count;
    return true;
}

// The body of a complete service manager reply that succeeded, or false.
static bool container_service_reply_body(const char *data, size_t length, const char **body, size_t *body_length) {
    uint32_t status = 0;
    return container_service_reply(data, length, &status, body, body_length) && status == 200;
}

static void container_link_init(ContainerLink *link, bool watcher) {
    *link = (ContainerLink){.watcher = watcher, .next_stream = 1};
}

static void link_stream_free(LinkStream *stream) {
    free(stream->output.data);
    free(stream->early.data);
}

static void container_link_free(ContainerLink *link) {
    for (size_t i = 0; i < link->stream_count; i++) link_stream_free(&link->streams[i]);
    free(link->streams);
    free(link->incoming.data);
    free(link->outgoing.data);
    free(link->reply.data);
    *link = (ContainerLink){0};
}

static bool link_send(ContainerLink *link, uint16_t type, uint32_t stream, const void *data, size_t length) {
    if (!link->running || link->broken) return false;
    unsigned char header[LINK_HEADER];
    write_uint32_le(header, LINK_MAGIC);
    write_uint16_le(header + 4, 1);
    write_uint16_le(header + 6, type);
    write_uint32_le(header + 8, stream);
    write_uint32_le(header + 12, (uint32_t)length);
    if (link->outgoing.length - link->written + LINK_HEADER + length > LINK_BUFFER_LIMIT ||
        !sb_append_n(&link->outgoing, (const char *)header, LINK_HEADER) ||
        (length && !sb_append_n(&link->outgoing, data, length))) {
        link->broken = true;
        return false;
    }
    return true;
}

static void link_send_data(ContainerLink *link, uint32_t stream, const char *data, size_t length) {
    for (size_t at = 0; at < length; at += LINK_CHUNK)
        link_send(link, LINK_DATA, stream, data + at, length - at < LINK_CHUNK ? length - at : LINK_CHUNK);
}

static LinkStream *link_find_client(ContainerLink *link, uint64_t client) {
    for (size_t i = 0; i < link->stream_count; i++)
        if (link->streams[i].client == client) return &link->streams[i];
    return NULL;
}

static LinkStream *link_find_stream(ContainerLink *link, uint32_t id) {
    for (size_t i = 0; i < link->stream_count; i++)
        if (link->streams[i].attached && link->streams[i].id == id) return &link->streams[i];
    return NULL;
}

static void link_remove_stream(ContainerLink *link, LinkStream *stream) {
    link_stream_free(stream);
    *stream = link->streams[--link->stream_count];
}

// Opens a stream at the running bridge.
static void link_open(ContainerLink *link, LinkStream *stream) {
    do {
        stream->id = link->next_stream++;
        if (!link->next_stream) link->next_stream = 1;
    } while (!stream->id || link_find_stream(link, stream->id));
    stream->sent_open = stream->attached = true;
    link_send(link, LINK_OPEN, stream->id, NULL, 0);
    link_send_data(link, stream->id, stream->early.data, stream->early.length);
    if (!stream->local_open) link_send(link, LINK_EOF, stream->id, NULL, 0);
    free(stream->early.data);
    stream->early = (StringBuilder){0};
}

// Ends a stream at the bridge, which will send nothing more for it.
static void link_detach(ContainerLink *link, LinkStream *stream, bool notify) {
    if (stream->attached && notify) link_send(link, LINK_CLOSE, stream->id, NULL, 0);
    stream->attached = false;
    stream->remote_open = false;
}

static bool link_drained(const LinkStream *stream) {
    return stream->written == stream->output.length;
}

// Starts the watcher's next long-poll, when it is due.
static void link_poll(ContainerLink *link, int64_t now) {
    if (!link->watcher || !link->running || link->broken || now < link->retry_at) return;
    for (size_t i = 0; i < link->stream_count; i++)
        if (!link->streams[i].client) return;
    LinkStream *grown = realloc(link->streams, (link->stream_count + 1) * sizeof(*grown));
    if (!grown) {
        link->retry_at = now + LINK_WATCH_RETRY_MS;
        return;
    }
    link->streams = grown;
    LinkStream *stream = &link->streams[link->stream_count++];
    *stream = (LinkStream){.remote_open = true, .local_open = true, .deadline = now + LINK_OPEN_MS};
    link->reply.length = 0;
    link_open(link, stream);
}

// The long-poll's reply ended. A change to the container's apps sets changed.
static void link_poll_ended(ContainerLink *link, LinkStream *stream, int64_t now) {
    const char *body = NULL;
    size_t length = 0;
    if (container_service_reply_body(link->reply.data, link->reply.length, &body, &length) && length >= 40) {
        const unsigned char *bytes = (const unsigned char *)body;
        uint64_t version = (uint64_t)read_uint32_le(bytes + 8) | (uint64_t)read_uint32_le(bytes + 12) << 32;
        if (link->baseline && version != link->version) link->changed = true;
        link->version = version;
        link->baseline = true;
    } else {
        link->retry_at = now + LINK_WATCH_RETRY_MS;
    }
    link_detach(link, stream, true);
    link_remove_stream(link, stream);
}

static void link_frame(ContainerLink *link, uint16_t type, uint32_t id, const char *data, size_t length, int64_t now) {
    if (type == LINK_PING) {
        link_send(link, LINK_PONG, id, data, length);
        return;
    }
    if (type == LINK_HELLO || type == LINK_PONG || type == LINK_SOCKET_STATE) return;
    LinkStream *stream = link_find_stream(link, id);
    if (!stream) {
        if (type != LINK_CLOSE) link_send(link, LINK_CLOSE, id, NULL, 0);
        return;
    }
    bool poll = !stream->client;
    if (type == LINK_OPEN_OK) {
        stream->opened = true;
        if (poll) {
            char query[96];
            snprintf(query, sizeof(query), "sinceBackends=%llu&sinceLog=0", (unsigned long long)link->version);
            StringBuilder message = container_service_message(7, query, "");
            link_send_data(link, id, message.data, message.length);
            link_send(link, LINK_EOF, id, NULL, 0);
            free(message.data);
        }
    } else if (type == LINK_DATA) {
        StringBuilder *target = poll ? &link->reply : &stream->output;
        size_t limit = poll ? LINK_REPLY_LIMIT : LINK_BUFFER_LIMIT;
        if (target->length - (poll ? 0 : stream->written) + length > limit || !sb_append_n(target, data, length)) {
            if (poll) {
                link->retry_at = now + LINK_WATCH_RETRY_MS;
                link_detach(link, stream, true);
                link_remove_stream(link, stream);
            } else {
                link_detach(link, stream, true);
                stream->closing = true;
            }
        }
    } else if (type == LINK_EOF) {
        if (poll) link_poll_ended(link, stream, now);
        else stream->remote_open = false;
    } else if (type == LINK_OPEN_ERROR || type == LINK_CLOSE) {
        if (poll) {
            if (type == LINK_CLOSE && link->reply.length) {
                link_poll_ended(link, stream, now);
            } else {
                link->retry_at = now + LINK_WATCH_RETRY_MS;
                link_detach(link, stream, false);
                link_remove_stream(link, stream);
            }
        } else {
            link_detach(link, stream, false);
            stream->finished = true;
        }
    }
}

// Whether the link needs a bridge now. While the bridge runs and this is false,
// the platform stops it and reports container_link_bridge_stopped.
static bool container_link_bridge_wanted(const ContainerLink *link, int64_t now) {
    if (link->broken || link->dormant) return false;
    if (link->watcher) return link->running || now >= link->retry_at;
    for (size_t i = 0; i < link->stream_count; i++) {
        const LinkStream *stream = &link->streams[i];
        if (!stream->closing && !stream->finished && (stream->attached || !stream->sent_open)) return true;
    }
    return link->running && now < link->idle_since + LINK_LINGER_MS;
}

static void container_link_bridge_started(ContainerLink *link, int64_t now) {
    link->running = true;
    link->broken = false;
    link->incoming.length = link->outgoing.length = link->written = 0;
    link->ping_at = now + LINK_PING_MS;
    link->idle_since = now;
    for (size_t i = 0; i < link->stream_count; i++) {
        LinkStream *stream = &link->streams[i];
        if (!stream->sent_open && !stream->closing) {
            stream->deadline = now + LINK_OPEN_MS;
            link_open(link, stream);
        }
    }
    link_poll(link, now);
}

// The bridge ended, or could not start. Its streams end, and their clients close
// once they have what the bridge sent.
static void container_link_bridge_stopped(ContainerLink *link, int64_t now) {
    link->running = link->broken = false;
    link->incoming.length = link->outgoing.length = link->written = 0;
    for (size_t i = link->stream_count; i-- > 0;) {
        LinkStream *stream = &link->streams[i];
        if (!stream->client) {
            link_remove_stream(link, stream);
            continue;
        }
        if (link->dormant && !stream->sent_open) continue;
        stream->attached = stream->remote_open = false;
        stream->finished = true;
    }
    if (link->watcher) link->retry_at = now + LINK_WATCH_RETRY_MS;
}

// Bytes from the bridge.
static void container_link_bridge_data(ContainerLink *link, const char *data, size_t length, int64_t now) {
    if (!link->running || link->broken) return;
    if (!sb_append_n(&link->incoming, data, length)) {
        link->broken = true;
        return;
    }
    size_t used = 0;
    while (!link->broken && link->incoming.length - used >= LINK_HEADER) {
        const unsigned char *header = (const unsigned char *)link->incoming.data + used;
        uint32_t size = read_uint32_le(header + 12);
        if (read_uint32_le(header) != LINK_MAGIC || read_uint16_le(header + 4) != 1 || size > LINK_MAX_FRAME) {
            link->broken = true;
            break;
        }
        if (link->incoming.length - used - LINK_HEADER < size) break;
        used += LINK_HEADER + (size_t)size;
        link_frame(link, read_uint16_le(header + 6), read_uint32_le(header + 8), (const char *)header + LINK_HEADER,
                   size, now);
    }
    memmove(link->incoming.data, link->incoming.data + used, link->incoming.length - used);
    link->incoming.length -= used;
    link_poll(link, now);
}

// The bytes waiting to be written to the bridge.
static const char *container_link_bridge_output(const ContainerLink *link, size_t *length) {
    *length = link->outgoing.length - link->written;
    return link->outgoing.data + link->written;
}

static void container_link_bridge_wrote(ContainerLink *link, size_t length) {
    link->written += length;
    if (link->written == link->outgoing.length) {
        link->outgoing.length = link->written = 0;
    } else if (link->written >= LINK_CHUNK * 16) {
        memmove(link->outgoing.data, link->outgoing.data + link->written, link->outgoing.length - link->written);
        link->outgoing.length -= link->written;
        link->written = 0;
    }
}

// A client connected to a relay. Returns false when the relay has too many.
static bool container_link_client_connected(ContainerLink *link, uint64_t client, int64_t now) {
    if (link->watcher || !client || link->stream_count >= LINK_MAX_STREAMS || link_find_client(link, client))
        return false;
    LinkStream *grown = realloc(link->streams, (link->stream_count + 1) * sizeof(*grown));
    if (!grown) return false;
    link->streams = grown;
    LinkStream *stream = &link->streams[link->stream_count++];
    *stream = (LinkStream){.client = client, .remote_open = true, .local_open = true,
                           .deadline = now + (link->dormant ? LINK_WAKE_MS : LINK_OPEN_MS)};
    if (link->running && !link->broken && !link->dormant) link_open(link, stream);
    return true;
}

// Whether a relay's container is stopped. A dormant relay's clients wait for it
// to wake; a relay that wakes opens their streams once its bridge runs.
static void container_link_set_dormant(ContainerLink *link, bool dormant, int64_t now) {
    if (link->watcher || link->dormant == dormant) return;
    link->dormant = dormant;
    for (size_t i = 0; i < link->stream_count; i++) {
        LinkStream *stream = &link->streams[i];
        if (stream->client && !stream->sent_open) stream->deadline = now + (dormant ? LINK_WAKE_MS : LINK_OPEN_MS);
    }
}

// Whether a dormant relay has clients waiting for its container to start.
static bool container_link_wants_wake(const ContainerLink *link) {
    if (!link->dormant) return false;
    for (size_t i = 0; i < link->stream_count; i++) {
        const LinkStream *stream = &link->streams[i];
        if (stream->client && !stream->sent_open && !stream->closing) return true;
    }
    return false;
}

// The container could not start: the clients waiting for it close.
static void container_link_wake_failed(ContainerLink *link) {
    for (size_t i = 0; i < link->stream_count; i++) {
        LinkStream *stream = &link->streams[i];
        if (stream->client && !stream->sent_open) stream->closing = true;
    }
}

// Bytes a client sent. Bytes that arrive before the bridge runs wait for it.
static void container_link_client_data(ContainerLink *link, uint64_t client, const char *data, size_t length) {
    LinkStream *stream = link_find_client(link, client);
    if (!stream || stream->closing || stream->finished || !stream->local_open) return;
    if (stream->attached) {
        link_send_data(link, stream->id, data, length);
    } else if (!stream->sent_open) {
        if (stream->early.length + length > LINK_READ_LIMIT || !sb_append_n(&stream->early, data, length))
            stream->closing = true;
    }
}

// A client shut its write side: it will send nothing more.
static void container_link_client_eof(ContainerLink *link, uint64_t client) {
    LinkStream *stream = link_find_client(link, client);
    if (!stream || !stream->local_open) return;
    stream->local_open = false;
    if (stream->attached) link_send(link, LINK_EOF, stream->id, NULL, 0);
}

// A client wrote LENGTH bytes of its output.
static void container_link_client_wrote(ContainerLink *link, uint64_t client, size_t length) {
    LinkStream *stream = link_find_client(link, client);
    if (!stream) return;
    stream->written += length;
    if (stream->written == stream->output.length) {
        stream->output.length = stream->written = 0;
    } else if (stream->written >= LINK_CHUNK * 16) {
        memmove(stream->output.data, stream->output.data + stream->written, stream->output.length - stream->written);
        stream->output.length -= stream->written;
        stream->written = 0;
    }
}

// A client is closed: the platform closed it, or it went away.
static void container_link_client_closed(ContainerLink *link, uint64_t client, int64_t now) {
    LinkStream *stream = link_find_client(link, client);
    if (!stream) return;
    link_detach(link, stream, true);
    link_remove_stream(link, stream);
    bool idle = true;
    for (size_t i = 0; i < link->stream_count; i++) idle = idle && !link->streams[i].client;
    if (idle) link->idle_since = now;
}

// The number of streams, for container_link_client_at.
static size_t container_link_stream_count(const ContainerLink *link) {
    return link->stream_count;
}

// What to do for the client of stream INDEX. Returns false for a stream that is
// the link's own.
static bool container_link_client_at(const ContainerLink *link, size_t index, ContainerLinkClient *client) {
    const LinkStream *stream = &link->streams[index];
    if (!stream->client) return false;
    bool drained = link_drained(stream);
    *client = (ContainerLinkClient){
        .client = stream->client,
        .output = stream->output.data + stream->written,
        .output_length = stream->output.length - stream->written,
        .read = stream->attached && stream->opened && stream->local_open && !stream->closing && link->running &&
                !link->broken && link->outgoing.length - link->written < LINK_READ_LIMIT,
        .shutdown = !stream->remote_open && stream->sent_open && drained,
        .close = stream->closing || (stream->finished && drained) ||
                 (!stream->remote_open && !stream->local_open && drained),
    };
    return true;
}

// Handles the link's deadlines: pings, streams the bridge never opened, and the
// watcher's next long-poll.
static void container_link_tick(ContainerLink *link, int64_t now) {
    if (link->dormant) {
        for (size_t i = 0; i < link->stream_count; i++) {
            LinkStream *stream = &link->streams[i];
            if (stream->client && !stream->sent_open && now >= stream->deadline) stream->closing = true;
        }
    }
    if (!link->running || link->broken) return;
    if (now >= link->ping_at) {
        link->ping_at = now + LINK_PING_MS;
        link_send(link, LINK_PING, 0, NULL, 0);
    }
    for (size_t i = link->stream_count; i-- > 0;) {
        LinkStream *stream = &link->streams[i];
        if (!stream->attached || stream->opened || now < stream->deadline) continue;
        link_detach(link, stream, true);
        if (stream->client) {
            stream->closing = true;
        } else {
            link->retry_at = now + LINK_WATCH_RETRY_MS;
            link_remove_stream(link, stream);
        }
    }
    link_poll(link, now);
}

// When the platform should call container_link_tick next.
static int64_t container_link_wake_at(const ContainerLink *link) {
    int64_t wake = LINK_NEVER;
    if (link->dormant) {
        for (size_t i = 0; i < link->stream_count; i++) {
            const LinkStream *stream = &link->streams[i];
            if (stream->client && !stream->sent_open && !stream->closing && stream->deadline < wake) wake = stream->deadline;
        }
    }
    if (link->running && !link->broken) {
        wake = link->ping_at;
        bool clients = false, polling = false;
        for (size_t i = 0; i < link->stream_count; i++) {
            const LinkStream *stream = &link->streams[i];
            clients = clients || stream->client;
            polling = polling || !stream->client;
            if (stream->attached && !stream->opened && stream->deadline < wake) wake = stream->deadline;
        }
        if (!link->watcher && !clients && link->idle_since + LINK_LINGER_MS < wake) wake = link->idle_since + LINK_LINGER_MS;
        if (link->watcher && !polling && link->retry_at < wake) wake = link->retry_at;
    } else if (link->watcher && !link->broken) {
        wake = link->retry_at;
    }
    return wake;
}

// Whether the watched container's apps changed since the last call.
static bool container_link_take_changed(ContainerLink *link) {
    bool changed = link->changed;
    link->changed = false;
    return changed;
}
