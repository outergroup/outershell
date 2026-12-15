#include "../Backend/OuterShellBuffer.h"
#include "../Backend/OffsetArchive.inc"
#include "../Backend/OuterShellJSON.h"
#include "../Resources/ContainerHelper.h"
#include <ctype.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ContainerCore/ContainerCore.inc"

static int failures;

#define EXPECT(condition) expect((condition), #condition, __LINE__)
static void expect(bool ok, const char *text, int line) {
    if (ok) return;
    failures++;
    fprintf(stderr, "FAIL line %d: %s\n", line, text);
}

typedef struct {
    uint16_t type;
    uint32_t stream;
    StringBuilder data;
} Frame;

static StringBuilder frame(uint16_t type, uint32_t stream, const void *data, size_t length) {
    StringBuilder b = {0};
    unsigned char header[16];
    write_uint32_le(header, LINK_MAGIC);
    write_uint16_le(header + 4, 1);
    write_uint16_le(header + 6, type);
    write_uint32_le(header + 8, stream);
    write_uint32_le(header + 12, (uint32_t)length);
    sb_append_n(&b, (const char *)header, sizeof(header));
    if (length) sb_append_n(&b, data, length);
    return b;
}

static void append_frame(StringBuilder *b, uint16_t type, uint32_t stream, const void *data, size_t length) {
    StringBuilder f = frame(type, stream, data, length);
    sb_append_n(b, f.data, f.length);
    free(f.data);
}

static void feed(ContainerLink *link, uint16_t type, uint32_t stream, const void *data, size_t length, int64_t now) {
    StringBuilder f = frame(type, stream, data, length);
    container_link_bridge_data(link, f.data, f.length, now);
    free(f.data);
}

// Takes the frames the link wrote to the bridge.
static size_t drain(ContainerLink *link, Frame *frames, size_t capacity) {
    size_t length = 0, count = 0;
    const char *data = container_link_bridge_output(link, &length);
    size_t at = 0;
    while (length - at >= 16) {
        const unsigned char *header = (const unsigned char *)data + at;
        uint32_t size = read_uint32_le(header + 12);
        if (count < capacity) {
            frames[count] = (Frame){read_uint16_le(header + 6), read_uint32_le(header + 8), {0}};
            sb_append_n(&frames[count].data, (const char *)header + 16, size);
        }
        count++;
        at += 16 + size;
    }
    container_link_bridge_wrote(link, length);
    return count;
}

static void free_frames(Frame *frames, size_t count) {
    for (size_t i = 0; i < count; i++) free(frames[i].data.data);
}

static bool client_state(const ContainerLink *link, uint64_t client, ContainerLinkClient *state) {
    for (size_t i = 0; i < container_link_stream_count(link); i++)
        if (container_link_client_at(link, i, state) && state->client == client) return true;
    return false;
}

static StringBuilder take_output(ContainerLink *link, uint64_t client) {
    ContainerLinkClient state;
    StringBuilder out = {0};
    if (client_state(link, client, &state) && state.output_length) {
        sb_append_n(&out, state.output, state.output_length);
        container_link_client_wrote(link, client, state.output_length);
    }
    return out;
}

// A relay with a running bridge and one client whose stream is open.
static uint32_t open_client(ContainerLink *link, uint64_t client, int64_t now) {
    EXPECT(container_link_client_connected(link, client, now));
    Frame frames[4];
    size_t count = drain(link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_OPEN);
    uint32_t id = count ? frames[0].stream : 0;
    free_frames(frames, count < 4 ? count : 4);
    feed(link, LINK_OPEN_OK, id, NULL, 0, now);
    return id;
}

