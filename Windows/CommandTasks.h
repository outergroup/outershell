#ifndef OUTER_COMMAND_TASKS_H
#define OUTER_COMMAND_TASKS_H
#include <windows.h>
/* "run", "end", "rerun", and "remove" act on tasks Outer Shell did not create:
 * unlike "start", "stop", "restart", and "uninstall", they leave the task's
 * enabled setting alone. */
HRESULT command_task(const char *name, const char *operation, const char *xml, DWORD *state);
#endif
