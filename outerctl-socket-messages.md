# outerctl And Socket Messages

`outerctl` is the command-line client for the `outershelld` command socket API.
Each `outerctl <resource> <action>` command maps to one dedicated structured
binary request message. Tools can call the same socket messages directly when a
command-line process would be unnecessary overhead.

For backend upserts, flags bit `0x04` means the service-manager path is a portable `.outerservice` file. `outerctl backend upsert --service-file PATH` sets this bit. Without it, the path retains the platform-specific launchd/systemd interpretation. See [outerservice.md](outerservice.md).

The socket API is intended for fast local control. A client sends a
length-prefixed frame to the `outershelld` API socket, and `outershelld` returns
a structured binary response. `outerctl` is only a convenient CLI wrapper
around those same messages.

## Socket Basics

The socket path is selected in this order:

```text
OUTERSHELLD_API_SOCKET
DARWIN_USER_TEMP_DIR/outershelld-api, TMPDIR/outershelld-api, or /tmp/outershelld-api-<uid> for a user on macOS
/var/run/outershelld-api for root on macOS
XDG_RUNTIME_DIR/outershelld-api or /run/user/<uid>/outershelld-api on Linux
/run/outershelld-api for root on Linux
```

Every frame starts with a little-endian length prefix:

```text
bytes 0..3:    UInt32 message length, L
bytes 4..<4+L: message bytes
```

Every message begins with:

```text
bytes 0..1: UInt16 messageType
```

Request message types are allocated contiguously from `10` through `36`.
Dedicated responses are allocated contiguously from `100` through `109`.

Strings are encoded as offset-based references into the same message:

```text
StringRef32:
bytes 0..3: UInt32 offset to UTF-8 bytes
bytes 4..7: UInt32 UTF-8 byte length
```

Offsets are relative to byte 0 of the message, not the frame. Empty optional
strings are encoded as a zero-length `StringRef32`.

Opaque data uses the same layout as `StringRef32`, but the referenced bytes
have no text encoding:

```text
DataRef32:
bytes 0..3: UInt32 offset to raw bytes
bytes 4..7: UInt32 byte length
```

Lists of strings use a compact offset to a list payload in the variable region:

```text
StringListRef32:
bytes 0..3: UInt32 offset to first StringRef32 entry, or 0 when item count is 0
bytes 4..7: UInt32 item count

List payload:
bytes 0..: item count consecutive StringRef32 entries
```

The nested `StringRef32` entries use the same offset rule as every other
reference: offsets are relative to byte 0 of the full message.

Command request messages do not include a registry path. The `outershelld`
instance that receives the request chooses its configured registry. Connect to
the user daemon to mutate the user registry, or connect to the root daemon to
mutate the system registry.

Mutating command requests return:

```text
commandResponse, messageType = 100
bytes 2..5:    UInt32 process-style exit status
bytes 6..13:   StringRef32 stdout bytes
bytes 14..21:  StringRef32 stderr bytes
```

Mutating commands usually return an empty `stdout` on success and diagnostics
in `stderr` on failure.

List requests return dedicated binary list response messages. `outerctl`
converts those responses into TSV for command-line output; socket clients
should consume the binary rows directly.

All list response messages start with:

```text
bytes 2..5:    UInt32 status, 0 for success
bytes 6..13:   StringRef32 error message
bytes 14..17:  UInt32 row count
bytes 18..21:  UInt32 row size in bytes
bytes 22..:    row count consecutive rows of row size bytes, followed by referenced string data
```

## Backend Commands

Backends are service records. They hold the stable service id, display name, and
the service-manager registration used by Outer Shell.

### `outerctl backend upsert`

```bash
outerctl backend upsert \
  --backend <service-id> \
  [--name <display-name>] \
  [--systemd-unit <unit>] \
  [--launchd-plist <plist-path>] \
  [--windows-task <task-path>] \
  [--outershell-owns true]
```

