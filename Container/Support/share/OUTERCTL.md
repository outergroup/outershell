# Publishing container tools with `outerctl`

`outerctl image` records declarations in a container image. You run these
commands in Dockerfile `RUN` lines. They don't need a running `outershelld`,
they don't register anything with one, and they don't start anything during the
build. When the container starts, Outer Shell's service manager in the container
reads the declarations and publishes them to the server's Outer Shell.

## Publish an endpoint

An endpoint belongs to a backend: the server that provides it. In a Dockerfile,
you declare them with the same commands and options you'd use to register them
with a running Outer Shell, with `image` in front:

```dockerfile
RUN outerctl image backend upsert --backend my-app \
        -- /usr/local/bin/python3 -m http.server 8000 --bind 127.0.0.1 --directory /srv \
    && outerctl image endpoint upsert --backend my-app --name "My App" --port 8000
```

`outerctl image backend upsert` takes the options of `outerctl backend upsert`
(`--backend ID`, and optionally `--name NAME`). After `--` comes the command
that runs the backend's server. These options describe that server, and go
before `--`:

- `--working-directory PATH`: where the server starts. Defaults to `/root`.
- `--start manual|eager`: with `manual`, the default, the server starts on
  the first connection to one of its endpoints, whether the user opens it in
  Outer Shell or follows a link to it. Use `eager` for a service that should
  run whenever the container does, such as one that works in the background.
  Either way, it's restarted if it fails. A server that exits cleanly stays
  stopped until the next connection.
- `--ready http|connect`: see below.
- `--needs-address`: see below.

The server starts with the image's environment, the same as the container's own
command would: every `ENV` in the Dockerfile applies, even ones after the
declaration. Outer Shell also sets `HOME=/root`, `USER=root`, `LOGNAME=root`,
`XDG_RUNTIME_DIR=/run/user/0`, `OUTERSHELL_HOME=/var/lib/outershell`, and
`OUTERSHELLD_API_SOCKET`. The server's output becomes the backend's log.
Backend IDs are 1–90 letters, digits, periods, underscores, or hyphens.

`outerctl image endpoint upsert` takes the options of `outerctl endpoint
upsert`: `--backend ID`, `--name NAME`, `--url PATH`, `--icon-path PATH`,
`--endpoint-id ID`, and one of these, which says how to reach the endpoint:

- `--port PORT`: the backend's server listens on `127.0.0.1:PORT`. A backend's
  server has one port, and several endpoints can use it with different
  `--url`s.
- `--socket-path PATH`: the server listens on this Unix socket itself.

Either way, the endpoint's address is a Unix socket that Outer Shell serves,
`/run/user/0/outershell/BACKEND`, from the time the container starts. A
connection to it starts the server if it isn't running, waits until it's
ready, and then reaches the server's port or socket. So the image needs nothing
else, and a link to the endpoint works even when its server isn't running, or
when the container is stopped: a connection starts the container too.
Don't have the server listen on that path itself.

Declare the backend before its endpoints. `--endpoint-id` defaults to
`BACKEND:main`. Give each further endpoint of a backend its own `--endpoint-id`,
since declaring an endpoint with the same ID replaces it. `--name` defaults to
the backend's name, so give one of them a name.

`outerctl image log add --backend ID --path PATH` adds another log file to a
backend.

An endpoint with `--port`, or one with `--socket-path` declared after its
backend's server, opens once the server answers an HTTP request, with any
status. Some development servers accept connections before they can answer, and
Outer Shell waits until they do. For a server that doesn't speak HTTP, use
`--ready connect`, and it's ready as soon as it accepts a connection.

Declaring a backend, an endpoint, or a log again replaces it. The declarations
are kept in `/etc/outershell/registrations.d`, and Outer Shell registers them
each time the container starts, so they're part of the image and survive
rebuilds.

Here's an example for a server that listens on a Unix socket:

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
proxy would. So the app sees a `Host` header like
`<encoded-path>.unix.outerssh.localhost`, not `localhost`. Most servers accept
any host name, but some accept only `localhost` and reject everything else with
`403 Forbidden`. JupyterLab is one of them, which is why the example passes
`--ServerApp.allow_remote_access=True`. That's safe only because the server can
be reached just through the container's Unix socket or loopback address. Don't
use it for a server on a published TCP port, especially with its token turned
off.

Apps that check the browser's `Origin` need the exact address. Outer Shell gives
it to the app in `OUTERSHELL_APP_ORIGIN`, for example
`http://f5yhe2lw….unix.outerssh.localhost`. The address is specific to the
server and the container, so read it when the app starts, rather than writing
it into the Dockerfile. The Outer Shell that displays the container assigns it,
so an app that starts with the container (`--start eager`) can start before it
has one. Add `--needs-address` to an app that can't work without it: the app
waits for its address, and restarts if the address changes. A start script can
pass the address to the app's allowed-origins setting before starting the app:

```dockerfile
RUN printf '%s\n' '#!/bin/sh' 'set -eu' \
        'example-app config set allowed-origins "$OUTERSHELL_APP_ORIGIN"' \
        'exec example-app serve --port 8000' \
        > /usr/local/bin/example-app-start \
    && chmod 0755 /usr/local/bin/example-app-start
```

When one app serves several endpoints, `OUTERSHELL_APP_ORIGINS` lists all their
addresses, separated by spaces. `OUTERSHELL_APP_ORIGIN` is set only when there's
exactly one.

## Publish an endpoint in the running container

A declaration in the Dockerfile takes effect at the next rebuild. To publish
the same endpoint right away, run the same `outerctl image` commands in the
running container, then register what they recorded:

```sh
outerctl image apply
```

The endpoint then shows up in Outer Shell and starts like one declared in the
image. `outerctl image add-command` works in the running container too, with no
extra step.

## Publish a command line tool

```dockerfile
RUN outerctl image add-command \
    --id ID \
    --name "Display Name" \
    [--working-directory /absolute/path] \
    [--user USER] \
    [--icon-path /absolute/path/icon.png] \
    -- /absolute/path/to/executable [ARGUMENTS...]
```

Outer Shell lists the command under the container's **Terminal commands**.
Choosing it opens the tool inside this container, either in Terminal or with a
command you can copy. The working directory defaults to `/root`, and the user to
`root`.

For example:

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

- Command IDs are 1–48 letters, digits, periods, underscores, or hyphens.
- Executables, working directories, and icon paths are absolute paths inside
  the image.
- A command's icon file has to exist already when `outerctl image add-command`
  runs. Common bitmap formats work; keep icon files to 512 KB or less.
- Give each launcher its own stable ID.
- Put declarations in the Dockerfile. Running them only in the running container
  isn't reproducible, and doesn't replace a rebuild.
- `outerctl image list-commands` prints the image's command declarations, for
  scripts to read.

When `outerctl` rejects a declaration, it prints its usage. If the installed
`outerctl` disagrees with this file, trust `outerctl`.
