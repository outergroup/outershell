#!/usr/bin/env python3
"""Generate the public container instructions from the canonical docs."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--site", type=Path, help="outershell.org Jekyll source directory")
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
source = root / "Docs/ContainerAgentInstructions"
agent = (source / "AGENTS.md").read_text()
reference = (source / "OUTERCTL.md").read_text()

support = root / "Container/Support/share"
(support / "skills/outer-shell").mkdir(parents=True, exist_ok=True)
(support / "OUTERCTL.md").write_text(reference)
skill_header = """---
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

"""
skill_body = agent[agent.index("## Preserve the result"):]
(support / "skills/outer-shell/SKILL.md").write_text(skill_header + skill_body)
if args.site is None:
    raise SystemExit(0)
intro = """# Inside a container

This page is for installing software and registering endpoints from inside an
Outer Shell container, whether you edit its Dockerfile yourself or have a
coding agent do it. To register endpoints from the host, see
[outerctl and the socket API](https://outershell.org/api/).

## Connect to the container

In Outer Shell, open the container's gear menu, choose **Edit Container…**,
then **Coding agent**, pick **Inside container**, and copy the prompt. It
includes the SSH command and the command that enters this container. The
container terminal's **Copy SSH command** does the same. Run the whole command
from your computer: SSH to the host alone doesn't put you in the container.

If your coding agent already runs inside the container, work there directly.
Check the environment before installing anything. The rest of this page assumes
the image has Outer Shell's support, with `outerctl` installed.

"""
body = intro + agent.replace("# Outer Shell container", "## Configure the container", 1)
body = body.replace("Read `/usr/local/share/outershell/OUTERCTL.md` before adding or changing a\npublished tool.", "Read the publishing reference below before adding or changing a published tool.")
fenced = False
nested = []
for line in reference.splitlines(keepends=True):
    if line.startswith("```"):
        fenced = not fenced
    nested.append("#" + line if not fenced and line.startswith("#") else line)
body += "\n" + "".join(nested)
(args.site / "_reference/container-apps.md").write_text("---\nlayout: page\ntitle: Inside a container\nnav_order: 2\npermalink: /api/containers/\n---\n\n" + body)