Creates or updates a backend service record. This is the root record that app,
log, opener, and content-type rows refer to by service id. Platform
service-manager metadata is stored on this backend row.

`--name` is optional. Set it for a backend that has, or may someday have,
multiple endpoints. Without it, the stored name is empty, and Outer Shell refers
to the backend by its endpoints' names. Each upsert replaces the whole row, so
omitting `--name` clears an earlier name.

Socket message: `backendUpsertRequest` (`messageType = 10`)

```text
bytes 2..3:    UInt16 flags
bytes 4..11:   StringRef32 backend service id
bytes 12..19:  StringRef32 display name, optional
bytes 20..27:  StringRef32 platform service-manager entry
```

Response: `commandResponse` (`messageType = 100`).

Flags:

```text
0x01 owns platform service-manager entry
0x04 entry is a portable .outerservice file
0x08 entry is a Windows Task Scheduler task path
```

The platform service-manager entry is a systemd unit name on Linux, a launchd
plist path on macOS, and a full Task Scheduler path such as `\Folder\MyApp` on
Windows. `outerctl` accepts `--systemd-unit`, `--launchd-plist`, and
`--windows-task` as command-line spellings, and they encode into the same field.
Use only the spelling that matches the platform. Windows accepts an entry only
with flag `0x08`, and other platforms reject that flag.

### `outerctl backend remove`

```bash
outerctl backend remove --backend <service-id>
```

Removes one backend service record.

Socket message: `backendRemoveRequest` (`messageType = 11`)

```text
bytes 2..9: StringRef32 backend service id
```

Response: `commandResponse` (`messageType = 100`).

Removing a backend also removes the app, log, opener, and content-type rows
owned by that backend, plus the platform service-manager metadata stored on the
backend row.

### `outerctl backend list`

```bash
outerctl backend list [--backend <service-id>]
```

Lists registered backend records. If `--backend` is present, the response
contains only the record whose service id exactly matches that value; if it is
empty, all backend records are returned.

Socket message: `backendListRequest` (`messageType = 12`)

```text
bytes 2..9: StringRef32 backend service id, empty for all backends
```

Response message: `backendListResponse` (`messageType = 101`)

This response uses the common list response header above. Its `row count`
field tells you how many backend rows follow at byte 22. Use the header's
`row size` field as the stride between rows; the current row size is 36 bytes.

```text
Backend row, 36 bytes:
bytes 0..3:    UInt32 flags
bytes 4..11:   StringRef32 service id
bytes 12..19:  StringRef32 display name
bytes 20..27:  StringRef32 systemd unit name or Windows task path
bytes 28..35:  StringRef32 launchd plist path
```

Flags:

```text
0x01 owns platform service-manager entry
```

`outerctl` prints these rows as TSV columns `service_id`, `display_name`,
`unit_name`, `unit_path`, and `owns_unit`.

## Endpoint Commands

> **Deprecated:** `outerctl app` is the former name of `outerctl endpoint`, and
> `--frontend-id` is the former name of `--endpoint-id`. Both still work.
> `outerctl app` prints a deprecation note when stderr is a terminal. The socket
> messages and TSV columns keep their original names.

Endpoint rows are user-facing entry points for a backend. Each one has either a TCP
endpoint, a Unix socket endpoint, or no endpoint yet. The endpoint scheme and
URL path are stored separately from the endpoint-specific payload.

### `outerctl endpoint upsert`

```bash
outerctl endpoint upsert \
  --backend <service-id> \
  --name <display-name> \
  [--endpoint-id <id>] \
  [--scheme http|https] \
  [--host <host>] \
  [--path <url-path>] \
  [--url <legacy-url-or-path>] \
  [--icon-path <path>] \
  [--port <port> | --socket-path <socket-path>]
```

Creates or updates a user-facing entry point for a backend. The entry can
target a TCP host and port or a Unix socket. `--path` is the URL path opened
inside the endpoint; `--url` is accepted as command-line convenience and is
parsed into scheme, host, port, and path before the socket request is sent.

