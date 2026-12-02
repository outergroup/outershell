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
