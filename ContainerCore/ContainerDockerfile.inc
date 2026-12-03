// What Outer Shell reads from and adds to container Dockerfiles. Include after
// Backend/OuterShellBuffer.h, <ctype.h>, <stdio.h>, <stdlib.h> and <string.h>.
// Functions that return text return NULL when memory runs out.

static const char container_support_image[] = "outershell/support";
static const char container_support_line[] = "COPY --from=outershell/support /outershell-rootfs/ /";
static const char container_default_base_image[] = "debian:trixie";
static const char container_init_path[] = "/usr/local/bin/outershell-container-init";
static const char container_entrypoint_line[] = "ENTRYPOINT [\"/usr/local/bin/outershell-container-init\"]";

static char *container_owned_text(StringBuilder *text) {
    if (text->data) return text->data;
    char *empty = calloc(1, 1);
    return empty;
}

static bool container_words_equal(const char *word, size_t length, const char *expected) {
    if (length != strlen(expected)) return false;
    for (size_t i = 0; i < length; i++)
        if (tolower((unsigned char)word[i]) != tolower((unsigned char)expected[i])) return false;
    return true;
}

static bool container_line_is(const char *start, size_t length, const char *text) {
    return length == strlen(text) && !memcmp(start, text, length);
}

static bool container_is_blank(char c) {
    return c == ' ' || c == '\t';
}

static char *container_default_dockerfile(const char *image) {
    StringBuilder dockerfile = {0};
    bool ok = sb_append(&dockerfile, "FROM ") && sb_append(&dockerfile, image) && sb_append(&dockerfile, "\n") &&
              sb_append(&dockerfile, container_support_line) && sb_append(&dockerfile, "\n") &&
              sb_append(&dockerfile, container_entrypoint_line) && sb_append(&dockerfile, "\n");
    if (ok) return dockerfile.data;
    free(dockerfile.data);
    return NULL;
}

// The image of a Dockerfile's first FROM line, or an empty string.
static char *container_base_image(const char *dockerfile) {
    const char *p = dockerfile;
    while (*p) {
        while (*p == '\r' || *p == '\n') p++;
        const char *end = p + strcspn(p, "\r\n");
        const char *line = p;
        p = end;
        while (line < end && container_is_blank(*line)) line++;
        if (end - line < 5 || !container_words_equal(line, 4, "FROM") || !container_is_blank(line[4])) continue;
        for (const char *field = line + 4; field < end;) {
            while (field < end && container_is_blank(*field)) field++;
            const char *field_end = field;
            while (field_end < end && !container_is_blank(*field_end)) field_end++;
            if (field_end > field && (field_end - field < 2 || strncmp(field, "--", 2))) {
                StringBuilder image = {0};
                if (!sb_append_n(&image, field, (size_t)(field_end - field))) { free(image.data); return NULL; }
                return image.data;
            }
            field = field_end;
        }
        break;
    }
    return calloc(1, 1);
}

