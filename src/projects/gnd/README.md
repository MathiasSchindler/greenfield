# GND search service

A standalone, read-only search service for the German National Library's
[Integrated Authority File (GND)](https://www.dnb.de/EN/Professionell/Metadatendienste/metadatendienste_node.html).
DNB releases the data under [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/).
This prototype serves a local snapshot, not the live DNB catalog. The
record view includes descriptions, dates, names, linked authorities,
external references, and retained RDF properties. It also links to the
original and does not attempt to reproduce the entire RDF graph.

## Run locally

From the repository root, with the Greenfield native build tools
(Clang and the in-tree macOS linker or `ld.lld` on Linux), `xxd`, and
Node.js 22+ for build-time Unicode tables and tests:

```sh
make -C src/projects/gnd index
make -C src/projects/gnd serve
```

Open [http://127.0.0.1:18084/](http://127.0.0.1:18084/). The importer reads
`data/gnd/authorities-gnd_lds.rdf.gz` without unpacking it to a separate file.
It is a freestanding native executable with no libc, SQLite, compression
library, or XML library. Node generates Unicode tables at build time; it
does not participate in the conversion. The converter reads a single gzip
member, checks its trailer, and accepts the subset of RDF/XML used by the
DNB dump (no DTDs or general RDF graph transformation).

It builds `build/gnd/gnd.gnd` offline and replaces the previous snapshot
only after a successful import. Use `make -C src/projects/gnd index` to
replace a previous SQLite-based deployment; the server does not read
old SQLite files. New imports write compact v2 snapshots. The native
server and guest disk mode still read legacy v1 files. Restart after
rebuilding; a running server does not switch to a newer snapshot. Override `DUMP`,
`INDEX`, `BUILD`, or `PORT` on the Make command line. The importer accepts
an optional positive record limit for a sample; `/health` identifies
partial snapshots. The limit counts source descriptions; multiple
descriptions of the same GND ID are combined. A forcibly interrupted
import can leave `INDEX.tmp`; remove that staging file only after the
importer has stopped. `make -C src/projects/gnd check` uses a generated
fixture and does not need the bulk dump.

## Search

Search preferred and variant names with all terms required, or look up a
GND ID. Search ignores case and strips combining marks. Select prefix search for
an incomplete final term of at least three characters. Results appear in
snapshot order, not relevance order. It retains direct GND literals and
links, selected crosswalk links and record metadata, and the values in
ordered RDF lists. Links to other indexed authorities resolve to their
names. There is no arbitrary RDF, SPARQL, or full-text document search.
The record view puts field labels beside their values and uses up to
three columns on wide screens. Search rows show the record's ID and type
alongside the name where space allows.

| Endpoint | Purpose |
|---|---|
| `/` | HTML search form and results |
| `/record/1-2` | HTML record page |
| `/api/search?q=Munchen&limit=20` | JSON results with a `next` cursor, or `null` at the end |
| `/api/record/1-2` | JSON record with preferred and variant names and retained properties |
| `/health` | Snapshot size, readiness, queue depth, and request counters |

Use the returned `next` value as `after` with the same search terms and
prefix flag. Cursors are valid only for the current snapshot. Search pages
are bounded to 50 records and eight terms; no total-hit count is calculated.
`prefix=1` enables the optional prefix search. The server asks for a more
specific query if it would expand to more than 512 dictionary terms or
exceed the posting-list work budget (`422`). A single-term prefix page
merges the matching posting lists with a bounded heap, emitting each row
once in snapshot order even when several terms match that row.

With the full index and server running, run
`node src/projects/gnd/bench.mjs http://127.0.0.1:18084 2000 8`
for a bounded warm-cache loopback test. It checks the responses from a
fixed mix of name, prefix, and identifier queries. It is not a cold
storage or public-ingress benchmark. Pass the snapshot path as the
last argument to test distinct record lookups spread across the row
directory instead. Add `--prefix-tail` after that path to interleave
record lookups with paged, broad-prefix queries; `recordP99Ms` measures
just the record lookups in that mixed run. The reported `responseSha256`
can be compared across builds for the same workload and snapshot.

## Hosting and kernel scope

The server is freestanding C and requires no JavaScript runtime. It binds
to loopback and uses Greenfield's [arenas](../../../docs/memory.md) and
[executor and completion-based I/O](../../../docs/threading.md). The main
thread owns the socket loop and passes bounded batches of ready requests
to `par_for`. Each request gets an exclusive arena and output buffer;
the immutable snapshot is mapped read-only and shared. The loop does
not turn while a batch executes. On a cold snapshot, file-backed page
faults can therefore delay other requests in the same batch.

`GND_WORKERS` sets the executor width for `make serve` (four by default).
When running `build/gnd/gnd-server` directly, use the runtime's `WORKERS`
setting. The service bounds connections, request and response sizes,
and posting-list work. It cancels expired socket I/O and waits for both
completions before releasing that connection slot. Replace snapshots by
rename and restart the service; do not edit or truncate a mapped file.

The HTTP loop owns a fixed-size response cache (about 8 MiB). It admits
successful record pages and first search pages only on a second eligible
miss, and only if the body fits in 32 KiB. Keys are exact request targets,
including the route and query string. One-off requests do not evict cached
bodies; errors and subsequent search pages are not cached. Bodies expire
when the server restarts with a new snapshot. Pass `--no-cache` after the
port on either server to disable it.

`/health` reports `cacheHits`, `cacheAdmitted`, and sampled mean times for
uncached requests: boot-CPU or native search, record reads and decoding,
other response-building work, and time from request preparation to send
submission. Delegated AP search time is not included in the search mean.
The HTML and JSON writers copy safe ASCII runs directly; escaping and
Unicode composition still use the full character path.

## Run in Greenfield

The guest's default TCP event loop is unchanged. For an experimental,
read-only, IPv4 service, start `gnd 18084 --loops=4 &` on a guest with four
online CPUs and the modern VirtIO profiles. `--loops=N` pins one TCP and
I/O loop per CPU, shares the loaded index, and keeps connection state,
request arenas and caches private. It cannot be combined with `--ap` or
`--bench-search`. The test profile does not do shared-loop IPv6 or
recover from a lost link in place. A cold read sleeps its CPU until the
block queue signals completion; it still blocks its own loop, not the
other loops. Use the default mode where IPv6 or link recovery is needed.

Run `make kernel-gnd-latency KERNEL_CPUS=4 KERNEL_TIMEOUT=70
GND_SNAPSHOT=build/gnd/gnd-compact.gnd` to compare 1, 2 and 4 loops
over direct Ethernet with the full compact snapshot. It measures a
short offered-rate ladder and a separate warm/cold test with throttled
storage. See the [latency and SMP results](../kernel/docs/network.md#latency-and-smp-experiments)
before choosing a width.

The guest serves the same snapshot and routes in the QEMU Multiboot
profile. With the full `build/gnd/gnd.gnd` snapshot already built:

```sh
make kernel-gnd-run
```

At the guest prompt run `gnd 18084 &` and open
[http://127.0.0.1:18084/](http://127.0.0.1:18084/) on the host. Run
`shutdown` at the guest prompt to stop QEMU. `GND_SNAPSHOT` overrides
the input file; `KERNEL_GND_PORT` overrides the host and guest port
(pass the same port to `gnd`), and `KERNEL_GND_RAM` defaults to `2G`.
The command stages a sector-padded disk copy, using a clone where the
host supports it. On macOS, the staging tool uses the native APFS clone
path instead of Node's copy fallback. On filesystems that cannot clone,
copying the snapshot can take longer than booting the guest. The
original snapshot is not attached or modified.

The guest loads the search index into RAM and reads descriptions through
a 2 MiB block-data cache. It uses six HTTP slots and one request arena,
reused serially on the boot CPU. Modern `virtio-blk` reads use MSI-X and
remain bounded and synchronous; a slow miss can delay other clients.
Ready responses are submitted individually, and the guest can pump TCP
between builds instead of waiting for the whole batch (`earlyFlushes` in
`/health`). Long individual requests are still not preempted by the HTTP
loop.
There is no guest filesystem or demand paging. It is not a physical SSD
or public-service test.

Plain `make kernel-gnd-run` does not select full-catalog RAM mode. For
that mode, use a compact v2 snapshot and give the guest 7 GiB. If the
compact file already exists, skip the first command:

```sh
make -C src/projects/gnd index INDEX=../../../build/gnd/gnd-compact.gnd
make kernel-gnd-run KERNEL_GND_RAM=7G GND_SNAPSHOT=build/gnd/gnd-compact.gnd
```

In the guest, run `gnd 18084 --ram &`. The read-only disk is used to
load the index and record bodies before opening the listener. Subsequent
requests use those resident bytes and do not use the block cache or disk.
`/health` reports `snapshotVersion`, `snapshotBytes`,
`residentSnapshotBytes` (snapshot payload, excluding kernel and server
overhead), and request-time `blockReads`. Without `--ram`, the compact
index and its search summaries reside in RAM and full records are read
on demand. The full compact index is larger than 1 GiB; use the default
2 GiB guest profile for compact disk mode.

To try shared-memory secondary-CPU (AP) search, boot with
`make kernel-gnd-run KERNEL_CPUS=4` and run `gnd 18084 --ap &` in the
guest. The shared executor runs batches of index searches in the same
address space on the immutable index. Single requests search locally;
HTTP, record reads, and rendering stay on the boot CPU. The old AP RPC
worker image is no longer used.
`/health` reports `apWorkers`, `apCpuMask`, `apSearches`, `apFailures`,
`apFallbacks`, and `apParallelBatches`, plus the guest TCP admission
counters `tcpPayloadFull` and `tcpBacklogFull`. Serial mode remains the
default.

Run the sample and full-snapshot checks from the repository root:

```sh
make kernel-gnd-check KERNEL_TIMEOUT=25
KERNEL_GND_AP=1 make kernel-gnd-check KERNEL_CPUS=4 KERNEL_TIMEOUT=25
KERNEL_GND_BENCH=1 make kernel-gnd-check KERNEL_CPUS=4 GND_SNAPSHOT=build/gnd/gnd.gnd KERNEL_TIMEOUT=60
KERNEL_GND_BENCH=1 KERNEL_GND_AP=1 KERNEL_GND_CACHE=0 make kernel-gnd-check KERNEL_CPUS=4 GND_SNAPSHOT=build/gnd/gnd.gnd KERNEL_TIMEOUT=60
KERNEL_GND_BENCH=1 KERNEL_GND_ADVANCED=1 KERNEL_GND_RAM_MODE=1 make kernel-gnd-check KERNEL_GND_RAM=7G GND_SNAPSHOT=build/gnd/gnd-compact.gnd KERNEL_TIMEOUT=100
KERNEL_GND_SEARCH_SCALE=1 make kernel-gnd-check GND_SNAPSHOT=build/gnd/gnd.gnd KERNEL_TIMEOUT=100
```

The full check reports the first record with an empty **guest** block
cache and repeats against the warm cache. The host page cache is not
flushed. The optional throughput test uses the same fixed query mix as
the native benchmark, with four clients. Compare `searchSha256` between
serial and AP runs to check ID, multi-term, prefix, pagination, and
empty-result response parity.
The search-scale check times 8,192 deterministic index searches on one,
two and four guest CPUs and checks for identical results at every width.
It excludes HTTP, rendering, block reads, and index loading; it does not
predict mixed HTTP throughput.

On the full 10.46-million-record snapshot, compact v2 uses 6.56 GB
(6.11 GiB), down from 8.49 GB (7.91 GiB). The index grows to 1.23 GB
because it includes the search projections. A matched comparison used
the same single-vCPU, 7 GiB QEMU TCG configuration and four HTTP clients:

| Snapshot mode | Mixed requests/s (p99) | Spread record requests/s (p99) |
| --- | ---: | ---: |
| Legacy, disk-backed | 2,309 (3.39 ms) | 3,745 (1.99 ms) |
| Compact, disk-backed | 5,066 (1.10 ms) | 5,813 (1.18 ms) |
| Compact, all RAM | 5,063 (1.17 ms) | 9,373 (0.97 ms) |

The mixed run used 2,000 requests; the spread run used 512 distinct
records. The API response digests matched across modes. RAM startup
took about 16 seconds and no request accessed the disk after startup.
Repeat runs showed the same direction of change, though some disk-mode
attempts hit intermittent connection resets. The host page cache was not
flushed; these are not production capacity figures.

On the compact all-RAM snapshot, a separate benchmark compared the
original server with the rendering, send scheduling, and prefix changes,
with and without the response cache. These are medians of three runs in
the same single-vCPU, 7 GiB QEMU guest with four preconnected clients:

| Workload | Original req/s (p99) | Optimized, no cache | Optimized, cache on |
| --- | ---: | ---: | ---: |
| 960 repeated mixed requests | 5,262 (1.10 ms) | 8,116 (0.68 ms) | 15,626 (0.57 ms) |
| 512 distinct record lookups | 9,566 (0.84 ms) | 13,538 (0.80 ms) | 11,867 (0.84 ms) |
| 512 interleaved record and broad-prefix requests | 2,529 (3.40 ms) | 4,713 (1.51 ms) | 4,795 (1.44 ms) |

JSON response digests matched across all builds. The repeated mix hit the
cache 957 times; the other workloads got almost no hits. Disable the
cache when optimizing for a stream of distinct records. Record p99 in
the interleaved workload fell from 2.95 ms to 1.33 ms with the default
optimized build.

On the legacy 10.46-million-record snapshot under four-vCPU QEMU TCG with 1 GiB
RAM, three paired runs of 2,000 mixed requests each gave these medians:

| Guest search mode | Requests/s | p50 | p99 |
| --- | ---: | ---: | ---: |
| Boot CPU | 2,385 | 1.63 ms | 2.23 ms |
| Three isolated AP workers | 2,254 | 1.72 ms | 2.31 ms |

AP mode used all three workers but did not improve this workload. It adds
dispatch and collection to searches while the same boot CPU still handles
HTTP and record reads. These are QEMU loopback measurements, not a
production capacity estimate. Two additional AP attempts saw a TCP
connection reset; the reset did not recur in the final checks and its
cause was not established.

## Snapshot layout

Both versions use little-endian integers and a fixed 128-byte header
containing the version, record count, sample flag, and index ranges.
The file body stores RDF descriptions as length-prefixed, typed fields.
Descriptions for the same ID form a backward chain, with a separate offset
for the preferred description. Version 2 shrinks the per-field header
from eight bytes to four and stores common resource URI prefixes as
three-bit codes. Full resource values are reconstructed on read. Literal
values are not prefix-encoded, and field order is preserved.

The index contains a packed-ID hash table, a fixed-stride record directory,
a byte-sorted term dictionary, and flat, sorted `u32` posting lists.
Dictionary ranges support prefix lookup; single-list pages seek once and
scan contiguously, while multi-term queries intersect with seeks.
Version 2 appends a row-to-summary directory and a compact projection of
preferred names and types. Search results and linked labels can use that
projection without parsing or fetching the full descriptions. Host
workers share the mapped index; the guest loads the same layout into a
private index region.