Registering a Unix socket or named pipe adds it to OuterSSH's allowlist. The
entries Outer Shell added are recorded in the registry resource
`outershell.allowlist-entries` and removed once no endpoint uses the path.
Entries that were already there are never removed.

Container hosts can publish the host-side endpoint without changing the app's
name, icon, local socket, or other metadata:

```bash
outerctl endpoint upsert --backend <service-id> --endpoint-id <id> \
  --external-socket-path <host-unix-socket-or-windows-named-pipe>
```

This requires an existing frontend belonging to that backend. File-opener
responses use the external endpoint while the service continues listening on
its original container socket.

Socket message: `appUpsertRequest` (`messageType = 13`)

```text
bytes 2..3:    UInt16 endpoint kind
bytes 4..5:    UInt16 scheme
bytes 6..7:    UInt16 endpoint flags, currently 0
bytes 8..9:    UInt16 TCP port, 0 when not a TCP endpoint
bytes 10..17:  StringRef32 backend service id
bytes 18..25:  StringRef32 frontend id
bytes 26..33:  StringRef32 display name
bytes 34..41:  StringRef32 URL path
bytes 42..49:  StringRef32 TCP host
bytes 50..57:  StringRef32 Unix socket path
bytes 58..65:  StringRef32 icon path
bytes 66..73:  reserved (zero)
bytes 74..81:  StringRef32 external Unix socket path
```

Response: `commandResponse` (`messageType = 100`).

Endpoint kinds are `0` none, `1` TCP, and `2` Unix socket. Schemes are `0`
default, `1` HTTP, and `2` HTTPS. Set either TCP fields or Unix socket path,
not both. If `frontend id` is empty, `outershelld` derives the main app id from
the backend id.

### `outerctl endpoint remove`

```bash
outerctl endpoint remove \
  --backend <service-id> \
  [--endpoint-id <id>] \
  [--port <port> | --socket-path <socket-path>]
```

Removes one endpoint for a backend. The command identifies the entry by
frontend id when provided, otherwise by socket path or port.

Socket message: `appRemoveRequest` (`messageType = 14`)

```text
bytes 2..5:    UInt32 port
bytes 6..13:   StringRef32 backend service id
bytes 14..21:  StringRef32 frontend id
bytes 22..29:  StringRef32 socket path
```

Response: `commandResponse` (`messageType = 100`).

### `outerctl endpoint list`

```bash
outerctl endpoint list [--backend <service-id>]
```

Lists endpoints. If `--backend` is present, the response contains only
endpoints whose backend service id exactly matches that value.

Socket message: `appListRequest` (`messageType = 15`)

```text
bytes 2..9: StringRef32 backend service id, empty for all app rows
```

Response message: `appListResponse` (`messageType = 102`)

This response uses the common list response header above. Its `row count`
field tells you how many app rows follow at byte 22. Use the header's
`row size` field as the stride between rows; the current row size is 88 bytes.

```text
App row, 88 bytes:
bytes 0..1:    UInt16 endpoint kind
bytes 2..3:    UInt16 scheme
bytes 4..5:    UInt16 endpoint flags, currently 0
bytes 6..7:    UInt16 TCP port, 0 when not a TCP endpoint
bytes 8..15:   StringRef32 frontend id
bytes 16..23:  StringRef32 backend service id
bytes 24..31:  StringRef32 display name
bytes 32..39:  StringRef32 TCP host
bytes 40..47:  StringRef32 Unix socket path
bytes 48..55:  StringRef32 external Unix socket path
bytes 56..63:  StringRef32 URL path
bytes 64..71:  StringRef32 derived URL
bytes 72..79:  StringRef32 icon path
bytes 80..87:  reserved (zero)
```

`outerctl` prints these rows as TSV columns `frontend_id`, `service_id`,
`display_name`, `endpoint_kind`, `scheme`, `host`, `port`, `socket_path`,
`external_socket_path`, `path`, `url`, and `icon_path`. The `url` column is
derived from the structured endpoint fields for compatibility and display.