static void test_frame_splitting(void) {
    StringBuilder script = {0};
    append_frame(&script, LINK_HELLO, 0, NULL, 0);
    append_frame(&script, LINK_SOCKET_STATE, 0, "\1", 1);
    append_frame(&script, LINK_OPEN_OK, 1, NULL, 0);
    append_frame(&script, LINK_DATA, 1, "hello, ", 7);
    append_frame(&script, LINK_PING, 0, "p", 1);
    append_frame(&script, LINK_DATA, 1, "world", 5);
    append_frame(&script, LINK_EOF, 1, NULL, 0);
    append_frame(&script, LINK_CLOSE, 1, NULL, 0);
    for (size_t split = 0; split <= script.length; split++) {
        for (int bytewise = 0; bytewise < 2; bytewise++) {
            ContainerLink link;
            container_link_init(&link, false);
            container_link_client_connected(&link, 7, 0);
            container_link_bridge_started(&link, 0);
            Frame frames[8];
            free_frames(frames, drain(&link, frames, 8));
            if (bytewise) {
                for (size_t i = 0; i < script.length; i++) container_link_bridge_data(&link, script.data + i, 1, 0);
            } else {
                container_link_bridge_data(&link, script.data, split, 0);
                container_link_bridge_data(&link, script.data + split, script.length - split, 0);
            }
            StringBuilder out = take_output(&link, 7);
            EXPECT(out.length == 12 && !memcmp(out.data, "hello, world", 12));
            free(out.data);
            ContainerLinkClient state;
            EXPECT(client_state(&link, 7, &state) && state.close && !state.read);
            size_t count = drain(&link, frames, 8);
            EXPECT(count == 1 && frames[0].type == LINK_PONG && frames[0].data.length == 1);
            free_frames(frames, count);
            EXPECT(!link.broken);
            container_link_free(&link);
            if (bytewise) break;
        }
    }
    free(script.data);
    ContainerLink link;
    container_link_init(&link, false);
    container_link_client_connected(&link, 7, 0);
    container_link_bridge_started(&link, 0);
    container_link_bridge_data(&link, "ORB2not a frame..", 17, 0);
    EXPECT(link.broken && !container_link_bridge_wanted(&link, 0));
    container_link_free(&link);
}

static void test_many_streams(void) {
    ContainerLink link;
    container_link_init(&link, false);
    EXPECT(!container_link_bridge_wanted(&link, 0));
    for (uint64_t client = 1; client <= LINK_MAX_STREAMS; client++)
        EXPECT(container_link_client_connected(&link, client, 0));
    EXPECT(!container_link_client_connected(&link, LINK_MAX_STREAMS + 1, 0));
    EXPECT(container_link_bridge_wanted(&link, 0));
    container_link_bridge_started(&link, 0);
    Frame frames[LINK_MAX_STREAMS + 1];
    size_t count = drain(&link, frames, LINK_MAX_STREAMS + 1);
    EXPECT(count == LINK_MAX_STREAMS);
    bool distinct = true;
    for (size_t i = 0; i < count; i++)
        for (size_t j = i + 1; j < count; j++) distinct = distinct && frames[i].stream != frames[j].stream;
    EXPECT(distinct);
    for (size_t i = 0; i < count; i++) {
        char text[32];
        int n = snprintf(text, sizeof(text), "to %u", frames[i].stream);
        feed(&link, LINK_OPEN_OK, frames[i].stream, NULL, 0, 0);
        feed(&link, LINK_DATA, frames[i].stream, text, (size_t)n, 0);
    }
    bool routed = true;
    for (size_t i = 0; i < count; i++) {
        StringBuilder out = take_output(&link, (uint64_t)i + 1);
        char text[32];
        snprintf(text, sizeof(text), "to %u", frames[i].stream);
        routed = routed && out.length == strlen(text) && !memcmp(out.data, text, out.length);
        free(out.data);
    }
    EXPECT(routed);
    container_link_client_data(&link, 3, "up", 2);
    Frame sent[2];
    size_t n = drain(&link, sent, 2);
    EXPECT(n == 1 && sent[0].type == LINK_DATA && sent[0].stream == frames[2].stream && sent[0].data.length == 2);
    free_frames(sent, n);
    free_frames(frames, count);
    container_link_free(&link);
}

