/* Entries that Outer Shell added to OuterSSH's socket and pipe allowlists, so
 * that it can remove them when no endpoint uses them, without removing entries
 * that someone else added. Stored in the registry as records of a scope byte and
 * two length-prefixed strings: the endpoint's path and the allowlist line. */
#define ALLOWLIST_RECORDS_KEY "outershell.allowlist-entries"

typedef struct {
    char scope;
    char *path;
    char *entry;
    size_t next;
} AllowlistRecord;

static void allowlist_record_free(AllowlistRecord *record) {
    free(record->path);
    free(record->entry);
    record->path = record->entry = NULL;
}

static bool allowlist_record_read(const RegistryResourceRecord *resource, size_t offset, AllowlistRecord *record) {
    memset(record, 0, sizeof(*record));
    if (!resource || offset >= resource->data_length) return false;
    record->scope = (char)resource->data[offset++];
    char **fields[] = {&record->path, &record->entry};
    for (size_t i = 0; i < 2; i++) {
        size_t available = resource->data_length - offset;
        size_t length = available >= 4 ? read_uint32_le(resource->data + offset) : 0;
        if (available < 4 || length > available - 4 || !(*fields[i] = malloc(length + 1))) {
            allowlist_record_free(record);
            return false;
        }
        memcpy(*fields[i], resource->data + offset + 4, length);
        (*fields[i])[length] = '\0';
        offset += 4 + length;
    }
    record->next = offset;
    return true;
}

static bool allowlist_record_append(StringBuilder *records, char scope, const char *path, const char *entry) {
    if (!sb_append_n(records, &scope, 1)) return false;
    const char *fields[] = {path, entry};
    for (size_t i = 0; i < 2; i++) {
        size_t offset = records->length;
        if (!binary_append_zero(records, 4) ||
            !binary_write_u32_at(records, offset, (uint32_t)strlen(fields[i])) ||
            !sb_append_n(records, fields[i], strlen(fields[i]))) return false;
    }
    return true;
}

static bool allowlist_record_add(RegistryStore *store, char scope, const char *path, const char *entry) {
    StringBuilder records = {0};
    RegistryResourceRecord *resource = registry_store_find_resource(store, ALLOWLIST_RECORDS_KEY);
    AllowlistRecord record;
    bool ok = true, found = false;
    for (size_t offset = 0; ok && allowlist_record_read(resource, offset, &record); offset = record.next) {
        if (record.scope == scope && strcmp(record.entry, entry) == 0) found = true;
        ok = allowlist_record_append(&records, record.scope, record.path, record.entry);
        allowlist_record_free(&record);
    }
    if (ok && !found) {
        ok = allowlist_record_append(&records, scope, path, entry) &&
             registry_store_upsert_resource(store, ALLOWLIST_RECORDS_KEY,
                                            (const unsigned char *)records.data, records.length);
    }
    free(records.data);
    return ok;
}

/* Calls `revoke` for each recorded entry that no endpoint uses, and forgets the
 * entries that it reports as removed. */
static bool allowlist_records_prune(RegistryStore *store,
                                    bool (*revoke)(const AllowlistRecord *record, void *context),
                                    void *context,
                                    bool *changed) {
    StringBuilder records = {0};
    RegistryResourceRecord *resource = registry_store_find_resource(store, ALLOWLIST_RECORDS_KEY);
    AllowlistRecord record;
    bool ok = true;
    *changed = false;
    for (size_t offset = 0; ok && allowlist_record_read(resource, offset, &record); offset = record.next) {
        bool used = false;
        for (size_t i = 0; !used && i < store->frontend_count; i++) {
            const char *path = store->frontends[i].socket_path;
            used = path && strcmp(path, record.path) == 0;
        }
        if (!used && revoke(&record, context)) *changed = true;
        else ok = allowlist_record_append(&records, record.scope, record.path, record.entry);
        allowlist_record_free(&record);
    }
    if (ok && *changed) {
        ok = records.length
            ? registry_store_upsert_resource(store, ALLOWLIST_RECORDS_KEY,
                                             (const unsigned char *)records.data, records.length)
            : registry_store_remove_resource(store, ALLOWLIST_RECORDS_KEY);
    }
    free(records.data);
    return ok;
}
