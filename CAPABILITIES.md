# Protocol capabilities

OpenGit speaks git's protocol **version 0**, the original protocol. It does not
ask for version 1 or 2. It clones and fetches but has no push, so push
capabilities do not apply.

OpenGit reads the capabilities the server offers but does not check them yet:
it requests the ones it uses whether or not the server offers them.

## Version 0 and 1: fetch (`git-upload-pack`)

| Capability | Supported | Notes |
|---|---|---|
| `multi_ack` | No | `multi_ack_detailed` is used instead |
| `multi_ack_detailed` | Yes | Fetch sends its `have` lines at once, then reads the `ACK`s |
| `no-done` | Requested | Not used, OpenGit sends `done` after its `have` lines |
| `thin-pack` | No | Not requested, so a pack holds every delta's base |
| `side-band` | No | No fallback if the server lacks `side-band-64k` |
| `side-band-64k` | Yes | Pack data, progress and errors |
| `ofs-delta` | Yes | `REF_DELTA` packs are read too |
| `agent` | Yes | Sends `agent=opengit/0.0.1-pre`. The server's is ignored |
| `symref` | Yes | `HEAD`'s branch, for the checkout |
| `shallow` | No | No `--depth` |
| `deepen-since` | Requested | Not used, no `--shallow-since` |
| `deepen-not` | Requested | Not used, no `--shallow-exclude` |
| `deepen-relative` | No | |
| `no-progress` | No | Progress is always requested (see #22) |
| `include-tag` | Yes | Fetch stores new tags that point into the pack |
| `allow-tip-sha1-in-want` | No | |
| `allow-reachable-sha1-in-want` | No | |
| `filter` | No | No partial clone |
| `object-format` | No | SHA-1 only, no SHA-256 repositories |
| `session-id` | No | |

## Version 0 and 1: push (`git-receive-pack`)

Not supported, as OpenGit has no push: `report-status`, `report-status-v2`,
`delete-refs`, `quiet`, `atomic`, `push-options`, `push-cert`.

## Version 2

Not supported. OpenGit sends neither the `Git-Protocol: version=2` HTTP header
nor `GIT_PROTOCOL=version=2` over SSH.

| Capability | Supported | Notes |
|---|---|---|
| `agent` | No | |
| `ls-refs` | No | With `ref-prefix`, would skip refs a clone doesn't want |
| `fetch` | No | Including `shallow`, `filter`, `ref-in-want`, `sideband-all`, `packfile-uris` and `wait-for-done` |
| `server-option` | No | |
| `object-format` | No | |
| `session-id` | No | |
| `object-info` | No | |
| `bundle-uri` | No | |
