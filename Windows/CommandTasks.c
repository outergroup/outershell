#define COBJMACROS
#include "Runtime.h"
#include "CommandTasks.h"
#include <taskschd.h>
#include <oleauto.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

static BSTR task_string(const char *value) {
    wchar_t *wide = win_wide(value);
    BSTR result = wide ? SysAllocString(wide) : NULL;
    free(wide);
    return result;
}
/* Task Scheduler reports a stopped task as ready before its process has exited. */
static HANDLE task_process(IRegisteredTask *task) {
    IRunningTaskCollection *instances = NULL;
    IRunningTask *instance = NULL;
    DWORD pid = 0;
    VARIANT index; VariantInit(&index);
    index.vt = VT_I4; index.lVal = 1;
    if (SUCCEEDED(IRegisteredTask_GetInstances(task, 0, &instances)) &&
        SUCCEEDED(IRunningTaskCollection_get_Item(instances, index, &instance)))
        IRunningTask_get_EnginePID(instance, &pid);
    if (instance) IRunningTask_Release(instance);
    if (instances) IRunningTaskCollection_Release(instances);
    return pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
}
HRESULT command_task(const char *name, const char *operation, const char *xml, DWORD *state) {
    HRESULT initialized = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(initialized)) return initialized;
    ITaskService *service = NULL;
    ITaskFolder *folder = NULL;
    IRegisteredTask *task = NULL;
    IRunningTask *running = NULL;
    bool administrator = !strncmp(name, "\\OuterShell-Admin-", 18);
    VARIANT empty; VariantInit(&empty);
    VARIANT security; VariantInit(&security);
    bool core = !strcmp(operation, "register-core");
    if ((administrator || core) && xml) {
        char *sid = win_sid();
        if (!sid) { CoUninitialize(); return E_FAIL; }
        char descriptor[256];
        snprintf(descriptor, sizeof(descriptor), administrator ? "O:BAG:BAD:P(A;;GA;;;BA)(A;;GA;;;SY)(A;;GRGX;;;%s)" : "D:P(A;;GA;;;BA)(A;;GA;;;SY)(A;;GA;;;%s)", sid);
        free(sid);
        security.vt = VT_BSTR; security.bstrVal = task_string(descriptor);
        if (!security.bstrVal) { CoUninitialize(); return E_OUTOFMEMORY; }
    }
    BSTR path = task_string(name), root = SysAllocString(L"\\"), definition = xml ? task_string(xml) : NULL;
    HRESULT hr = path && root && (!xml || definition) ? S_OK : E_OUTOFMEMORY;
    if (SUCCEEDED(hr)) hr = CoCreateInstance(&CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER, &IID_ITaskService, (void **)&service);
    if (SUCCEEDED(hr)) hr = ITaskService_Connect(service, empty, empty, empty, empty);
    if (SUCCEEDED(hr)) hr = ITaskService_GetFolder(service, root, &folder);
    if (SUCCEEDED(hr)) {
        if (xml) hr = ITaskFolder_RegisterTask(folder, path, definition, (core ? TASK_CREATE_OR_UPDATE : TASK_CREATE) | ((administrator || core) ? TASK_DONT_ADD_PRINCIPAL_ACE : 0), empty, empty, TASK_LOGON_INTERACTIVE_TOKEN, security, &task);
        else hr = ITaskFolder_GetTask(folder, path, &task);
    }
    if (SUCCEEDED(hr) && !strcmp(operation, "query")) {
        TASK_STATE value = TASK_STATE_UNKNOWN;
        hr = IRegisteredTask_get_State(task, &value);
        if (SUCCEEDED(hr) && state) *state = (DWORD)value;
    } else if (SUCCEEDED(hr)) {
        bool rerun = !strcmp(operation, "rerun"), remove = !strcmp(operation, "remove"), end = !strcmp(operation, "end");
        bool run = !strcmp(operation, "run");
        bool keep_enabled = administrator || run || end || rerun || remove;
        bool stop = end || rerun || remove || !strcmp(operation, "stop") || !strcmp(operation, "restart") || !strcmp(operation, "uninstall");
        bool start = run || rerun || !strcmp(operation, "start") || !strcmp(operation, "restart");
        if (stop) {
            HANDLE process = end || rerun || remove ? task_process(task) : NULL;
            hr = keep_enabled ? S_OK : IRegisteredTask_put_Enabled(task, VARIANT_FALSE);
            if (SUCCEEDED(hr)) hr = IRegisteredTask_Stop(task, 0);
            if (hr == SCHED_E_TASK_NOT_RUNNING) hr = S_OK;
            else if (hr == S_FALSE) {
                TASK_STATE remaining = TASK_STATE_UNKNOWN;
                hr = IRegisteredTask_get_State(task, &remaining);
                if (SUCCEEDED(hr) && (remaining == TASK_STATE_RUNNING || remaining == TASK_STATE_QUEUED)) hr = E_ACCESSDENIED;
            }
            ULONGLONG deadline = GetTickCount64() + 10000;
            TASK_STATE value = TASK_STATE_RUNNING;
            while (SUCCEEDED(hr) && GetTickCount64() < deadline) {
                hr = IRegisteredTask_get_State(task, &value);
                if (value != TASK_STATE_RUNNING && value != TASK_STATE_QUEUED) break;
                Sleep(50);
            }
            if (SUCCEEDED(hr) && (value == TASK_STATE_RUNNING || value == TASK_STATE_QUEUED)) hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            if (SUCCEEDED(hr) && process && WaitForSingleObject(process, 10000) != WAIT_OBJECT_0) hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            if (process) CloseHandle(process);
        }
        if (SUCCEEDED(hr) && !strcmp(operation, "enable")) hr = IRegisteredTask_put_Enabled(task, VARIANT_TRUE);
        if (SUCCEEDED(hr) && start) {
            hr = keep_enabled ? S_OK : IRegisteredTask_put_Enabled(task, VARIANT_TRUE);
            TASK_STATE value = TASK_STATE_UNKNOWN;
            if (SUCCEEDED(hr) && run) hr = IRegisteredTask_get_State(task, &value);
            if (SUCCEEDED(hr) && value != TASK_STATE_RUNNING) hr = IRegisteredTask_Run(task, empty, &running);
        }
        if (SUCCEEDED(hr) && (remove || !strcmp(operation, "uninstall"))) hr = ITaskFolder_DeleteTask(folder, path, 0);
    }
    if (running) IRunningTask_Release(running);
    if (task) IRegisteredTask_Release(task);
    if (folder) ITaskFolder_Release(folder);
    if (service) ITaskService_Release(service);
    SysFreeString(path); SysFreeString(root); SysFreeString(definition);
    VariantClear(&security);
    CoUninitialize();
    return hr;
}
