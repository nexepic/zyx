# ZYX performance research backup

This is an independent archival branch. Candidate implementations are unmerged, experimental, and paused. The branch contains no workflow definitions. Each experiment stays in its own directory.

## Restore

```sh
git fetch origin refs/heads/backup/perf-2026-12-26
git worktree add --detach ../zyx-perf-backup FETCH_HEAD
cd ../zyx-perf-backup
python3 -c 'import hashlib,pathlib; p=pathlib.Path; rows=p("MANIFEST.tsv").read_text().splitlines()[1:]; assert all(hashlib.sha256(p(r.split("\t")[0]).read_bytes()).hexdigest()==r.split("\t")[2] for r in rows); print(len(rows),"verified")'
```

Use a separate source checkout of ZYX at original native base `f98a5591ce1b0245c82535e940002f8a921c4ac3`. A578 final patch is `a578/release/route.patch`. A638 `factor.patch` is a separate diff against the original native source. A652 `fix.patch` is incremental against the A638 experiment. Its final edited translation unit and modified include files are also included as a reference. Verify patch context in the isolated checkout. Paths such as `/path/to/research` are placeholders for the restored research directory. Per-run build and linkage dependencies must be recreated from the corresponding ZYX Release configuration. The backup does not establish that the archived commands run unattended on a fresh machine.

- A559 includes 4K and 16K synthetic input pairs and the seed source.
- A677 includes the full reported comparison, raw timing matrices and scripts.
- A648 and A650 include the native maintenance and verification sources, logs, endpoint and file digest records. Run the mutation probes only against a disposable reconstruction with the recorded layout and guards. The unique truncated copy and large raw row dumps remain outside the backup.
- A679 and A719 include the stage series and the derived analysis. From the root, run `python3 -B a719/audit.py | cmp - a719/results`.
- A412, A640 and A716–A718 preserve independent candidate or diagnostic material. A412 and A640 are partial archives, with historical dependencies described in their reports. A716 million-row recalculation also requires historical inputs.
- MANIFEST.tsv records the original and archived SHA-256 for every payload and any rewrite. Historical manifests refer to the original archives, including files excluded here. The payload manifest is the verifier for this branch.

Scope exclusions include SDK binaries, static libraries, DB images, build products, machine configuration, private notes and redundant historical logs. Older experiments, proprietary or unavailable dependencies and cross-experiment links are not exhaustively preserved.
