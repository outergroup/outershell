# Outer Shell

Most of this README is written by AI, to serve as useful context for coding agents.

Human-written documentation is here: https://outershell.org/

Outer Shell is an Outerframe app for installing, launching, and opening apps on
the machine it is connected to. It is the default home app used by Outer Loop for
local and SSH sessions.

This repository contains the Outer Shell app, its local registry daemon, the
command-line tool used by installed apps, release packaging scripts, and the
starter app catalog format. The bundled apps themselves live in their own
repositories and publish their own payload archives.

## Components

- `Outer Shell.app` / `OuterShellAgent`: the macOS agent app. It hosts the Outer
  Shell HTTP backend locally and owns the subtle macOS menu bar status item.
- `OuterShellBackend`: the HTTP backend that serves the Outerframe UI and bridges
  UI requests to `outershelld`.
- `outershelld`: the registry daemon. It owns the local socket API, the registry,
  content-type/openers metadata, app install records, and log metadata.
- `outerctl`: the small command-line client used by installers and apps to update
  the registry through `outershelld`.
- `Outer Shell` Xcode target: the Outerframe frontend bundle for the Outer Shell UI.
- `Resources/OuterShellWeb`: the HTML and JavaScript frontend served to clients
  that do not advertise native Outerframe support.
- `Resources/app-catalog.example.json`: the app catalog schema used to discover
  installable starter apps.

The old internal product name was "Backends"; some source file or target names
still reflect that history, but user-facing names should be "Outer Shell" or
`org.outershell.*`.

## Run Locally

For localhost macOS development, run the agent app:

```bash
SOCKET_PATH="$(getconf DARWIN_USER_TEMP_DIR)org.outershell.OuterShell"
"./build/macos/Release/Outer Shell.app/Contents/MacOS/Outer Shell" \
  --socket-path "$SOCKET_PATH" \
  --app-base-url https://outershell.org/outer-shell/apps
```

For backend-only development, run `outershelld` and `OuterShellBackend`
separately:

```bash
PORT=7354
API_SOCKET="$(getconf DARWIN_USER_TEMP_DIR)outershelld-api"
./build/macos/Release/outershelld --api-socket-path "$API_SOCKET" &
./build/macos/Release/OuterShellBackend \
  --port "$PORT" \
  --api-socket-path "$API_SOCKET" \
  --bundles-dir ./build/run/bundles
```

Then open:

```text
http://127.0.0.1:7354/
```

Top-level requests use the cross-platform negotiation header. Clients sending
`Outerframe-Accept: application/vnd.outerframe` receive the compiled native
descriptor; ordinary browsers receive the web frontend. Both frontends use the
same `/api/*` operations and therefore see and control the same apps.

## Deploy From This Checkout

Configure an SSH target once, then build and install Outer Shell with the same
task-runner workflow used by generated native apps:

```bash
./app target "ssh -p 22 you@server"
./app deploy
```

`target.env` is gitignored. `./app deploy` probes the target operating system
and CPU architecture, builds a static-musl package for Linux (or the matching
macOS package), streams it over the configured SSH command, and runs the normal
Outer Shell installer with the locally built archive. Run `./app help` for
frontend-only push, status, logs, SSH, uninstall, and clean commands.

On Linux, Outer Shell uses Docker in rootless mode for containers. Install
Docker's rootless prerequisites before deploying. On Debian and Ubuntu:

```bash
sudo apt-get install uidmap
```

The Outer Shell installer then creates and starts the signed-in user's rootless
Docker service. It deliberately does not fall back to the system Docker daemon:
container root maps to the signed-in server account instead of host root, while
other container users retain distinct subordinate UID and GID mappings.

