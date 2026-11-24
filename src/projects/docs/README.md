# Greenfield Docs

Greenfield Docs is a proof of concept for collaborative Markdown editing, inspired by [La Suite Docs](https://lasuite.numerique.gouv.fr/produits/docs). It is not a drop-in replacement. The server and document model are written in freestanding C11, without linking libc or a third-party library. The browser runs handwritten HTML, CSS, and JavaScript with a WebAssembly build of the same document model. There is no package restore, database server, or CDN.

## What works today

- **Visual and Source editing.** Visual mode opens by default and supports paragraphs, headings, bold, italic, and nested bulleted and numbered lists. Press Enter to continue a list, or use Tab and Shift+Tab to change its nesting level. Paste multiple lines, replace a selection across ordinary paragraphs, or join adjacent paragraphs without leaving Visual. Use the toolbar to insert links, autolinks, and images. Complex changes open an in-place Markdown editor rather than forcing a mode switch.
- **Local undo and redo.** Visual keeps this tab's recent edits in memory. An incoming collaborator edit clears the undo and redo history so those controls don't rewind someone else's work.
- **Whitespace stays in Source.** Switching views does not rewrite the Markdown. A new empty paragraph in Visual is local until you type into it; Enter in the middle of existing text still splits that paragraph immediately.
- **Markdown preview and export.** Source mode shows a live, client-side [CommonMark](https://commonmark.org/) preview. Raw HTML is shown as text. Click **Load image** in either view to display a linked image; the browser doesn't fetch it before then. **Download .md** exports the current Markdown.
- **Live collaboration and reconnect.** Clients can type into the same document in separate tabs. The footer counts connected tabs, including your own; it does not count distinct people. **Work offline** disconnects sync without closing the editor. IndexedDB retains pending edits; **Reconnect** replays missed edits and sends pending operations. The page itself still needs the server to load.
- **Durable storage.** The server syncs edits to an append-only journal before acknowledging or broadcasting them. It replays the journal on restart and tolerates an incomplete final record.

This prototype serves **one document per process**, with no sign-in or document permissions yet. Keep it on loopback and use test documents. Sharing permissions and other planned features are tracked in [todo.md](./todo.md).

## Architecture

| Area | Responsibility |
| --- | --- |
| [`client/`](./client/) | Visual editing, Markdown source and preview, browser selection and IME handling, IndexedDB outbox, and WebSocket sync. Rendering stays in the browser. |
| [`core/`](./core/) | Replicated Growable Array (RGA), compiled into the native server and into Wasm. Stable character IDs let concurrent inserts and deletes converge without relying on the arrival order of independent edits. |
| [`server/`](./server/) | One event loop serves embedded browser assets and the `/sync` WebSocket, validates edits, deduplicates retries, and commits them to the journal. The server understands text operations, not Markdown formatting. |
| [Platform adapters](./server/docs_platform.h) | The build links either the [hosted adapter](./server/platform_hosted.c) or the [Greenfield guest adapter](../../system/greenfield/docs_start.c) for TLS startup policy and platform diagnostics. |
| [`src/shared/`](../../shared/) | Greenfield's runtime and completion-based I/O. It uses `kqueue` on macOS and `epoll` on Linux. Optional inbound TLS 1.3 builds from the in-tree CC0 code adapted from newos. |
| [`tests/`](./tests/) | Native and Wasm checks, browser regressions, sync and recovery tests, TLS interoperability checks, and benchmarks. |

The server uses Greenfield's [memory](../../../docs/memory.md) and [threading](../../../docs/threading.md) conventions: explicit allocation and ownership, bounded buffers, and no threads per connection. The PoC limits are eight simultaneous sockets, 32,768 operations, 16,384 inserted Unicode scalars including deleted ones, and a 16 MiB journal. Deleting text does not reclaim history capacity.

## Build and run

Run the commands below from the repository root. Build tools are `make`, Clang, `wasm-ld`, `xxd`, and `sha256sum` or `shasum`. The Linux build also needs `ld.lld`, `llvm-nm`, and `llvm-readelf`. The macOS build uses the [in-tree linker](../../linker/); a fresh tree without a retained linker seed needs the one-time [macOS linker bootstrap](../../../docs/tutorial/README.md).

### macOS AArch64

```sh
make docs
journal="$HOME/.local/state/greenfield-docs/shared.log"
(umask 077; mkdir -p "$(dirname "$journal")" && touch "$journal")
build/macos/aarch64/release/docs_server "$journal" 18443
```

Open the printed URL, normally [http://127.0.0.1:18443/](http://127.0.0.1:18443/), in two tabs. Type in one tab and watch it appear in the other. To test offline merging, click **Work offline** in one tab, edit both tabs, then click **Reconnect**.

### Linux

```sh
make OS=linux ARCH=x86_64 docs
```

Run `build/x86_64/release/docs_server` on a matching Linux host as an unprivileged user. Use the same journal setup and port argument as above. For Linux AArch64, use `ARCH=aarch64` and `build/aarch64/release/docs_server`. The x86-64 build has been run on Linux 6.8; the Linux AArch64 build has been cross-built and audited but not run. To reach a remote loopback instance, use the [private SSH forwarding instructions](./todo.md#try-the-linux-build-privately).

### Greenfield kernel guest

Run `make kernel-run KERNEL_NETWORK=docs`, type `docs` at the guest prompt, then open
[http://127.0.0.1:18443/](http://127.0.0.1:18443/) in two browser tabs.
This runs the real server inside the QEMU guest over virtio-net.
**The guest's journal is RAM-only, and the default profile uses HTTP.**
An [opt-in QEMU profile](../kernel/README.md#experimental-guest-httpswss)
uses the native Docs TLS implementation to terminate HTTPS and WSS inside
Greenfield. Use disposable documents and keep the port on host loopback.
See the [kernel instructions](../kernel/README.md#networking-and-docs)
for the browser test, port overrides, and restrictions.

### Storage and launch options on macOS and Linux

- **Journal:** The server requires an existing writable file. `touch` creates a blank journal if it doesn't exist, without truncating an existing one. Reuse the same journal and port after restart. Use a different port when switching to another journal so its browser outbox is separate.
- **Port:** Pass a free port, or use `0` to let the OS choose and print one.
- **Group commit:** Add `--batch` to let concurrent edits share a disk sync, or `--adaptive` to open a batching window only when another connection has recently submitted an edit. Without either flag, the server syncs each edit individually.
- **HTTPS/WSS:** Add `--tls CHAIN.der KEY.der` with files you have provisioned. The [local HTTPS quickstart](./todo.md#try-https-locally) shows how to generate a test certificate and RSA key. The OpenSSL CLI is used for that setup and TLS tests, not to build or run the server.
- **Backups:** Stop the server before copying its journal. A `.md` download preserves document text but not the collaborative history.

The HTML revalidates using an ETag. Its JavaScript modules and Wasm use
content-fingerprinted bundle URLs that browsers can reuse across navigations.
Unversioned asset URLs remain available and are not cached.

## Tests and benchmarks

| Command | What it exercises |
| --- | --- |
| `make docs-check` | Markdown rendering, native and Wasm document tests, concurrent edits, replay, and backup recovery. |
| `make docs-browser-check` | Real Chromium typing, selection, nested lists, IME, and synchronization, including offline editing and restart with a 15,600-character document. Set `DOCS_CHROME` if needed. |
| `make docs-tls-check` | TLS vectors and HTTPS/WSS interoperability with temporary credentials. |
| `make docs-bench` | Request throughput, durable latency for mixed edits on a 30-section Markdown document, and reconnect behavior. See the [benchmark options](./todo.md#milestone-4-performance-and-single-server-pilot) for TLS, keep-alive, and batching. |

Node.js is used only by tests and benchmarks; it is not required to build or run Docs. See [todo.md](./todo.md) for wire and journal formats, deployment gates, and the roadmap.
