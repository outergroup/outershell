# Publishing container tools with `outerctl`

`outerctl image` records portable declarations in an OCI image. These commands
are intended for Dockerfile `RUN` instructions: they do not need a running
`outershelld`, they never register anything with one, and they do not start
software during the image build. When the
container starts, Outer Shell's internal service manager reads the declarations
and publishes them to the server-level Outer Shell.

## Publish an endpoint

An endpoint belongs to a backend: the server that provides it. In a
Dockerfile, declare them with the same commands and options that register them
with a running Outer Shell, preceded by `image`:

```dockerfile
RUN outerctl image backend upsert --backend my-app \
        -- /usr/local/bin/python3 -m http.server 8000 --bind 127.0.0.1 --directory /srv \
    && outerctl image endpoint upsert --backend my-app --name "My App" --port 8000
```

`outerctl image backend upsert` takes the options of `outerctl backend upsert`
(`--backend ID`, and optionally `--name NAME`), and after `--`, the command of
the server that provides the backend's endpoints. These options describe that
server, and go before `--`:

- `--working-directory PATH`: where the server starts (default: `/root`).
- `--start manual|eager`: by default (`manual`), the server starts the first
  time the user opens one of its endpoints after the container starts. Use
  `eager` for a service that should run whenever the container runs, such as
  one that does work in the background. Either way, it is restarted after
  failure.
- `--ready http|connect`: see below.
- `--needs-address`: see below.

The server starts with the image's environment, as the container's own command
would: every `ENV` in the Dockerfile applies, including those after the
declaration. Outer Shell sets `HOME=/root`, `USER=root`, `LOGNAME=root`,
`XDG_RUNTIME_DIR=/run/user/0`, `OUTERSHELL_HOME=/var/lib/outershell`, and
`OUTERSHELLD_API_SOCKET` on top. The server's
output is kept as the backend's log. Backend IDs contain 1–90
letters, digits, periods, underscores, or hyphens.

`outerctl image endpoint upsert` takes the options of `outerctl endpoint
upsert`: `--backend ID`, `--name NAME`, `--url PATH`, `--icon-path PATH`,
`--endpoint-id ID`, and how the endpoint is reached:

- `--port PORT`: the backend's server listens on `127.0.0.1:PORT`. Outer Shell
  serves that port at the endpoint's Unix socket, `/run/user/0/BACKEND`. The
  image needs nothing else. A backend's server provides one port; several
  endpoints can use it, with different `--url`s.
- `--socket-path PATH`: the server listens on this Unix socket itself.

Declare the backend before its endpoints. `--endpoint-id` defaults to `BACKEND:main`. Give each further endpoint of a
backend its own `--endpoint-id`: declaring an endpoint with the same ID again
replaces it. `--name` defaults to the backend's name, so give one of them a name.

`outerctl image log add --backend ID --path PATH` adds another log file to a
backend.

An endpoint with `--port`, or with `--socket-path` declared after its
backend's server, becomes reachable once the server answers an HTTP request,
with any status. A server that accepts connections before it can answer, as some
development servers do, is not opened until it answers. For a server that
doesn't speak HTTP, use `--ready connect`: it is ready once it accepts a
connection.

Declaring a backend, an endpoint, or a log again replaces it. The declarations
are kept in `/etc/outershell/registrations.d`; Outer Shell registers them each
time the container starts, so they are part of the image and survive rebuilds.

Example, for a server that listens on a Unix socket:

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

### Host names and addresses

Outer Loop passes the browser's host name through to the app, the way a reverse
proxy would. The app sees a `Host` header like
`<encoded-path>.unix.outerssh.localhost`, not `localhost`. Most servers accept
any host name, but some only accept `localhost` and reject everything else with
`403 Forbidden`. JupyterLab is one of them, so the example passes
`--ServerApp.allow_remote_access=True`. This is safe only because the server is
reachable just through the container's Unix socket or its loopback address. Don't
use it for a server on a published TCP port, especially with the token disabled.

Apps that check the browser's `Origin` instead need the exact address. Outer
Shell gives it to the app in `OUTERSHELL_APP_ORIGIN`, for example
`http://f5yhe2lw….unix.outerssh.localhost`. The address is specific to the
server and the container, so read it at startup rather than writing it into the
Dockerfile. It's assigned by the Outer Shell that displays the container, so an
app that starts with the container (`--start eager`) may start before it has one.
Add `--needs-address` to an app that can't work without it: the app then waits for
its address, and is restarted if the address changes. A start script can pass it to the app's allowed-origins setting
before starting the app:

```dockerfile
RUN printf '%s\n' '#!/bin/sh' 'set -eu' \
        'example-app config set allowed-origins "$OUTERSHELL_APP_ORIGIN"' \
        'exec example-app serve --port 8000' \
        > /usr/local/bin/example-app-start \
    && chmod 0755 /usr/local/bin/example-app-start
```

`OUTERSHELL_APP_ORIGINS` lists every address when one app serves several
endpoints; `OUTERSHELL_APP_ORIGIN` is set only when there is exactly one.

## Publish an endpoint in the running container

A declaration in the Dockerfile takes effect at the next rebuild. To publish
the same endpoint right away, run the identical `outerctl image` commands in
the running container, then register what they recorded:

```sh
outerctl image apply
```

The endpoint then appears in Outer Shell and starts like an endpoint declared in
the image. Running `outerctl image add-command` in the running container publishes
a command-line tool the same way, without a separate step.

## Publish a command-line tool

```dockerfile
RUN outerctl image add-command \
    --id ID \
    --name "Display Name" \
    [--working-directory /absolute/path] \
    [--user USER] \
    [--icon-path /absolute/path/icon.png] \
    -- /absolute/path/to/executable [ARGUMENTS...]
```

Outer Shell displays the declaration under the container's **Terminal
commands**. Selecting it opens the tool interactively inside this container,
either in Terminal or through a command you can copy.
The working directory defaults to `/root`, and the user defaults to `root`.

Example:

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

## Rules and inspection

- Command IDs contain 1–48 letters, digits, periods, underscores, or hyphens.
- Executables, working directories, and icon paths are absolute paths inside
  the image.
- A command's icon file must already exist when `outerctl image add-command`
  runs. Common bitmap formats are supported; keep icon files at or below
  512 KB.
- Use a different stable ID for each distinct launcher.
- Add declarations to the Dockerfile. Running them only in a live container is
  not a reproducible configuration and does not replace an Outer Shell rebuild.
- `outerctl image list-commands` prints the command declarations in the current
  image for machine consumption.

The installed `outerctl` prints its usage synopsis when an invalid declaration
is rejected. Treat that binary as authoritative if it differs from this file.
