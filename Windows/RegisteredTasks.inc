typedef struct RegisteredTask {
    char *path;
    DWORD state;
    ULONGLONG queried_at;
    struct RegisteredTask *next;
} RegisteredTask;
#define REGISTERED_TASK_MISSING 0xffffffffu
static RegisteredTask *registered_tasks;

static const char *registered_task_path(const RegistryBackendRecord *b) {
    return b->unit_name && b->unit_name[0] == '\\' && strcmp(b->service_id, shell_id) ? b->unit_name : NULL;
}
static void registered_task_query(ShellHost *s, RegisteredTask *task) {
    ULONGLONG now = GetTickCount64();
    if (task->queried_at && now - task->queried_at < 1000) return;
    DWORD state = REGISTERED_TASK_MISSING;
    if (FAILED(command_task(task->path, "query", NULL, &state))) state = REGISTERED_TASK_MISSING;
    if (task->queried_at && state != task->state) changed(s);
    task->state = state;
    task->queried_at = now;
}
static DWORD registered_task_state(ShellHost *s, const char *path) {
    RegisteredTask *task = registered_tasks;
    while (task && strcmp(task->path, path)) task = task->next;
    if (!task) {
        task = win_alloc(sizeof(*task));
        task->path = win_strdup(path);
        task->next = registered_tasks;
        registered_tasks = task;
    }
    registered_task_query(s, task);
    return task->state;
}
static void registered_tasks_poll(ShellHost *s) {
    for (RegisteredTask *task = registered_tasks; task; task = task->next) registered_task_query(s, task);
}
static void registered_task_forget(const char *path) {
    for (RegisteredTask **link = &registered_tasks; *link; link = &(*link)->next) {
        RegisteredTask *task = *link;
        if (strcmp(task->path, path)) continue;
        *link = task->next;
        free(task->path);
        free(task);
        return;
    }
}
static bool registered_backend_external(ShellHost *s, const RegistryBackendRecord *b) {
    return !s->administrator && strcmp(b->service_id, shell_id) && !bundled_find(b->service_id) && !command_find(s, b->service_id);
}
static uint32_t registered_backend_removal_flag(ShellHost *s, const RegistryBackendRecord *b) {
    if (!registered_backend_external(s, b)) return 0;
    return registered_task_path(b) && b->owns_unit ? 2u : 0x1000u;
}
static bool registered_backend_remove(ShellHost *s, const char *id, char *error, size_t error_size) {
    RegistryStore store;
    if (!store_open(s, &store, true)) {
        snprintf(error, error_size, "Could not open the registry.");
        return false;
    }
    bool ok = registry_store_remove_backend_and_owned_records(&store, id);
    if (!store_close(s, &store, ok) || !ok) {
        snprintf(error, error_size, "Could not update the registry.");
        return false;
    }
    return true;
}
static bool registered_backend_control(ShellHost *s, const char *id, const char *operation, char *message, size_t size) {
    snprintf(message, size, "This operation is not supported for this backend.");
    RegistryStore store;
    if (!store_open(s, &store, false)) return false;
    const RegistryBackendRecord *b = registry_store_find_backend(&store, id);
    bool external = b && registered_backend_external(s, b);
    uint32_t removal = external ? registered_backend_removal_flag(s, b) : 0;
    const char *path = external ? registered_task_path(b) : NULL;
    char *task = path ? win_strdup(path) : NULL;
    if (!store_close(s, &store, false) || !external) {
        free(task);
        return false;
    }
    bool ok = false;
    if (!strcmp(operation, "unregister")) {
        ok = removal == 0x1000u && registered_backend_remove(s, id, message, size);
    } else if (task) {
        const char *action = !strcmp(operation, "start") ? "run" : !strcmp(operation, "stop") ? "end" :
            !strcmp(operation, "restart") ? "rerun" : !strcmp(operation, "uninstall") && removal == 2u ? "remove" : NULL;
        HRESULT hr = action ? command_task(task, action, NULL, NULL) : E_INVALIDARG;
        bool uninstall = action && !strcmp(action, "remove");
        if (uninstall && hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) hr = S_OK;
        if (action && FAILED(hr)) {
            char reason[512];
            win_hresult_text(hr, reason, sizeof(reason));
            snprintf(message, size, "Windows could not %s the task: %s", operation, reason);
        }
        ok = SUCCEEDED(hr) && (!uninstall || registered_backend_remove(s, id, message, size));
    }
    if (task) registered_task_forget(task);
    free(task);
    return ok;
}
