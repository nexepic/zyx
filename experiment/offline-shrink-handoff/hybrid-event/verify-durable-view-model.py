"""Model a single lost A/B header without claiming a filesystem/media reproduction."""
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

here=Path(__file__).resolve().parent
core=here/'build/shadow_shrink'
audit=here/'build/hybrid_census'
graph=here/'build/hybrid_seed'
out=here/'durable-view-evidence'
out.mkdir(exist_ok=True)
env=dict(os.environ,ZYX_TEST_REUSE_PROPERTY_POOLS='1',ZYX_LAB_ALIGN_NO_IDS='1')


def image(p):
    with p.open('rb') as f: digest=hashlib.file_digest(f,'sha256').hexdigest()
    stat=p.stat()
    return stat.st_size,stat.st_blocks,digest


def run(tag,*commands,code=0,extra=None):
    r=subprocess.run(commands,text=True,capture_output=True,timeout=240,
                     env=env if extra is None else {**env,**extra})
    (out/(tag+'.log')).write_text(r.stdout+r.stderr)
    assert r.returncode==code,(tag,r.returncode,r.stderr)
    return r.stdout


def watch(width):
    master=here/f'revised/width{width}/stripe.db'
    before=image(master)
    stem=f'w{width}-'
    with tempfile.TemporaryDirectory(prefix=stem,dir=out) as d:
        d=Path(d)
        for stage in ('move','release','align'):
            halted=d/(stage+'.db')
            shutil.copyfile(master,halted)
            prev=d/'prior.block'
            extra={'ZYX_LAB_CAPTURE_MISSED_ROOT':str(prev)} if stage=='align' else None
            stop=run(stem+'stop-'+stage,core,'dense',halted,f'root-{stage}-stop',extra=extra)
            assert f'ROOT_STOP {stage}' in stop and 'ROOT_UNCERTAIN_NO_RETRY' in stop
            assert 'ROOT_RETRY' not in stop and 'IO truncate' not in stop
            after_error=stop.split('ROOT_STOP',1)[1]
            assert not any(x.startswith('IO ') for x in after_error.splitlines()[1:])
            assert halted.stat().st_size==before[0]
            assert 'OUTSIDE_EOF' not in run(stem+'stop-audit-'+stage,audit,'recovery-extents',halted)
        block,missing,newer=map(int,re.search(r'MODEL_BLOCK offset (\d+) previous_gen (\d+) candidate_gen (\d+)',stop).groups())
        assert prev.stat().st_size==4096 and newer==missing+2
        simulated=d/'no-header-writeback.db'
        shutil.copyfile(halted,simulated)
        with simulated.open('r+b') as f:
            f.seek(block); f.write(prev.read_bytes()); f.flush(); os.fsync(f.fileno())
        assert simulated.stat().st_size==before[0]
        current=run(stem+'retained-cut-audit',audit,'recovery-extents',simulated)
        assert f'CHECKED generation {missing} ' in current
        assert f'CHECKED generation {newer-1} ' in current
        for earlier in (False,True):
            reopened=d/f'graph-{earlier}.db'
            shutil.copyfile(simulated,reopened)
            if earlier: run(stem+'select-older',audit,'force-older',reopened)
            values=run(stem+f'oracle-{earlier}',graph,'verify-stripe',reopened,'100000')
            assert 'verify-stripe rows=80000 ' in values
        hot=d/'no-eio-on-shim-retry.db'
        shutil.copyfile(master,hot)
        retry=run(stem+'legacy-retry-control',core,'dense',hot,'root-align')
        assert 'ROOT_RETRY align sync-confirmed' in retry
        assert hot.stat().st_size==before[0]-131072
        assert 'OUTSIDE_EOF' not in run(stem+'hot-controlled-audit',audit,'recovery-extents',hot)
        # Only length is changed in the model below. No claim that Linux device
        # writeback actually lost exactly this page or persisted a resize.
        os.truncate(simulated,hot.stat().st_size)
        wrong=run(stem+'counterexample',audit,'recovery-extents',simulated,code=4)
        assert f'OUTSIDE_EOF root {missing} catalog' in wrong
        assert f'OUTSIDE_EOF root {missing} retire-queue' in wrong and 'owned 1' in wrong
        assert f'OUTSIDE_EOF root {newer-1}' not in wrong
        print(f'W{width}: no retry/no trim on all three pre-truncate faults; modeled lost root write '
              f'leaves old root {missing} owning missing suffix only if truncation is incorrectly continued.',flush=True)
        for line in wrong.splitlines():
            if line.startswith('OUTSIDE_EOF'): print(f'W{width} {line}',flush=True)
    assert image(master)==before


with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
    futures=[pool.submit(watch,w) for w in (1,8)]
    for f in futures: f.result()
