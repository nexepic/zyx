"""Check one Linux kernel-lease guard before the first real source write."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
import shutil
import subprocess
import tempfile

here=Path(__file__).resolve().parent
out=here/'leased-plan-evidence'
out.mkdir(exist_ok=True)
env=dict(os.environ,ZYX_TEST_REUSE_PROPERTY_POOLS='1',ZYX_LAB_ALIGN_NO_IDS='1',
         ZYX_LAB_REQUIRE_KERNEL_LEASE='1')


def image(p):
    with p.open('rb') as f: h=hashlib.file_digest(f,'sha256').hexdigest()
    s=p.stat()
    return s.st_size,s.st_blocks,h


def case(w,credits,noms,mode):
    master=here/f'revised/width{w}/stripe.db'
    master_before=image(master)
    with tempfile.TemporaryDirectory(dir=out,prefix=f'w{w}-{mode}-') as d:
        root=Path(d)/'case.db'
        shutil.copyfile(master,root)
        alias=Path(d)/'alias.db'
        alias.hardlink_to(root)
        with root.open('rb+') as f: os.fsync(f.fileno())
        before=image(root)
        cmd=[here/'build/shadow_capacity','single-fd',root,'execute',str(credits),*noms]
        if mode=='legacy-reader-already-open':
            with alias.open('rb'):
                r=subprocess.run(cmd,capture_output=True,text=True,env=env,timeout=20)
                assert r.returncode==6 and 'KERNEL_LEASE_REFUSED_BEFORE_WRITES' in r.stdout and image(root)==before
            (out/f'w{w}-{mode}.log').write_text(r.stdout+r.stderr)
        else:
            with subprocess.Popen(cmd,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True,env=env) as p:
                prefix=[]
                for line in p.stdout:
                    prefix.append(line)
                    if line.startswith('PLANNED single_native_inode'):break
                assert prefix and prefix[-1].startswith('PLANNED')
                if mode=='legacy-opens-after-plan':
                    # Stock binary uses its ordinary blocking open; no OFD or
                    # lease cooperation. It completes only once guard aborts.
                    with subprocess.Popen([here/'build/hybrid_census','frames-only',alias],stdout=subprocess.PIPE,
                                          stderr=subprocess.PIPE,text=True) as r:
                        try:
                            r.wait(timeout=0.40)
                            raise AssertionError('stock read did not block in open')
                        except subprocess.TimeoutExpired: pass
                        stdout,stderr=p.communicate('continue\n',timeout=60)
                        legacy_out,legacy_err=r.communicate(timeout=20)
                        (out/f'w{w}-{mode}-legacy.log').write_text(legacy_out+legacy_err)
                        assert r.returncode==0,(legacy_out,legacy_err)
                else: stdout,stderr=p.communicate('continue\n',timeout=60)
                text=''.join(prefix)+stdout
                (out/f'w{w}-{mode}.log').write_text(text+stderr)
                if mode=='legacy-opens-after-plan':
                    assert p.returncode==7 and 'LEASE_BREAK_BEFORE_WRITES' in text
                    assert 'IO truncate' not in text and image(alias)==image(root)==before
                else:
                    assert p.returncode==0,(text,stderr)
                    assert 'SINGLE_FD_TRIM' in text and root.stat().st_size==before[0]-131072
        print(f'W{w} {mode}: verified',flush=True)
    assert image(master)==master_before


with ThreadPoolExecutor(max_workers=3) as pool:
    cases=(pool.submit(case,*layout,mode) for layout in ((1,29,['266']),(8,32,['231','233']))
            for mode in ('legacy-reader-already-open','legacy-opens-after-plan','uncontended'))
    for f in list(cases): f.result()
