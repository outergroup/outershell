#ifndef OUTER_SERVICE_H
#define OUTER_SERVICE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct OuterServiceManager OuterServiceManager;

typedef void (*OuterServiceEventCallback)(void *context, const char *service_id);

/* Returns extra NAME=value entries for a service's environment as a
 * NULL-terminated array that the manager frees, or NULL for none. Entries the
 * service's own Environment lines define take precedence. */
typedef char **(*OuterServiceEnvironmentCallback)(void *context, const char *service_id);

/* Returns the addresses a service's endpoints have been given as a string that
 * the manager frees, or NULL if any of them doesn't have one yet. */
typedef char *(*OuterServiceAddressCallback)(void *context, const char *service_id);

typedef struct {
    const char *services_directory;
    const char *launcher_path;
    const char *api_socket_path;
    OuterServiceEventCallback event_callback;
    void *event_context;
    OuterServiceEnvironmentCallback environment_callback;
    void *environment_context;
    OuterServiceAddressCallback address_callback;
    void *address_context;
} OuterServiceManagerOptions;

typedef struct {
    bool available;
    bool running;
    bool failed;
    int exit_status;
    const char *state;
} OuterServiceStatus;

OuterServiceManager *outer_service_manager_create(const OuterServiceManagerOptions *options,
                                                  char *error,
                                                  size_t error_size);
void outer_service_manager_destroy(OuterServiceManager *manager);

bool outer_service_manager_reload(OuterServiceManager *manager,
                                  char *error,
                                  size_t error_size);
bool outer_service_manager_load_service(OuterServiceManager *manager,
                                        const char *service_id,
                                        char *error,
                                        size_t error_size);
bool outer_service_manager_unload_service(OuterServiceManager *manager,
                                          const char *service_id,
                                          char *error,
                                          size_t error_size);
bool outer_service_manager_has_service(OuterServiceManager *manager, const char *service_id);
bool outer_service_manager_status(OuterServiceManager *manager,
                                  const char *service_id,
                                  OuterServiceStatus *status);
bool outer_service_manager_operate(OuterServiceManager *manager,
                                   const char *service_id,
                                   const char *operation,
                                   char *error,
                                   size_t error_size);

/* Starts a service that was waiting for its address, or restarts a running one
 * whose address changed. Services without NeedsAddress are unaffected. */
void outer_service_manager_address_changed(OuterServiceManager *manager, const char *service_id);

/* Stops every child process and waits for the supervisor thread to finish. */
void outer_service_manager_shutdown(OuterServiceManager *manager);
bool outer_service_manager_exit_requested(OuterServiceManager *manager);
int outer_service_manager_exit_status(OuterServiceManager *manager);

/* Used by the posix_spawn helper before normal daemon option parsing. */
int outer_service_exec_child(int argc, char **argv);

#endif