## Log Commands

Log rows tell Outer Shell which files belong to a backend.

### `outerctl log add`

```bash
outerctl log add --backend <service-id> --path <log-path>
```

Registers a log file path as belonging to a backend.

Socket message: `logAddRequest` (`messageType = 16`)

```text
bytes 2..9:    StringRef32 backend service id
bytes 10..17:  StringRef32 log path
```

Response: `commandResponse` (`messageType = 100`).

Windows accepts only absolute paths that start with a drive letter.

### `outerctl log remove`

```bash
outerctl log remove --backend <service-id> --path <log-path>
```

Removes one registered log path for a backend.

Socket message: `logRemoveRequest` (`messageType = 17`)

```text
bytes 2..9:    StringRef32 backend service id
bytes 10..17:  StringRef32 log path
```

Response: `commandResponse` (`messageType = 100`).

### `outerctl log list`

```bash
outerctl log list [--backend <service-id>]
```

Lists registered log paths. If `--backend` is present, the response contains
only log rows whose backend service id exactly matches that value.

Socket message: `logListRequest` (`messageType = 18`)

```text
bytes 2..9: StringRef32 backend service id, empty for all log rows
```

Response message: `logListResponse` (`messageType = 103`)

This response uses the common list response header above. Its `row count`
field tells you how many log rows follow at byte 22. Use the header's
`row size` field as the stride between rows; the current row size is 16 bytes.

```text
Log row, 16 bytes:
bytes 0..7:   StringRef32 log path
bytes 8..15:  StringRef32 backend service id
```

`outerctl` prints these rows as TSV columns `path` and `service_id`.

## Service Manager Metadata

Service-manager metadata is now stored on the backend row. Prefer
`backend upsert --systemd-unit`, `--launchd-plist`, or `--windows-task` to set it.
`backend remove` removes the backend row, app rows, log rows, opener rows,
content-type rows, and service-manager metadata for that backend. Use
`backend list` to inspect the `unit_name`, `unit_path`, and `owns_unit` fields.

## Content Type Commands

Content types are normalized, lowercase dotted identifiers such as
`public.text` or `org.example.source`. A type can conform to one or more other
types, and it can match extensions or MIME type hints.

### `outerctl content-type add`

```bash
outerctl content-type add \
  --backend <service-id> \
  --content-type <identifier> \
  --name <display-name> \
  [--conforms-to <comma-separated-types>] \
  [--extensions <comma-separated-extensions>] \
  [--mime-types <comma-separated-mime-types>]
```

Creates or updates one backend-owned custom content type definition. These
definitions augment the built-in content types used for file matching.
`backend remove` clears the custom definitions owned by that backend.

Socket message: `contentTypeAddRequest` (`messageType = 19`)

```text
bytes 2..9:    StringRef32 backend service id
bytes 10..17:  StringRef32 content type
bytes 18..25:  StringRef32 display name
bytes 26..33:  StringListRef32 conforms-to content types
bytes 34..41:  StringListRef32 filename extensions
bytes 42..49:  StringListRef32 MIME types
```

Response: `commandResponse` (`messageType = 100`).

### `outerctl content-type remove`

```bash
outerctl content-type remove --backend <service-id> --content-type <identifier>
```

Removes one backend-owned custom content type definition. Built-in content
types are not stored in the registry and cannot be removed.

Socket message: `contentTypeRemoveRequest` (`messageType = 20`)

```text
bytes 2..9:    StringRef32 backend service id
bytes 10..17:  StringRef32 content type
```

Response: `commandResponse` (`messageType = 100`).

### `outerctl content-type list`

```bash
outerctl content-type list [--backend <service-id>] [--content-type <identifier>]
```

Lists built-in and custom content type definitions. If `--content-type` is
present, the response contains only the definition whose identifier exactly
matches the normalized value. If `--backend` is present, the response contains
only custom definitions owned by that backend; built-ins have no backend owner
and are omitted.

