# Windows native shrink boundary experiment

Run on native Windows and local NTFS, from a Developer PowerShell with MSVC available:

```powershell
.\run.ps1 -Repo C:\path\to\zyx
```

The checked-out ZYX repo is included for the **existing** portable truncate and sync helpers. This harness creates only unique temporary files and does not open or amend a real database. It does not change the product code or the CI workflow.

- **Admission:** a single synchronous native handle with no sharing versus ordinary read/write opens on both the path and its hard link, in this process and a separate process. Reverse the order to check pre-existing readers/writers. Report metadata-only access separately.
- **Truncate:** interrupt the exact helper between the seek and truncate. Complete an explicit-offset read on the same handle or a duplicate, then record the cursor and actual EOF. Compare with direct FileEndOfFileInfo using the same sequence, verifying retained bytes and EOF in a fresh process.
- **Live mapping:** keep only a read or write mapping after closing the file and section handles. Record whether the exclusive open is denied or an explicit shrink is denied; run an unmapped positive control. An unexpected admitted shrink with a live mapping is a deliberate test failure.
- **Sync:** inject a post-truncate sync-call error (no claim of actual power loss), assert local shorter EOF is not treated as durable, retry sync on the same handle, and check again in a fresh process.

This folder has also a POSIX positive control for the existing explicit-length helper. The Linux syntax check uses a declaration-only stand-in for windows.h. It does **not** validate Windows ABI, SDK linking, filesystem behavior, or results. The Windows experiment becomes evidence only after a native run prints `WINDOWS_NATIVE_MATRIX_OK` and the expected cell results. These small fixtures do not validate hybrid structure or snapshots.