Deploys rebuild the macOS frontend with fresh intermediates and verify that its
dSYM contains function and source-line information with UUIDs matching the
packaged bundle. The matching dSYM is retained by arm64 UUID under
`build/app-deploy/symbols/`, or under `$OUTERSHELL_SYMBOLS_DIR` if set (useful
for keeping symbols outside `build/` so `./app clean` doesn't remove them). Both
`./app deploy` and `./app push-frontend` retain this dSYM and print its exact
path and architecture UUIDs for use in Instruments.
Both commands default to Release: Swift uses `-Osize` and whole-module
optimization, with DWARF source information in the companion dSYM. To explicitly
select this configuration, use `CONFIGURATION=Release ./app push-frontend`.
Keep the dSYM for the build being profiled. Deployment also maintains a direct
UUID index at `uuid-map` inside that symbols directory for both architectures. To enable
automatic discovery on this Mac, add that absolute directory to
`com.apple.DebugSymbols`'s `DBGFileMappedPaths` preference (an array of paths).
Preserve any existing entries. If `DBGSpotlightPaths` is unset, set it to an empty
array to keep normal Spotlight symbol discovery enabled. See
[Apple symbol lookup configuration](https://lldb.llvm.org/use/symbols.html#file-mapped-uuid-directories).
Restart Instruments after changing these preferences; an open recording can also
be resolved immediately by supplying the printed dSYM path in View → Show Symbols.

## Registry And Installed Files

Outer Shell stores its registry as an `.orwa` file. The default user registry is:

```text
macOS: ~/Library/Application Support/outershell/registry.orwa
Linux: ${XDG_STATE_HOME:-~/.local/state}/outershell/registry.orwa
```

Linux root/system installs use:

```text
/var/lib/outershell/registry.orwa
```

See these documents for details:

- `installed-files.md`: files, units, logs, caches, sockets, and root locations.
- `outershell-registry.md`: registry structure.
- `file-association-api.md`: content types and openers.
- `outershelld-socket-api.md`: daemon socket API.
- `outerctl-socket-messages.md`: binary protocol used by `outerctl`.

## App Catalog And Bundled Apps

Outer Shell does not embed every starter app. The app catalog points to
platform-specific app archives, and each app owns its own backend/frontend build.
See:

- `Resources/app-catalog.example.json` for the catalog shape.
- `Resources/README.md` for Outer Shell release assets and starter app archive
  layout.
- `deployment-testing.md` for public release deployment and direct server deploy
  commands.

Installed app payloads are copied into user or root locations appropriate for the
platform, registered with `outershelld`, and launched through launchd on macOS,
systemd where it is operational, or the portable internal manager on init-less
Unix/container hosts.

## Release Packaging

Release assets are produced by:

```bash
PUBLIC_BASE_URL="https://example.com/outer-shell" \
OUTER_SHELL_VERSION="0.1.0" \
APP_CATALOG_PATH="/path/to/app-catalog.json" \
./Scripts/package_release.sh
```

The script writes:

```text
build/release/outer-shell/latest/install.sh
build/release/outer-shell/latest/version.txt
build/release/outer-shell/latest/outer-shell-linux-aarch64.tar.gz
build/release/outer-shell/latest/outer-shell-linux-x86_64.tar.gz
build/release/outer-shell/latest/outer-shell-linux-aarch64-musl.tar.gz
build/release/outer-shell/latest/outer-shell-linux-x86_64-musl.tar.gz
build/release/outer-shell/latest/outer-shell-macos-arm64.zip
build/release/outer-shell/latest/outer-shell-macos-x86_64.zip
build/release/outer-shell/app-catalog.json
```

The musl archives are statically linked and are selected automatically on
Alpine and other musl-based Linux systems. See [outerservice.md](outerservice.md)
for the internal manager and portable service format.

Update checks request `latest/version.txt` with coarse platform fields in the
query string: `heartbeat`, `os`, `osVersion`, `arch`, `serviceManager`, and the
installed `appVersion` when available. Linux also reports the binary's `libc`
(`glibc` or `musl`) and, when detectable, the installed `systemd` major version.
`serviceManager` is the manager Outer Shell actually selected (`systemd`,
`internal`, or `launchd`), rather than a guess based on container detection.

Publishing to a website, object storage, or CDN is intentionally handled outside
this repository.

## Tests

Run the focused daemon integration tests with:

```bash
./Scripts/test_bundled_app_control.sh
./Scripts/test_registry_list_responses.sh
./Scripts/test_outerservice.sh
./Scripts/test_update_query.sh
```

The bundled-app test covers the `outerctl bundled-app` request path. The
registry-list test verifies multi-row binary responses, including nested string
lists, across every list resource. The outerservice test covers `.outerservice`
parsing, dynamic service loading, socket activation, restart behavior,
essential-service exits, and shutdown.

## Related Documentation

- `custom-backend-integration.md`: how custom shell-command apps are generated
  and installed.
- `endpoint-icons.md`: how iconless apps get icons from OuterSSH's endpoint
  icon cache, which Outer Loop fills.
- `Resources/README.md`: release asset and app archive layouts.
