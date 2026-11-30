"""Barrier tests. Every file that may be written is a detached lab copy."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import os
import re
import shutil
import subprocess
import tempfile

here = Path(__file__).resolve().parent
out = here/'singlefd-evidence'
out.mkdir(exist_ok=True)
env = dict(os.environ, ZYX_TEST_REUSE_PROPERTY_POOLS='1', ZYX_LAB_ALIGN_NO_IDS='1',
           ZYX_LAB_ROUTE_INTENTS='1')


def image(path):
    with path.open('rb') as f:
        s = path.stat()
        return s.st_size, s.st_blocks, hashlib.file_digest(f,'sha256').hexdigest()


def run(case,*args,expected=0):
    p = subprocess.run(args, text=True, env=env, capture_output=True,timeout=120)
    (out/f'{case}.log').write_text(p.stdout+p.stderr)
    assert p.returncode==expected, (case,p.stderr)
    return p


def start(*argv):
    return subprocess.Popen(argv,env=env,text=True,stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE,stderr=subprocess.PIPE)


def finish(process, partial, case, expected=0):
    stdout,stderr=process.communicate('continue\n',timeout=90)
    stdout=partial+stdout
    (out/f'{case}.log').write_text(stdout+stderr)
    assert process.returncode==expected, (case,stdout,stderr)
    return stdout,stderr


def suite(w,cap,noms):
    master=here/f'revised/width{w}/stripe.db'
    baseline=image(master)
    for mode in ('same','after-stream','after-write'):
        case=f'w{w}-split-{mode}'
        with tempfile.TemporaryDirectory(prefix=case,dir=out) as d:
            d=Path(d); destination=d/'live.db'; alias=d/'retained'; replacement=d/'new'
            shutil.copyfile(master,destination);alias.hardlink_to(destination)
            shutil.copyfile(master,replacement)
            assert image(replacement)==image(alias) and replacement.stat().st_ino!=alias.stat().st_ino
            before=image(alias)
            with start(here/'build/split_open_probe',mode,destination) as p:
                barrier=p.stdout.readline()
                assert barrier==('BARRIER after-stream\n' if mode=='after-stream' else 'BARRIER after-write\n'), (case,barrier)
                if mode!='same': os.replace(replacement,destination)
                log,_=finish(p,barrier,case)
            assert image(alias)==image(destination)==before
            assert 'STOPPED pristine_io=1' in log
            assert ('REJECT_MIXED_BEFORE_RECOVERY nominal_ticket_match=1' in log)==(mode!='same')
            print(case, next(x for x in log.splitlines() if x.startswith('HANDLE_IDENTITIES')),flush=True)

    for mode in ('pass','rename','below-budget','stock-reconcile'):
        case=f'w{w}-singlefd-{mode}'
        with tempfile.TemporaryDirectory(prefix=case,dir=out) as d:
            d=Path(d); db=d/'live.db'; alias=d/'retained'; replacement=d/'new'
            shutil.copyfile(master, db);alias.hardlink_to(db)
            before=image(db)
            argv = [here/'build/shadow_capacity','single-fd',db,'execute',str(cap-(mode=='below-budget')),*noms]
            if mode=='below-budget':
                r=run(case,*argv,expected=4)
                assert 'CAPACITY_REFUSED_BEFORE_WRITES' in r.stdout and image(db)==before
                assert 'IO truncate' not in r.stdout and 'IO datasync' not in r.stdout
                continue
            with start(*argv) as p:
                lines=[]
                for line in p.stdout:
                    lines.append(line)
                    if line.startswith('PLANNED single_native_inode'):break
                assert lines and lines[-1].startswith('PLANNED single_native_inode'), (case,lines[-8:])
                assert before==image(db)==image(alias)
                for lock in ('maint-ofd','hold-ofd'):
                    res=run(f'{case}-{lock}',here/'build/maintenance_fence',lock,alias,expected=3)
                    assert 'BUSY_BEFORE_BACKEND_OPEN' in res.stdout
                if mode=='rename':
                    shutil.copyfile(db,replacement)
                    with replacement.open('rb+') as f: os.fsync(f.fileno())
                    replacement_before=image(replacement)
                    assert replacement_before[0]==before[0] and replacement_before[2]==before[2]
                    os.replace(replacement,db)
                if mode=='stock-reconcile':
                    # The older nonparticipating open ignores the cooperative OFD
                    # lock. Its startup reclaims an older-root frame, but leaves
                    # file identity, both header records and EOF intact.
                    with db.open('rb') as f: exact_headers=f.read(8192)
                    alias.unlink()  # The separate legacy probe requires a one-link detached fixture.
                    run(case+'-legacy-open',here/'build/hybrid_move','open-only',db)
                    alias.hardlink_to(db)
                    with db.open('rb') as f: assert f.read(8192)==exact_headers
                    observed=image(db)
                    assert observed[0]==before[0] and observed[2]!=before[2]
                expect={'rename':5,'stock-reconcile':1}.get(mode,0)
                log,err=finish(p,''.join(lines),case,expected=expect)
            if mode=='rename':
                assert 'PATH_CHANGED_BEFORE_WRITES' in log and before==image(alias) and replacement_before==image(db)
                continue
            if mode=='stock-reconcile':
                assert 'unavailable or duplicate pool frame' in err and image(db)==image(alias)==observed
                assert 'SINGLE_FD_TRIM' not in log and 'IO truncate' not in log
                print(case,'legacy open bypasses OFD; both-root recheck rejected without further changes',flush=True)
                continue
            assert f'SINGLE_FD_TRIM capacity {cap}' in log and db.stat().st_size==before[0]-131072
            assert db.stat().st_blocks==before[1]-256 and image(db)==image(alias)
            assert re.findall(r'property_destination_slot=(\d+)',err)==noms
            for previous in (False,True):
                chosen = d/f'selected-{previous}.db'
                shutil.copyfile(db,chosen)
                if previous:
                    run(case+'-select-earlier',here/'build/hybrid_census','force-older',chosen)
                assert 'verify-stripe rows=80000 ' in run(case+f'-graph-{previous}',
                    here/'build/hybrid_seed','verify-stripe',chosen,'100000').stdout
            print(case, next(x for x in log.splitlines() if x.startswith('SINGLE_FD_TRIM')),flush=True)
    assert image(master)==baseline


with ThreadPoolExecutor(max_workers=2) as exec:
    for result in [exec.submit(suite,w,c,n) for w,c,n in ((1,29,['266']),(8,32,['231','233']))]:
        result.result()
