"""Check composed shrink root-fence errors on detached copies and private shadows."""
import concurrent.futures
import hashlib
import os
from pathlib import Path
import shutil
import subprocess

here = Path(__file__).resolve().parent
exe = here / 'build/shadow_shrink'
env = dict(os.environ, ZYX_TEST_REUSE_PROPERTY_POOLS='1', ZYX_LAB_ALIGN_NO_IDS='1')
out = here / 'root-sync-evidence'
out.mkdir(exist_ok=True)


def image(p):
    with p.open('rb') as f:
        st = p.stat()
        return (st.st_size, st.st_blocks, hashlib.file_digest(f, 'sha256').hexdigest())


def checked(argv, logfile, timeout=90):
    run = subprocess.run(argv, env=env, text=True, capture_output=True, timeout=timeout)
    logfile.write_text(run.stdout + run.stderr)
    assert run.returncode == 0, (argv, logfile, run.stderr)
    return run.stdout.splitlines()


def run_cell(w, stage, persistent):
    mode = 'root-' + stage + ('-persistent' if persistent else '')
    prefix = out / f'w{w}-{mode}'
    master = here / f'revised/width{w}/stripe.db'
    before = image(master)
    dense = prefix.with_suffix('.db')
    shutil.copyfile(master, dense)
    a = checked([exe, 'dense', dense, mode], prefix.with_suffix('.dense.log'))
    b = checked([exe, 'shadow', master, mode, dense], prefix.with_suffix('.shadow.log'))
    assert a == [x for x in b if not x.startswith(('MATCH_ALL_BYTES', 'OVERLAY'))]
    assert 'MATCH_ALL_BYTES' in b and image(master) == before
    stop, = [i for i,x in enumerate(a) if x.startswith('ROOT_STOP')]
    retry, = [i for i,x in enumerate(a) if x.startswith('ROOT_RETRY')]
    faults = [i for i,x in enumerate(a) if x.startswith(('IO sync','IO datasync')) and x.split()[4]=='-1']
    assert len(faults)==1+persistent and faults[0]<stop<retry
    header = a[faults[0]-1].split()
    assert header[:2]==['IO','write'] and header[2] in ('0','4096') and header[3:5]==['4096','4096']
    intermediate_io = [x.split() for x in a[faults[0]+1:retry] if x.startswith('IO ')]
    assert len(intermediate_io)==1 and intermediate_io[0][1] in ('sync','datasync')
    assert intermediate_io[0][4] == ('-1' if persistent else '0')
    trims = [i for i,x in enumerate(a) if x.startswith('IO truncate')]
    assert len(trims)==(0 if persistent else 1)
    if trims:
        assert trims[0]>retry
    if persistent:
        assert not any(x.startswith('IO ') for x in a[retry+1:])
    after = image(dense)
    assert after[0]==before[0]-(0 if persistent else 128*1024)
    assert len([x for x in a if x.startswith('ROOT ')])==2
    evidence = '; '.join(x for x in a if x.startswith(('ROOT_STOP','ROOT_RETRY','RESULT')))
    print(f'W{w} {stage} {persistent=}: {evidence}',flush=True)
    return w, stage, persistent, prefix, dense


def verify_graph(cell):
    w, stage, persistent, prefix, dense = cell
    for previous in (False, True):
        kind = 'previous' if previous else 'current'
        clone = Path(f'{prefix}.{kind}.db')
        shutil.copyfile(dense, clone)
        try:
            if previous:
                checked([here/'build/hybrid_census', 'force-older', clone],
                        Path(f'{prefix}.{kind}.select.log'))
            rows = checked([here/'build/hybrid_seed','verify-stripe',clone,'100000'],
                           Path(f'{prefix}.{kind}.values.log'), 300)
            assert any('verify-stripe rows=80000 ' in line for line in rows), rows
            print(f'W{w} {stage} {persistent=} {kind}: exact 80,000 keys and three properties',flush=True)
        finally:
            clone.unlink()


if __name__ == '__main__':
    cells = [run_cell(w,stage,persistent) for w in (1,8)
             for stage in ('move','release','align') for persistent in (False,True)]
    print('All 12 dense/shadow pairs matched; checking both graph versions independently.',flush=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(verify_graph,cells))
