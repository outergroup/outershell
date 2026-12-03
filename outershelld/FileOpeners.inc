// The content types that Outer Shell knows, how it infers a file's types, and
// which registered openers can open a file. Shared by outershelld and the
// Windows registry.

#include "../Backend/OuterShellAppOrigin.h"

static void append_url_encoded(StringBuilder *builder, const char *value) {
    static const char hex[] = "0123456789ABCDEF";
    if (!builder || !value) return;
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        unsigned char ch = *p;
        if (isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            char one[2] = {(char)ch, '\0'};
            sb_append(builder, one);
        } else {
            char escaped[4] = {'%', hex[ch >> 4], hex[ch & 0x0f], '\0'};
            sb_append(builder, escaped);
        }
    }
}

typedef struct {
    const char *identifier;
    const char *display_name;
    StaticStringList conforms_to;
    StaticStringList extensions;
    StaticStringList mime_types;
} BuiltInContentType;

#define STATIC_LIST(values) {values, sizeof(values) / sizeof((values)[0])}
#define STATIC_EMPTY_LIST {NULL, 0}

static const char *const kContentTypePublicDataMimeTypes[] = {"application/octet-stream"};
static const char *const kContentTypePublicTextConformsTo[] = {"public.data"};
static const char *const kContentTypePublicTextExtensions[] = {"txt", "text", "log", "conf", "ini", "cfg"};
static const char *const kContentTypePublicTextMimeTypes[] = {"text/plain"};
static const char *const kContentTypePlainTextConformsTo[] = {"public.text"};
static const char *const kContentTypePlainTextExtensions[] = {"txt", "text", "log", "conf", "ini", "cfg"};
static const char *const kContentTypePlainTextMimeTypes[] = {"text/plain"};
static const char *const kContentTypeMarkdownConformsTo[] = {"public.text"};
static const char *const kContentTypeMarkdownExtensions[] = {"md", "markdown", "mdown", "mkdn"};
static const char *const kContentTypeMarkdownMimeTypes[] = {"text/markdown"};
static const char *const kContentTypeJsonConformsTo[] = {"public.text"};
static const char *const kContentTypeJsonExtensions[] = {"json"};
static const char *const kContentTypeJsonMimeTypes[] = {"application/json"};
static const char *const kContentTypeXmlConformsTo[] = {"public.text"};
static const char *const kContentTypeXmlExtensions[] = {"xml"};
static const char *const kContentTypeXmlMimeTypes[] = {"application/xml", "text/xml"};
static const char *const kContentTypeShellScriptConformsTo[] = {"public.text"};
static const char *const kContentTypeShellScriptExtensions[] = {"sh", "bash", "zsh", "fish", "command"};
static const char *const kContentTypeShellScriptMimeTypes[] = {"text/x-shellscript"};
static const char *const kContentTypePythonScriptConformsTo[] = {"public.text"};
static const char *const kContentTypePythonScriptExtensions[] = {"py"};
static const char *const kContentTypePythonScriptMimeTypes[] = {"text/x-python"};
static const char *const kContentTypeJavascriptConformsTo[] = {"public.text"};
static const char *const kContentTypeJavascriptExtensions[] = {"js", "mjs", "cjs"};
static const char *const kContentTypeJavascriptMimeTypes[] = {"text/javascript", "application/javascript"};
static const char *const kContentTypeHtmlConformsTo[] = {"public.text"};
static const char *const kContentTypeHtmlExtensions[] = {"html", "htm"};
static const char *const kContentTypeHtmlMimeTypes[] = {"text/html"};
static const char *const kContentTypeCssConformsTo[] = {"public.text"};
static const char *const kContentTypeCssExtensions[] = {"css"};
static const char *const kContentTypeCssMimeTypes[] = {"text/css"};
static const char *const kContentTypeImageConformsTo[] = {"public.data"};
static const char *const kContentTypeImageMimeTypes[] = {"image/*"};
static const char *const kContentTypePngConformsTo[] = {"public.image"};
static const char *const kContentTypePngExtensions[] = {"png"};
static const char *const kContentTypePngMimeTypes[] = {"image/png"};
static const char *const kContentTypeJpegConformsTo[] = {"public.image"};
static const char *const kContentTypeJpegExtensions[] = {"jpg", "jpeg", "jpe"};
static const char *const kContentTypeJpegMimeTypes[] = {"image/jpeg"};
static const char *const kContentTypeGifConformsTo[] = {"public.image"};
static const char *const kContentTypeGifExtensions[] = {"gif"};
static const char *const kContentTypeGifMimeTypes[] = {"image/gif"};
static const char *const kContentTypePdfConformsTo[] = {"public.data"};
static const char *const kContentTypePdfExtensions[] = {"pdf"};
static const char *const kContentTypePdfMimeTypes[] = {"application/pdf"};
static const char *const kContentTypeZipConformsTo[] = {"public.data"};
static const char *const kContentTypeZipExtensions[] = {"zip"};
static const char *const kContentTypeZipMimeTypes[] = {"application/zip"};

