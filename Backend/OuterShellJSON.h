#ifndef OUTER_SHELL_JSON_H
#define OUTER_SHELL_JSON_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>

static inline bool json_value(const unsigned char **cursor, const unsigned char *end, unsigned depth);

static inline void json_space(const unsigned char **cursor, const unsigned char *end) {
    while (*cursor < end && (**cursor == ' ' || **cursor == '\n' || **cursor == '\r' || **cursor == '\t'))
        ++*cursor;
}

static inline bool json_string(const unsigned char **cursor, const unsigned char *end) {
    if (*cursor == end || *(*cursor)++ != '"')
        return false;
    while (*cursor < end) {
        unsigned char c = *(*cursor)++;
        if (c == '"')
            return true;
        if (c < 32)
            return false;
        if (c == '\\') {
            if (*cursor == end)
                return false;
            c = *(*cursor)++;
            if (c == 'u') {
                for (unsigned i = 0; i < 4; i++) {
                    if (*cursor == end || !isxdigit(*(*cursor)++))
                        return false;
                }
            } else if (c == 0 || !strchr("\"\\/bfnrt", c))
                return false;
        }
    }
    return false;
}

static inline bool json_value(const unsigned char **cursor, const unsigned char *end, unsigned depth) {
    json_space(cursor, end);
    if (*cursor == end || depth > 32)
        return false;
    unsigned char c = **cursor;
    if (c == '"')
        return json_string(cursor, end);
    if (c == '{' || c == '[') {
        ++*cursor;
        unsigned char close = c == '{' ? '}' : ']';
        json_space(cursor, end);
        if (*cursor < end && **cursor == close) {
            ++*cursor;
            return true;
        }
        while (*cursor < end) {
            if (c == '{') {
                if (!json_string(cursor, end))
                    return false;
                json_space(cursor, end);
                if (*cursor == end || *(*cursor)++ != ':')
                    return false;
            }
            if (!json_value(cursor, end, depth + 1))
                return false;
            json_space(cursor, end);
            if (*cursor == end)
                return false;
            unsigned char separator = *(*cursor)++;
            if (separator == close)
                return true;
            if (separator != ',')
                return false;
            json_space(cursor, end);
        }
        return false;
    }
    const char *literal = c == 't' ? "true" : c == 'f' ? "false" : c == 'n' ? "null" : NULL;
    if (literal) {
        size_t length = strlen(literal);
        if ((size_t)(end - *cursor) < length || memcmp(*cursor, literal, length))
            return false;
        *cursor += length;
        return true;
    }
    const unsigned char *p = *cursor;
    if (*p == '-') {
        if (++p == end)
            return false;
    }
    if (*p == '0')
        ++p;
    else {
        if (*p < '1' || *p > '9')
            return false;
        while (p < end && isdigit(*p))
            ++p;
    }
    if (p < end && *p == '.') {
        if (++p == end || !isdigit(*p))
            return false;
        while (p < end && isdigit(*p))
            ++p;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        if (++p < end && (*p == '+' || *p == '-'))
            ++p;
        if (p == end || !isdigit(*p))
            return false;
        while (p < end && isdigit(*p))
            ++p;
    }
    *cursor = p;
    return true;
}

static inline unsigned json_hex4(const unsigned char *p) {
    unsigned value = 0;
    for (unsigned i = 0; i < 4; i++) {
        unsigned char c = p[i];
        value = value * 16 + (unsigned)(isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
    }
    return value;
}

static inline bool json_string_decode(const unsigned char **cursor, const unsigned char *end, char **out) {
    const unsigned char *start = *cursor;
    if (!json_string(cursor, end))
        return false;
    const unsigned char *p = start + 1, *stop = *cursor - 1;
    char *text = (char *)malloc((size_t)(stop - p) + 1);
    if (!text)
        return false;
    size_t length = 0;
    while (p < stop) {
        unsigned char c = *p++;
        if (c != '\\') {
            text[length++] = (char)c;
            continue;
        }
        c = *p++;
        if (c != 'u') {
            const char *escapes = "\"\\/bfnrt", *replacements = "\"\\/\b\f\n\r\t";
            text[length++] = replacements[strchr(escapes, c) - escapes];
            continue;
        }
        uint32_t value = json_hex4(p);
        p += 4;
        if (value >= 0xd800 && value <= 0xdbff) {
            if (stop - p < 6 || p[0] != '\\' || p[1] != 'u' || !isxdigit(p[2]) || !isxdigit(p[3]) ||
                !isxdigit(p[4]) || !isxdigit(p[5])) {
                free(text);
                return false;
            }
            uint32_t low = json_hex4(p + 2);
            if (low < 0xdc00 || low > 0xdfff) {
                free(text);
                return false;
            }
            p += 6;
            value = 0x10000 + ((value - 0xd800) << 10) + (low - 0xdc00);
        } else if (value == 0 || (value >= 0xdc00 && value <= 0xdfff)) {
            free(text);
            return false;
        }
        if (value < 0x80) {
            text[length++] = (char)value;
        } else if (value < 0x800) {
            text[length++] = (char)(0xc0 | (value >> 6));
            text[length++] = (char)(0x80 | (value & 0x3f));
        } else if (value < 0x10000) {
            text[length++] = (char)(0xe0 | (value >> 12));
            text[length++] = (char)(0x80 | ((value >> 6) & 0x3f));
            text[length++] = (char)(0x80 | (value & 0x3f));
        } else {
            text[length++] = (char)(0xf0 | (value >> 18));
            text[length++] = (char)(0x80 | ((value >> 12) & 0x3f));
            text[length++] = (char)(0x80 | ((value >> 6) & 0x3f));
            text[length++] = (char)(0x80 | (value & 0x3f));
        }
    }
    text[length] = '\0';
    *out = text;
    return true;
}

#endif
