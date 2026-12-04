# Outer Shell Installed Files

This document lists the persistent files and sockets installed by Outer Shell and its bundled apps. Temporary `mktemp` files used during install are not retained and are not listed here.

## Path Variables

- `<user-state>` is `${OUTERSHELL_HOME}` when set. Otherwise it is `$HOME/Library/Application Support/outershell` on macOS and `${XDG_STATE_HOME:-$HOME/.local/state}/outershell` on Linux. When `outershelld` is running as effective uid 0 on Linux and `OUTERSHELL_HOME` is not set, it uses `<system-state>` instead of `/root/.local/state/outershell`.
- `<user-cache>` is `$HOME/Library/Caches/outershell` on macOS and `${XDG_CACHE_HOME:-$HOME/.cache}/outershell` on Linux.
- `<user-runtime>` is `$(getconf DARWIN_USER_TEMP_DIR)` on macOS and `${XDG_RUNTIME_DIR:-/run/user/$(id -u)}` on Linux.
- `<system-state>` is `/Library/Application Support/outershell` on macOS and `/var/lib/outershell` on Linux.
- `<system-cache>` is `/var/cache/outershell` on Linux.
- `<service-id>` is the backend service identifier, such as `org.outershell.Profile`.
- `<bundle-prefix>` is the outerframe bundle prefix, such as `ProfileContent`.

## Registry And API

User registry files:

- `<user-state>/registry.orwa`
- `<user-state>/registry.orwa.lock`
- `<user-state>/registry.orwa.tmp.XXXXXX` while rewriting the registry

System registry files:

- `<system-state>/registry.orwa`
- `<system-state>/registry.orwa.lock`
- `<system-state>/registry.orwa.tmp.XXXXXX` while rewriting the registry

Registry overrides:

- `OUTERSHELL_REGISTRY` overrides the user registry path.
- `OUTERSHELL_SYSTEM_REGISTRY` overrides the system registry path.

API socket:

- `OUTERSHELLD_API_SOCKET` overrides the API socket path.
- macOS user default: the launchd-managed API socket exported as `OUTERSHELL_API_SOCKET_org.outershell.OuterShell`; clients resolve its current location at runtime. Standalone mode falls back to `<user-runtime>/outershelld-api`.
- macOS root default: `/var/run/outershelld-api`
- Linux user default: `<user-runtime>/outershelld-api`
- Linux direct-root default: `/run/outershelld-api`

Outer Shell log views fetch log files by the full path registered in `log_files.path`.

Linux systemd units use `StandardOutput=append:` and `StandardError=append:` for service logs. This requires systemd v240 or newer.

## Outer Shell User Install

macOS public install:

- `<user-state>/apps/org.outershell.OuterShell/Outer Shell.app/`
- `<user-state>/apps/org.outershell.OuterShell/Outer Shell.app/Contents/Resources/app-icon.png`
- `<user-state>/apps/org.outershell.OuterShell/Outer Shell.app/Contents/Resources/bundles/OuterShell.bundle.macos-arm.aar`
- `<user-state>/apps/org.outershell.OuterShell/Outer Shell.app/Contents/Resources/bundles/OuterShell.bundle.macos-x86.aar`
- `<user-state>/apps/org.outershell.OuterShell/version`
- `<user-state>/outershelld/outershelld`
- `<user-state>/outershelld/version`
- `<user-state>/bin/outerctl`
- `$HOME/Library/LaunchAgents/org.outershell.OuterShell.plist`
- `$HOME/Library/Logs/org.outershell.OuterShell/output.log`
- launchd-managed public and API sockets at generated locations under `/var/run/com.apple.launchd.*`

The LaunchAgent runs once at login and on socket demand, without `KeepAlive`. It stays running while its menu-bar item is visible, clients are connected, or management work is active. Otherwise, it exits after 60 seconds of inactivity. Both sockets remain available to activate it again. Running backends appear in the menu bar unless the user has hidden it; socket-activated backends that have not started do not count as running.

Linux public install:

