# Greenfield AGRIS Specification

A technical specification for a standalone, read-only bibliographic search and
record service targeting the [FAO AGRIS](https://www.fao.org/agris/) catalog
(~16 million records).

The goal of this project is to demonstrate that an entire multi-million-record
bibliographic database can be compiled offline into a compact immutable snapshot
and served with predictable, sub-millisecond to low-millisecond latency—mostly
or entirely from RAM—on a single moderately sized desktop PC.

This is a read-only reference prototype built in freestanding C11 with no
external runtime dependencies, extending the design established by
[Greenfield GND](../gnd/README.md) and following Greenfield's
[memory](../../../docs/memory.md) and [threading](../../../docs/threading.md)
specifications.

---

## 1. Design Goals and Scope

### Goals

- **Single-machine simplicity:** Run the full ~16 million record AGRIS catalog
  on one ordinary desktop or small server (4–8 CPU cores, 16–32 GiB RAM, local
  NVMe SSD) with no database daemon, search cluster, JVM, or external cache.
- **RAM-first indexing:** Keep the ARN lookup directory, columnar metadata,
  vocabulary tables, and inverted search index resident in RAM so searches and
  record routing avoid random disk seeks.
- **Predictable latency under any access pattern:** Maintain flat memory usage
  and bounded CPU work per request whether traffic is interactive human
  browsing, high-concurrency API calls, or uncached scans spread uniformly across
  all 16 million records.
- **Minimal operational footprint:** Produce a single statically linked server
  executable and a single offline importer executable, serving an immutable
  snapshot file swapped atomically on restart.

### Non-goals

- Live editing, record submission, or incremental real-time indexing.
- Arbitrary RDF graph queries, SPARQL endpoints, or full-text PDF hosting.
- Machine-learning relevance ranking or personalized search.
- User accounts, sessions, or multi-tenant access control.
- Replacing FAO's authoritative AGRIS publishing pipeline; record pages link
  back to the canonical upstream AGRIS entry.

---

## 2. Target Hardware and Memory Profiles

The snapshot format supports two operating profiles on standard x86-64 or
AArch64 Linux/macOS hardware:

| Profile | Target RAM | What stays in RAM | What uses NVMe / page cache |
| --- | --- | --- | --- |
| **Compact (16 GiB PC)** | 16 GiB | ARN lookup table, columnar metadata, AGROVOC/vocabulary tables, inverted index, hot summary cache, fixed HTTP response cache | Compressed full record blocks (titles, authors, abstracts, citations), paged on demand via `mmap` or explicit block reads |
| **Full-RAM (32 GiB+ PC)** | 32 GiB+ | Entire snapshot (index + summaries + compressed full record blocks) | None after warm-up (zero disk I/O per request) |

### Estimated 16M-Record Footprint

Exact sizes depend on the AGRIS export subset and whether abstracts are indexed,
but back-of-the-envelope budgets for 16,000,000 records are:

| Snapshot section | Representation | Estimated size |
| --- | --- | ---: |
| ARN lookup table | Sorted compact hash / prefix table (`ARN → row_id`) | ~192–256 MiB |
| Columnar row metadata | Fixed 16–24 bytes/row (year, lang, type, block ID, offsets) | ~256–384 MiB |
| Vocabularies & AGROVOC | Interned URIs, language codes, AGROVOC concepts | ~32–64 MiB |
| Inverted index (titles, authors, AGROVOC) | Normalized term dictionary + delta-varint posting lists + skip pointers | ~2.5–4.5 GiB |
| Structured facet index | Year, language, document type, top AGROVOC bitsets/postings | ~200–400 MiB |
| Search summaries | Packed/block-compressed title + lead author + year + ARN | ~1.5–2.5 GiB |
| Full record payloads | 8–16 KiB independently compressed blocks (all authors, citations, links, abstracts) | ~4.5–8.0 GiB |
| **Total (index + facets + metadata)** | **Minimum hot working set** | **~3.2–5.6 GiB** |
| **Total (complete snapshot)** | **Full-RAM footprint** | **~9.2–16.1 GiB** |

Even with full abstracts retained in compressed blocks, the entire 16M-record
snapshot is expected to fit comfortably inside 16–32 GiB of RAM—and the hot
search structures fit easily in under 6 GiB, leaving ample headroom for OS page
cache on a 16 GiB desktop.

---

## 3. Data Model and Offline Import

### Source Data

The standalone importer (`agris-import`) reads official FAO AGRIS bibliographic
exports (e.g., AGRIS Application Profile XML / RDF / compressed bulk archives)
directly without requiring a relational database or third-party XML/compression
libraries.

Records are deduplicated and normalized into a canonical bibliographic view:

- **Identity:** Canonical ARN (AGRIS Record Number) and upstream URL.
- **Core citation:** Preferred and alternate titles (with ISO language tags),
  personal and corporate creators, publication year, publication venue/journal,
  volume/issue/pages, document type, and external identifiers (DOI, ISSN, ISBN).
- **Classification:** Language codes and interned AGROVOC subject concepts
  (URI/code + preferred label).
- **Abstracts & links:** Optional abstracts (stored in the full record tier,
  separated from search summaries) and external full-text/source links.

### Offline Snapshot Ordering

During import, records are assigned dense 32-bit `row_id`s (`0 .. N-1`) sorted
by:

```text
(publication_year DESC, canonical_arn ASC)
```

Sorting once at build time gives two major runtime benefits:

1. **Zero-cost recency ordering:** Intersecting sorted posting lists naturally
   emits newer publications first without sorting candidate sets at query time.
2. **Simple, stateless cursor pagination:** Any query resumes directly from
   `row_id > after` using skip pointers inside each posting list.

### Atomic Build and Replacement

1. `agris-import` builds the snapshot into a staging path (`agris.agris.tmp`),
   writing section checksums and a top-level header digest.
2. On success, the staging file is flushed and atomically renamed into place.
3. The server validates the header, version, bounds, and integrity metadata at
   startup. Updating to a newer snapshot is a clean process restart; a running
   server never mutates or reopens a live snapshot file.

---

## 4. Binary Snapshot Format (`.agris`)

The snapshot is a single little-endian, read-only file designed for direct
memory mapping with explicit bounds checks on every offset:

```text
+------------------------------------------------------------------+
| Header (256 bytes: magic, version, flags, record_count,          |
|         section directory, integrity digest)                     |
+------------------------------------------------------------------+
| ARN Lookup Table (compact open-addressed / MPH index → row_id)   |
+------------------------------------------------------------------+
| Columnar Row Table (fixed-width per-row metadata & locators)     |
+------------------------------------------------------------------+
| Interned Vocabularies (AGROVOC concepts, languages, URI prefixes)|
+------------------------------------------------------------------+
| Term Dictionary (sorted UTF-8 folded terms + posting offsets)    |
+------------------------------------------------------------------+
| Posting Lists (delta-varint row_ids with periodic skip entries)  |
+------------------------------------------------------------------+
| Facet Index (year, language, type, AGROVOC posting lists)        |
+------------------------------------------------------------------+
| Summary Blocks (compact title/author snippets for result pages)  |
+------------------------------------------------------------------+
| Full Record Blocks (8-16 KiB independently compressed blocks)    |
+------------------------------------------------------------------+
```

Key format invariants:

- **Two-tier payload separation:** Search result pages only read the columnar
  row table and compact summary blocks; full record blocks (long author lists,
  abstracts, extended metadata) are decompressed only for `/record/<ARN>` and
  `/api/record/<ARN>`.
- **Independent small blocks:** Full records are grouped into small
  independently compressed blocks (8–16 KiB uncompressed) so a random record
  lookup decompresses at most one small block instead of scanning a large
  stream.
- **No pointer swizzling:** All internal references are checked relative offsets
  or dense integer indices, allowing safe read-only `mmap` sharing across worker
  threads.
- **Optional abstract indexing flag:** By default, the inverted index covers
  titles, authors, identifiers, and AGROVOC descriptors to keep the RAM working
  set small. A build-time importer flag (`--index-abstracts`) can opt into
  abstract indexing on machines with 32+ GiB RAM.

---

## 5. Query Semantics and Work Bounds

### HTTP and JSON Endpoints

| Endpoint | Purpose |
| --- | --- |
| `GET /` | Minimal HTML search page and result list |
| `GET /record/<ARN>` | HTML bibliographic record view with canonical link to FAO AGRIS |
| `GET /api/search` | JSON search results with opaque `next` cursor (`null` at end) |
| `GET /api/record/<ARN>` | JSON representation of a single bibliographic record |
| `GET /health` | Snapshot version, record count, RAM/cache counters, latency stats |

Supported search parameters on `/` and `/api/search`:

- `q` — space-separated search terms (all terms required; Unicode case-folded
  and combining marks stripped, reusing Greenfield's build-time Unicode tables).
- `prefix=1` — optional prefix matching on the final term (minimum 3 characters).
- `year` — exact year (`2021`) or bounded range (`2018-2023`).
- `lang` — ISO language filter (e.g., `en`, `fr`, `es`).
- `agrovoc` — exact AGROVOC concept code filter.
- `limit` — page size (`1..50`, default `20`).
- `after` — opaque cursor from the previous response's `next` field.

If `q` matches a canonical ARN or DOI format, the service can resolve it directly
via the lookup index in O(1).

### Explicit Cost Bounds

To keep worst-case request latency predictable without relying on external
throttling:

- **No total-hit counts (`COUNT(*)`):** Returning a page stops as soon as
  `limit + 1` matching rows are found (the extra match determines whether `next`
  is non-null).
- **No arbitrary `OFFSET`:** Pagination is strictly cursor-based (`after=`) and
  advances forward through posting lists via skip pointers.
- **Bounded query shape:** At most 8 search terms and 3 structured filters per
  query; prefix queries expand to at most 512 dictionary terms.
- **Hard posting-list work budget:** Each query enforces a fixed maximum number
  of posting-list steps; queries exceeding the budget return HTTP `422` asking
  for a more specific term or filter rather than stalling a worker.

---

## 6. Server Architecture

The server (`agris-server`) is a single static executable built on Greenfield's
shared runtime ([memory](../../../docs/memory.md),
[threading](../../../docs/threading.md), and completion-based I/O):

- **Event loop and socket handling:** One event loop (`epoll` on Linux,
  `kqueue` on macOS) owns a bounded table of concurrent connections (default
  256–1,024 slots) with HTTP/1.1 keep-alive, `TCP_NODELAY`, bounded request
  headers, and short idle/read timeouts.
- **Shared-nothing request execution:** Ready requests are dispatched in bounded
  batches across a fixed worker pool (`par_for`, defaulting to the host core
  count). Each worker uses an exclusive scratch arena and fixed output buffer
  reset after every request, reading from the single shared read-only snapshot
  mapping with no locks in the hot path.
- **Scan-resistant response cache:** A fixed-size response cache (e.g., 32–64
  MiB, configurable or disabled via `--no-cache`) uses a **2-hit admission
  policy**: eligible record pages and first-page search responses (up to 32 KiB)
  are cached only on a second miss. Single-pass walks over millions of unique
  ARNs therefore never evict hot pages.
- **Zero-allocation rendering:** HTML and JSON serializers stream directly into
  each request's preallocated output buffer, copying safe ASCII spans directly
  and escaping control/markup characters in a single pass.
- **TLS deployment:** Supports running behind a local reverse proxy/TLS
  terminator on loopback, or directly with Greenfield's in-tree TLS 1.3 stack
  when hardware AES acceleration is enabled.

---

## 7. Verification and Benchmark Plan

Before considering the prototype complete, validate both correctness and desktop
performance with deterministic fixtures and full-scale measurements:

1. **Synthetic fixture & unit checks (`make -C src/projects/agris check`):**
   - Importer round-trip on a small generated AGRIS XML fixture (multilingual
     titles, multi-author lists, AGROVOC codes, missing abstracts, malformed
     records rejected cleanly).
   - Exact equivalence between cursor pagination and full result sets, facet
     intersection correctness, prefix budget enforcement (`422`), and
     bounds-checked snapshot validation on truncated/corrupted headers.
2. **Full 16M-record desktop benchmarks:**
   - **Import time & snapshot size:** Wall time, peak importer RAM, and final
     `.agris` size broken down by section.
   - **Warm mixed search throughput:** Queries/sec and p50/p95/p99 latency on a
     fixed mix of title, author, prefix, ARN, and filtered queries, recording a
     reproducible `responseSha256`.
   - **Uniform random record lookups across all 16M rows:** Throughput and
     p50/p95/p99 latency when every request hits a distinct random ARN (zero
     cache locality), measured in both the **16 GiB NVMe-backed** and **32 GiB
     full-RAM** profiles.
   - **Mixed tail latency:** Random record lookups interleaved with broad
     multi-term and prefix searches, tracking `recordP99Ms`, cache hit ratio,
     and server RSS stability over sustained runs.

---

## 8. Implementation Milestones

1. **Milestone 1 — Format & Importer:** Define `format.h`, build `agris-import`
   for a representative subset of the AGRIS export schema, verify snapshot
   integrity, and measure compression ratio and index size per million records.
2. **Milestone 2 — Core Server:** Implement `agris-server` with ARN lookup,
   multi-term cursor search, `(year DESC, arn ASC)` ordering, HTML/JSON output,
   and `/health` telemetry.
3. **Milestone 3 — Full 16M-Record Scale-Up:** Import the full 16M-record
   dataset on desktop hardware, tune block sizes and posting-list skip strides,
   and verify both 16 GiB and 32 GiB memory profiles.
4. **Milestone 4 — Facets, Polish & Benchmarks:** Add `year`, `lang`, and
   `agrovoc` filters, 2-hit response caching, and the automated random-walk and
   mixed-load benchmark harness.