static const BuiltInContentType kBuiltInContentTypes[] = {
    {"public.data", "Data", STATIC_EMPTY_LIST, STATIC_EMPTY_LIST, STATIC_LIST(kContentTypePublicDataMimeTypes)},
    {"public.text", "Text", STATIC_LIST(kContentTypePublicTextConformsTo), STATIC_LIST(kContentTypePublicTextExtensions), STATIC_LIST(kContentTypePublicTextMimeTypes)},
    {"public.plain-text", "Plain Text", STATIC_LIST(kContentTypePlainTextConformsTo), STATIC_LIST(kContentTypePlainTextExtensions), STATIC_LIST(kContentTypePlainTextMimeTypes)},
    {"public.markdown", "Markdown", STATIC_LIST(kContentTypeMarkdownConformsTo), STATIC_LIST(kContentTypeMarkdownExtensions), STATIC_LIST(kContentTypeMarkdownMimeTypes)},
    {"public.json", "JSON", STATIC_LIST(kContentTypeJsonConformsTo), STATIC_LIST(kContentTypeJsonExtensions), STATIC_LIST(kContentTypeJsonMimeTypes)},
    {"public.xml", "XML", STATIC_LIST(kContentTypeXmlConformsTo), STATIC_LIST(kContentTypeXmlExtensions), STATIC_LIST(kContentTypeXmlMimeTypes)},
    {"public.shell-script", "Shell Script", STATIC_LIST(kContentTypeShellScriptConformsTo), STATIC_LIST(kContentTypeShellScriptExtensions), STATIC_LIST(kContentTypeShellScriptMimeTypes)},
    {"public.python-script", "Python Script", STATIC_LIST(kContentTypePythonScriptConformsTo), STATIC_LIST(kContentTypePythonScriptExtensions), STATIC_LIST(kContentTypePythonScriptMimeTypes)},
    {"public.javascript", "JavaScript", STATIC_LIST(kContentTypeJavascriptConformsTo), STATIC_LIST(kContentTypeJavascriptExtensions), STATIC_LIST(kContentTypeJavascriptMimeTypes)},
    {"public.html", "HTML", STATIC_LIST(kContentTypeHtmlConformsTo), STATIC_LIST(kContentTypeHtmlExtensions), STATIC_LIST(kContentTypeHtmlMimeTypes)},
    {"public.css", "CSS", STATIC_LIST(kContentTypeCssConformsTo), STATIC_LIST(kContentTypeCssExtensions), STATIC_LIST(kContentTypeCssMimeTypes)},
    {"public.image", "Image", STATIC_LIST(kContentTypeImageConformsTo), STATIC_EMPTY_LIST, STATIC_LIST(kContentTypeImageMimeTypes)},
    {"public.png", "PNG", STATIC_LIST(kContentTypePngConformsTo), STATIC_LIST(kContentTypePngExtensions), STATIC_LIST(kContentTypePngMimeTypes)},
    {"public.jpeg", "JPEG", STATIC_LIST(kContentTypeJpegConformsTo), STATIC_LIST(kContentTypeJpegExtensions), STATIC_LIST(kContentTypeJpegMimeTypes)},
    {"public.gif", "GIF", STATIC_LIST(kContentTypeGifConformsTo), STATIC_LIST(kContentTypeGifExtensions), STATIC_LIST(kContentTypeGifMimeTypes)},
    {"public.pdf", "PDF", STATIC_LIST(kContentTypePdfConformsTo), STATIC_LIST(kContentTypePdfExtensions), STATIC_LIST(kContentTypePdfMimeTypes)},
    {"public.zip-archive", "ZIP Archive", STATIC_LIST(kContentTypeZipConformsTo), STATIC_LIST(kContentTypeZipExtensions), STATIC_LIST(kContentTypeZipMimeTypes)}
};