- `<user-state>/outer-shell/OuterShellBackend`
- `<user-state>/outer-shell/bundles/`
- `<user-state>/outer-shell/app-icon.png`
- `<user-state>/outer-shell/version`
- `<user-state>/outer-shell/logs/OuterShellBackend.log`
- `<user-state>/outershelld/outershelld`
- `<user-state>/outershelld/version`
- `<user-state>/outershelld/logs/outershelld.log`
- `<user-state>/bin/outerctl`
- `$HOME/.config/systemd/user/org.outershell.OuterShell.service`
- `$HOME/.config/systemd/user/org.outershell.OuterShell.socket`
- `$HOME/.config/systemd/user/outershelld.service`
- `$HOME/.config/systemd/user/outershelld.socket`
- `<user-runtime>/org.outershell.OuterShell`
- `<user-runtime>/outershelld-api`

When the portable internal manager is selected, the four user systemd unit/socket files above are replaced by:

- `<user-state>/outershelld/services/org.outershell.OuterShell.outerservice`
- `<user-state>/outershelld/outershelld.pid`

Linux public install when connected directly as root:

- `/opt/outershell/outer-shell/bin/OuterShellBackend`
- `/opt/outershell/outer-shell/bundles/`
- `/opt/outershell/outer-shell/app-icon.png`
- `/opt/outershell/outer-shell/version`
- `/opt/outershell/libexec/outershelld`
- `/opt/outershell/libexec/version`
- `/opt/outershell/bin/outerctl`
- `/etc/systemd/system/org.outershell.OuterShell.service`
- `/etc/systemd/system/org.outershell.OuterShell.socket`
- `/etc/systemd/system/outershelld.service`
- `/etc/systemd/system/outershelld.socket`
- `/var/log/outershell/org.outershell.OuterShell.log`
- `/var/log/outershell/outershelld.log`
- `/run/org.outershell.OuterShell`
- `/run/outershelld-api`
- `<system-state>/system-binary-users/uid-0`
- `<system-cache>/outer-shell/install/` for downloaded public install/update artifacts while install or update is in progress
- `<system-cache>/outer-shell/bundled-apps/` for downloaded bundled app staging while install is in progress

When the portable internal manager is selected, the four systemd unit/socket files above are replaced by:

- `<system-state>/outershelld/services/org.outershell.OuterShell.outerservice`
- `<system-state>/outershelld/outershelld.pid`

In this direct-root Linux mode, Outer Shell treats bundled app installs as system installs. It should not create `/root/.local/state/outershell` or `$HOME/.config/systemd/user` units for the root account.

Downloaded bundled app staging directories are removed after a successful install. Failed installs can leave staging files behind for inspection or retry.

## Linux Root Support

A non-root Linux Outer Shell can promote `outershelld` and `outerctl` into system scope the first time it needs to install, uninstall, or update root-owned records. This installs the system `outershelld` API socket and root-owned copies of the binaries. Each user install keeps its own `outershelld` and `outerctl`, so one user's update never changes the daemon that serves another user's registry:

- `/opt/outershell/libexec/outershelld`
- `/opt/outershell/libexec/version`
- `/opt/outershell/bin/outerctl`
- `/etc/systemd/system/outershelld.service`
- `/etc/systemd/system/outershelld.socket`
- `/var/log/outershell/outershelld.log`
- `/run/outershelld-api`
- `<system-state>/system-binary-users/uid-<uid>`

The shared binaries only move forward. Root bootstrap and user updates replace them only when they are missing or the caller's version is newer than `/opt/outershell/libexec/version`. Before replacing them, Linux finds user installs from older releases whose `<user-state>/outershelld/outershelld` or `<user-state>/bin/outerctl` is still a symlink to the shared copy, and, acting as that user, replaces the symlink with a private copy of the binary it currently runs. Direct-root installs do the same before replacing their binaries. This uses `runuser` or `setpriv` and the default `$HOME/.local/state/outershell` location.

