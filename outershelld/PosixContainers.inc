// Container management in outershelld, through the shared container core: Docker
// for this server user on Linux, and Apple container and Docker in the macOS
// agent. Requests arrive as container messages (type 35), transfer chunks (OSCT)
// and environment queries (OSED), and run on the threads that outershelld gives
// in-process container providers.
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include "../Backend/OuterShellJSON.h"
#include "../Resources/ContainerHelper.h"
#include <math.h>
#include "../ContainerCore/ContainerCore.inc"
#include "PosixContainerHost.inc"
#include "ContainerLinks.inc"
#include "PosixContainerApps.inc"
#include "PosixContainerStorage.inc"
#include "PosixContainerWorkspaces.inc"
#include "PosixContainerPlatform.inc"