#undef STATIC_LIST
#undef STATIC_EMPTY_LIST

static bool normalize_content_type_identifier(const char *raw, char *out, size_t out_size) {
    if (!raw || !raw[0] || !out || out_size == 0) return false;
    size_t offset = 0;
    for (const unsigned char *p = (const unsigned char *)raw; *p && offset + 1 < out_size; p++) {
        if (!isalnum(*p) && *p != '-' && *p != '_' && *p != '.') return false;
        out[offset++] = (char)tolower(*p);
    }
    if (raw[offset] != '\0') return false;
    out[offset] = '\0';
    return offset > 0 && strchr(out, '.') != NULL;
}

static bool normalize_file_extension(const char *raw, char *out, size_t out_size) {
    if (!raw || !raw[0] || !out || out_size == 0) return false;
    while (*raw == '.') raw++;
    if (!raw[0]) return false;
    size_t offset = 0;
    for (const unsigned char *p = (const unsigned char *)raw; *p && offset + 1 < out_size; p++) {
        if (*p == '/' || *p == '\\' || *p == '?' || *p == '#') return false;
        out[offset++] = (char)tolower(*p);
    }
    if (raw[offset] != '\0') return false;
    out[offset] = '\0';
    return offset > 0;
}

typedef struct {
    char values[32][160];
    size_t count;
} ContentTypeList;

static bool content_type_list_contains(const ContentTypeList *list, const char *identifier) {
    if (!list || !identifier || !identifier[0]) return false;
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->values[i], identifier) == 0) return true;
    }
    return false;
}

static bool content_type_list_append(ContentTypeList *list, const char *identifier) {
    if (!list || !identifier || !identifier[0]) return true;
    char normalized[160];
    if (!normalize_content_type_identifier(identifier, normalized, sizeof(normalized))) return true;
    if (content_type_list_contains(list, normalized)) return true;
    if (list->count >= sizeof(list->values) / sizeof(list->values[0])) return false;
    snprintf(list->values[list->count++], sizeof(list->values[0]), "%s", normalized);
    return true;
}

static const BuiltInContentType *builtin_content_type_for_identifier(const char *identifier) {
    for (size_t i = 0; i < sizeof(kBuiltInContentTypes) / sizeof(kBuiltInContentTypes[0]); i++) {
        if (strcmp(kBuiltInContentTypes[i].identifier, identifier ? identifier : "") == 0) {
            return &kBuiltInContentTypes[i];
        }
    }
    return NULL;
}

static bool append_content_type_conformance_closure(const RegistryStore *store, ContentTypeList *list, const char *identifier, int depth);

static bool append_content_type_and_conformance_closure(const RegistryStore *store, ContentTypeList *list, const char *identifier) {
    return content_type_list_append(list, identifier) &&
           append_content_type_conformance_closure(store, list, identifier, 0);
}

