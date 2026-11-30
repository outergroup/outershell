#include <math.h>
#include "../Backend/OffsetArchive.inc"

static void container_write64(unsigned char *p, uint64_t value) {
    write_uint32_le(p, (uint32_t)value);
    write_uint32_le(p + 4, (uint32_t)(value >> 32));
}

// Output from the container runtimes can contain partial or invalid UTF-8, which
// an archive string cannot. Invalid bytes become U+FFFD.
static OrwvValue *container_text_n(const char *text, size_t length) {
    OrwvValue *value = orwv_string_n(text, length);
    if (value) return value;
    StringBuilder repaired = {0};
    size_t offset = 0;
    while (offset < length) {
        size_t size = 1;
        while (size <= 4 && size <= length - offset &&
               !orwv_utf8_valid((const unsigned char *)text + offset, size)) size++;
        if (size <= 4 && size <= length - offset) {
            bytes(&repaired, text + offset, size);
            offset += size;
        } else {
            append(&repaired, "\xef\xbf\xbd");
            offset++;
        }
    }
    value = orwv_string_n(repaired.data ? repaired.data : "", repaired.length);
    free(repaired.data);
    return value;
}

static void container_set(OrwvValue *dictionary, const char *key, OrwvValue *value) {
    orwv_dictionary_set(dictionary, key, value);
}
static void container_set_text(OrwvValue *dictionary, const char *key, const char *text) {
    container_set(dictionary, key, container_text_n(text, strlen(text)));
}
static void container_set_flag(OrwvValue *dictionary, const char *key, bool flag) {
    container_set(dictionary, key, orwv_bool(flag));
}
static void container_set_number(OrwvValue *dictionary, const char *key, int64_t number) {
    container_set(dictionary, key, orwv_int(number));
}

static OrwvValue *container_copy(const OrwvValue *value) {
    if (!value || value->failed) return NULL;
    OrwvValue *copy;
    switch (value->type) {
    case ORWV_STRING:
    case ORWV_DATA:
        return orwv_bytes_value(value->type, value->as.data.bytes, value->as.data.length);
    case ORWV_ARRAY:
        copy = orwv_array();
        for (size_t i = 0; i < value->as.collection.count; i++)
            orwv_array_append(copy, container_copy(value->as.collection.items[i]));
        return copy;
    case ORWV_DICTIONARY:
        copy = orwv_dictionary();
        for (size_t i = 0; i < value->as.collection.count; i++) {
            const OrwvEntry *entry = &value->as.collection.entries[i];
            orwv_dictionary_set_n(copy, entry->key, entry->key_length, container_copy(entry->value));
        }
        return copy;
    default:
        copy = orwv_new(value->type);
        if (copy) copy->as = value->as;
        return copy;
    }
}

static OrwvValue *container_copy_array(const OrwvValue *dictionary, const char *key) {
    const OrwvValue *value = orwv_dictionary_get(dictionary, key);
    return value ? container_copy(value) : orwv_array();
}

static char *container_string(const OrwvValue *dictionary, const char *key) {
    return orwv_copy_string(orwv_dictionary_get(dictionary, key));
}

static bool container_flag(const OrwvValue *dictionary, const char *key) {
    bool flag = false;
    return orwv_get_bool(orwv_dictionary_get(dictionary, key), &flag) && flag;
}

static unsigned container_number(const OrwvValue *dictionary, const char *key, unsigned fallback) {
    const OrwvValue *value = orwv_dictionary_get(dictionary, key);
    double number;
    if (!value) return fallback;
    if (value->type == ORWV_DATE || !orwv_get_double(value, &number) || !(number >= 0 && number <= UINT32_MAX) ||
        number != floor(number)) return 0;
    return (unsigned)number;
}

static bool container_value_encode(const OrwvValue *value, StringBuilder *out) {
    unsigned char *encoded = NULL;
    size_t length = 0;
    if (!orwv_encode(value, &encoded, &length)) return false;
    free(out->data);
    *out = (StringBuilder){(char *)encoded, length, length};
    return true;
}

static OrwvValue *container_dictionary_decode(const StringBuilder *data) {
    OrwvValue *value = data->data ? orwv_decode(data->data, data->length) : NULL;
    if (value && value->type == ORWV_DICTIONARY) return value;
    orwv_free(value);
    return NULL;
}

