# Outer Shell container support image

Managed containers get Outer Shell's in-container tools from a small local
image named `outershell/support`. Dockerfiles copy it in right after `FROM`:

```dockerfile
FROM debian:bookworm
COPY --from=outershell/support /outershell-rootfs/ /
ENTRYPOINT ["/usr/local/bin/outershell-container-init"]
```

Each container provider builds the image on its own machine from this folder,
with the static Linux `outershelld`, `outerctl`, and `outershell-socket-bridge`
for the container engine's architecture placed in `bin/`. The provider appends
`LABEL org.outershell.support-context=<sha256 of the build context>` and
rebuilds the image under the same tag whenever that hash changes, so the tools
inside a container always match the host's Outer Shell.

Tests that use a real Docker engine set `OUTER_SHELL_CONTAINER_SUPPORT_IMAGE`
to a test-only tag. outershelld then builds that tag, and gives Docker builds
`--build-context outershell/support=docker-image://<tag>` so the `COPY` line
reads it, leaving the user's own `outershell/support` alone.

The same two lines work whether Outer Shell or someone else runs the container.
Providers don't override the image's entrypoint, user, or environment. The
entrypoint must run as root.

A Dockerfile in Outer Shell's own folder that has the `COPY` line and no
`ENTRYPOINT` gets one added to its end when it is built, along with `USER root`
if it needs it. For a folder the user registered, the build fails with a message
that gives the lines to add. A Dockerfile without the `COPY` line runs as it is,
without Outer Shell's tools.