static void test_backpressure(void) {
    ContainerLink link;
    container_link_init(&link, false);
    container_link_bridge_started(&link, 0);
    uint32_t a = open_client(&link, 1, 0), b = open_client(&link, 2, 0);
    ContainerLinkClient state;
    EXPECT(client_state(&link, 1, &state) && state.read);
    static char chunk[LINK_CHUNK];
    while (client_state(&link, 1, &state) && state.read) container_link_client_data(&link, 1, chunk, sizeof(chunk));
    EXPECT(client_state(&link, 2, &state) && !state.read);
    size_t length = 0;
    container_link_bridge_output(&link, &length);
    EXPECT(length >= LINK_READ_LIMIT && !link.broken);
    container_link_bridge_wrote(&link, length / 2);
    EXPECT(client_state(&link, 1, &state) && state.read);
    container_link_bridge_output(&link, &length);
    container_link_bridge_wrote(&link, length);
    for (size_t sent = 0; sent <= LINK_BUFFER_LIMIT; sent += sizeof(chunk))
        feed(&link, LINK_DATA, a, chunk, sizeof(chunk), 0);
    EXPECT(client_state(&link, 1, &state) && state.close);
    Frame frames[4];
    size_t count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_CLOSE && frames[0].stream == a);
    free_frames(frames, count);
    feed(&link, LINK_DATA, b, "fine", 4, 0);
    StringBuilder out = take_output(&link, 2);
    EXPECT(out.length == 4);
    free(out.data);
    EXPECT(client_state(&link, 2, &state) && !state.close && state.read);
    container_link_free(&link);
}

static void test_client_disconnects(void) {
    ContainerLink link;
    container_link_init(&link, false);
    container_link_bridge_started(&link, 0);
    uint32_t a = open_client(&link, 1, 0), b = open_client(&link, 2, 0);
    feed(&link, LINK_DATA, a, "partial", 7, 0);
    container_link_client_closed(&link, 1, 5);
    Frame frames[4];
    size_t count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_CLOSE && frames[0].stream == a);
    free_frames(frames, count);
    feed(&link, LINK_DATA, a, "late", 4, 5);
    count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_CLOSE && frames[0].stream == a);
    free_frames(frames, count);
    feed(&link, LINK_CLOSE, a, NULL, 0, 5);
    EXPECT(drain(&link, frames, 4) == 0);
    feed(&link, LINK_DATA, b, "still", 5, 5);
    StringBuilder out = take_output(&link, 2);
    EXPECT(out.length == 5);
    free(out.data);
    container_link_client_eof(&link, 2);
    count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_EOF && frames[0].stream == b);
    free_frames(frames, count);
    ContainerLinkClient state;
    EXPECT(client_state(&link, 2, &state) && !state.read && !state.close);
    feed(&link, LINK_DATA, b, "reply", 5, 5);
    feed(&link, LINK_EOF, b, NULL, 0, 5);
    EXPECT(client_state(&link, 2, &state) && state.output_length == 5 && !state.shutdown && !state.close);
    out = take_output(&link, 2);
    free(out.data);
    EXPECT(client_state(&link, 2, &state) && state.shutdown && state.close);
    container_link_client_closed(&link, 2, 6);
    EXPECT(container_link_bridge_wanted(&link, 6 + LINK_LINGER_MS - 1));
    EXPECT(container_link_wake_at(&link) <= 6 + LINK_LINGER_MS);
    EXPECT(!container_link_bridge_wanted(&link, 6 + LINK_LINGER_MS));
    container_link_free(&link);
}