// Docker and wslc report their state as JSON. Null members are omitted.
static OrwvValue *container_runtime_value(const unsigned char **cursor, const unsigned char *end, unsigned depth, bool *absent) {
    *absent = false;
    if (depth > 64) return NULL;
    json_space(cursor, end);
    const unsigned char *p = *cursor;
    if (p == end) return NULL;
    if (*p == '[' || *p == '{') {
        bool dictionary = *p++ == '{';
        OrwvValue *value = dictionary ? orwv_dictionary() : orwv_array();
        json_space(&p, end);
        while (value && p < end && *p != (dictionary ? '}' : ']')) {
            char *key = NULL;
            if (dictionary) {
                if (!json_string_decode(&p, end, &key)) goto invalid;
                json_space(&p, end);
                if (p == end || *p++ != ':') { free(key); goto invalid; }
            }
            bool skipped = false;
            OrwvValue *item = container_runtime_value(&p, end, depth + 1, &skipped);
            if (!item && !skipped) { free(key); goto invalid; }
            if (item) {
                bool added = dictionary ? orwv_dictionary_set(value, key, item) : orwv_array_append(value, item);
                if (!added) { free(key); goto invalid; }
            }
            free(key);
            json_space(&p, end);
            if (p < end && *p == ',') { p++; json_space(&p, end); }
            else break;
        }
        if (!value || p == end || *p++ != (dictionary ? '}' : ']')) goto invalid;
        *cursor = p;
        return value;
invalid:
        orwv_free(value);
        return NULL;
    }
    if (*p == '"') {
        char *text = NULL;
        if (!json_string_decode(&p, end, &text)) return NULL;
        OrwvValue *value = container_text_n(text, strlen(text));
        free(text);
        *cursor = p;
        return value;
    }
    const unsigned char *start = p;
    if (!json_value(&p, end, 0)) return NULL;
    *cursor = p;
    if (*start == 't' || *start == 'f') return orwv_bool(*start == 't');
    if (*start == 'n') {
        *absent = true;
        return NULL;
    }
    char number[48];
    size_t size = (size_t)(p - start);
    if (size >= sizeof(number)) return NULL;
    memcpy(number, start, size);
    number[size] = 0;
    char *tail = NULL;
    long long integer = strtoll(number, &tail, 10);
    if (!*tail) return orwv_int(integer);
    double value = strtod(number, &tail);
    return *tail ? NULL : orwv_double(value);
}

static OrwvValue *container_runtime_object(const char *text, size_t length) {
    const unsigned char *cursor = (const unsigned char *)text, *end = cursor + length;
    bool absent = false;
    OrwvValue *value = container_runtime_value(&cursor, end, 0, &absent);
    if (value && value->type == ORWV_DICTIONARY) return value;
    orwv_free(value);
    return NULL;
}

static bool container_empty_snapshot(StringBuilder *snapshot) {
    OrwvValue *value = orwv_dictionary();
    container_set_text(value, "hostPlatform", "windows");
    container_set(value, "providers", orwv_array());
    container_set(value, "workspaces", orwv_array());
    bool ok = container_value_encode(value, snapshot);
    orwv_free(value);
    return ok;
}

static bool container_current_snapshot(Wsl *w, StringBuilder *snapshot) {
    EnterCriticalSection(&w->gate);
    bool available = w->snapshot.data != NULL;
    if (available) bytes(snapshot, w->snapshot.data, w->snapshot.length);
    LeaveCriticalSection(&w->gate);
    return available || container_empty_snapshot(snapshot);
}

static void container_send_reply(Wsl *w, Connection *c, HttpRequest *r, const char *error, const OrwvValue *result_value,
                                 bool include_snapshot) {
    StringBuilder result = {0}, snapshot = {0}, message = {0};
    bool ok = true;
    if (result_value && (result_value->failed || orwv_count(result_value)))
        ok = container_value_encode(result_value, &result);
    if (ok && include_snapshot && !error)
        ok = container_current_snapshot(w, &snapshot);
    if (!ok) error = "Outer Shell could not encode the container response.";
    bool built = binary_append_zero(&message, 30) && binary_write_u16_at(&message, 0, 109) &&
                 binary_write_u32_at(&message, 2, error ? 1 : 0) &&
                 binary_append_data_ref_at(&message, 6, error, error ? strlen(error) : 0) &&
                 binary_append_data_ref_at(&message, 14, ok ? result.data : NULL, ok ? result.length : 0) &&
                 binary_append_data_ref_at(&message, 22, ok ? snapshot.data : NULL, ok ? snapshot.length : 0);
    if (built) http_send(c, r, 200, "application/octet-stream", message.data, message.length);
    else http_text(c, r, 500, "Outer Shell could not encode the container response.");
    free(result.data);
    free(snapshot.data);
    free(message.data);
}
