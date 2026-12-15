# Outer Shell Portable Services

`outershelld` can supervise services directly on Unix hosts where neither launchd nor an operational systemd instance is available. Current release packaging enables this for containers and minimal Linux distributions. The service format and supervisor avoid Linux service-manager APIs so the same model can be used by future native FreeBSD and OpenBSD packages.

The installer selects a manager as follows:

1. macOS uses launchd.
2. Other hosts use systemd when `systemctl` exists, `/run/systemd/system` exists, and `systemctl show-environment` succeeds in the selected user or system scope.
3. Otherwise the installer starts `outershelld` with its internal service manager.

Set `OUTERSHELL_SERVICE_MANAGER=systemd` or `OUTERSHELL_SERVICE_MANAGER=internal` to override automatic selection. A forced but non-operational systemd selection is an install error.

## File Format

Each service is one UTF-8 text file named `<service-id>.outerservice`. The service identifier is the filename without the suffix and may contain ASCII letters, digits, `.`, `_`, and `-`.

The format is deliberately stricter than a general INI parser:

- Sections and keys are case-sensitive.
- Blank lines and whole-line comments beginning with `#` or `;` are ignored.
- A setting is `Key=Value`, split at the first `=`. Surrounding whitespace is removed.
- There are no quoted strings, escapes, inline comments, substitutions, or includes.
- Unknown keys, unknown sections, invalid values, and repeated scalar keys are errors.
- `Argument`, `Environment`, and `PassEnvironment` are ordered list keys and may repeat.
- Paths must be absolute. An argument occupies exactly one `argv` element; use an explicit `/bin/sh` executable when shell evaluation is wanted.

Example:

```ini
[Service]
Format=1
Name=Example HTTP service
Executable=/opt/example/bin/server
Argument=--listen-fd
Argument=3
WorkingDirectory=/opt/example
Environment=EXAMPLE_MODE=production
PassEnvironment=TZ
EnvironmentPolicy=clean
Start=socket
Restart=on-failure
RestartDelayMilliseconds=1000
StopTimeoutMilliseconds=10000
LogPath=/var/log/example.log
Essential=false

[Socket.http]
Type=unix
Path=/run/example.sock
Mode=0600
Backlog=64
```

`[Service]` keys:

