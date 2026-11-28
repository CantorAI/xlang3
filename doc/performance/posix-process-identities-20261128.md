# Native POSIX process identities

An actual isolated Linux provider request failed before model dispatch because
the native `posix` module did not expose `geteuid`. Its embedding journal checks
that private directories/files belong to the effective process user. Keep that
ownership check intact rather than replacing it with a guessed UID.

Expose `getuid`, `geteuid`, `getgid` and `getegid` through the native POSIX module,
using the real libc process identity on every call. The ordinary Python `os`
module imports these functions as usual. They remain absent on Windows. New
functions reject both positional and keyword arguments with `TypeError`.
No UID/GID setter or generic native-call behavior changes.

The native fixture compares every value through both `os` and `posix` with real
libc. A separate root fixture process changes its own effective IDs to65534,
checks real/effective identities remain distinct and restores its credentials.
The existing Windows native runtime passes the POSIX-name absence branch; this
is not a newly built Windows release. No application or shared host changes
identity or activates this runtime during qualification.

The final Linux x86-64 library SHA-256 is
`356ed78f77d8d131cc508d9e19ae731b9dc3f8a30add4e02d6bdb3c38019db86`;
the unchanged CLI is
`97ec927d7c40f4f8e01d770a1b16b3babc6b15a140accead48f56be0f2be429c`.
It builds on f0acba4899a4effaaf54726cb8c8e77fa5c4d4fe and retains the qualified
POSIX signal repair. Only `os_module.cpp` is recompiled with unchanged Clang19
Release flags; one system archive member is replaced and all other members
verified identical. The retained GCC13 VM object still uses `-fno-tree-pta`;
LLD19 links the release. Sixteen SDK headers and90 C API exports are unchanged.

All457 native golden cases run:441 pass,16 fail identically on the fixed
accepted baseline, with zero new regressions. This is relative correctness,
not a clean suite. Focused POSIX identity/signal/GC checks and retained embedded
signal/package/native-host contracts also pass.

The [full unchanged performance report](posix-process-identities-20261128/performance.json)
passes with exit0: all11 default cases,21 pairs,5 warmups,10% threshold, equal
CPU4 affinity. The fixed accepted baseline remains library
`cfc86af2f4c5a8f2f51aa37fc3dacd1692c2b780d9c9e17cddffaceec5b5f081`.
No workload, threshold, measurement count or baseline is relaxed.

Earlier artifact-layout harness failures, a positional-argument error-class
failure, a fixture-registration count assertion, and a later keyword error-class
failure remain recorded. The fixture registry now includes the new case; no case
is removed. The intermediate727570e0 candidate passed its then-current complete
gate but failed an additional keyword check, and is not the final candidate.
See the [summary](posix-process-identities-20261128/summary.json), full gate,
source/build/link-input hashes and root/Windows logs beside it.

Nothing is activated by this qualification. Actual provider journal/model
delivery, managed cross-host inference, GPU compatibility and production load
still require their own acceptance.