Socket message: `contentTypeListRequest` (`messageType = 21`)

```text
bytes 2..9:    StringRef32 backend service id, empty for all backends and built-ins
bytes 10..17:  StringRef32 content type identifier, empty for all content types
```

Response message: `contentTypeListResponse` (`messageType = 104`)

This response uses the common list response header above. Its `row count`
field tells you how many content-type rows follow at byte 22. Use the header's
`row size` field as the stride between rows; the current row size is 48 bytes.

```text
Content-type row, 48 bytes:
bytes 0..7:    StringRef32 backend service id, empty for built-ins
bytes 8..15:   StringRef32 identifier
bytes 16..23:  StringRef32 display name
bytes 24..31:  StringListRef32 conforms-to content types
bytes 32..39:  StringListRef32 filename extensions
bytes 40..47:  StringListRef32 MIME types
```

`outerctl` prints these rows as TSV columns `service_id`, `identifier`,
`display_name`, `conforms_to`, `extensions`, and `mime_types`,
joining each list column with commas for display.

## Opener Commands

Openers connect a backend to a content type. When a file matches the content
type or any child type, Outer Shell can present the backend as an app that can
open the file.

### `outerctl opener upsert`

```bash
outerctl opener upsert \
  [--backend <service-id>] \
  [--endpoint-id <frontend-id>] \
  --content-type <identifier> \
  [--url-template <template>] \
  [--rank <non-negative-integer>] \
  [--capabilities view,edit]
```

Creates or updates an opener record for a frontend and content type. The opener
record tells Outer Shell that the frontend can view, edit, or otherwise open
files that match that content type. If `--endpoint-id` is omitted, `outershelld`
derives `<backend>:main` from `--backend`.

Socket message: `openerUpsertRequest` (`messageType = 22`)

```text
bytes 2..5:    UInt32 rank
bytes 6..9:    UInt32 capability flags
bytes 10..17:  StringRef32 backend service id, optional shorthand
bytes 18..25:  StringRef32 frontend id, optional if backend is present
bytes 26..33:  StringRef32 content type
bytes 34..41:  StringRef32 URL template
```

Response: `commandResponse` (`messageType = 100`).

Capability flags:

```text
0x01 view
0x02 edit
```

If `--capabilities` is omitted, `outerctl` sends both flags.

The URL template can include `{file}`. `outershelld` percent-encodes the file
path and substitutes it into the template when resolving opener URLs.

### `outerctl opener remove`

```bash
outerctl opener remove \
  [--backend <service-id>] \
  [--endpoint-id <frontend-id>] \
  --content-type <identifier>
```

Removes one opener record for the frontend and registered content type.

Socket message: `openerRemoveRequest` (`messageType = 23`)

```text
bytes 2..9:    StringRef32 backend service id, optional shorthand
bytes 10..17:  StringRef32 frontend id, optional if backend is present
bytes 18..25:  StringRef32 content type
```

Response: `commandResponse` (`messageType = 100`).

### `outerctl opener list`

```bash
outerctl opener list \
  [--backend <service-id>] \
  [--endpoint-id <frontend-id>] \
  [--content-type <identifier>]
```

Lists registered opener records. If `--backend` is present, only opener rows
whose frontend belongs to that backend are returned. If `--endpoint-id` is
present, only opener rows for that exact frontend are returned. If
`--content-type` is present, only opener rows whose registered content type
exactly matches the normalized value are returned. This is a registry listing
filter; it does not expand content type conformance and does not infer a file's
type.

Use `outerctl opener query` when you want “which apps can open this file?”
behavior with content-type inference, optional explicit content type,
conformance expansion, and resolved URLs.

Socket message: `openerListRequest` (`messageType = 24`)

```text
bytes 2..9:    StringRef32 backend service id, empty for all openers
bytes 10..17:  StringRef32 frontend id, empty for all openers
bytes 18..25:  StringRef32 registered content type, empty for all openers
```

