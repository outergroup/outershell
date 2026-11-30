# Server-owned web layout

Outer Shell stores endpoint display names, pinned endpoints, endpoint list order,
and user/container card order on the server. This metadata is separate from the
registry's discovered service records, so discovery and container refreshes cannot
replace user choices. The record belongs to the daemon's user: all browsers using
that daemon share a layout, including its view of root services and containers.

## API

`GET /api/layout` reads the record. `POST /api/layout` replaces it using a
compare-and-swap revision. Both are proxied to outershelld (UI route IDs 11 and 12).
The content type is `application/octet-stream`; the format is:

- Bytes 0–7: ASCII `OSLAY002`.
- Bytes 8–15: unsigned 64-bit little-endian revision.
- Remaining bytes: four sections in order, with nothing after them.

The maximum total record size is 256 KiB. Integers are little-endian. A `string`
is a `UInt32` byte length followed by that many bytes of UTF-8 without NUL. A
`list` is a `UInt32` count followed by that many strings.

```text
pins:   UInt32 count, then for each group: string group ID, list of endpoint keys
order:  UInt32 count, then for each group: string group ID, list of endpoint keys
groups: list of group IDs
names:  UInt32 count, then for each endpoint: string endpoint key, string display name
```

GET on an uninitialized server returns revision 0 and four empty sections (32
bytes in all). POST must supply the revision it read. A successful write
increments the revision and returns the new record. A stale write returns HTTP 409 without modifying storage. Invalid framing,
encoding, or size returns 400. Storage failures and
corrupted existing records return 500; corrupt records are never reset silently.

Clients normally don't GET the layout. Every `/api/events` response that sets the
overview-changed flag also carries the current layout record, so watching clients
receive layout changes as notifications. GET remains for recovery, such as after a
409 or when an events response could not include the record.

Group IDs are `user`, `root`, and `container:<workspace-id>`. An endpoint key is a
sequence of fields, each written as its UTF-8 byte length in decimal, a colon, and
the field's text, with no separators (for example `4:host4:user11:com.example`…):

```text
host endpoint:      "host", scope, service ID, frontend ID (or its URL when it has no ID)
container endpoint: "container", workspace ID, service ID, frontend ID, socket path, URL
```

Container keys use internal frontend identities, not transient host relay
addresses. Clients compare keys as whole strings and never parse them. The web
client builds them in `hostBookmarkKey` and `containerBookmarkKey`, historical
names that do not imply a favorites feature.

Array position is the ordinal. A missing pin list uses the Files/Top defaults;
an empty list explicitly pins nothing. Unlisted endpoints/cards follow saved
entries in discovery order. The lists are small, so replacing an ordered array
is simpler than floating-point ranks, which eventually require rebalancing.
Missing endpoints are omitted from display without discarding saved preferences.

The daemon validates the whole record, including every string's encoding.

Records written before this format have the magic `OSLAY001` and a JSON body with
JSON endpoint keys. outershelld converts such a file when it starts, and the
Windows host converts the registry resource as it reads it. The revision is kept.
A record that cannot be converted is left unchanged. The conversion is in
`Backend/OuterShellLayoutLegacy.h`, and nothing else reads that format. Versions
of Outer Shell that predate it treat a converted record as corrupt.

The daemon writes `<registry-path>.layout` under an advisory lock, with mode 0600,
a temporary file, fsync, atomic rename, and directory fsync. No SQLite dependency
is introduced. Include this sidecar in backups of the registry.

## Web synchronization

The web client holds an in-memory cache only. Changes render optimistically;
failed writes restore the previous layout. Conflicts reload the server's layout
and ask the user to retry, rather than overwriting another client's changes.
Other open pages refresh the layout every two seconds while visible. Refreshes
are deferred during dragging or saving; older revisions never replace newer ones.

An uninitialized server uses the default layout until the first edit is saved.
The web client does not read or write browser storage. The one-time legacy layout
migration has been removed; existing server records remain unchanged.

## Verification

Compile outershelld using the same sources and libraries as
`Scripts/test_registry_list_responses.sh`, then run:

```sh
python3 Scripts/test_layout_storage.py /path/to/outershelld [/path/to/OuterShellBackend]
node Scripts/test_web_layout.cjs .
```

The storage test uses temporary state and sockets and covers revisions, concurrent
writers, malformed inputs, restart persistence, permissions, and corrupt-record
protection. Supplying the HTTP backend also tests GET/POST through `/api/layout`.
The web test covers empty-server defaults, cross-client updates, failed writes,
conflicts, stale responses, and the absence of browser storage access.
