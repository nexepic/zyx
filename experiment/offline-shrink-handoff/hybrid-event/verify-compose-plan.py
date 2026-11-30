"""Check source-only combined math, strict native controls, unsafe shortcuts."""
import concurrent.futures
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

here = Path(__file__).resolve().parent
exe = here / 'build/shadow_capacity'
out = here / 'compose-evidence'
out.mkdir(exist_ok=True)


def image(p):
    with p.open('rb') as f:
        s = p.stat()
        return s.st_size, s.st_blocks, hashlib.file_digest(f, 'sha256').hexdigest()


def run(path, *argv, env=None, ok=True, timeout=120):
    r = subprocess.run(argv, capture_output=True, text=True, env=env, timeout=timeout)
    (out / (path+'.log')).write_text(r.stdout+r.stderr)
    assert (r.returncode==0)==ok, (path,r.returncode,r.stderr)
    return r


def width_test(w, demand, noms, got_id):
    master = here / f'revised/width{w}/stripe.db'
    base = image(master)
    start = f'w{w}'
    planned = {}
    for cap in (1,demand-1,demand):
        r = run(f'{start}-compose-{cap}',exe,'shadow',master,'plan-compose',str(cap),*noms,ok=cap!=1)
        assert ('COMPOSE_METADATA_FITS' in r.stdout)==(cap==demand)
        assert 'IO truncate' not in r.stdout and 'IO sync' not in r.stdout and 'IO datasync' not in r.stdout
        assert image(master)==base
        if cap==demand-1: assert 'COMPOSE_UNKNOWN at alignment' in r.stdout
        if cap==demand:
            assert f'next {got_id}' in r.stdout and f'claims {demand} release 14' in r.stdout
            assert f'eof {base[0]} predicted_eof {base[0]-131072}' in r.stdout
            planned['move'] = re.search(r'^MOVE_FORECAST gen (\d+) payload_frames \d+ gross (\d+) final (\d+).*ids=(\S+)',r.stdout,re.M).groups()
            planned['release'] = re.search(r'^COMPOSE_RELEASE (\d+) next_id \d+ gross (\d+) final (\d+) available \d+ ids=(\S+)',r.stdout,re.M).groups()
            print(start, next(x for x in r.stdout.splitlines() if x.startswith('COMPOSE_METADATA_FITS')),flush=True)
    run(f'{start}-no-pool',exe,'shadow',master,'plan-compose',str(demand),'3',ok=False)
    assert image(master)==base
    with tempfile.TemporaryDirectory(prefix=start+'-',dir=out) as work:
        dst = Path(work)/'dense.db'
        shutil.copyfile(master,dst)
        before_clone=image(dst)
        env = dict(os.environ,ZYX_TEST_REUSE_PROPERTY_POOLS='1',ZYX_LAB_ALIGN_NO_IDS='1',
                   ZYX_LAB_KEEP_PREVIOUS_FROM_OPEN='1',ZYX_LAB_ROUTE_INTENTS='1',
                   ZYX_LAB_FRAME_CREDITS=str(demand))
        native = run(f'{start}-native',exe,'dense',dst,'full',env=env)
        obs = re.findall(r'^INTENTS gen (\d+) gross (\d+) count (\d+) rebuild 0 ids=(\S+)',native.stderr,re.M)
        assert obs == list(planned.values()), (obs,planned)
        assert re.findall(r'property_destination_slot=(\d+)',native.stderr)==noms
        assert 'CREDITS_LEFT 0' in native.stdout and dst.stat().st_size==base[0]-131072
        assert dst.stat().st_blocks==before_clone[1]-256
        for prior in (False,True):
            file = dst if prior else Path(work)/'latest.db'
            if not prior: shutil.copyfile(dst,file)
            if prior: run(f'{start}-native-prior-select',here/'build/hybrid_census','force-older',file)
            graph = run(f'{start}-native-graph-{prior}',here/'build/hybrid_seed','verify-stripe',file,'100000')
            assert 'verify-stripe rows=80000 ' in graph.stdout
        negative = Path(work)/'id-control.db'
        shutil.copyfile(master,negative)
        control = run(f'{start}-frontier-negative',exe,'dense',negative,'frontier-negative')
        assert f'guarded_next_id {got_id}' in control.stdout and negative.stat().st_size==base[0]
        print(start, next(x for x in control.stdout.splitlines() if x.startswith('FRONTIER_NEGATIVE')),flush=True)
        stale = Path(work)/'same-headers.db'
        shutil.copyfile(master,stale)
        with stale.open('rb') as f: old_headers=f.read(8192)
        run(f'{start}-make-stale',here/'build/hybrid_move','open-only',stale)
        with stale.open('rb') as f: assert f.read(8192)==old_headers
        stale_before=image(stale)
        assert stale_before[0]==base[0] and stale_before[2]!=base[2]
        refuse=run(f'{start}-stale-controls',exe,'shadow',stale,'plan-compose',str(demand),*noms,ok=False)
        assert 'COMPOSE_METADATA_FITS' not in refuse.stdout and image(stale)==stale_before
        assert 'unavailable or duplicate pool frame' in refuse.stderr, refuse.stderr
    assert image(master)==base
    print(f'{start}: zero source writes, strict native and both graph versions match',flush=True)


with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
    pending = [pool.submit(width_test,w,c,n,f) for w,c,n,f in ((1,29,['266'],34814),(8,32,['231','233'],15529))]
    for item in pending: item.result()