Before proceeding with the app operation, Linux root bootstrap verifies the system API with a read-only `outerctl backend list` request and a 15-second deadline. Failure reports the systemd service status and recent startup log, then stops setup. App-operation errors remain in a selectable web dialog until dismissed. This readiness check uses the Linux `timeout` utility.

On SELinux-enabled Linux systems, root setup, root app installation, and shared binary updates apply the distribution’s default file contexts to executables with `restorecon`. The `/opt/outershell/bin`, `/opt/outershell/libexec`, and app-specific `bin` directories receive executable labels under Fedora’s standard policy. No custom file-context rules are installed. Missing `restorecon` (`policycoreutils` on Fedora) or a labeling failure stops setup. Registries, app state, service definitions for the portable manager, and runtime PID files remain under `<system-state>`.

The `system-binary-users` directory contains blank marker files. A valid `uid-<uid>` marker means that user install is using the shared root binaries. A valid `uid-0` marker means the direct-root Outer Shell install is using them. A valid `root-apps` marker means one or more Linux root-installed bundled apps still depend on `/opt/outershell/bin/outerctl`. The shared Linux root support files are removed only when no valid marker remains.

Linux removes old helper files and units when installing current root support:

- `/usr/local/libexec/outershelld-root-helper`
- `/etc/systemd/system/outershelld-root-helper-<uid>.service`
- `/etc/systemd/system/outershelld-root-helper-<uid>.socket`

macOS root app installs promote the same `outershelld` and `outerctl` tools into system scope. Outer Shell itself remains a user LaunchAgent and is never installed as a root app. After promotion, user tool paths are symlinks to root-owned tools:

- `<system-state>/outershelld/outershelld`
- `<system-state>/bin/outerctl`
- `/Library/LaunchDaemons/org.outershell.outershelld.plist`
- `/var/run/outershelld-api`
- `<user-state>/outershelld/outershelld -> <system-state>/outershelld/outershelld`
- `<user-state>/bin/outerctl -> <system-state>/bin/outerctl`

## Bundled Apps

Bundled app payloads use these generated files.

macOS user install:

- `<user-state>/apps/<service-id>/<app-name>.app`
- `<user-state>/apps/<service-id>/<app-name>.app/Contents/MacOS/<binary-name>`
- `<user-state>/apps/<service-id>/<app-name>.app/Contents/Resources/bundles/<bundle-prefix>.bundle.macos-arm.aar`
- `<user-state>/apps/<service-id>/<app-name>.app/Contents/Resources/bundles/<bundle-prefix>.bundle.macos-x86.aar`
- `<user-state>/apps/<service-id>/<app-name>.app/Contents/Resources/app-icon.png` when the app has a raster icon
- `<user-state>/apps/<service-id>/version` when the payload has a version
- `$HOME/Library/LaunchAgents/<service-id>.plist`
- `$HOME/Library/Logs/<service-id>/output.log`
- `<user-runtime>/<service-id>` for socket-activated apps

macOS root install:

- `<system-state>/apps/<service-id>/<app-name>.app`
- `<system-state>/apps/<service-id>/<app-name>.app/Contents/MacOS/<binary-name>`
- `<system-state>/apps/<service-id>/<app-name>.app/Contents/Resources/bundles/<bundle-prefix>.bundle.macos-arm.aar`
- `<system-state>/apps/<service-id>/<app-name>.app/Contents/Resources/bundles/<bundle-prefix>.bundle.macos-x86.aar`
- `<system-state>/apps/<service-id>/<app-name>.app/Contents/Resources/app-icon.png` when the app has a raster icon
- `<system-state>/apps/<service-id>/version` when the payload has a version
- `/Library/LaunchDaemons/<service-id>.plist`
- `/Library/Logs/<service-id>.log`
- `/var/run/<service-id>` for socket-activated apps

The LaunchDaemon sets `OUTERCTL_PATH` to `<system-state>/bin/outerctl` and `OUTERSHELL_SERVICE_STATE_DIR` to `<system-state>/apps/<service-id>`.

User and root bundled-app installations are independent. Installing in either scope copies its own payload and registers only that scope’s service. It does not create, replace, or remove the other scope’s installation.

