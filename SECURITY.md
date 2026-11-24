# Security Policy

## Project Status and Scope

Greenfield is a collection of experimental freestanding C11 software. It
includes an x86-64 kernel and userland, an x86-64 emulator, a shared runtime,
the Docs editor and server, the GND importer and search service, and tools for
building and testing them.

Bugs are expected. Much of the code has been developed with help from large
language models. The project makes no promise that the software is correct,
reliable, secure, ready for production, or fit for any particular purpose.
Strict builds and automated tests are useful, but they are not a security
review or proof of memory safety.

Do not use Greenfield to protect systems or data you depend on. In particular:

- Do not treat the kernel, its experimental DMA isolation, or the emulator
  as a security boundary for untrusted code, guest images, or devices.
- Do not expose network services, including the experimental SSH listener,
  to the Internet or an untrusted network. SSH-enabled images contain the
  provisioned host private key; keep those images and build outputs private.
- Test untrusted input in an independently isolated environment with CPU,
  memory, and storage limits. For physical boot or device passthrough, use
  hardware and data you can afford to lose.

## Reporting Security Issues

Reports are welcome at
[mathiasschindler@github.com](mailto:mathiasschindler@github.com). Examples
include memory corruption, hangs or excessive resource use, failures of
process or device isolation, authentication errors, and build or artifact
problems that expose secrets or misrepresent what was built. Reports about
malformed files, guest images, or network input are welcome even if the
security impact is not yet clear.

When practical, include the commit, the build options, the hardware or
emulator configuration, what you expected, and what happened. A small input,
a short set of steps, or a relevant excerpt from a log is helpful. Remove
credentials, private keys, and anyone else's private data before sharing.

## Disclosure and Response

There is no required embargo or private reporting period. Early notice is
appreciated so the issue can be understood and addressed, but you are not
asked to delay independent discussion or publication. Please test only on
systems you own or have permission to test.

This is an independent research project, so response times may vary. The
maintainer will make a reasonable effort to review clear reports and publish
fixes or mitigations where practical. The project does not promise supported
release branches, fixes for older versions, formal advisories, or CVE
assignments. Security-related changes may be recorded in the repository
history.
