import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

here=Path(__file__).resolve().parent
exe=here/'build/shadow_capacity'
def image(p):
    with p.open('rb') as fd:
        return (p.stat().st_size,p.stat().st_blocks,hashlib.file_digest(fd,'sha256').hexdigest())

def run(args,env):
    return subprocess.run([exe,*args],capture_output=True,text=True,timeout=60,env=env)
def fields(p):
    assert p.returncode==0,p
    ln=next(ln for ln in p.stdout.splitlines() if ln.startswith('RELEASE_FORECAST '))
    return dict(zip(ln.split()[1::2],ln.split()[2::2])) | {'route_ids':ln.split('ids=')[1]}

for width, cap in ((1,29),(8,32)):
    master=here/f'revised/width{width}/stripe.db'
    before=image(master)
    env=dict(os.environ,ZYX_TEST_REUSE_PROPERTY_POOLS='1',ZYX_LAB_FRAME_CREDITS=str(cap),ZYX_LAB_ROUTE_INTENTS='1')
    with tempfile.TemporaryDirectory(prefix='release-plan-',dir=here) as d:
        moved=Path(d)/'moved.db'
        shutil.copyfile(master,moved)
        move=run(['dense',moved,'move-only'],env)
        assert move.returncode==0,move
        m=image(moved)
        # Forecasts receive the source image plus a budget only. No route trace
        # or measured demand is supplied to the C++ planner.
        plan_cases={}
        for variant,budget in (('plan-release',14),('plan-release',13),('plan-release-no-erase',14)):
            got=run(['shadow',moved,variant,str(budget)],env)
            (here/f'release-plan-w{width}-{variant}-{budget}.log').write_text(got.stdout+got.stderr)
            assert image(moved)==m
            plan_cases[variant,budget]=fields(got)
            print(f'W{width} {variant} budget={budget} {got.stdout.splitlines()[-2]} {got.stdout.splitlines()[-1]}',flush=True)
        too_small=run(['shadow',moved,'plan-release','7'],env)
        assert too_small.returncode!=0 and 'UNKNOWN: private projected frame budget exhausted' in too_small.stderr,too_small
        assert image(moved)==m
        real=run(['shadow',master,'full'],env)
        assert real.returncode==0,real
        want=list(re.finditer(r'^INTENTS gen (\d+) gross (\d+) count (\d+) rebuild (\d+) ids=([^\n]*)$',
                             real.stderr,re.M))[-1].groups()
        good=plan_cases['plan-release',14]
        assert (good['gen'],good['gross'],good['final'],'0',good['route_ids'])==want,(good,want)
        assert good['decision']=='STAGE_FITS'
        assert plan_cases['plan-release',13]['decision']=='UNKNOWN'
        assert int(plan_cases['plan-release-no-erase',14]['gross'])<int(good['gross'])
        assert image(master)==before and image(moved)==m