Linux user install:

- `<user-state>/apps/<service-id>/<binary-name>`
- `<user-state>/apps/<service-id>/bundles/<bundle-prefix>.bundle.macos-arm.aar`
- `<user-state>/apps/<service-id>/bundles/<bundle-prefix>.bundle.macos-x86.aar`
- `<user-state>/apps/<service-id>/app-icon.png` when the app has a raster icon
- `<user-state>/apps/<service-id>/web/` when the staged app includes browser resources
- `<user-state>/apps/<service-id>/version` when the payload has a version
- `<user-state>/apps/<service-id>/backend.log`
- `$HOME/.config/systemd/user/<service-id>.service`
- `$HOME/.config/systemd/user/<service-id>.socket` for socket-activated apps
- `<user-runtime>/<service-id>` for socket-activated apps

With the portable internal manager, the systemd service/socket files are replaced by
`<user-state>/outershelld/services/<service-id>.outerservice`. `outershelld` adds,
updates, and removes that definition live without restarting unrelated apps.

Linux root install:

- `/opt/outershell/<service-id>/bin/<binary-name>`
- `/opt/outershell/<service-id>/bundles/<bundle-prefix>.bundle.macos-arm.aar`
- `/opt/outershell/<service-id>/bundles/<bundle-prefix>.bundle.macos-x86.aar`
- `/opt/outershell/<service-id>/app-icon.png` when the app has a raster icon
- `/opt/outershell/<service-id>/web/` when the staged app includes browser resources
- `/opt/outershell/<service-id>/version` when the payload has a version
- `/etc/systemd/system/<service-id>.service`
- `/etc/systemd/system/<service-id>.socket` for socket-activated apps
- `/var/log/outershell/<service-id>.log`
- `<system-state>/apps/<service-id>` for root service state, exposed to the app as `OUTERSHELL_SERVICE_STATE_DIR`
- `/run/<service-id>` for socket-activated apps
- `<system-state>/system-binary-users/root-apps`

With the portable internal manager, the systemd service/socket files are replaced by
`<system-state>/outershelld/services/<service-id>.outerservice`. The payload, log,
state, and runtime socket paths remain the same.

Linux root app services use `/opt/outershell/bin/outerctl` directly. A root install initiated from a non-root Outer Shell session first installs Linux root support, then writes the root app systemd unit with `OUTERCTL_PATH=/opt/outershell/bin/outerctl`.

Linux user and root installations also use separate payloads and services. The User and Root catalogs track installation independently, and uninstall removes only the selected scope.

Windows user install:

- `%LOCALAPPDATA%\OuterShell\apps\<service-id>\current`, naming the folder in use
- `%LOCALAPPDATA%\OuterShell\apps\<service-id>\<folder>\version` when the payload has a version

Each bundled app's `version` file holds its release version, copied from the
`version` file in its release archive. The latest published version is at
`<public-base-url>/apps/<app-name>/version.txt`. Linux installs made before
archives carried versions contain `1`, and older macOS and Windows installs
have no `version` file; both are older than any published version.

Outer Shell checks the published app versions alongside its own update checks
and when the user chooses Check for Updates, and caches them in
`<user-state>/app-versions` (`%LOCALAPPDATA%\OuterShell\app-versions` on
Windows), one `<service-id>` tab `<version>` line per app. An installed app
older than its cached version offers Update in its menu and in the app catalog.
Updating downloads the published archive and reinstalls the app in the same
scope. Windows administrator apps are not updated this way yet.

Bundled app table:

| App | Service ID | Binary | Bundle Prefix | Root |
| --- | --- | --- | --- | --- |
| Top | `org.outershell.Top` | `TopBackend` | `TopContent` | optional |
| Files | `org.outershell.Files` | `FilesBackend` | `FilesContent` | optional |
| Plaintext | `org.outershell.Plaintext` | `PlaintextBackend` | `PlaintextContent` | optional |
| Firehose | `org.outershell.Firehose` | `FirehoseBackend` | `FirehoseContent` | required |
| Profile | `org.outershell.Profile` | `ProfileBackend` | `ProfileContent` | optional |