Response message: `openerListResponse` (`messageType = 105`)

This response uses the common list response header above. Its `row count`
field tells you how many opener rows follow at byte 22. Use the header's
`row size` field as the stride between rows; the current row size is 32 bytes.

```text
Opener row, 32 bytes:
bytes 0..3:    UInt32 rank
bytes 4..11:   StringRef32 content type
bytes 12..19:  StringRef32 frontend id
bytes 20..27:  StringRef32 URL template
bytes 28..31:  UInt32 capability flags
```

`outerctl` prints these rows as TSV columns `content_type`, `frontend_id`,
`url_template`, `rank`, and `capabilities`.

## Bundled App Deployment

Official bundled-app repositories can install a locally built staging payload
through the same platform installer used by the Outer Shell UI:

```bash
outerctl bundled-app install \
  --backend org.outershell.Top \
  --scope user \
  --stage-root /path/to/Top

outerctl bundled-app uninstall \
  --backend org.outershell.Top \
  --scope user
```

Use `--scope system` for a root-capable installation. When the current user
needs to authorize that operation, pipe the administrator password to
`--sudo-password-stdin`. The password is carried only in the local socket
request and is not persisted.

On Linux, the installer chooses
`RemoteLinuxBinaries/<arch>/<BackendBinary>` on glibc systems and
`RemoteLinuxBinariesMusl/<arch>/<BackendBinary>` on musl systems. Published app
archives therefore use the platform names `linux-aarch64`, `linux-x86_64`,
`linux-aarch64-musl`, and `linux-x86_64-musl`.

A staging payload may also contain a `web/` directory. The installer copies
that directory recursively alongside `bundles/`, so a bundled backend can
serve an HTML/JavaScript frontend from the same installed payload. Symlinks and
other special files are rejected; web resources must be regular files and
directories. Each installation replaces the previous web-resource tree;
omitting `web/` removes resources left by an earlier version.

Socket message: `bundledAppControlRequest` (`messageType = 27`)

```text
bytes 2..9:    StringRef32 action, install or uninstall
bytes 10..17:  StringRef32 backend service id
bytes 18..25:  StringRef32 scope, user or system
bytes 26..33:  StringRef32 staging root, required for install
bytes 34..41:  StringRef32 administrator password, optional
```

Response: `commandResponse` (`messageType = 100`).

## Querying File Openers Directly

File opener lookup also has a specialized read-only query. Use it when the
caller needs opener data for a file. This message does not take a backend
service id; it asks the daemon to infer or use a content type, expand conformance
types, and return all matching openers.

```text
fileOpenersQuery, messageType = 25
bytes 2..9:    StringRef32 file path
bytes 10..17:  StringRef32 content type, optional
bytes 18..25:  StringRef32 requester user, optional
```

The response is:

```text
fileOpenersResponse, messageType = 106
bytes 2..5:    UInt32 status, 0 for success
bytes 6..13:   StringRef32 error message
bytes 14..17:  UInt32 opener row count
bytes 18..:    opener rows, 44 bytes each

Opener row:
bytes 0..7:    StringRef32 content type
bytes 8..15:   StringRef32 service id
bytes 16..23:  StringRef32 display name
bytes 24..31:  StringRef32 socket path
bytes 32..39:  StringRef32 resolved URL
bytes 40..43:  UInt32 capability flags
```

## Container Commands

Container rows register containers that Outer Shell should show. A row names
the runtime container, optionally a build context, and who owns what. These
commands only change the registry; they never create, build, or delete a
runtime container.

These messages are accepted only by the host's `outershelld`. The daemon inside
a container runs with `--container-guest` and refuses every container message,
and the host's API socket is never mounted into containers, so `outerctl`
inside a container cannot register or reconfigure containers.


### `outerctl opener query`

```bash
outerctl opener query --file <path> [--content-type <identifier>]
outerctl opener query --content-type <identifier>
```

