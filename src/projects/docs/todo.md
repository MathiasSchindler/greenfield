# La Suite Docs proof of concept in freestanding C11

## Goal and boundaries

Build a proof-of-concept replacement for the core [La Suite Docs](https://lasuite.numerique.gouv.fr/produits/docs) workflow: write a document together, share it with a reader or editor, and take a copy away. Work in UTF-8 Markdown source and export a plain `.md` file. This is not a drop-in replacement for [upstream Docs](https://github.com/suitenumerique/docs); it does not aim for feature or data-format compatibility.

- **Application code:** zero third-party packages and no linked libc. Reuse Greenfield as first-party source. A clean build needs a pinned compiler/linker and `make`, but no `pip`, `npm`, package restore, or CDN assets. The OS, browser APIs, GitHub OAuth, and the HTTPS infrastructure used by a particular deployment are external requirements, not part of the zero-package claim. Native TLS is a separate, gated milestone.
- **Browser:** handwritten HTML, CSS, and JavaScript around Wasm. JavaScript provides the native text area, selection, clipboard, input method events, IndexedDB, and WebSocket. The C core owns the text model and operations.
- **Server:** one freestanding native C process, one event loop, and local files. It validates and stores operations, controls access, and delivers updates; it never renders Markdown. No database server, Redis, or per-client threads. Start on loopback and use test documents only until the deployment gates pass.
- **Deferred beyond this roadmap:** unrestricted rich-text editing, attachments, office/PDF exports, AI, and multi-server deployment.

## Source layout

- [`client/`](client/) holds the browser UI, Markdown renderer, and Wasm entry points.
- [`server/`](server/) holds the native HTTP and WebSocket service.
- [`core/`](core/) holds the document model compiled for both the server and the browser.
- [`tests/`](tests/) holds native and browser-code checks, the transport smoke test, and the benchmark.

Platform I/O stays in [`src/shared`](../../shared).

## Milestone 0: Prove the Greenfield build and I/O path

- [x] **Build for macOS and Linux.** `make docs` targets macOS AArch64 locally. `make OS=linux ARCH=x86_64 docs` and `make OS=linux ARCH=aarch64 docs` cross-build and audit static ELF binaries with no imports. The x86-64 binary was verified on the Linux 6.8 experiment host; AArch64 has been cross-built and audited but not run. macOS x86-64 is not currently a Greenfield target. macOS Mach-O follows the [documented dyld boundary](../../../docs/memory.md#scope) with no explicit dylib imports or binds.
- [ ] **Keep platform code in [`src/shared`](../../shared).** Put the completion-based `Io` interface and its backends there. Keep syscall numbers, kernel structures, and OS or CPU ABI details in the shared platform code (`os_linux.c`, `os_macos.c`, and `arch_*.S` or sibling backend files). Select backends at build time; the server in `src/projects/docs` uses the same code and APIs on both systems, without platform branches. Encode wire and log records explicitly rather than writing native structs.
- [ ] **Build the editor core for native tests and `wasm32`.** Use the same C sources on both paths. Keep the Wasm host interface to explicit byte buffers and lengths, with no WASI and only allowlisted imports. Audit all targets for unresolved symbols and unexpected compiler helpers; supply any required memory helpers in project source rather than linking a runtime.
- [ ] **Apply [memory.md](../../../docs/memory.md#rules).** Use explicit ownership and lifetimes: a document arena, a bounded connection pool, and request scratch reached through `Ctx *`. Pass a destination arena for allocations that outlive a call. Never queue a scratch pointer for I/O. Put recover points before publishing state or submitting I/O; reject a request that exceeds its budget without leaving a partial edit.
- [x] **Apply [threading.md](../../../docs/threading.md#io).** The main thread owns the `Io`, document state, and all connections. No executor is needed for the PoC. The implemented subset is accept, receive/send, read/write/sync, and cancel/close. Use `epoll` on Linux and `kqueue` on macOS, with synchronous regular-file operations reported through the same completion API. The experiment host returned `ENOSYS` for `io_uring`; that backend remains planned. Keep each submitted operation and buffer alive until completion, and wait for both target and cancel completions before recycling their records.
- [ ] **Run the same smoke test on both hosts.** Accept a loopback connection, append one framed record, sync it, then reply. Restart and replay the record. Disconnect a client with a receive pending and check that draining completions makes its slot reusable. Check that a log fixture written on either OS replays on the other. Run this first on the Mac, then on the remote Linux host; a successful cross-build alone does not verify runtime support.

**macOS smoke test:** `make docs-smoke` builds [`smoke.c`](tests/smoke.c) with the [project linker](../../linker), audits the Mach-O binary, and runs two passes against the same temporary log. The server listens only on IPv4 loopback. It cancels a pending receive on the first connection, then appends a length-prefixed record from the second and replies only after `F_FULLFSYNC` succeeds. The test checks the reply, log bytes, replay count after restart, and rejection of a truncated log. This is a transport and durability test, not the editor protocol.

## Milestone 1: One shared Markdown document in two tabs

- [x] **Use RGA.** The [C core](core/doc.c) implements the same RGA on the server and in Wasm. Each editor instance has a random 64-bit replica ID. An insertion creates a chain of Unicode scalars with IDs `(Lamport tick, replica, part)`. The first scalar names the original predecessor; subsequent scalars follow the previous scalar in the chain. Traverse child branches in descending ID order. Concurrent deletions tombstone only the IDs they name, not concurrent insertions. An unknown predecessor or deletion target is rejected; clients replay first, then submit pending operations in causal order. The log cursor has no effect on merge order.
- [x] **Use an ordinary text area.** The [browser host](client/app.js) maps UTF-16 selections to atom IDs, preserves caret anchors across remote updates, defers rendering during IME composition, and exports the visible draft as Markdown.
- [x] **Preview Markdown in the browser.** The first-party [renderer](client/markdown.mjs) follows [CommonMark 0.31.2](https://spec.commonmark.org/0.31.2/) for headings, emphasis, lists, quotes, links, references, and code. This is a safe preview, not an unrestricted HTML export: raw HTML is shown literally, links allow only HTTP(S), `mailto:` and relative destinations, and image previews make a request only when clicked. Preview output is never stored or synced. `make docs-check` runs preview fixtures as well as the existing sync tests.
- [x] **Open in Visual mode.** Edit single-line paragraphs, ATX headings, and simple list items in [Visual](client/visual.mjs), including from an empty document. The toolbar formats selected text as bold or italic across inline styles in the same block and toggles a block between paragraph, heading, and bulleted list. The view maps supported edits to ranges in the original Markdown and sends them through the same RGA path as Source. Visual retains trailing spaces while you type, even when the read-only preview omits them. Complex blocks have an in-place **Edit Markdown** action. If another edit arrives, keep the draft visible but prevent saving it over newer content. Use Source to edit across blocks.
- [x] **Edit nested lists.** Use **Bulleted list** or **Numbered list** to start a list. **Enter** continues the list, and **Tab** / **Shift+Tab** (or **Indent** / **Outdent**) move items between levels. Use Source for list items with multiline bodies or other constructs that Visual cannot safely map.
- [x] **Run one loopback sync server.** The [native server](server/server.c) validates operations, appends and durably syncs them before broadcasting, and rejects a reused operation ID if the bytes differ. It truncates only an incomplete tail at startup; full corrupt records prevent startup. Storage errors stop new writes.
- [x] **Reconnect with a durable browser outbox.** IndexedDB stores pending operations before they are sent. On reload the editor replays server records, restores unsent operations, and resends them with their original IDs. Each tab uses its own WebSocket. The application still needs the server to load the page after a reload.

**Done when:** two tabs can edit the same document without reloading. Disconnect one, edit in both, and reconnect: both must converge without losing independent edits or duplicating a retry, including when a durable acknowledgement was lost. Reload a tab with pending edits and restart the server; a fresh tab must recover the same Markdown. Test concurrent inserts at the same location, deletes, duplicate delivery, emoji and non-Latin input, and interruption during an append.

### Run on macOS AArch64

```sh
make docs
log=$(mktemp -t greenfield-docs)
build/macos/aarch64/release/docs_server "$log" 8080
```

Open the URL printed by the running process, not a URL from an earlier preview. The header shows the document's download name (`shared.md`); sync status is in the footer. Begin writing in Visual, or click **Switch to Source** to edit the Markdown directly. In Source, type `# Heading` (with a space) to see the read-only preview update next to the editor, or below it on a narrow screen. To try offline merge, click **Work offline** in one tab, edit in both, then click **Reconnect** or reload the offline tab. For restart experiments reuse both the existing log and the same port; use a different port for a different log so the browser does not share its outbox. The build uses Clang, `wasm-ld`, `xxd`, and the project linker. `make docs-check` also uses Node (with a built-in WebSocket client) to run the native/Wasm fixtures, check Wasm imports, and verify durable replay and a lost-ack retry.

### v1 format and limits

All integers are big-endian. An operation contains its 12-byte key (`u32` tick and `u64` replica), a 16-byte predecessor ID (key followed by `u32` part, or all zeros for the root), a `u16` deletion count, and a `u16` UTF-8 byte length. Deletion IDs and inserted UTF-8 follow the header. Line endings are LF. The journal stores `DCR1`, `u32` payload length, `u32` FNV-1a checksum, then operation bytes. The checksum detects accidental corruption; it is not authentication.

`/sync` uses unfragmented binary WebSocket messages: `1` + version `1` + cursor (`u32`) resumes, `2` + operation submits, `3` + cursor + operation delivers a durable record, `4` ends initial replay, `5` + operation key acknowledges an exact retry, and `6` + error code reports a rejected edit. The PoC caps retained history at 16,384 inserted scalars (including tombstones), 32,768 operations, 16 MiB of journal, and eight simultaneous sockets. An operation can insert at most 65,535 UTF-8 bytes; larger wire frames are supported when an operation deletes or replaces a large range. Existing journals still replay. Reload browser tabs after upgrading so they use the matching client limits. The service must remain on loopback on both operating systems.

Resume version `2` uses the same durable frames and opts into ephemeral presence messages: `7` + connected editor count (`u8`). The count includes all subscribed tabs, even version `1` clients, and excludes HTTP requests and WebSockets that have not joined. Version `1` clients do not receive presence messages. Presence does not advance the replay cursor or enter the journal.

### Try the Linux build privately

On the Linux host, run the matching ELF binary as an unprivileged user with a writable, existing journal and a free port, for example `./docs_server experiment.log 18443`. Use a disposable journal. From the client machine, forward the **same port** with `ssh -N -L 127.0.0.1:18443:127.0.0.1:18443 SERVER`, replacing `SERVER` with the SSH destination. Open `http://127.0.0.1:18443/`. SSH encrypts the connection between machines; Docs only listens on remote loopback and checks the port in the Host and WebSocket Origin headers. Do not open the port to the public network.

## Milestone 2: GitHub sign-in, ownership, and sharing

**GitHub authenticates people; the app authorizes document access.** Use GitHub's [OAuth web application flow](https://docs.github.com/en/apps/oauth-apps/building-oauth-apps/authorizing-oauth-apps#web-application-flow), not GitHub Actions OIDC. Exchange the code on the trusted server side, verify the callback state, use PKCE where supported, then fetch [the authenticated user](https://docs.github.com/en/rest/users/users#get-the-authenticated-user). Request no repository or private-profile permissions. Store the numeric GitHub account ID as the principal and treat the username as a display label. Resolve typed handles to IDs when adding collaborators so that a future username change does not transfer access. GitHub accounts do not need to sign in before being invited.

Issue your own revocable, expiring session cookie (`Secure`, `HttpOnly`, `SameSite=Lax`). Keep GitHub tokens out of browser JavaScript and Wasm; discard them after identity lookup if the app has no other GitHub API work on the user's behalf. For a hosted pilot, use a reviewed HTTPS terminator until the native TLS milestone passes its gates. OAuth remains separate from TLS termination: whether or not Docs terminates inbound TLS, outbound calls to GitHub must validate the chain and hostname. Use a reviewed outbound HTTPS client or broker for that path. If a separate component handles sign-in, accept identity assertions only over a private, authenticated interface, never from browser-supplied headers.

Add document creation with a stable ID, persisted owner and sharing metadata, and an isolated operation log. Bind pending browser edits to the account and document so signing in as someone else cannot silently resubmit them.

Recommended initial policy:

| Setting | Read | Edit |
| --- | --- | --- |
| Private (default) | Owner and individually invited readers or editors | Owner and individually invited editors |
| Any GitHub user | Anyone signed in through GitHub | Owner and individually invited editors |
| Everyone with the link | Anyone, including signed-out visitors | Owner and individually invited editors |

Only the owner changes sharing. Keep broad editing separate from broad visibility: if broad editing is needed later, consider signed-in GitHub users first, with rate limits and rollback, rather than enabling anonymous writes. Public links are not confidential.

**Done when:** the owner can create, share, and export a private document. Sharing changes persist and apply to both new and already-open connections. The server checks access before content delivery and writes, validates WebSocket origins, and protects cookie-authenticated state changes against CSRF. Test owner, invited reader, invited editor, other GitHub user, and signed-out visitor in separate browser contexts, including revocation on an active socket and isolation between two documents. Revocation stops future access; it cannot erase copies already downloaded.

## Milestone 3: Native TLS 1.3

The [TLS](../../shared/tls/) and [crypto](../../shared/crypto/) sources were adapted from the CC0 newos revision `5f37f985375dfb7e72de98e4b20944b10d411ec3`. They build directly with Greenfield; there is no newos checkout or TLS library dependency at build or run time.

- [x] **Port the inbound server path on macOS AArch64.** The TLS handshake and record layer consume bytes without owning sockets or waiting. The native server owns bounded per-connection buffers through completion and clears them when closing the connection. Handshake scratch uses `Ctx *`.
- [x] **Serve HTTPS and WSS on the same loopback origin.** Start `docs_server EXISTING_LOG [PORT] --tls CHAIN.der KEY.der`. `CHAIN.der` is a concatenation of certificate DER files, leaf first, with at most eight entries and 12 KiB total. `KEY.der` is the matching RSA-2048 private key in PKCS#1 DER form, not PKCS#8. Use a certificate valid for `127.0.0.1` and trust its issuer in the local client. Keep the key file private (`chmod 600`). For rotation, provision and verify the replacement pair, stop the server, and restart on the same port with the same journal and the replacement paths. Keep the previous pair for rollback. Without `--tls`, the existing HTTP/WS loopback mode is unchanged.
- [x] **Verify local interoperability.** `make docs-tls-check` runs X25519 and AES-GCM known-answer tests, rejects a bad record authentication tag, and uses OpenSSL only to provision temporary credentials for a Node TLS client. It exercises hostname/certificate validation, ALPN, TLS 1.2 rejection, incomplete handshakes, WSS reconnect/retry/restart, and mixed HTTPS/WSS load. Chromium also loaded the editor and durably saved an edit over WSS using a pinned test certificate in an isolated profile.
- [ ] **Gate native TLS outside loopback.** The initial profile is TLS 1.3, X25519, RSA-PSS/SHA-256 and AES-128-GCM with HTTP/1.1. It does not negotiate resumption, 0-RTT or client certificates and does not implement KeyUpdate or an outbound TLS client. Before non-loopback use, require independent security review (including side-channel and key handling), more fragmented-handshake and timeout/limit tests, target-platform verification, and a documented fallback to the reviewed terminator. For a hosted pilot use that reviewed terminator; do not expose this prototype directly.

### Try HTTPS locally

`EXISTING_LOG`, `CHAIN.der`, and `KEY.der` in the usage line are placeholders. `make docs` builds the server; it does not create these files. From the repository root, use the OpenSSL CLI to create a disposable document and a one-day loopback certificate:

```sh
(
    set -e
    umask 077
    tls_dir=$(mktemp -d "${TMPDIR:-/tmp}/docs-https.XXXXXX")
    openssl req -x509 -newkey rsa:2048 -nodes -days 1 -sha256 \
        -subj '/CN=Greenfield Docs local' -addext 'subjectAltName=IP:127.0.0.1' \
        -keyout "$tls_dir/key.pem" -out "$tls_dir/cert.pem"
    openssl x509 -in "$tls_dir/cert.pem" -outform DER -out "$tls_dir/chain.der"
    openssl rsa -in "$tls_dir/key.pem" -traditional -outform DER -out "$tls_dir/key.der"
    : >"$tls_dir/docs.log"
    printf 'Verify from another terminal:\n  curl --cacert "%s/cert.pem" https://127.0.0.1:8443/health\n' "$tls_dir"
    build/macos/aarch64/release/docs_server "$tls_dir/docs.log" 8443 \
        --tls "$tls_dir/chain.der" "$tls_dir/key.der"
)
```

The browser must trust `cert.pem` to open `https://127.0.0.1:8443/`; the printed `curl` command verifies HTTPS without changing system trust. When you are done, stop the server with Ctrl-C and remove the disposable directory if you no longer need its journal or credentials. To use an existing document, pass its actual journal path instead of `"$tls_dir/docs.log"`.

## Milestone 4: Performance and single-server pilot

`make docs-check` includes a [mixed-load regression](tests/check_concurrent.mjs) on loopback. Four WebSocket editors submit overlapping replacements, deletes, and inserts without waiting for one another while four HTTP requests fetch editor assets. Each replica applies its own edit optimistically, then verifies that its final text matches the other replicas. The test also checks idempotent retries, rejection of a reused operation ID with different content, and exact journal replay after restart. Request deadlines catch stalls; this test does not impose a latency target.

Run `make docs-browser-check` for [real-browser typing tests](tests/check_browser.mjs) with an installed Chrome or Chromium and a disposable journal. Set `DOCS_CHROME` to the browser executable if it is not in the default location. The check includes a 15,600-character fixture mixing lists, quotes, code, links, images, and Unicode, and verifies Visual edits, offline reconnect, overflow rejection, and exact restart replay. The native/Wasm and sync checks also exercise the operation cap and large delete frames.

Run `make docs-bench` for per-edit sync and `make docs-bench DOCS_BENCH_ARGS=--batch` for group commit on macOS AArch64. For HTTPS/WSS, use the paths from the local TLS setup:

```sh
NODE_EXTRA_CA_CERTS="$tls_dir/cert.pem" make docs-bench \
    DOCS_BENCH_ARGS="--tls \"$tls_dir/chain.der\" \"$tls_dir/key.der\""
```

Put `--reuse` first in `DOCS_BENCH_ARGS` to benchmark HTTP keep-alive (`--reuse --tls …` for HTTPS). The [benchmark](tests/bench.mjs) uses Node's built-in clients and temporary logs. It measures mixed HTML/Wasm requests over new TCP connections (including a full TLS handshake per HTTPS request) by default and counts reused sockets in keep-alive mode. The edit benchmark starts with 30 Markdown sections and mixes formatted inserts, replacements, deletions, and multiline Unicode inserts. It records durable acknowledgements, peer delivery, reconnects, and what happens when all eight slots are occupied. Throughput is the median of three trials and latency percentiles pool their samples. This is a local, closed-loop test, not a browser-rendering or internet benchmark.

The server reuses HTTP/1.1 connections by default for bodyless GETs, including HTTPS. It sends `Connection: close` on request or after 128 responses, and closes idle connections after five seconds. WebSocket connections are unaffected by the HTTP request cap.

### macOS performance and operating notes

- [x] **Measure server phases.** The loopback `GET /health` endpoint reports aggregate validation/apply, staging queue, write, sync, and durable-to-send times, plus edit, batch, send and timeout counts and the largest cursor lag observed while sending. Counters reset on restart and do not contain document text or credentials. Queue time starts after validation, not when a packet first reaches the OS; the benchmark also reports end-to-end acknowledgement latency.
- [x] **Offer bounded group commit.** Start `docs_server EXISTING_LOG [PORT] --batch` to collect up to eight edits or 64 KiB for up to 1 ms before submitting the batch. An edit larger than 64 KiB is committed alone. One journal writer preserves causal dependencies and cursor order; staged records are neither acknowledged nor broadcast until sync succeeds. The existing journal format is unchanged. Per-edit sync remains the default because it was faster with one editor.
- [x] **Offer adaptive group commit.** `--adaptive` uses the same bounds, but waits to fill a batch only if another live writer submitted an edit in the last 50 ms. The `/health` counter `timed_batches` reports how often a collection window was opened. Compare with `make docs-bench DOCS_BENCH_ARGS="--reuse --adaptive"`.
- [x] **Reduce slot bias without adding threads.** Rotate which slot the event loop services first. Incomplete HTTP requests or WebSocket handshakes expire five seconds after acceptance, and a pending send with no progress expires after five seconds. An incomplete WebSocket frame has five seconds from when the parser first waits for more bytes; a partial read does not extend that deadline. The cap remains eight accepted sockets; additional connections can wait in the OS backlog until a slot opens. Long-lived, subscribed editors do not expire simply for being idle.
- [ ] **Confirm on Linux.** Repeat the timing and mixed-load checks on the target server. Profile large documents before adding RGA indexes. Measure per-client latency and long-running slow-reader behavior before raising the connection cap.

Historical baseline on the Apple M4 Max release build, before the mixed-document workload, for 256 measured one-character edits per trial:

| Editors | Per-edit sync: edits/s | Group commit: edits/s | Per-edit sync: p95 ack | Group commit: p95 ack |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 238 | 177 | 4.34 ms | 6.50 ms |
| 2 | 246 | 388 | 9.00 ms | 6.02 ms |
| 4 | 244 | 764 | 18.62 ms | 6.13 ms |
| 8 | 247 | 1,611 | 34.23 ms | 5.83 ms |

At eight editors, group commit averaged 7.93 edits per sync; sync itself still averaged 3.90 ms. This build used a 131,500-byte native binary and 73,297 bytes of uncompressed browser assets, including a 3,146-byte Wasm module. There are no third-party application packages; Clang, `wasm-ld`, `xxd`, and the project linker are build tools, and Node is used for testing and benchmarking only.

For an offline backup, stop the server before copying its journal. To restore, copy the backup into a new private file, then start a local server with that file. Keep the original until the restored document is verified. `make docs-check` covers a lone edit, grouped mixed load, restart, the incomplete-connection deadline, and offline backup/restore. `make PROFILE=debug docs-check` adds simulated disk-full, sync-failure, and partial-write crash checks. After an uncertain sync, restart replays and syncs complete valid records before listening; an unacknowledged operation may therefore be present after restart, and an exact retry is deduplicated.

### Pilot gates

When using an HTTPS reverse proxy, translate only the exact configured public `Origin` to the loopback origin that Docs validates. Apply that translation to both asset requests and the WebSocket upgrade: browsers send `Origin` when loading JavaScript modules. Verify startup in a browser in addition to checking HTTPS and WebSockets separately.

- [ ] **Finish the pilot limit checks.** The current local server bounds each client to one receive and one send buffer (about 320 KiB each); the document, journal, and socket caps are described above. Verify real disk-full and sustained slow-reader behavior on the target system. Back up and restore sharing metadata once Milestone 2 exists, and check that permissions survive a restore.
- [ ] **Deploy one instance.** Verify the Linux I/O backend on the target server, pass the access-control checks, and use either the reviewed HTTPS terminator or native TLS after its separate gates pass. Document deployment, upgrade, and rollback. Log errors and expose bounded health and performance counters without logging document content or secrets.
- [ ] **Publish the comparison.** Report the verified application package count, native binary size, browser payload size, peak RSS, and edit-to-peer latency for a named test workload. List the build tools and deployment dependencies separately. Treat the roughly 2,900 upstream pip/npm dependencies as an unverified estimate; before quoting a measured total, pin the upstream commit and state how lockfile entries, transitive/dev packages, and duplicates are counted. Compare the smaller workflow, not feature parity.

## Milestone 5: Daily editing and document organization

- [ ] **Make documents easy to find and move.** Add a permission-filtered document list, editable titles and download names, Markdown import, and archive and restore. Keep stable document IDs and links when names change.
- [ ] **Make common edits predictable.** Visual handles multiline paste in paragraphs, cross-paragraph replacement, paragraph joins, and formatting-preserving splits directly. Ambiguous changes open an in-place Markdown editor. Visual undo/redo is local to the tab and clears when a collaborator edit arrives; extending that history safely across incoming edits is still planned. Continue testing keyboard navigation, selection, IME, and paste in both views.
- [x] **Add image support.** Insert and edit URL-based images in Visual mode, with editable alt text and standard Markdown image syntax. Load images only on request. The toolbar also inserts links and autolinks; editable occurrences offer their own controls next to the block.
- [x] **Show connected editors.** Display the document's connected-tab count in the footer, including the current tab.
- [ ] **Let people pick a display name.** Keep it as a bounded, user-chosen label for presence, not a verified identity. Give unnamed editors a guest label and a distinct color.
- [ ] **Show remote cursors and selections.** Use a labeled caret for where someone is typing and a lighter, temporary highlight for what they have selected. Anchor both to CRDT IDs so they move with concurrent edits. Rate-limit updates, clear stale presence on disconnect or timeout, and keep it out of Markdown, exports and the journal.
- [ ] **Highlight recent contributions.** Try a subtle, short-lived highlight for text a collaborator just changed. Keep it distinct from their live selection, so users can tell what was edited from what is merely selected. Leave durable authorship to document history rather than treating a chosen guest name as proof of who edited.
- [ ] **Add comments.** Anchor comments to document ranges separately from Markdown; if the referenced text is deleted, show the comment as detached. Defer nested documents until the flat list becomes hard to use.

## Milestone 6: History, recovery, and search

- [ ] **Expose document history.** Show saved revisions and allow an authorized editor to restore a revision as a new change rather than silently rewriting history. Verify that online and reconnecting clients converge after a restore.
- [ ] **Add snapshots only when replay cost justifies them.** Define recovery for outdated offline clients before compacting; do not discard operation IDs or CRDT anchors they may still reference. Verify restart from snapshot plus journal and backup/restore before enabling compaction.
- [ ] **Start search locally and keep it permission-aware.** Begin with in-document find and title search over documents the user can read. Add a rebuildable full-text index only if usage warrants it; test that revocation removes results and snippets.