// Rewrites Dockerfiles from before the support image. The old Outer Shell base
// image becomes the Debian release it was built on, plus the support line, and
// the old bootstrap install steps become the support line.
static char *container_upgraded_dockerfile(const char *dockerfile) {
    static const char legacy_base[] = "outershell/container-base:";
    static const char legacy_base_replacement[] = "debian:bookworm";
    static const char legacy_copy[] = "COPY --chmod=0755 .outershell/bootstrap/ /tmp/outershell-bootstrap/";
    static const char legacy_run[] = "RUN /tmp/outershell-bootstrap/install.sh && rm -rf /tmp/outershell-bootstrap";
    StringBuilder text = {0};
    bool ok = true;
    const char *line = dockerfile;
    while (ok && *line) {
        const char *newline = strchr(line, '\n');
        size_t length = newline ? (size_t)(newline - line) : strlen(line);
        const char *start = line, *end = line + length;
        while (start < end && container_is_blank(*start)) start++;
        while (end > start && (container_is_blank(end[-1]) || end[-1] == '\r')) end--;
        size_t trimmed = (size_t)(end - start);
        const char *image = NULL;
        size_t image_length = 0;
        if (trimmed > 5 && container_words_equal(start, 4, "FROM") && container_is_blank(start[4])) {
            const char *field = start + 4;
            while (field < end) {
                while (field < end && container_is_blank(*field)) field++;
                const char *field_end = field;
                while (field_end < end && !container_is_blank(*field_end)) field_end++;
                if (field_end > field && (field_end - field < 2 || strncmp(field, "--", 2))) {
                    image = field;
                    image_length = (size_t)(field_end - field);
                    break;
                }
                field = field_end;
            }
        }
        if (container_line_is(start, trimmed, legacy_copy)) {
            ok = sb_append(&text, container_support_line) && (!newline || sb_append(&text, "\n"));
        } else if (container_line_is(start, trimmed, legacy_run)) {
        } else if (image && image_length > strlen(legacy_base) && !strncmp(image, legacy_base, strlen(legacy_base))) {
            ok = sb_append_n(&text, line, (size_t)(image - line)) && sb_append(&text, legacy_base_replacement) &&
                 sb_append_n(&text, image + image_length, (size_t)(line + length - (image + image_length))) &&
                 sb_append(&text, "\n") && sb_append(&text, container_support_line) &&
                 (!newline || sb_append(&text, "\n"));
        } else {
            ok = sb_append_n(&text, line, length) && (!newline || sb_append(&text, "\n"));
        }
        line = newline ? newline + 1 : line + length;
    }
    if (ok) return container_owned_text(&text);
    free(text.data);
    return NULL;
}

typedef struct {
    char name[128], user[128];
    bool support, entrypoint, init;
} ContainerStage;

static bool container_word(const char **cursor, const char *end, char *word, size_t capacity) {
    const char *p = *cursor;
    while (p < end && isspace((unsigned char)*p)) p++;
    const char *start = p;
    while (p < end && !isspace((unsigned char)*p)) p++;
    size_t length = (size_t)(p - start);
    *cursor = p;
    if (length >= capacity) length = capacity - 1;
    memcpy(word, start, length);
    word[length] = 0;
    return length > 0;
}

static bool container_word_is(const char *word, const char *expected) {
    return container_words_equal(word, strlen(word), expected);
}

