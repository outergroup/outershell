#ifndef OUTER_SHELL_LAYOUT_H
#define OUTER_SHELL_LAYOUT_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "OuterShellBuffer.h"

#define LAYOUT_MAX_BYTES (256u * 1024u)
#define LAYOUT_MAGIC "OSLAY002"
#define LAYOUT_EMPTY_BYTES 32

typedef struct {
    const unsigned char *cursor;
    const unsigned char *end;
} LayoutReader;

static inline bool layout_utf8_valid(const unsigned char *p, const unsigned char *end) {
    while (p < end) {
        uint32_t value = *p++;
        if (value < 0x80)
            continue;
        unsigned continuation;
        uint32_t minimum;
        if (value >= 0xc2 && value <= 0xdf) {
            continuation = 1;
            minimum = 0x80;
            value &= 0x1f;
        } else if (value >= 0xe0 && value <= 0xef) {
            continuation = 2;
            minimum = 0x800;
            value &= 0x0f;
        } else if (value >= 0xf0 && value <= 0xf4) {
            continuation = 3;
            minimum = 0x10000;
            value &= 0x07;
        } else
            return false;
        for (unsigned i = 0; i < continuation; i++) {
            if (p == end || (*p & 0xc0) != 0x80)
                return false;
            value = (value << 6) | (*p++ & 0x3f);
        }
        if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
            return false;
    }
    return true;
}

static inline bool layout_read_u32(LayoutReader *reader, uint32_t *value) {
    if (reader->end - reader->cursor < 4)
        return false;
    const unsigned char *p = reader->cursor;
    *value = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    reader->cursor += 4;
    return true;
}

static inline bool layout_read_string(LayoutReader *reader, const unsigned char **text, uint32_t *length) {
    if (!layout_read_u32(reader, length) || (size_t)(reader->end - reader->cursor) < *length)
        return false;
    *text = reader->cursor;
    reader->cursor += *length;
    return !memchr(*text, 0, *length) && layout_utf8_valid(*text, reader->cursor);
}

static inline bool layout_skip_list(LayoutReader *reader) {
    uint32_t count, length;
    const unsigned char *text;
    if (!layout_read_u32(reader, &count))
        return false;
    while (count--) {
        if (!layout_read_string(reader, &text, &length))
            return false;
    }
    return true;
}

static inline bool layout_skip_group_lists(LayoutReader *reader) {
    uint32_t count, length;
    const unsigned char *text;
    if (!layout_read_u32(reader, &count))
        return false;
    while (count--) {
        if (!layout_read_string(reader, &text, &length) || !layout_skip_list(reader))
            return false;
    }
    return true;
}

typedef struct {
    char **keys;
    char **values;
    size_t count;
} LayoutNames;

static inline void layout_names_free(LayoutNames *names) {
    for (size_t i = 0; i < names->count; i++) {
        free(names->keys[i]);
        free(names->values[i]);
    }
    free(names->keys);
    free(names->values);
    memset(names, 0, sizeof(*names));
}

static inline bool layout_names_add(LayoutNames *names, char *key, char *value) {
    char **keys = (char **)realloc(names->keys, (names->count + 1) * sizeof(*keys));
    if (!keys)
        return false;
    names->keys = keys;
    char **values = (char **)realloc(names->values, (names->count + 1) * sizeof(*values));
    if (!values)
        return false;
    names->values = values;
    names->keys[names->count] = key;
    names->values[names->count] = value;
    names->count++;
    return true;
}

static inline char *layout_copy_string(const unsigned char *text, uint32_t length) {
    char *copy = (char *)malloc((size_t)length + 1);
    if (!copy)
        return NULL;
    memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static inline bool layout_read_document(const char *data, size_t length, LayoutNames *names) {
    if (!data || length < LAYOUT_EMPTY_BYTES || length > LAYOUT_MAX_BYTES || memcmp(data, LAYOUT_MAGIC, 8))
        return false;
    LayoutReader reader = {(const unsigned char *)data + 16, (const unsigned char *)data + length};
    uint32_t count;
    if (!layout_skip_group_lists(&reader) || !layout_skip_group_lists(&reader) || !layout_skip_list(&reader) ||
        !layout_read_u32(&reader, &count))
        return false;
    while (count--) {
        const unsigned char *key, *value;
        uint32_t key_length, value_length;
        if (!layout_read_string(&reader, &key, &key_length) || !layout_read_string(&reader, &value, &value_length))
            return false;
        if (!names || !value_length)
            continue;
        char *key_copy = layout_copy_string(key, key_length), *value_copy = layout_copy_string(value, value_length);
        if (!key_copy || !value_copy || !layout_names_add(names, key_copy, value_copy)) {
            free(key_copy);
            free(value_copy);
            return false;
        }
    }
    return reader.cursor == reader.end;
}

static inline bool layout_document_valid(const char *data, size_t length) {
    return layout_read_document(data, length, NULL);
}

static inline bool layout_names_parse(const char *data, size_t length, LayoutNames *names) {
    memset(names, 0, sizeof(*names));
    if (layout_read_document(data, length, names))
        return true;
    layout_names_free(names);
    return false;
}

static inline const char *layout_names_find(const LayoutNames *names, const char *key) {
    for (size_t i = 0; i < names->count; i++) {
        if (!strcmp(names->keys[i], key))
            return names->values[i];
    }
    return NULL;
}

static inline bool layout_append_u32(StringBuilder *out, uint32_t value) {
    unsigned char bytes[4] = {(unsigned char)value, (unsigned char)(value >> 8), (unsigned char)(value >> 16),
                              (unsigned char)(value >> 24)};
    return sb_append_n(out, (const char *)bytes, sizeof(bytes));
}

static inline bool layout_append_string(StringBuilder *out, const char *text) {
    size_t length = strlen(text);
    return length <= UINT32_MAX && layout_append_u32(out, (uint32_t)length) && sb_append_n(out, text, length);
}

static inline bool layout_append_empty(StringBuilder *out) {
    static const char empty[LAYOUT_EMPTY_BYTES - 8] = {0};
    return sb_append_n(out, LAYOUT_MAGIC, 8) && sb_append_n(out, empty, sizeof(empty));
}

#endif
