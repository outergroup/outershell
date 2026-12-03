---
name: outer-shell
description: Make a web page, dashboard, or small web app that the user can open from Outer Loop on any of their devices, or add a terminal command they can launch. Also explains this Outer Shell container and how to make changes survive a rebuild.
metadata: { "openclaw": { "requires": { "bins": ["outerctl"] } } }
---

# Outer Shell container

You are running inside a container managed by Outer Shell. The user reaches
this container from Outer Loop, a browser on their Mac, iPhone, and other
devices. Web apps you publish here appear in Outer Shell next to the user's
other apps, and they open in Outer Loop from any of those devices.

Published apps are private to the user. Outer Loop reaches them through Unix
sockets over SSH, so they need no password, token, or open network port. Don't
publish anything on a network port, and don't add your own sign-in.

To make something the user can open:

1. Write a small web server. Keep its code with the container's build context
   (see below), not in `/tmp`, so it survives a rebuild.
2. Prefer a server that listens on a Unix socket; otherwise use a loopback TCP
   port.
3. Declare it in the Dockerfile with `outerctl image backend upsert` and
   `outerctl image endpoint upsert`, then publish it in the running container
   too, as described in `/usr/local/share/outershell/OUTERCTL.md`.
4. Tell the user the app's name, so they can open it in Outer Shell.

## Preserve the result

First, check whether `/var/lib/outershell/project` exists.

- If it does, this is a self-modifying container. Its build context is mounted
  there, and you can edit it.
- If it doesn't, this is a sealed container. Its build context is on the host,
  where you can't see it. Make the change in the running container, then give
  the user the exact Dockerfile lines, and any files to put beside the
  Dockerfile, that would make it survive a rebuild. Tell them the change will
  be lost at the next rebuild until they add those lines.

The rest of this section is for self-modifying containers.

The build context at `/var/lib/outershell/project` is an ordinary Docker build
context, and it's the source of truth. Its Dockerfile is:

```text
/var/lib/outershell/project/Dockerfile
```

When a change should survive a rebuild, or move to another server, make it in
that Dockerfile and the files beside it. Prefer Dockerfile instructions that are
portable, noninteractive, and safe to run twice. A root process can edit the
build context directly. Don't create a second build definition or startup
system.

Keep the line `COPY --from=outershell/support /outershell-rootfs/ /` right
after the Dockerfile's final `FROM`. It installs Outer Shell's tools in the
container, which `outerctl image` and the container's startup depend on. You
can change the `FROM` image, but keep this line after it. Also keep the line
`ENTRYPOINT ["/usr/local/bin/outershell-container-init"]`, which starts those
tools and has to run as root. `CMD` has no effect: publish servers with
`outerctl image backend upsert` instead. Those servers start with the image's
`ENV`.

Once you've recorded a change in the Dockerfile, make the same change in the
running container too, so the user can use it right away. For example, install
the same packages, write the same configuration, create the same folders, and
start or restart the affected service. The Dockerfile is still the source of
truth: a change made only in the running container isn't finished.

There are two good ways to finish a change:

1. Preferably, update the Dockerfile and make the same change in the running
   container. Tell the user it's available now, and that future rebuilds will
   keep it.
2. Ask the user to rebuild the container, when making the change live is
   impossible, unsafe, or much harder than rebuilding. Explain why it needs a
   rebuild.

Don't make the user rebuild just because the Dockerfile changed. Build-only
instructions such as `COPY`, `ENV`, `USER`, and `VOLUME` may need a rebuild, but
when there's a safe way to get the same effect at runtime, do that. Don't run
Docker, `container`, or any other container engine from inside this container.

Folder mounts, persistent volumes, environment variables, and secrets are
settings that Outer Shell owns. Don't add, remove, or change host mounts from
inside the container. Treat folders the user mounted as their data, and change
what's in them only when the request calls for it. Never put credentials or
other secrets in the Dockerfile or image.

## Publish tools in Outer Shell

Outer Shell's support is installed in this image. Declare the tools you publish
with `outerctl image` commands in the Dockerfile, so they come back after every
rebuild:

- `outerctl image backend upsert` and `outerctl image endpoint upsert` publish
  a server and its endpoints, such as a web app or an outerframe app. They take
  the options of `outerctl backend upsert` and `outerctl endpoint upsert`.
- `outerctl image add-command` publishes a command line tool, with a launch
  command the user can copy from Outer Shell.

Read `/usr/local/share/outershell/OUTERCTL.md` before adding or changing a
published tool. Use stable, descriptive IDs. Give icon files by absolute path
with `--icon-path`; there's no set of built-in icon names.

After editing the Dockerfile, summarize the change, and anything you also did in
the running container. Ask the user to rebuild the container (**Edit Container…
→ Save & rebuild** in Outer Shell) only when you couldn't reasonably make the
change live. Don't say a newly declared app or command is available until it's
been published, in the running container or by a rebuild.