// The lines a Dockerfile that copies in Outer Shell's support still needs to start
// it, or an empty string. Sets *entrypoint if they include the entrypoint.
static char *container_missing_support_lines(const char *dockerfile, bool *entrypoint) {
    enum { STAGES = 64, HEREDOCS = 8 };
    *entrypoint = false;
    ContainerStage *stages = malloc(STAGES * sizeof(*stages));
    if (!stages) return NULL;
    size_t count = 0;
    ContainerStage stage = {0};
    char heredocs[HEREDOCS][64];
    size_t heredoc = 0, heredoc_count = 0;
    bool continued = false;
    for (const char *line = dockerfile; line && *line;) {
        const char *newline = strchr(line, '\n');
        const char *start = line, *end = newline ? newline : line + strlen(line);
        line = newline ? newline + 1 : NULL;
        while (start < end && isspace((unsigned char)*start)) start++;
        while (end > start && isspace((unsigned char)end[-1])) end--;
        if (heredoc < heredoc_count) {
            if (container_line_is(start, (size_t)(end - start), heredocs[heredoc])) heredoc++;
            continue;
        }
        if (start == end || *start == '#') continue;
        bool continuation = continued;
        continued = end[-1] == '\\';
        char instruction[16] = "", word[256], first[256] = "";
        const char *cursor = start;
        if (!continuation) container_word(&cursor, end, instruction, sizeof(instruction));
        if (continuation || container_word_is(instruction, "RUN") || container_word_is(instruction, "COPY") ||
            container_word_is(instruction, "ADD")) {
            heredoc = heredoc_count = 0;
            for (const char *p = start; p < end;) {
                size_t run = 0;
                while (p + run < end && p[run] == '<') run++;
                if (run != 2) { p += run ? run : 1; continue; }
                p += run;
                if (p < end && *p == '-') p++;
                if (p < end && (*p == '"' || *p == '\'')) p++;
                size_t length = 0;
                while (p + length < end && (isalnum((unsigned char)p[length]) || p[length] == '_')) length++;
                if (length && length < sizeof(*heredocs) && !isdigit((unsigned char)*p) && heredoc_count < HEREDOCS) {
                    memcpy(heredocs[heredoc_count], p, length);
                    heredocs[heredoc_count++][length] = 0;
                }
                p += length;
            }
        }
        if (container_word_is(instruction, "FROM")) {
            if (stage.name[0] && count < STAGES) stages[count++] = stage;
            stage = (ContainerStage){0};
            while (container_word(&cursor, end, first, sizeof(first)) && !strncmp(first, "--", 2)) first[0] = 0;
            for (size_t i = count; i-- > 0;)
                if (container_word_is(stages[i].name, first)) { stage = stages[i]; break; }
            stage.name[0] = 0;
            if (container_word(&cursor, end, word, sizeof(word)) && container_word_is(word, "AS"))
                container_word(&cursor, end, stage.name, sizeof(stage.name));
        } else if (container_word_is(instruction, "COPY")) {
            while (container_word(&cursor, end, word, sizeof(word)))
                if (!strcmp(word, "--from=outershell/support") || !strncmp(word, "--from=outershell/support:", 26))
                    stage.support = true;
        } else if (container_word_is(instruction, "ENTRYPOINT")) {
            stage.entrypoint = true;
            stage.init = false;
            size_t length = strlen(container_init_path);
            for (const char *p = cursor; p + length <= end; p++)
                if (!memcmp(p, container_init_path, length)) { stage.init = true; break; }
        } else if (container_word_is(instruction, "USER") && container_word(&cursor, end, word, sizeof(word))) {
            char *group = strchr(word, ':');
            if (group) *group = 0;
            snprintf(stage.user, sizeof(stage.user), "%.*s", (int)sizeof(stage.user) - 1, word);
        }
    }
    free(stages);
    StringBuilder lines = {0};
    bool ok = true;
    if (stage.support && (!stage.entrypoint || stage.init)) {
        if (stage.user[0] && strcmp(stage.user, "root") && strcmp(stage.user, "0") && !strchr(stage.user, '$'))
            ok = sb_append(&lines, "USER root\n");
        *entrypoint = !stage.entrypoint;
        if (*entrypoint) ok = ok && sb_append(&lines, container_entrypoint_line) && sb_append(&lines, "\n");
    }
    if (ok) return container_owned_text(&lines);
    free(lines.data);
    return NULL;
}

// Adds the missing lines to a Dockerfile in Outer Shell's own folder. Returns NULL
// and an error if they have to be added by hand, or if memory runs out.
static char *container_completed_dockerfile(const char *dockerfile, bool external, StringBuilder *error) {
    bool entrypoint = false;
    char *missing = container_missing_support_lines(dockerfile, &entrypoint);
    if (!missing) return NULL;
    StringBuilder completed = {0};
    char *result = NULL;
    if (*missing && (!entrypoint || external)) {
        sb_append(error, "To start Outer Shell's support, add this to the end of the Dockerfile:\n");
        sb_append(error, missing);
    } else if (sb_append(&completed, dockerfile) &&
               (!*missing || !*dockerfile || dockerfile[strlen(dockerfile) - 1] == '\n' || sb_append(&completed, "\n")) &&
               sb_append(&completed, missing)) {
        result = container_owned_text(&completed);
    } else {
        free(completed.data);
    }
    free(missing);
    return result;
}