| Key | Meaning | Default |
| --- | --- | --- |
| `Format` | Required format version; currently `1` | required |
| `Name` | Human-readable name | service identifier |
| `Executable` | Absolute executable path | required |
| `Argument` | One argument, in declaration order | none |
| `WorkingDirectory` | Absolute child working directory | unchanged |
| `Environment` | One `NAME=value` child environment entry | none |
| `PassEnvironment` | Copy one named variable from `outershelld` | none |
| `EnvironmentPolicy` | `clean` (only `PATH`, `PassEnvironment`, and `Environment`), or `inherit` (`outershelld`'s environment, with `Environment` entries in place of inherited ones of the same name) | `clean` |
| `Start` | `manual`, `eager`, or `socket` | `manual` |
| `Restart` | `never`, `on-failure`, or `always` | `on-failure` |
| `RestartDelayMilliseconds` | Delay before restart, at most one hour | `1000` |
| `StopTimeoutMilliseconds` | SIGTERM grace period before SIGKILL | `10000` |
| `LogPath` | Absolute combined stdout/stderr append log | inherited |
| `Essential` | Shut down the internal manager if this service exits permanently | `false` |
| `NeedsAddress` | Don't start until the service's app address is known | `false` |
| `TcpPort` | The server listens on `127.0.0.1:TcpPort`; requires `ForwardSocket` | none |
| `ForwardSocket` | Absolute Unix socket path at which `outershelld` serves the server's `TcpPort` or `ReadySocket`, mode `0600`; requires one of them | none |
| `ReadySocket` | The server's own Unix socket, checked for readiness | none |
| `Ready` | `http` or `connect` | `http` |

A service with `TcpPort` or `ReadySocket` counts as running only once its server
is ready. With `Ready=http` (the default), `outershelld` sends `GET /` with
`Connection: close` every quarter second while the server runs, and the server is
ready when it answers with an HTTP status line, whatever the status. With
`Ready=connect`, it is ready once it accepts a connection. Until then the service
reports `starting`.

`ForwardSocket` listens for as long as the service is loaded, whether or not its
server runs. A connection to it starts a stopped server, with any `Start` mode,
after the restart delay if the last start failed. The connection waits until the
server is ready, for at most two minutes, and is then joined to a new connection
to the server's `TcpPort` or `ReadySocket`. When the server exits or stops,
`outershelld` closes the connections it joined, and the next connection starts
the server again. So a server may exit cleanly when it has been idle for a while,
and its socket keeps working. `ForwardSocket` and `ReadySocket` must be different
paths. A service with a `ForwardSocket` reports `available` while it is stopped.

Every service also receives `OUTERSHELLD_API_SOCKET` and, when its backend has
app endpoints on Unix sockets, the browser addresses Outer Loop uses for them:

- `OUTERSHELL_APP_ORIGINS`: the origins of all the backend's Unix-socket
  endpoints, separated by spaces, such as
  `http://f5yhe2lw….unix.outerssh.localhost`.
- `OUTERSHELL_APP_ORIGIN`: the same origin, set only when there is exactly one.

Apps that check the `Origin` or `Host` header can trust these. Inside a
container, an endpoint's address is assigned by the Outer Shell that displays it,
with `outerctl app upsert --external-socket-path`: a host-side socket, a Windows
pipe, or `tcp://127.0.0.1:PORT` for a published port. Until then the endpoint has
no origin, and neither variable is set if none of them do. The values are fixed
when the service starts; an endpoint registered later appears after the service
restarts.

A service with `NeedsAddress=true` isn't started until all its Unix-socket
endpoints have an address, and is restarted if an address changes. An `Environment` line with the same name replaces
the computed value. TCP and named-pipe endpoints are not included.

A socket section is named `[Socket.<descriptor-name>]`. Unix sockets use `Type=unix` and an absolute `Path`. IPv4 TCP sockets use `Type=tcp`, `Address` (default `127.0.0.1`), and `Port`. `Mode` applies to Unix sockets; `Backlog` defaults to 64.

## Activation and Lifecycle

The manager binds activation sockets before starting children. A `Start=socket` service remains dormant until a listener becomes readable, so the pending connection stays queued while the child launches.

Children receive activation descriptors starting at file descriptor 3 and the systemd-compatible variables `LISTEN_PID`, `LISTEN_FDS`, and `LISTEN_FDNAMES`. `LISTEN_FDNAMES` follows socket-section declaration order. Each child runs in its own process group; stop sends SIGTERM to that group and SIGKILL after the configured timeout. `outershelld` reaps children and applies the configured restart policy.

Bundled-app installation updates one definition at a time. A new app becomes available immediately; replacing or uninstalling an existing app stops only that app. Other managed children, including the Outer Shell frontend serving the install request, continue running.

Register portable services with:

```sh
outerctl backend upsert \
  --backend org.example.Service \
  --service-file /absolute/path/org.example.Service.outerservice \
  --outershell-owns true
```

When authoring a container image, `outerctl image backend upsert … -- COMMAND`
writes the service file at
`/var/lib/outershell/services/BACKEND.outerservice` and records the
registrations above, without contacting a running `outershelld`.
`outerctl image endpoint upsert` records the backend's endpoints:

```dockerfile
RUN outerctl image backend upsert --backend example \
        -- /opt/example/bin/server --port 8000 \
    && outerctl image endpoint upsert --backend example --name "Example" --port 8000
```

The records are kept in `/etc/outershell/registrations.d/BACKEND.outerregistration`,
one `[Command]` section per command with one `Argument=` line per argument.
`outerctl image apply`, which the container runs when it starts, sends them to
`outershelld`: the backends, then their endpoints and logs, then their
services.

The service file has `EnvironmentPolicy=inherit`, so the server starts with the
container's environment, which includes every `ENV` of the image. Outer Shell's
variables (`HOME`, `USER`, `LOGNAME`, `XDG_RUNTIME_DIR`,
`OUTERSHELLD_API_SOCKET`) replace inherited ones of the same name. Images built
before this have `EnvironmentPolicy=clean`, and keep it until they are rebuilt.

An endpoint's `--port PORT` adds `TcpPort` and `ForwardSocket` to the
backend's service file, and an endpoint's `--socket-path PATH` adds
`ReadySocket=PATH` and `ForwardSocket`. Either way, `ForwardSocket` is
`/run/user/0/outershell/BACKEND`, and the endpoint is recorded with that
`--socket-path`. The backend's `--ready connect` writes `Ready=connect`.

The internal manager is intentionally not used on a working launchd/systemd host. The same registry remains compatible across all three managers.

Image apps default to `Start=manual`: they are registered at container boot, and their endpoints' sockets start them on the first connection. Use `--start eager` with `outerctl image backend upsert` for an app that should start with the container. Rebuild existing images to regenerate their service definitions.
