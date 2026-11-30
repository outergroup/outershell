#ifndef OUTER_SHELL_LAYOUT_LEGACY_H
#define OUTER_SHELL_LAYOUT_LEGACY_H
#include "EndpointNames.h"
#include "OuterShellJSON.h"
#include "OuterShellLayout.h"

/* Converts OSLAY001 records, whose body and endpoint keys were JSON. */

typedef struct {
    const unsigned char *cursor;
    const unsigned char *end;
    unsigned char close;
    bool first;
} LegacyLayoutItems;

static inline bool legacy_layout_open(LegacyLayoutItems *items, const unsigned char **cursor, const unsigned char *end,
                                      char open, char close) {
    json_space(cursor, end);
    if (*cursor == end || **cursor != (unsigned char)open)
        return false;
    const unsigned char *start = *cursor + 1;
    if (!json_value(cursor, end, 1))
        return false;
    *items = (LegacyLayoutItems){start, *cursor, (unsigned char)close, true};
    return true;
}

static inline bool legacy_layout_next(LegacyLayoutItems *items) {
    json_space(&items->cursor, items->end);
    if (!items->first && *items->cursor == ',') {
        items->cursor++;
        json_space(&items->cursor, items->end);
    }
    items->first = false;
    return *items->cursor != items->close;
}

static inline char *legacy_layout_member(LegacyLayoutItems *items) {
    char *key = NULL;
    if (!json_string_decode(&items->cursor, items->end, &key))
        return NULL;
    json_space(&items->cursor, items->end);
    items->cursor++;
    json_space(&items->cursor, items->end);
    return key;
}

static inline bool legacy_layout_key_fields(const char *key, char *fields[4]) {
    const unsigned char *cursor = (const unsigned char *)key, *end = cursor + strlen(key);
    LegacyLayoutItems items;
    size_t count = 0;
    if (!legacy_layout_open(&items, &cursor, end, '[', ']') || cursor != end)
        return false;
    while (legacy_layout_next(&items)) {
        if (count == 4)
            return false;
        if (*items.cursor == '"') {
            if (!json_string_decode(&items.cursor, items.end, &fields[count++]))
                return false;
        } else {
            if (!json_value(&items.cursor, items.end, 1))
                return false;
            count++;
        }
    }
    return count == 4;
}

static inline bool legacy_layout_append_key(StringBuilder *out, const char *key) {
    char *fields[4] = {0}, *frontend[4] = {0};
    StringBuilder converted = {0};
    bool parsed = legacy_layout_key_fields(key, fields) && fields[0] && fields[1] && fields[2] && fields[3];
    bool ok = true, matched = false;
    if (parsed && !strcmp(fields[0], "host")) {
        matched = true;
        ok = endpoint_name_host_layout_key(&converted, fields[1], fields[2], fields[3]);
    } else if (parsed && !strcmp(fields[0], "container") && legacy_layout_key_fields(fields[3], frontend) &&
               frontend[0] && frontend[1] && frontend[2]) {
        matched = true;
        const char *values[] = {"container", fields[1], fields[2], frontend[0], frontend[1], frontend[2]};
        for (size_t i = 0; ok && i < 6; i++)
            ok = endpoint_name_append_key_field(&converted, values[i]);
    }
    ok = ok && layout_append_string(out, matched ? converted.data : key);
    for (size_t i = 0; i < 4; i++) {
        free(fields[i]);
        free(frontend[i]);
    }
    free(converted.data);
    return ok;
}

static inline bool legacy_layout_append_list(StringBuilder *out, const unsigned char **cursor, const unsigned char *end,
                                             bool keys) {
    LegacyLayoutItems items;
    StringBuilder values = {0};
    uint32_t count = 0;
    bool ok = legacy_layout_open(&items, cursor, end, '[', ']');
    while (ok && legacy_layout_next(&items)) {
        char *text = NULL;
        ok = json_string_decode(&items.cursor, items.end, &text) &&
            (keys ? legacy_layout_append_key(&values, text) : layout_append_string(&values, text));
        free(text);
        count++;
    }
    ok = ok && layout_append_u32(out, count) && sb_append_n(out, values.data ? values.data : "", values.length);
    free(values.data);
    return ok;
}

static inline bool legacy_layout_append_map(StringBuilder *out, const unsigned char **cursor, const unsigned char *end,
                                            bool names) {
    LegacyLayoutItems items;
    StringBuilder values = {0};
    uint32_t count = 0;
    bool ok = legacy_layout_open(&items, cursor, end, '{', '}');
    while (ok && legacy_layout_next(&items)) {
        char *key = legacy_layout_member(&items), *name = NULL;
        ok = key != NULL;
        if (ok && names)
            ok = json_string_decode(&items.cursor, items.end, &name) &&
                legacy_layout_append_key(&values, key) && layout_append_string(&values, name);
        else if (ok)
            ok = layout_append_string(&values, key) &&
                legacy_layout_append_list(&values, &items.cursor, items.end, true);
        free(key);
        free(name);
        count++;
    }
    ok = ok && layout_append_u32(out, count) && sb_append_n(out, values.data ? values.data : "", values.length);
    free(values.data);
    return ok;
}

static inline bool layout_is_legacy(const char *data, size_t length) {
    return length >= 8 && !memcmp(data, "OSLAY001", 8);
}

static inline bool layout_convert_legacy(const char *data, size_t length, StringBuilder *out) {
    const char *members[] = {"pins", "order", "groups", "names"};
    StringBuilder sections[4] = {{0}};
    if (!layout_is_legacy(data, length) || length < 18 || length > LAYOUT_MAX_BYTES)
        return false;
    const unsigned char *cursor = (const unsigned char *)data + 16, *end = (const unsigned char *)data + length;
    LegacyLayoutItems items;
    bool ok = layout_utf8_valid(cursor, end) && legacy_layout_open(&items, &cursor, end, '{', '}');
    if (ok) {
        json_space(&cursor, end);
        ok = cursor == end;
    }
    while (ok && legacy_layout_next(&items)) {
        char *member = legacy_layout_member(&items);
        ok = member != NULL;
        size_t index = 0;
        while (ok && index < 4 && strcmp(member, members[index]))
            index++;
        free(member);
        if (!ok)
            break;
        if (index == 4) {
            ok = json_value(&items.cursor, items.end, 1);
            continue;
        }
        sections[index].length = 0;
        ok = index == 2 ? legacy_layout_append_list(&sections[index], &items.cursor, items.end, false)
                        : legacy_layout_append_map(&sections[index], &items.cursor, items.end, index == 3);
    }
    ok = ok && sb_append_n(out, LAYOUT_MAGIC, 8) && sb_append_n(out, data + 8, 8);
    for (size_t i = 0; i < 4; i++) {
        ok = ok && (sections[i].length ? sb_append_n(out, sections[i].data, sections[i].length)
                                       : layout_append_u32(out, 0));
        free(sections[i].data);
    }
    return ok && layout_document_valid(out->data, out->length);
}

#endif
