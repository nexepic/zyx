from pathlib import Path
import hashlib
import os
import shutil
import subprocess
import tempfile

here=Path(__file__).resolve().parent
exe=here/'build/shadow_shrink'
env=dict(os.environ,ZYX_LAB_ALIGN_NO_IDS='1')
def image(p):
    with p.open('rb') as f:
        return (p.stat().st_size,p.stat().st_blocks,hashlib.file_digest(f,'sha256').hexdigest())

for w in (1,8):
    master=here/f'pinned-release/w{w}/moved.db'
    expected=image(master)
    with tempfile.TemporaryDirectory(prefix='tail-sync-',dir=here) as d:
        for mode in ('tail-control','tail-pre-sync','tail-ftruncate','tail-post-sync'):
            dense=Path(d)/'dense.db'
            shutil.copyfile(master,dense)
            actual=subprocess.run([exe,'dense',dense,mode],capture_output=True,text=True,timeout=60,env=env)
            shadow=subprocess.run([exe,'shadow',master,mode,dense],capture_output=True,text=True,timeout=60,env=env)
            for name,proc in [('dense',actual),('shadow',shadow)]:
                (here/f'tail-sync-w{w}-{mode}-{name}.log').write_text(proc.stdout+proc.stderr)
                assert proc.returncode==0,(w,mode,name,proc.stderr)
            audit=shadow.stdout.splitlines()
            assert any(x.startswith("ALIGN_NO_IDS") for x in audit)
            assert actual.stdout.splitlines()==[x for x in audit if not x.startswith(('MATCH_ALL_BYTES','OVERLAY'))]
            assert image(master)==expected
            if mode!="tail-control": assert any(x.startswith("TAIL_ERROR") for x in audit)
            assert dense.stat().st_size==expected[0]-128*1024 and 'MATCH_ALL_BYTES' in shadow.stdout
            print(f'W{w} {mode}: '+'; '.join(x for x in audit if x.startswith(('TAIL_ERROR','ORDINARY_RETRY',
                            'EXPLICIT_RETRY','RESULT','ROOT','ALIGN_NO_IDS'))),flush=True)