static bool append_conforms_to_items(const RegistryStore *store, ContentTypeList *list, const char *const *types, size_t type_count, int depth) {
    for (size_t i = 0; i < type_count; i++) {
        const char *type = types[i] ? types[i] : "";
        if (!type[0]) continue;
        if (!content_type_list_append(list, type) ||
            !append_content_type_conformance_closure(store, list, type, depth + 1)) {
            return false;
        }
        if (depth > 16) break;
    }
    return true;
}

static bool append_content_type_conformance_closure(const RegistryStore *store, ContentTypeList *list, const char *identifier, int depth) {
    if (depth > 16) return true;
    if (store) {
        for (size_t i = 0; i < store->content_type_count; i++) {
            const RegistryContentTypeRecord *custom = &store->content_types[i];
            if (strcmp(custom->identifier ? custom->identifier : "", identifier ? identifier : "") != 0) continue;
            if (!append_conforms_to_items(store, list, (const char *const *)custom->conforms_to.items, custom->conforms_to.count, depth + 1)) return false;
        }
    }
    const BuiltInContentType *builtin = builtin_content_type_for_identifier(identifier);
    if (builtin && !append_conforms_to_items(store, list, builtin->conforms_to.items, builtin->conforms_to.count, depth + 1)) return false;
    return true;
}

static bool content_type_matches_extension(const RegistryStore *store, const char *identifier, const char *extension) {
    if (!identifier || !extension || !extension[0]) return false;
    if (store) {
        for (size_t i = 0; i < store->content_type_count; i++) {
            const RegistryContentTypeRecord *custom = &store->content_types[i];
            if (strcmp(custom->identifier ? custom->identifier : "", identifier) == 0 &&
                registry_string_list_contains(&custom->extensions, extension, false)) {
                return true;
            }
        }
    }
    const BuiltInContentType *builtin = builtin_content_type_for_identifier(identifier);
    return builtin && string_list_contains(builtin->extensions.items, builtin->extensions.count, extension, false);
}

static const char *path_file_name(const char *path) {
    const char *name = path ? path : "";
    for (const char *cursor = name; *cursor; cursor++) {
#ifdef _WIN32
        if (*cursor == '\\') name = cursor + 1;
#endif
        if (*cursor == '/') name = cursor + 1;
    }
    return name;
}

static bool path_file_extension(const char *path, char *out, size_t out_size) {
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    const char *name = path_file_name(path);
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return false;
    return normalize_file_extension(dot + 1, out, out_size);
}

typedef struct {
    const char *filename;
    const char *content_type;
} BuiltInFilenameContentTypeRule;

static const BuiltInFilenameContentTypeRule kBuiltInFilenameContentTypeRules[] = {
    {"README", "public.plain-text"},
    {"LICENSE", "public.plain-text"},
    {".gitignore", "public.plain-text"},
    {".env", "public.plain-text"},
    {"Makefile", "public.text"},
    {"Dockerfile", "public.text"},
    {"CMakeLists.txt", "public.text"},
};

static bool append_content_types_for_builtin_filename(const RegistryStore *store, const char *filename, ContentTypeList *list) {
    if (!filename || !filename[0]) return true;
    for (size_t i = 0; i < sizeof(kBuiltInFilenameContentTypeRules) / sizeof(kBuiltInFilenameContentTypeRules[0]); i++) {
        const BuiltInFilenameContentTypeRule *rule = &kBuiltInFilenameContentTypeRules[i];
        if (strcasecmp(filename, rule->filename) == 0 &&
            !append_content_type_and_conformance_closure(store, list, rule->content_type)) {
            return false;
        }
    }
    return true;
}

static bool file_sample(const char *path, unsigned char *buffer, size_t capacity, size_t *out_count) {
    if (out_count) *out_count = 0;
    if (!path || !path[0] || !buffer || capacity == 0) return false;
#ifdef _WIN32
    wchar_t *wide = windows_path(path);
    FILE *file = wide ? _wfopen(wide, L"rb") : NULL;
    free(wide);
#else
    FILE *file = fopen(path, "rb");
#endif
    if (!file) return false;
    size_t count = fread(buffer, 1, capacity, file);
    fclose(file);
    if (out_count) *out_count = count;
    return true;
}

