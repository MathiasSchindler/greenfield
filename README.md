# Greenfield

Greenfield is a collection of freestanding C11 software and experiments.
It includes a shared runtime, an x86-64 kernel and its userland, an x86-64
emulator, and several applications. The design documents describe the principles
behind the code; each project has its own build instructions and limitations.

## Design principles

- [Memory](docs/memory.md) specifies how programs reserve and commit virtual
  memory, manage allocation lifetimes with arenas, pools, and sized heaps,
  transfer ownership between threads, and handle allocation failure.
- [Threading](docs/threading.md) specifies an executor with explicit
  per-thread context, structured parallel loops and ordered streams, and
  completion-based I/O. Serial execution is a valid schedule for parallel work.

## Implementation notes

[The workzone](docs/workzone/) records implementation status, build and
validation procedures, design rationale, diagnostics, and performance
experiments. It is not part of the specifications. Start with the
[implementation guide](docs/workzone/implementation.md) for the current
state of the [shared runtime](src/shared/) and its platform support, or the
[benchmark notes](docs/workzone/benchmarks.md) for measurement methods and
results.

## Projects and userland

| Area | Contents |
| --- | --- |
| [Kernel](src/projects/kernel/README.md) | An experimental x86-64 kernel with Multiboot and UEFI boot paths, isolated user programs, multicore scheduling experiments, device drivers, and QEMU integration tests. |
| [Docs](src/projects/docs/README.md) | A collaborative Markdown editor prototype with a browser client, a WebSocket server, and a document model shared between native code and WebAssembly. It can run as a native application or as a Greenfield guest. |
| [GND](src/projects/gnd/README.md) | A read-only search service for local snapshots of the German National Library's Integrated Authority File (GND). It includes an RDF/XML importer, a compact index format, and native and Greenfield guest server builds. |
| [Minecraft](src/projects/minecraft/README.md) | A freestanding Minecraft Java Edition 26.3 server that boots as a Greenfield user process and serves a small offline world over Ethernet. |
| [Emulator](src/projects/emu/README.md) | A freestanding x86-64 interpreter that boots the Greenfield kernel directly. It also runs selected other guests, including Alpine Linux in tested configurations, and provides CPU, device, and boot tests. |
| [Userland](src/userland/) | The Greenfield shell and separately built commands for file and text operations, networking, hardware diagnostics, and benchmarks. |