static void test_bridge_dies(void) {
    ContainerLink link;
    container_link_init(&link, false);
    EXPECT(container_link_client_connected(&link, 1, 0));
    container_link_client_data(&link, 1, "early ", 6);
    container_link_client_data(&link, 1, "bytes", 5);
    EXPECT(container_link_client_connected(&link, 9, 0));
    container_link_client_data(&link, 9, "x", 1);
    container_link_client_eof(&link, 9);
    ContainerLinkClient state;
    EXPECT(client_state(&link, 1, &state) && !state.read && !state.close);
    container_link_bridge_started(&link, 0);
    Frame frames[8];
    size_t count = drain(&link, frames, 8);
    EXPECT(count == 5 && frames[0].type == LINK_OPEN && frames[1].type == LINK_DATA &&
           frames[1].data.length == 11 && !memcmp(frames[1].data.data, "early bytes", 11) &&
           frames[2].type == LINK_OPEN && frames[3].type == LINK_DATA && frames[3].data.length == 1 &&
           frames[4].type == LINK_EOF && frames[4].stream == frames[2].stream);
    uint32_t a = count ? frames[0].stream : 0;
    free_frames(frames, count < 8 ? count : 8);
    container_link_client_closed(&link, 9, 0);
    free_frames(frames, drain(&link, frames, 8));
    feed(&link, LINK_OPEN_OK, a, NULL, 0, 0);
    EXPECT(open_client(&link, 2, 0) != a);
    feed(&link, LINK_DATA, a, "last words", 10, 0);
    container_link_bridge_stopped(&link, 1);
    EXPECT(client_state(&link, 1, &state) && state.output_length == 10 && !state.close && !state.read);
    EXPECT(client_state(&link, 2, &state) && state.close);
    StringBuilder out = take_output(&link, 1);
    free(out.data);
    EXPECT(client_state(&link, 1, &state) && state.close);
    EXPECT(!container_link_bridge_wanted(&link, 1));
    container_link_client_closed(&link, 1, 1);
    container_link_client_closed(&link, 2, 1);
    EXPECT(container_link_client_connected(&link, 3, 2) && container_link_bridge_wanted(&link, 2));
    container_link_bridge_stopped(&link, 2);
    EXPECT(client_state(&link, 3, &state) && state.close && !container_link_bridge_wanted(&link, 2));
    container_link_client_closed(&link, 3, 2);
    EXPECT(container_link_client_connected(&link, 4, 3));
    container_link_bridge_started(&link, 3);
    count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_OPEN);
    free_frames(frames, count);
    container_link_free(&link);
}

static void test_deadlines(void) {
    ContainerLink link;
    container_link_init(&link, false);
    EXPECT(container_link_wake_at(&link) == LINK_NEVER);
    container_link_client_connected(&link, 1, 100);
    container_link_bridge_started(&link, 100);
    Frame frames[4];
    size_t count = drain(&link, frames, 4);
    uint32_t a = count ? frames[0].stream : 0;
    free_frames(frames, count);
    EXPECT(container_link_wake_at(&link) == 100 + LINK_OPEN_MS);
    container_link_tick(&link, 100 + LINK_OPEN_MS);
    ContainerLinkClient state;
    EXPECT(client_state(&link, 1, &state) && state.close);
    count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_CLOSE && frames[0].stream == a);
    free_frames(frames, count);
    container_link_client_closed(&link, 1, 100 + LINK_OPEN_MS);
    open_client(&link, 2, 200);
    EXPECT(container_link_wake_at(&link) == 100 + LINK_PING_MS);
    container_link_tick(&link, 100 + LINK_PING_MS - 1);
    EXPECT(drain(&link, frames, 4) == 0);
    container_link_tick(&link, 100 + LINK_PING_MS);
    count = drain(&link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_PING && frames[0].stream == 0);
    free_frames(frames, count);
    EXPECT(container_link_wake_at(&link) == 100 + 2 * LINK_PING_MS);
    container_link_free(&link);
}

static void reply(ContainerLink *link, uint32_t stream, uint64_t version, int64_t now) {
    StringBuilder body = {0};
    binary_append_zero(&body, 40);
    write_uint64_le((unsigned char *)body.data + 8, version);
    unsigned char packet[28] = {0};
    write_uint32_le(packet, 24 + 40);
    write_uint16_le(packet + 4, 107);
    write_uint32_le(packet + 6, 200);
    write_uint32_le(packet + 20, 24);
    write_uint32_le(packet + 24, 40);
    StringBuilder message = {0};
    sb_append_n(&message, (const char *)packet, sizeof(packet));
    sb_append_n(&message, body.data, body.length);
    feed(link, LINK_DATA, stream, message.data, 10, now);
    feed(link, LINK_SOCKET_STATE, 0, "\1", 1, now);
    feed(link, LINK_DATA, stream, message.data + 10, message.length - 10, now);
    feed(link, LINK_EOF, stream, NULL, 0, now);
    free(body.data);
    free(message.data);
}