static bool sample_looks_like_text(const unsigned char *bytes, size_t count) {
    if (!bytes) return false;
    if (count == 0) return true;
    size_t suspicious = 0;
    for (size_t i = 0; i < count; i++) {
        unsigned char c = bytes[i];
        if (c == 0) return false;
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != '\b') suspicious++;
    }
    return suspicious * 8 <= count;
}

static bool sample_contains_ascii(const unsigned char *bytes, size_t count, const char *needle) {
    if (!bytes || !needle || !needle[0]) return false;
    size_t needle_len = strlen(needle);
    if (needle_len > count) return false;
    for (size_t i = 0; i <= count - needle_len; i++) {
        bool match = true;
        for (size_t j = 0; j < needle_len; j++) {
            unsigned char a = (unsigned char)tolower(bytes[i + j]);
            unsigned char b = (unsigned char)tolower((unsigned char)needle[j]);
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

static bool infer_content_types_for_path(const RegistryStore *store, const char *path, ContentTypeList *list) {
    if (!list) return false;
    const char *filename = path_file_name(path);
    char extension[128] = "";
    (void)path_file_extension(path, extension, sizeof(extension));

    for (size_t i = 0; i < sizeof(kBuiltInContentTypes) / sizeof(kBuiltInContentTypes[0]); i++) {
        const char *identifier = kBuiltInContentTypes[i].identifier;
        if (extension[0] && content_type_matches_extension(store, identifier, extension)) {
            if (!append_content_type_and_conformance_closure(store, list, identifier)) return false;
        }
    }
    if (store) {
        for (size_t i = 0; i < store->content_type_count; i++) {
            const char *identifier = store->content_types[i].identifier;
            if (extension[0] && content_type_matches_extension(store, identifier, extension)) {
                if (!append_content_type_and_conformance_closure(store, list, identifier)) return false;
            }
        }
    }
    if (!append_content_types_for_builtin_filename(store, filename, list)) return false;

    unsigned char sample[4096];
    size_t count = 0;
    if (file_sample(path, sample, sizeof(sample), &count)) {
        if (count >= 4 && memcmp(sample, "%PDF", 4) == 0) {
            if (!append_content_type_and_conformance_closure(store, list, "public.pdf")) return false;
        } else if (count >= 8 && memcmp(sample, "\x89PNG\r\n\x1a\n", 8) == 0) {
            if (!append_content_type_and_conformance_closure(store, list, "public.png")) return false;
        } else if (count >= 3 && sample[0] == 0xff && sample[1] == 0xd8 && sample[2] == 0xff) {
            if (!append_content_type_and_conformance_closure(store, list, "public.jpeg")) return false;
        } else if (count >= 6 && (memcmp(sample, "GIF87a", 6) == 0 || memcmp(sample, "GIF89a", 6) == 0)) {
            if (!append_content_type_and_conformance_closure(store, list, "public.gif")) return false;
        } else if (count >= 4 && memcmp(sample, "PK\x03\x04", 4) == 0) {
            if (!append_content_type_and_conformance_closure(store, list, "public.zip-archive")) return false;
        }
        if (count >= 2 && sample[0] == '#' && sample[1] == '!') {
            if (sample_contains_ascii(sample, count, "python")) {
                if (!append_content_type_and_conformance_closure(store, list, "public.python-script")) return false;
            } else {
                if (!append_content_type_and_conformance_closure(store, list, "public.shell-script")) return false;
            }
        } else if (sample_looks_like_text(sample, count)) {
            if (!append_content_type_and_conformance_closure(store, list, "public.text")) return false;
        }
    }

    if (list->count == 0) {
        if (!append_content_type_and_conformance_closure(store, list, "public.data")) return false;
    }
    return true;
}

static bool append_file_opener_url(StringBuilder *out,
                                   const char *endpoint_base,
                                   const char *url_template,
                                   const char *file_path) {
    const char *safe_base = endpoint_base ? endpoint_base : "";
    const char *safe_template = (url_template && url_template[0]) ? url_template : "?file={file}";
    if (safe_base[0]) {
        size_t base_length = strlen(safe_base);
        if (safe_template[0] == '/' && safe_base[base_length - 1] == '/') base_length -= 1;
        if (!sb_append_n(out, safe_base, base_length)) return false;
        if (safe_template[0] == '?' && safe_base[base_length - 1] != '/') {
            if (!sb_append(out, "/")) return false;
        } else if (safe_template[0] != '/' && safe_template[0] != '?' && safe_base[base_length - 1] != '/') {
            if (!sb_append(out, "/")) return false;
        }
    }
    const char *cursor = safe_template;
    const char *placeholder = "{file}";
    size_t placeholder_len = strlen(placeholder);
    while (*cursor) {
        const char *match = strstr(cursor, placeholder);
        if (!match) {
            return sb_append(out, cursor);
        }
        if (!sb_append_n(out, cursor, (size_t)(match - cursor))) return false;
        append_url_encoded(out, file_path ? file_path : "");
        cursor = match + placeholder_len;
    }
    return true;
}

typedef bool (*FileOpenerVisitor)(void *context,
                                  const RegistryFileOpenerRecord *opener,
                                  const RegistryFrontendRecord *endpoint,
                                  const char *socket_path,
                                  const char *url);

// Calls VISIT for each opener in DATABASE of one of CONTENT_TYPES, with the
// endpoint's address to report and the URL that opens FILE_PATH. An endpoint
// that a container host publishes is reported at its host-side socket.
static bool visit_file_openers(const RegistryStore *database,
                               const ContentTypeList *content_types,
                               const char *file_path,
                               FileOpenerVisitor visit,
                               void *context) {
    bool ok = true;
    for (size_t i = 0; ok && database && i < database->opener_count; i++) {
        const RegistryFileOpenerRecord *opener = &database->openers[i];
        if (!content_type_list_contains(content_types, opener->extension ? opener->extension : "")) continue;
        const RegistryFrontendRecord *endpoint = registry_store_find_frontend_const(database, opener->frontend_id);
        if (!endpoint) continue;
        const char *socket_path = endpoint->socket_path ? endpoint->socket_path : "";
        bool socket = endpoint->endpoint_kind == OUTERSHELLD_API_FRONTEND_ENDPOINT_UNIX ||
            endpoint->endpoint_kind == OUTERSHELLD_API_FRONTEND_ENDPOINT_NAMED_PIPE;
        const char *base = socket ? socket_path : (endpoint->url ? endpoint->url : "");
        if (endpoint->external_socket_path && endpoint->external_socket_path[0] &&
            !outer_shell_loopback_port(endpoint->external_socket_path)) {
            socket_path = endpoint->external_socket_path;
            base = endpoint->external_socket_path;
        }
        StringBuilder url = {0};
        ok = append_file_opener_url(&url, base, opener->url_template, file_path ? file_path : "") &&
             visit(context, opener, endpoint, socket_path, url.data ? url.data : "");
        free(url.data);
    }
    return ok;
}

static bool content_type_list_for_opener_query(const RegistryStore *database,
                                               const char *file_path,
                                               const char *content_type,
                                               ContentTypeList *list,
                                               char *error,
                                               size_t error_size) {
    if (content_type && content_type[0]) {
        char normalized[160];
        if (!normalize_content_type_identifier(content_type, normalized, sizeof(normalized))) {
            snprintf(error, error_size, "Invalid content type.");
            return false;
        }
        return append_content_type_and_conformance_closure(database, list, normalized);
    }
    if (file_path && file_path[0]) {
        return infer_content_types_for_path(database, file_path, list);
    }
    snprintf(error, error_size, "Missing file opener query.");
    return false;
}
