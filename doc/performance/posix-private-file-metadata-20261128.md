# POSIX private file ownership and creation modes

An actual private Azure service-user journal test exposed fabricated native file
metadata: `stat`/`lstat` reported UID/GID zero and omitted permission bits, while
`mkdir(mode=0o700)` created a default-mode directory. The new effective-identity
APIs correctly reported UID1000, so the journal refused the directory. Preserve
the security check and repair the underlying POSIX behavior.

For filesystems that expose a native host path through the existing VFS
resolution contract, use real `stat`/`lstat` and native descriptor `fstat` data.
Return actual mode, owner/group, inode, device, link count, size and nanosecond
timestamps in the normal `os.stat_result`. Directory-entry stats and inodes
agree with the same kernel data. Virtual/embedded filesystems retain their own
metadata; no VFS layout, SDK or public C API changes. Native-path `mkdir` applies
the requested mode atomically at creation with the kernel umask. It preserves
the original path and errno on errors. Ordinary Python `os` and `pathlib` remain
Python modules using their native POSIX backing.

The final Linux x86-64 library is
`b35af1d461f455a4809d25413e9b8ee1ab017d331f961809cd8f25a6345dbf0f`.
The CLI remains `97ec927d7c40f4f8e01d770a1b16b3babc6b15a140accead48f56be0f2be429c`.
Parent commit2ed830a0 retains the earlier signal and process-identity repairs.
Only the POSIX OS module object is recompiled with unchanged Clang19 Release
flags; all other system archive members remain identical. The retained GCC13 VM
object uses its already-qualified `-fno-tree-pta` profile; LLD19 links the result.
Sixteen SDK headers and90 public C exports are unchanged.

All458 native golden cases run:442 pass,16 fail identically on the fixed
accepted baseline,zero new regressions. This is relative correctness,not a clean
suite. The new fixture checks private permissions,real identities,file/descriptor
agreement,hard links,symlinks including dangling targets,directory entries,FIFO
descriptors,umask and path/errno errors. An isolated root fixture changes its own
temporary file's owner/group to65534/65533,checks all stat forms,and restores it.
An existing Windows native runtime executes only the unchanged platform-skip
branch; no new Windows/macOS build is claimed.

The [full unchanged performance report](posix-private-file-metadata-20261128/performance.json)
passes with exit0:all11 default cases,21 pairs,5 warmups,10% threshold,equal CPU4
affinity. The fixed accepted Release baseline remains
`cfc86af2f4c5a8f2f51aa37fc3dacd1692c2b780d9c9e17cddffaceec5b5f081`.
No workload,threshold,count or baseline changes. Full correctness results,
compiler/link provenance,hashes and additional logs are beside the report.

The first focused fixture attempt omitted explicit ctypes pointer signatures
and failed before the hard-link check. Its original receipt remains preserved;
only C signatures were corrected,and a distinct complete correctness/performance
run qualified the same runtime bytes. No application security check is relaxed.
This proof does not activate a shared runtime or establish model delivery,
REST/database settlement,legacy GPU compatibility or production load behavior.