// Expects the watcher to have opened a long-poll and asked from VERSION; returns its stream.
static uint32_t expect_poll(ContainerLink *link, uint64_t version, int64_t now) {
    Frame frames[4];
    size_t count = drain(link, frames, 4);
    EXPECT(count == 1 && frames[0].type == LINK_OPEN);
    uint32_t id = count ? frames[0].stream : 0;
    free_frames(frames, count < 4 ? count : 4);
    feed(link, LINK_OPEN_OK, id, NULL, 0, now);
    count = drain(link, frames, 4);
    char query[96];
    snprintf(query, sizeof(query), "sinceBackends=%llu&sinceLog=0", (unsigned long long)version);
    EXPECT(count == 2 && frames[0].type == LINK_DATA && frames[1].type == LINK_EOF && frames[0].stream == id);
    if (count == 2) {
        StringBuilder *m = &frames[0].data;
        EXPECT(m->length == 28 + strlen(query) && read_uint16_le((unsigned char *)m->data + 6) == 7 &&
               !memcmp(m->data + 28, query, strlen(query)));
    }
    free_frames(frames, count < 4 ? count : 4);
    return id;
}

static void test_watch(void) {
    ContainerLink link;
    container_link_init(&link, true);
    EXPECT(!container_link_client_connected(&link, 1, 0));
    EXPECT(container_link_bridge_wanted(&link, 0));
    container_link_bridge_started(&link, 0);
    uint32_t id = expect_poll(&link, 0, 0);
    reply(&link, id, 5, 1);
    EXPECT(!container_link_take_changed(&link));
    Frame frames[4];
    size_t count = drain(&link, frames, 4);
    EXPECT(count == 2 && frames[0].type == LINK_CLOSE && frames[1].type == LINK_OPEN);
    uint32_t next = count == 2 ? frames[1].stream : 0;
    free_frames(frames, count < 4 ? count : 4);
    feed(&link, LINK_OPEN_OK, next, NULL, 0, 1);
    count = drain(&link, frames, 4);
    EXPECT(count == 2 && strstr(frames[0].data.data + 28, "sinceBackends=5&"));
    free_frames(frames, count < 4 ? count : 4);
    reply(&link, next, 5, 2);
    EXPECT(!container_link_take_changed(&link));
    free_frames(frames, drain(&link, frames, 4));
    feed(&link, LINK_OPEN_OK, link.streams[0].id, NULL, 0, 2);
    free_frames(frames, drain(&link, frames, 4));
    reply(&link, link.streams[0].id, 6, 3);
    EXPECT(container_link_take_changed(&link) && !container_link_take_changed(&link));
    count = drain(&link, frames, 4);
    uint32_t failing = count == 2 ? frames[1].stream : 0;
    free_frames(frames, count < 4 ? count : 4);
    feed(&link, LINK_OPEN_ERROR, failing, "no", 2, 10);
    EXPECT(drain(&link, frames, 4) == 0);
    EXPECT(container_link_wake_at(&link) == 10 + LINK_WATCH_RETRY_MS);
    container_link_tick(&link, 10 + LINK_WATCH_RETRY_MS);
    expect_poll(&link, 6, 10 + LINK_WATCH_RETRY_MS);
    container_link_bridge_stopped(&link, 20000);
    EXPECT(!container_link_bridge_wanted(&link, 20000 + LINK_WATCH_RETRY_MS - 1));
    EXPECT(container_link_wake_at(&link) == 20000 + LINK_WATCH_RETRY_MS);
    EXPECT(container_link_bridge_wanted(&link, 20000 + LINK_WATCH_RETRY_MS));
    container_link_bridge_started(&link, 20000 + LINK_WATCH_RETRY_MS);
    id = expect_poll(&link, 6, 20000 + LINK_WATCH_RETRY_MS);
    feed(&link, LINK_DATA, id, "\4\0\0\0junk", 8, 30000);
    feed(&link, LINK_EOF, id, NULL, 0, 30000);
    EXPECT(!container_link_take_changed(&link) && container_link_wake_at(&link) == 30000 + LINK_WATCH_RETRY_MS);
    container_link_free(&link);
}

