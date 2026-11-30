"""Compare standalone sizing to independent actual move/publication logs."""
from pathlib import Path
import hashlib
import re
import subprocess

here = Path(__file__).resolve().parent
exe = here / 'build/shadow_shrink'
payload = here / 'build/payload_placement'


def image(p):
    with p.open('rb') as f:
        st = p.stat()
        return st.st_size, st.st_blocks, hashlib.file_digest(f,'sha256').hexdigest()


for w, demand, destinations in ((1,14,['266']),(8,17,['231','233'])):
    source = here / f'revised/width{w}/stripe.db'
    moved = here / f'pinned-release/w{w}/moved.db'
    before = image(source),image(moved)
    oracle = re.search(r'^INTENTS gen (\d+) gross (\d+) count (\d+) rebuild 0 ids=(\S+)',
                       (here / f'real-route-w{w}.log').read_text(),re.M).groups()
    plan = []
    for budget in (demand-1,demand):
        res = subprocess.run([exe,'shadow',source,'plan-move',str(budget),*destinations],
                             capture_output=True,text=True,timeout=90,check=True)
        (here / f'move-plan-w{w}-{budget}.log').write_text(res.stdout+res.stderr)
        line, = [l for l in res.stdout.splitlines() if l.startswith('MOVE_FORECAST')]
        expected = 'STAGE_FITS' if budget==demand else 'UNKNOWN'
        assert re.search(r'gen (\d+) payload_frames \d+ gross (\d+) final (\d+)',line).groups()==oracle[:3]
        assert f'decision {expected}' in line and f'durable_writes 0 ids={oracle[3]}' in line
        assert all(x.split()[1]=='write' and int(x.split()[2])>=131072
                   for x in res.stdout.splitlines() if x.startswith('IO '))
        projected = ['PLAN '+' '.join(x.split()[1:4]) for x in res.stdout.splitlines()
                     if x.startswith('MOVE_POINT')]
        assert projected
        if plan: assert plan==projected
        plan=projected
        print(f'W{w} {budget=} {line}')
    points = subprocess.run([payload,'real-observe',moved,*[x.split()[1] for x in plan]],
                            capture_output=True,text=True,timeout=90,check=True)
    assert [l for l in points.stdout.splitlines() if l.startswith('PLAN ')]==plan
    for name,bad,budget in (('wrong-pool',['3'],demand),('exhausted-upstream',destinations,1),
                            ('duplicate',[destinations[0]]*2,demand)):
        res = subprocess.run([exe,'shadow',source,'plan-move',str(budget),*bad],
                             capture_output=True,text=True,timeout=90)
        (here / f'move-plan-w{w}-{name}.log').write_text(res.stdout+res.stderr)
        assert res.returncode!=0 and 'STAGE_FITS' not in res.stdout,(w,name,res.returncode)
        assert 'IO truncate' not in res.stdout and 'IO sync' not in res.stdout and 'IO datasync' not in res.stdout
    assert before==(image(source),image(moved))
    print(f'W{w}: verified {len(plan)} ordered placements and three negative cells, masters unchanged.')
