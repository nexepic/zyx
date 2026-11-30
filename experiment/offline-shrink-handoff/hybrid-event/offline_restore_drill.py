"""Linux fixture-only offline clone-and-publish drill, never a live replacement."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import os
import shutil
import stat
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
EVIDENCE = HERE / 'offline-restore-evidence'
EVIDENCE.mkdir(exist_ok=True)
LAB = dict(os.environ, ZYX_TEST_REUSE_PROPERTY_POOLS='1', ZYX_LAB_ALIGN_NO_IDS='1',
           ZYX_LAB_KEEP_PREVIOUS_FROM_OPEN='1')
SEED = HERE/'build/hybrid_seed'
CENSUS = HERE/'build/hybrid_census'
CAP = HERE/'build/shadow_capacity'
SHRINK = HERE/'build/shadow_shrink'


def digest(fd, output=None):
    h = hashlib.sha256()
    at = 0
    while data := os.pread(fd, 1024*1024, at):
        h.update(data)
        if output is not None: output.write(data)
        at += len(data)
    return h.hexdigest(),at


def stable_id(st):
    return st.st_dev,st.st_ino,st.st_size,st.st_mtime_ns,st.st_ctime_ns


def image(path):
    with path.open('rb') as f:
        s = os.fstat(f.fileno())
        return s.st_size,s.st_blocks,hashlib.file_digest(f,'sha256').hexdigest()


def syncdir(path):
    fd=os.open(path,os.O_RDONLY|os.O_DIRECTORY|os.O_CLOEXEC)
    try: os.fsync(fd)
    finally: os.close(fd)


def run(label,*args,credits=None):
    env={**LAB,**({'ZYX_LAB_FRAME_CREDITS':str(credits)} if credits else {})}
    r=subprocess.run(args,check=False,capture_output=True,text=True,env=env,timeout=240)
    (EVIDENCE/(label+'.log')).write_text(r.stdout+r.stderr)
    assert r.returncode==0,(label,r.stderr)
    return r.stdout


def copy_frozen(fd, path):
    # Different inode and backed-up bytes, never a hard link to the source.
    with path.open('xb') as f:
        result=digest(fd,f)
        f.flush()
        os.fsync(f.fileno())
    syncdir(path.parent)
    assert path.stat().st_ino!=os.fstat(fd).st_ino
    assert (image(path)[2],path.stat().st_size)==result
    return result


def audit(path, label):
    result=run(label,CENSUS,'recovery-extents',path)
    assert result.count('CHECKED generation')==2 and 'OUTSIDE_EOF' not in result


def oracle(path, label, verify_both=False):
    # Public writable startup may reconcile allocation metadata; verify on
    # own detached scratch file so never changes backup or result root bytes.
    with tempfile.TemporaryDirectory(prefix='graph-',dir=path.parent) as d:
        for prior in (False,True) if verify_both else (False,):
            p=Path(d)/f'check-{prior}.db'
            shutil.copyfile(path,p)
            if prior: run(f'{label}-select-prior',CENSUS,'force-older',p)
            result=run(f'{label}-graph-{prior}',SEED,'verify-stripe',p,'100000')
            assert 'verify-stripe rows=80000 ' in result
            p.unlink()


def publish_new(stage, output):
    # Atomic name creation, NOT replacement. A race cannot overwrite a
    # similarly named existing file or a user path. Same-filesystem fixture only.
    os.link(stage,output,follow_symlinks=False)
    syncdir(output.parent)


def frozen_source(fd, source, pinned, expected):
    assert stable_id(os.fstat(fd))==stable_id(source.stat())==pinned
    assert digest(fd)==expected


def drill(w,cap):
    master=HERE/f'revised/width{w}/stripe.db'
    before=image(master)
    stem=f'w{w}'
    with tempfile.TemporaryDirectory(dir=EVIDENCE,prefix=stem+'-') as d:
        work=Path(d)
        closed=work/'source-closed.db'
        shutil.copyfile(master,closed)
        with closed.open('rb+') as f: os.fsync(f.fileno())
        backup=work/'before-shrink.backup.db'
        output=work/'new-shrunk.db'
        source_fd=os.open(closed,os.O_RDONLY|os.O_CLOEXEC|os.O_NOFOLLOW)
        try:
            source=os.fstat(source_fd)
            assert stat.S_ISREG(source.st_mode)
            pinned=stable_id(source)
            expected=copy_frozen(source_fd,backup)
            backup_before=image(backup)
            audit(backup,stem+'-backup-audit')
            assert expected==(before[2],before[0])
            # Simulated error in the last pre-truncate publication: no
            # visible output, no mutation of source or actual backup.
            failed_stage=work/'failed-private.db'
            assert copy_frozen(source_fd,failed_stage)==expected
            failed=run(stem+'-failure',SHRINK,'dense',failed_stage,'root-align-stop')
            assert 'ROOT_UNCERTAIN_NO_RETRY' in failed and 'IO truncate' not in failed
            assert not output.exists() and failed_stage.stat().st_size==source.st_size
            audit(failed_stage,stem+'-failure-audit')
            failed_stage.unlink()  # Verified disposable daughter only; no production recovery deletion.
            frozen_source(source_fd,closed,pinned,expected)
            assert image(backup)==backup_before
            # Healthy run: shrink a new work file and publish it as a different
            # path only after both roots and exact graph values passed.
            stage=work/'private-stage.db'
            assert copy_frozen(source_fd,stage)==expected
            peak_sample=sum(p.stat().st_blocks*512 for p in (closed,backup,stage))
            evidence=run(stem+'-success',CAP,'dense',stage,'full',credits=cap)
            assert 'CREDITS_LEFT 0' in evidence and stage.stat().st_size==source.st_size-131072
            audit(stage,stem+'-success-audit')
            oracle(stage,stem+'-publish-oracle',verify_both=True)
            frozen_source(source_fd,closed,pinned,expected)
            with stage.open('rb+') as f: os.fsync(f.fileno())
            conflict=work/'exists'
            conflict.write_bytes(b'must-not-overwrite')
            try: publish_new(stage,conflict)
            except FileExistsError: pass
            else: raise AssertionError('would overwrite pre-existing name')
            assert conflict.read_bytes()==b'must-not-overwrite'
            publish_new(stage,output)
            stage.unlink()
            syncdir(work)
            assert output.stat().st_nlink==1 and output.stat().st_ino!=source.st_ino
            assert image(backup)==backup_before
        finally: os.close(source_fd)

        # A later independent client write to the original source is visible
        # after clean close/reopen, but absent from the real A backup and result.
        append=run(stem+'-source-after-B',SEED,'append-after-fallback',closed,'100000')
        assert 'durable append' in append
        check=run(stem+'-reopen-source-B',SEED,'read-after-fallback',closed,'100000')
        assert 'exact value and count=80001' in check
        restored=work/'fresh-restore-A.db'
        with backup.open('rb') as f:
            assert copy_frozen(f.fileno(),restored)==expected
        audit(restored,stem+'-restored-A-audit')
        oracle(restored,stem+'-restored-A',verify_both=True)
        oracle(output,stem+'-export-A')
        assert image(backup)==backup_before and image(master)==before
        print(f'W{w} backup/restore A 80,000, source B 80,001; new result {source.st_size}->{output.stat().st_size}; '
              f'fault no truncate or publication; sampled source+backup+work {peak_sample} allocated B',flush=True)


with ThreadPoolExecutor(max_workers=2) as pool:
    fs=[pool.submit(drill,w,cap) for w,cap in ((1,29),(8,32))]
    for f in fs: f.result()