Lists the openers of a file, or of a content type, with conformance expansion,
as `file-association-api.md` describes. `outerctl` makes `--file` absolute
(`~` is the home folder) and prints TSV columns `content_type`, `service_id`,
`display_name`, `socket_path`, `url`, and `capabilities`. Not available on
Windows.

Socket message: `fileOpenersQuery` (`messageType = 25`)

```text
bytes 2..9:    StringRef32 file path, empty with a content type
bytes 10..17:  StringRef32 content type, empty to infer it from the file
bytes 18..25:  StringRef32 requester user, empty
```

Response message: `fileOpenersResponse` (`messageType = 106`), with 44-byte
rows starting at byte 18; see `file-association-api.md`.

### `outerctl container upsert`

```bash
outerctl container upsert \
  --container 54a0a9ae-71f2-4dfa-a69e-3b875ca20a0f \
  --name Science \
  --provider docker \
  --build-context ~/projects/science-env \
  --outershell-owns-runtime true \
  --self-modifying
```

Only the fields you pass change; the rest keep their registered values. A new
row needs `--provider` and `--runtime-name` (the runtime name may be left empty
only when Outer Shell owns the runtime).

```text
--name NAME                       display name
--provider ID --runtime-name NAME the runtime container (docker, apple.container, wsl.container)
--build-context PATH              an existing folder; outerctl sends its canonical path
--outershell-build-context        Outer Shell's own folder for this container
--self-modifying | --sealed       whether the build context is mounted read-write inside;
                                  needs one of the two options above. Outer Shell's folder
                                  defaults to self-modifying, an external folder to sealed.
--outershell-owns-runtime true|false
--cpus N --memory-mb N --created-at-milliseconds N
--mount HOST_FOLDER:/CONTAINER_FOLDER[:ro]   a folder to mount; repeatable
--publish HOST_PORT:CONTAINER_PORT           a TCP port to publish on 127.0.0.1; repeatable
--env NAME=VALUE | --env NAME                an environment variable; NAME alone copies it
                                             from outerctl's environment; repeatable
--clear-mounts --clear-ports --clear-env     empty that list
```

Build context, CPU, memory, mount, port, and environment options apply only to a
container whose runtime Outer Shell owns; `outerctl` refuses them for any other.
Mounts, ports, and environment variables take effect at the next `rebuild`. Each of the three is a
list: passing any `--mount` replaces all the mounts, and leaves the ports and
environment alone. `outerctl container describe` prints the current mounts, ports,
and environment variable names. A writable mount can't contain or be inside Outer
Shell's own folders. These options are sent after the registration, as the
`configure` operation of `containerRequest` (`messageType = 35`). If that fails,
the registration remains.

`--self-modifying` on an external folder prints a warning that processes in the
container will be able to modify that folder. The daemon refuses a
self-modifying build context that contains or sits inside Outer Shell's own
folders or its API socket.

Socket message: `containerUpsertRequest` (`messageType = 31`).

```text
bytes 2..3:    reserved, 0
bytes 4..7:    UInt32 flags: 0x01 owns runtime, 0x04 owns build context, 0x08 self-modifying
bytes 8..11:   UInt32 fields to set: 0x01 name, 0x02 provider and runtime name,
               0x04 build context (path, 0x04, and 0x08), 0x08 owns runtime,
               0x10 CPUs, 0x20 memory, 0x40 creation time
bytes 12..15:  UInt32 CPU ceiling
bytes 16..19:  UInt32 memory ceiling in MiB
bytes 20..27:  UInt64 creation time in Unix milliseconds
bytes 28..35:  StringRef32 container identifier (a UUID)
bytes 36..43:  StringRef32 display name
bytes 44..51:  StringRef32 provider identifier
bytes 52..59:  StringRef32 provider runtime name
bytes 60..67:  StringRef32 build-context path; empty with flag 0x04 means Outer Shell's folder
```

The reply is a `commandResponse`.

### `outerctl container remove`

