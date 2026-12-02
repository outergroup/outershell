# Outer Shell Container Cookbook

## Coding agents

Use any coding agent installed in a container from Terminal, whether it came
with the image or you added it. Open the container's **Terminal** command, or
open an agent registered as a terminal command directly. Terminal sessions keep
running when you close the page or switch devices.

To add an agent, add it to the Dockerfile. Containers are rebuilt from their
Dockerfile, so anything installed only in the running container is lost on the
next rebuild.

To build Claude Code or Codex into a container, open its editor's **Coding
agent** tab, choose **Inside container**, and add one of the ready-made
snippets, then **Save & rebuild**. The snippets are below.

For any other agent, add it to the Dockerfile:

- **Install it** with `RUN`.
- **Keep its sign-in** across rebuilds by making its settings folder a
  `VOLUME`.
- **Runs in a terminal:** register it with `RUN outerctl image add-command`,
  and it appears among the container's terminal commands.
- **Runs in a browser:** register it with `RUN outerctl image backend upsert`
  and `outerctl image endpoint upsert`, and it appears with the container's
  apps; see
  [Publish another app](#publish-another-app).

These snippets are ordinary Dockerfile instructions. They can be used in Outer
Shell, `docker build`, or any OCI builder that supports Dockerfile syntax.

## Use a build context from anywhere

A container's build context does not have to live in Outer Shell's folder. Any
folder with a Dockerfile can be one, such as a folder in a project you keep
under version control. Register it from a terminal on the server:

```sh
ID=$(uuidgen | tr A-Z a-z)
outerctl container upsert --container $ID --name Science --provider docker \
  --build-context ~/projects/science-env --outershell-owns-runtime true \
  --cpus 4 --memory-mb 8192
outerctl container rebuild --container $ID --wait
```

Outer Shell then builds, runs, and rebuilds it from that folder, the same as
a container it created. It never deletes a folder you registered.

By default a registered folder is sealed: the container cannot see it. Add
`--self-modifying` to mount it read-write at `/var/lib/outershell/project`, so
coding agents in the container can edit the Dockerfile and the files beside it.
Only do this for a folder you are comfortable letting the container change;
`outerctl` prints a warning, and Outer Shell refuses folders that contain its
own state. Containers Outer Shell creates are self-modifying, and you can turn
this off or on in the container's Runtime settings.

`outerctl container list` shows every registered container with its build
context, and `outerctl container describe --container ID` shows one
container's state. For a container that Outer Shell runs,
`outerctl container start`, `stop`, `rebuild`, and `delete` control it. `delete`
needs `--delete-data`, because it also deletes the container's volumes and
settings. `rebuild` leaves a stopped container stopped. `outerctl` never operates a container that you run yourself: use its
container runtime. `outerctl container remove` only forgets a registration. Registration commands
work only on the host; inside a container, `outerctl` cannot register or change
containers.

## Persistent storage and sharing

New containers store Dockerfile `VOLUME` paths in named Linux volumes managed by
Docker, Apple container, or WSLC. Rebuilding reuses those volumes. Deleting a
container deletes its named volumes. Existing containers with host-directory
storage continue using their existing data.

Version 3 `.outershell-container` exports contain `manifest.orwv`, `BuildContext/`
(the Dockerfile, the files beside it, and `configuration.orwv`),
and, when persistent data is included, `Volume Archives/<volume-id>.tar`.
Each inner tar preserves Linux ownership, permissions, symlinks, hard links,
and filenames. The destination restores it inside a temporary Linux container
into a new runtime volume; Windows never extracts those files onto NTFS.
A failed restore retains the archive for retry and removes the incomplete volume.
The restore helper can write only its own filesystem and the destination volume;
the archive directory is mounted read-only.

Older exports must be recreated with the current Outer Shell. Build contexts and optional
host-mounted folders are still host files and must be compatible with the
destination filesystem. Persistent-volume archives do not have that limitation.
Exports preserve files, not CPU architecture: software installed by the Dockerfile
is rebuilt for the destination, while architecture-specific binaries stored in a
persistent volume may need to be reinstalled.

## Choose a base image

New containers start from an ordinary Linux image, followed by two lines that
add and start Outer Shell's in-container tools:

```dockerfile
FROM debian:bookworm
COPY --from=outershell/support /outershell-rootfs/ /
ENTRYPOINT ["/usr/local/bin/outershell-container-init"]
```

`outershell/support` is a small local image that Outer Shell builds on each
machine from its own `outershelld`, `outerctl`, socket bridge, and container
init script, so the tools in a container always match the host. Keep the
`COPY` line right after the final `FROM`: later `RUN outerctl image ...` lines
need `outerctl`. The entrypoint must run as root, so a Dockerfile that uses `USER`
needs `USER root` at the end. The same Dockerfile works whether Outer Shell runs the
container or you do. Without the two lines, Outer Shell still runs the image, but
can't show its apps. Any Linux image works, because the tools are static
binaries that need only `/bin/sh` and standard file utilities.

Outer Shell builds that image when it builds a container. To build one yourself,
make the support image current first:

```sh
outerctl container support-image --provider docker
docker build -t science ~/projects/science
```

The provider is `docker`, `apple.container`, or `wsl.container`. The command does
nothing if the image is already current.

Dockerfiles from before this change, which start `FROM outershell/container-base:<N>`
or install `.outershell/bootstrap`, are rewritten to this form on their next
rebuild or import.

## Give container-configuration tools their instructions

Codex CLI reads `AGENTS.md`, and Claude Code reads `CLAUDE.md`, from their
working directory. Outer Shell provides matching instruction files that explain
the container boundary, identify the mounted Dockerfile as the reproducible
source of truth, and document how tools are published with `outerctl`.

Copy the files from `ContainerAgentInstructions` into the Dockerfile build
context, then include them in the image:

```dockerfile
RUN mkdir -p /work /usr/local/share/outershell
COPY AGENTS.md CLAUDE.md /work/
COPY OUTERCTL.md /usr/local/share/outershell/OUTERCTL.md
```

Use `/work` as the working directory for command-line tools that should act as
coding agents for container configuration. Both tools receive the same contract,
while `OUTERCTL.md` remains available as detailed, versionable documentation.
The instruction files direct root-capable tools to edit
`/var/lib/outershell/project/Dockerfile`, which Outer Shell mounts from the
server as the container's ordinary OCI build context.

## Install and publish Codex CLI

Install the standalone Codex CLI. The native installer does not require Node.js
or npm. Its build-time `CODEX_HOME` keeps the installed package in the image,
while the runtime `CODEX_HOME` points Codex at separately persisted state:

```dockerfile
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates curl \
    && curl -fsSL https://chatgpt.com/codex/install.sh \
        | CODEX_HOME=/opt/codex-cli \
          CODEX_NON_INTERACTIVE=1 \
          CODEX_INSTALL_DIR=/usr/local/bin sh \
    && rm -rf /var/lib/apt/lists/*

ENV CODEX_HOME=/var/lib/codex
VOLUME ["/var/lib/codex"]
```

Then publish an interactive command launcher. This is distinct from
an endpoint: the command runs only after someone copies and invokes it in a
terminal. Put any PNG, JPEG, GIF, TIFF, or BMP icon in the Dockerfile's build
context, copy it into the image, and register its absolute path. The example
asset is available at `ContainerCookbookAssets/codex-cli.png`:

```dockerfile
COPY codex-cli.png /usr/local/share/outershell/icons/codex-cli.png

RUN outerctl image add-command \
    --id codex \
    --name "Codex CLI" \
    --working-directory /work \
    --user root \
    --icon-path /usr/local/share/outershell/icons/codex-cli.png \
    -- /usr/local/bin/codex --dangerously-bypass-approvals-and-sandbox
```

Outer Shell shows **Codex CLI** among the container's terminal commands. It
opens in Terminal, or offers its command to copy when Terminal isn't installed,
and starts Codex interactively inside this container in `/work`. Codex can change anything available to its container user without
additional approval prompts. Any explicitly mounted folders are also within
that boundary and remain accessible according to their mount permissions. The
standard `VOLUME` declaration tells Outer Shell to preserve Codex's login and
settings across rebuilds without putting credentials in the image. During the
build, the native installer puts its downloaded package under `/opt/codex-cli`
and creates `/usr/local/bin/codex` as its stable launcher. At runtime,
`CODEX_HOME=/var/lib/codex` gives Codex a distinct location for mutable login,
configuration, history, and session data. Persisting that directory therefore
does not hide any part of the installed program.

## Install and publish Claude Code

Install Claude Code with Anthropic's native installer. It does not require
Node.js or npm. The installer places its root-owned launcher at
`/root/.local/bin/claude`:

```dockerfile
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates curl \
    && curl -fsSL https://claude.ai/install.sh | bash \
    && rm -rf /var/lib/apt/lists/*

ENV CLAUDE_CONFIG_DIR=/root/.claude
VOLUME ["/root/.claude"]
```

Register its terminal command separately. The example asset is available at
`ContainerCookbookAssets/claude-code.png`:

```dockerfile
COPY claude-code.png /usr/local/share/outershell/icons/claude-code.png

RUN outerctl image add-command \
    --id claude \
    --name "Claude Code" \
    --working-directory /work \
    --user root \
    --icon-path /usr/local/share/outershell/icons/claude-code.png \
    -- /root/.local/bin/claude
```

Repeat `image add-command` with another ID, working directory, user, or command
arguments when one image should expose several distinct terminal workflows.
Outer Shell gives every declared `VOLUME` stable, container-specific storage,
so Claude Code's credentials and settings survive image rebuilds as well.
`CLAUDE_CONFIG_DIR` is Claude Code's supported configuration-directory
override. It keeps credentials, account state, settings, sessions, and plugins
together under the one persisted path instead of splitting state between
`~/.claude` and `~/.claude.json`.

## Install Python

These examples target Debian and Ubuntu images. Install the distribution's
Python runtime independently from any particular Python application:

```dockerfile
RUN apt-get update \
    && apt-get install -y --no-install-recommends python3 python3-venv \
    && rm -rf /var/lib/apt/lists/*
```

Create a project environment and choose its libraries in a separate, editable
fragment. JupyterLab is one package in this environment rather than the thing
that owns Python:

```dockerfile
RUN python3 -m venv /opt/venvs/default \
    && /opt/venvs/default/bin/pip install --no-cache-dir \
        jupyterlab \
        matplotlib \
        numpy \
        pandas \
        scipy
ENV PATH="/opt/venvs/default/bin:${PATH}"
```

Add, remove, and pin packages to match the project. A published or long-lived
image should generally pin the versions that matter to its results.

## Publish JupyterLab as an Outer Shell app

Installing JupyterLab does not decide how it should appear. This separate step
publishes one app rooted at `/work`:

```dockerfile
RUN outerctl image backend upsert --backend jupyter-work --working-directory /work \
        -- /opt/venvs/default/bin/jupyter-lab \
            --allow-root \
            --no-browser \
            --ServerApp.sock=/run/user/0/jupyter-work \
            --ServerApp.sock_mode=0600 \
            --IdentityProvider.token= \
            --ServerApp.password= \
            --ServerApp.allow_remote_access=True \
            --ServerApp.root_dir=/work \
    && outerctl image endpoint upsert --backend jupyter-work --name "JupyterLab: work" \
        --url /lab --socket-path /run/user/0/jupyter-work
```

Browsers reach the socket through Outer Shell's own hostname, not
`localhost`, so JupyterLab needs `--ServerApp.allow_remote_access=True`.

`outerctl image backend upsert` writes the portable service declaration into
the image, and `outerctl image endpoint upsert` the endpoint's registration
(see [Publish another app](#publish-another-app)). Neither needs a running
daemon during the build.

Create additional JupyterLab apps by repeating the step with another ID, name,
and working directory. They can share the same Python environment.

## Install R

R is likewise independent from RStudio Server:

```dockerfile
RUN apt-get update \
    && apt-get install -y --no-install-recommends r-base \
    && rm -rf /var/lib/apt/lists/*
```

Project-specific R packages can be another ordinary layer:

```dockerfile
RUN Rscript -e \
    'install.packages(c("data.table", "ggplot2"), repos="https://cloud.r-project.org")'
```

## Install RStudio Server

This fragment selects Posit's Debian package for the target architecture. It
expects R to have been installed by the preceding fragment:

```dockerfile
RUN set -eux; \
    apt-get update; \
    apt-get install -y --no-install-recommends ca-certificates curl; \
    case "$(dpkg --print-architecture)" in \
        arm64) package_url='https://s3.amazonaws.com/rstudio-ide-build/server/jammy/arm64/rstudio-server-2026.07.0-139-arm64.deb' ;; \
        amd64) package_url='https://download2.rstudio.org/server/jammy/amd64/rstudio-server-2026.07.1-147-amd64.deb' ;; \
        *) echo 'Unsupported architecture' >&2; exit 1 ;; \
    esac; \
    curl --fail --location --retry 4 --retry-delay 2 \
        --output /tmp/rstudio-server.deb "${package_url}"; \
    apt-get install -y --no-install-recommends /tmp/rstudio-server.deb; \
    rm -f /tmp/rstudio-server.deb; \
    rm -rf /var/lib/apt/lists/*
```

## Publish RStudio Server as an Outer Shell app

RStudio Server listens on a TCP port. The backend declares the server, and the
endpoint's `--port` tells Outer Shell to serve that loopback port at the
endpoint's Unix socket once RStudio Server answers:

```dockerfile
RUN outerctl image backend upsert --backend rstudio \
        -- /usr/lib/rstudio-server/bin/rserver \
            --server-user=root \
            --server-daemonize=0 \
            --server-working-dir=/root \
            --www-address=127.0.0.1 \
            --www-port=8787 \
            --www-thread-pool-size=2 \
            --auth-none=1 \
            --auth-minimum-user-id=0 \
    && outerctl image endpoint upsert --backend rstudio --name "RStudio Server" --port 8787
```

## Publish a TCP port to this server

An endpoint's `--port` keeps an application available to Outer
Loop through its normal Unix-socket route. It does not publish that port from
the container to the server.

To also use the application in an ordinary browser, open **Edit container**, go
to **Ports**, and add one mapping per line:

```text
4000:4000
```

The first number is the port on the server and the second is the port inside
the container. Outer Shell binds the server port to `127.0.0.1`, so it is only
reachable from that server by default. The application inside the container
must listen on `0.0.0.0`, rather than `127.0.0.1`, for the runtime to forward
connections to it.

You may also include `EXPOSE 4000` in the Dockerfile to document the
application's container port. `EXPOSE` is OCI image metadata; it does not
create the server-to-container mapping by itself.

## Publish another app

Declare the application's server as a backend, and each page it serves as an
endpoint. They take the same options as `outerctl backend upsert` and
`outerctl endpoint upsert`:

```dockerfile
RUN outerctl image backend upsert --backend my-app --working-directory /srv/my-app \
        -- /srv/my-app/server --listen 127.0.0.1:4000 \
    && outerctl image endpoint upsert --backend my-app --name "My App" --port 4000 \
    && outerctl image endpoint upsert --backend my-app --endpoint-id my-app:admin \
        --name "My App admin" --url /admin --port 4000
```

The first endpoint's ID defaults to `my-app:main`; give each further endpoint
its own `--endpoint-id`. For an application that listens on a Unix socket,
give the endpoint `--socket-path` instead of `--port`.

Use a distinct backend ID for each independently launchable app. IDs contain
letters, digits, periods, underscores, and hyphens.

## Add a non-root user

```dockerfile
USER root
RUN useradd --create-home --user-group --shell /bin/bash scientist
ENV HOME=/home/scientist USER=scientist LOGNAME=scientist
USER scientist
WORKDIR /home/scientist
```

Switch back to `USER root` before instructions that require administrative
access. The final `USER` instruction determines the default account used by the
container command unless the runtime overrides it.

## Mount working data

Mounts are container runtime configuration and do not belong in a Dockerfile:

```sh
docker run --mount \
  type=bind,source=/Users/me/data,target=/data,readonly \
  my-science-image
```

Outer Shell stores the equivalent mapping in its own registry, outside the
Dockerfile's build context, and reconnects it when creating the container.
Because it is not in `/var/lib/outershell/project`, tools inside the container
cannot change their own mounts. Set them in the UI, or on the server:

```sh
outerctl container upsert --container ID --mount ~/data:/data:ro \
  --publish 8080:80 --env API_TOKEN
outerctl container rebuild --container ID --wait
```

Each kind of option replaces that whole list. `--env NAME` without a value copies
the variable from your shell, which keeps secrets out of its history.
Published ports listen only on the server's `127.0.0.1`.

Moving the project to another server requires choosing the corresponding folder
on that server.

## Runtime setup and readiness

Outer Shell reports runtime states as `unsupported`, `notInstalled`, `stopped`,
`ready`, or `failed`. Open New container to see setup guidance for the server
hosting Outer Shell. Check again refreshes detection after installing or starting
a runtime, without restarting Outer Shell. Installing a runtime remains an
explicit user action; setup links open the vendor documentation.

On macOS, Docker uses the server user's Docker context and configuration,
including explicit Docker environment variables. Outer Shell does not require
`/var/run/docker.sock` or replace the user's Docker configuration. Apple container
requires Apple Silicon and macOS 26 or later. A stopped Apple runtime can start
when creating a container; this permits its initial kernel download and bounds
startup to 60 seconds. Readiness probes time out after three seconds and the
macOS provider caches them for 15 seconds; Check again bypasses that cache.

On Linux, Outer Shell requires rootless Docker. It checks the endpoint selected
by `OUTER_SHELL_DOCKER_HOST`, or the user runtime directory's `docker.sock`, and
verifies that the responding engine reports rootless mode. An inherited
`DOCKER_CONTEXT` does not override that endpoint. The installer can start an
existing user service or invoke an installed rootless setup tool; it does not
install Docker or its system prerequisites.

Focused tests (no real container engine required):

```sh
sh Scripts/test_container_core.sh
sh Scripts/test_linux_containers.sh
node Scripts/test_web_runtime_readiness.cjs .
```

With this Mac's real runtimes (Docker, and Apple container when named):

```sh
sh Scripts/test_macos_containers.sh docker apple.container
```