static void test_service_messages(void) {
    StringBuilder message = container_service_message(3, "a=b", "form");
    EXPECT(message.length == 35 && read_uint32_le((unsigned char *)message.data) == 31 &&
           read_uint16_le((unsigned char *)message.data + 6) == 3 && !memcmp(message.data + 28, "a=bform", 7));
    free(message.data);
    EXPECT(container_service_reply_length("\0\0", 2) == 0);
    EXPECT(container_service_reply_length("\1\0\0\0", 4) == SIZE_MAX);
    const char *body = NULL;
    size_t length = 0;
    EXPECT(!container_service_reply_body("\30\0\0\0", 4, &body, &length));
}

static void test_dormant(void) {
    ContainerLink link;
    container_link_init(&link, false);
    container_link_set_dormant(&link, true, 0);
    EXPECT(!container_link_bridge_wanted(&link, 0) && !container_link_wants_wake(&link));
    EXPECT(container_link_client_connected(&link, 1, 0));
    ContainerLinkClient state;
    EXPECT(container_link_wants_wake(&link) && !container_link_bridge_wanted(&link, 0));
    EXPECT(client_state(&link, 1, &state) && !state.close && !state.read);
    container_link_bridge_stopped(&link, 10);
    EXPECT(client_state(&link, 1, &state) && !state.close);
    EXPECT(container_link_wake_at(&link) == LINK_WAKE_MS);
    container_link_tick(&link, LINK_WAKE_MS - 1);
    EXPECT(client_state(&link, 1, &state) && !state.close);
    container_link_set_dormant(&link, false, 1000);
    EXPECT(!container_link_wants_wake(&link) && container_link_bridge_wanted(&link, 1000));
    container_link_bridge_started(&link, 1000);
    Frame frames[8];
    size_t count = drain(&link, frames, 8);
    EXPECT(count == 1 && frames[0].type == LINK_OPEN);
    uint32_t id = count ? frames[0].stream : 0;
    free_frames(frames, count < 8 ? count : 8);
    feed(&link, LINK_OPEN_OK, id, NULL, 0, 1000);
    EXPECT(client_state(&link, 1, &state) && state.read && !state.close);
    container_link_free(&link);

    container_link_init(&link, false);
    container_link_set_dormant(&link, true, 0);
    EXPECT(container_link_client_connected(&link, 2, 0));
    container_link_tick(&link, LINK_WAKE_MS);
    EXPECT(client_state(&link, 2, &state) && state.close && !container_link_wants_wake(&link));
    EXPECT(container_link_client_connected(&link, 3, LINK_WAKE_MS));
    container_link_wake_failed(&link);
    EXPECT(client_state(&link, 3, &state) && state.close && !container_link_wants_wake(&link));
    container_link_free(&link);

    container_link_init(&link, false);
    container_link_bridge_started(&link, 0);
    open_client(&link, 4, 0);
    container_link_set_dormant(&link, true, 5);
    EXPECT(!container_link_bridge_wanted(&link, 5));
    EXPECT(container_link_client_connected(&link, 5, 5));
    free_frames(frames, drain(&link, frames, 8));
    container_link_bridge_stopped(&link, 6);
    EXPECT(client_state(&link, 4, &state) && state.close);
    EXPECT(client_state(&link, 5, &state) && !state.close && container_link_wants_wake(&link));
    container_link_free(&link);
}

int main(void) {
    test_frame_splitting();
    test_many_streams();
    test_backpressure();
    test_client_disconnects();
    test_bridge_dies();
    test_deadlines();
    test_dormant();
    test_watch();
    test_service_messages();
    if (failures) {
        fprintf(stderr, "%d link engine checks failed\n", failures);
        return 1;
    }
    puts("Link engine tests passed.");
    return 0;
}
