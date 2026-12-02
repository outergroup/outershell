# Container core

Container management that every Outer Shell platform shares, in C. A platform
includes `ContainerCore.inc` into one of its translation units, the way
`Windows/NativeRegistry.c` includes `outershelld/ContainerRegistration.inc`, and
describes itself to the core with a `ContainerHost`: how to run the container
runtime's command-line tool, read and write files, store a container's
configuration, and check folders, and which options its runtime takes. For the
operations that people ask for (creating, configuring, rebuilding, starting and
stopping, deleting, duplicating, moving between runtimes, mounting folders,
sharing and importing, and controlling apps), a platform also gives a
`ContainerPlatform`: its runtimes, where it records containers and their state,
how it runs work in the background, and what only it can do. Discovery, runtime
selection, relays, image-storage cleanup and threading stay with the platform:
`outershelld/PosixContainerPlatform.inc` and `Windows/ContainerPlatform.inc`. Windows
includes it from `Windows/Wsl.c` (Docker and WSL containers), and outershelld
from `outershelld/PosixContainers.inc`, on Linux (Docker) and in the macOS agent
(Apple container and Docker).

| File | Contents |
|---|---|
| `ContainerValue.inc` | ORWV helpers, and the reader for the JSON that runtimes print |
| `ContainerDockerfile.inc` | The support lines, the default Dockerfile, legacy upgrades, completing a Dockerfile |
| `ContainerHost.inc` | `ContainerHost` and `ContainerSubject` |
| `ContainerConfiguration.inc` | The configuration format, `configure`, image volumes, realized state |
| `ContainerArguments.inc` | `create` arguments, persistent data volumes |
| `ContainerSupport.inc` | The `outershell/support` image and its fingerprint label |
| `ContainerRebuild.inc` | Building, creating, and replacing containers under their stable name, and moving them between runtimes |
| `ContainerAddresses.inc` | App addresses, relay names, identities of discovered containers |
| `ContainerLink.inc` | The link engine: relays and app watchers over outershell-socket-bridge, without I/O or threads |
| `ContainerOperations.inc` | The container operations, their requests and responses, and the snapshot parts from a definition, through a `ContainerPlatform` |

`Scripts/test_container_core.sh` runs `Tests/ContainerCoreTest.c` against a fake
host that records the commands the core runs, `Tests/ContainerOperationsTest.c` runs the
operations on an in-memory platform, and `Tests/ContainerLinkTest.c` drives the
link engine against a scripted bridge. outershelld drives the engine from its poll() reactor
(`outershelld/ContainerLinks.inc`), and Windows from the thread pool (`Windows/Wsl.c`). On Linux,
`Scripts/test_linux_containers.py` (or `Scripts/test_linux_containers.sh` from
another system) drives outershelld with a fake Docker, and
`Scripts/test_linux_containers_rootless.sh` with a real rootless Docker. On a
Mac, `Scripts/test_macos_containers.sh docker apple.container` drives the
agent's outershelld against the Mac's real runtimes.