## User-Created Backends

Backends created from the Add Endpoints dialog are user installs, except in Linux direct-root mode. In that case they are system installs.

macOS:

- `<user-state>/apps/<service-id>/`
- `$HOME/Library/LaunchAgents/<service-id>.plist`
- `$HOME/Library/Logs/<service-id>/output.log`
- Generated recipe scripts live at the user-selected script path.

Linux:

- `<user-state>/apps/<service-id>/`
- `<user-state>/apps/<service-id>/output.log`
- `$HOME/.config/systemd/user/<service-id>.service`
- Generated recipe scripts live at the user-selected script path.

Custom backends that use Unix sockets or fixed ports register those frontends in `<user-state>/registry.orwa`.

Linux direct-root:

- `<system-state>/apps/<service-id>/`
- `/var/log/outershell/<service-id>.log`
- `/etc/systemd/system/<service-id>.service`
- Generated recipe scripts live at the user-selected script path.

Custom backends that use Unix sockets or fixed ports register those frontends in `<system-state>/registry.orwa`.

## OuterSSH Homepage

Installing or updating Outer Shell makes it the homepage that OuterSSH clients, such as Outer Loop, open on the server. It writes the SSH user's OuterSSH homepage file when that file doesn't exist yet, so a homepage the user chose is left alone. Uninstalling Outer Shell removes the file only if it still points at Outer Shell.

- macOS: `$HOME/Library/Application Support/org.outerssh/homepage`, containing `http+unix://%2Flaunchd%2Fuser%2Forg.outershell.OuterShell/`
- Linux: `$XDG_CONFIG_HOME/outerssh/homepage` when `XDG_CONFIG_HOME` is absolute, otherwise `$HOME/.config/outerssh/homepage`, containing `http+unix://` and the percent-encoded `<user-runtime>/org.outershell.OuterShell`, or `/run/org.outershell.OuterShell` for a direct-root install
- Windows: `%LOCALAPPDATA%\OuterSSH\homepage`, containing `http+pipe://` and the percent-encoded `\\.\pipe\org.outershell.outershell.<lowercase-user-SID>`

## Uninstall Cleanup

Uninstalling Outer Shell removes its service unit, socket unit, launch agent, runtime sockets, registry entries, Outer Shell frontend payload, and cached installer files. It does not delete root-installed bundled app payloads. Before shutting down, `outershelld` checks whether the user registry contains anything other than Outer Shell itself; if not, user-scope uninstall also removes the empty user registry, `apps`, `bin`, and `outershell` state directories, plus the user `outer-shell` cache directory. On macOS, that same empty-registry uninstall path also removes an empty `/Library/Application Support/outershell` registry directory when no root app payloads remain, prompting for an administrator password if needed. On Linux, user-scope uninstall removes that user's root-support marker and prompts for a sudo password if elevated cleanup is needed. Direct-root uninstall removes `uid-0`. Shared root support remains while any `system-binary-users` marker is still valid. When the last valid marker is removed and no root app payloads remain, Linux removes the shared root support files, the system registry, and empty root log/state directories.

Uninstalling a bundled app removes its unit/plist, socket unit when present, app payload directory, cached archive/extracted installer payload, registry backend/app/log/opener records, and registered log path for the selected scope. On Linux, uninstalling the last root-installed app removes the `root-apps` marker; if that was the last root-support marker, shared root support is also removed.

Some old pre-release paths may still be removed during install:

- macOS legacy user root: `$HOME/Library/dev.outergroup.OuterLoop`
- Linux legacy user root: `$HOME/.outeragent`
- Linux legacy user systemd unit: `$HOME/.config/systemd/user/outeragent.service`
- Linux legacy Outer Shell root: `$HOME/.outerloop/outer-shell`
- macOS legacy system root: `/Library/dev.outergroup.OuterLoop`
- Linux legacy system root: `/var/lib/outershell/outeragent`
- Linux legacy root systemd unit: `/etc/systemd/system/outerloop-rootd.service`