```bash
outerctl container remove --container 54a0a9ae-71f2-4dfa-a69e-3b875ca20a0f
```

Socket message: `containerRemoveRequest` (`messageType = 32`). Removing a row
only unregisters it; it never deletes a runtime container or a folder.

```text
bytes 2..9: StringRef32 container identifier
```

### `outerctl container start`, `stop`, `rebuild`, and `delete`

```bash
outerctl container start --container ID [--wait]
outerctl container stop --container ID
outerctl container rebuild --container ID [--wait]
outerctl container delete --container ID --delete-data
```

These control a container whose runtime Outer Shell owns. `outerctl` refuses them
for any other container, which is controlled with its own container runtime.
`start` builds the container first if it has never been built. `rebuild` builds
the image and replaces the container. A running container is started again, a
stopped one stays stopped, and one that doesn't exist yet is started. `delete` deletes the container,
its image, its volumes, its settings, and its registration. It deletes the build
context only if that is Outer Shell's own folder. They use the operations of the
same names in `containerRequest` (`messageType = 35`).

### `outerctl container support-image`

```bash
outerctl container support-image --provider docker
```

Builds the provider's `outershell/support` image unless it is already current,
and waits for it. Run it on the host before building an image whose Dockerfile
copies from `outershell/support`. Outer Shell does this itself when it rebuilds a
container. It uses the `supportImage` operation of `containerRequest`
(`messageType = 35`), which `Docs/ContainerSnapshot.md` describes.

### `outerctl container list`

```bash
outerctl container list [--container ID]
```

Socket message: `containerListRequest` (`messageType = 33`), with an optional
identifier filter at bytes 2..9. The reply is `containerListResponse`
(`messageType = 108`), using the common list header and 64-byte rows:

```text
bytes 0..3:    UInt32 flags
bytes 4..7:    UInt32 CPU ceiling
bytes 8..11:   UInt32 memory ceiling in MiB
bytes 12..15:  reserved
bytes 16..23:  UInt64 creation time in Unix milliseconds
bytes 24..31:  StringRef32 container identifier
bytes 32..39:  StringRef32 display name
bytes 40..47:  StringRef32 provider identifier
bytes 48..55:  StringRef32 provider runtime name
bytes 56..63:  StringRef32 build-context path
```

`outerctl` prints it as TSV with the columns `container_id`, `display_name`,
`provider`, `runtime_name`, `build_context`, `owns_runtime`,
`owns_build_context`, `self_modifying`, `cpus`, `memory_mb`, and
`created_at_milliseconds`.

## Private Resource Commands

Private resources are opaque binary values stored in the `resources` table of
`registry.orwa`. They are intended for cooperating Outer Shell components, not
as a text interchange format.

### `outerctl resource get`

```bash
outerctl resource get --key containers/records >records.orwv
```

Socket message: `resourceGetRequest` (`messageType = 28`).

```text
bytes 2..9: StringRef32 resource key
```

The command response carries the resource bytes verbatim in its stdout field.
A missing key produces an empty stdout field.

### `outerctl resource set`

```bash
outerctl resource set --key containers/records <records.orwv
```

Socket message: `resourceSetRequest` (`messageType = 29`).

```text
bytes 2..9:    StringRef32 resource key
bytes 10..17:  DataRef32 resource payload
```

### `outerctl resource remove`

```bash
outerctl resource remove --key containers/records
```

Socket message: `resourceRemoveRequest` (`messageType = 30`).

```text
bytes 2..9: StringRef32 resource key
```

All three commands return `commandResponse` (`messageType = 100`).

## When To Use `outerctl` Versus Messages

Use `outerctl` for shell scripts, packaging hooks, and debugging. It gives you
human-readable commands and TSV output.

Use the structured socket messages when a program is already running and wants
to avoid spawning a process, reparsing text, or serializing through shell
quoting rules. The command messages are stable binary records with fixed fields
and offset-based variable data, so they can be generated directly from native
data structures.
