from pathlib import Path
import gzip, hashlib, statistics as st
root = Path(__file__).resolve().parent.parent / 'a679'
manifest = (root/'SHA256').read_text().splitlines()
def check(p):
    assert hashlib.sha256(p.read_bytes()).hexdigest()+'  '+p.name in manifest
for name in ['stages.hpp','sdk.cpp','generic.py','instrument.py']:
    check(root/name)
for layout in ['inter','sorted']:
    for workload in ['aggregate','miss','projection']:
        rows=[]
        for p in sorted(root.glob(f'{layout}-{workload}-stages-*.out.gz')):
            check(p)
            for run in gzip.open(p,'rt').read().split('RUN ')[1:]:
                lines=run.splitlines()
                n,w,d,c,dr,*_=map(int,lines[0].split())
                if not n: continue
                stages = [list(map(int,l.split()[1:])) for l in lines if l.startswith('STAGE ')]
                assert [a[0] for a in stages]==list(range(15))
                assert 0 <= c-sum(a[2] for a in stages)<100000
                def share(*idx):
                    return sum(stages[i][2] for i in idx)/(c+dr)
                row=share(4,6,9,13,14)
                narrow=row+share(5)
                wide=narrow+share(3,7,8)
                no_handoff=wide-share(6)
                residual=1-wide
                # In projection Handoff includes publication. Keep it intact in this sensitivity case.
                usable_row=row-(share(6) if workload=='projection' else 0)
                other_work=wide-row
                required=(.53-.8*usable_row)/other_work
                conservative=1/(1.03-.8*usable_row-.4*other_work)
                rows.append([row,narrow,wide,no_handoff,share(3),share(5),share(6),share(7,8),share(12),dr/(c+dr),.53/wide,1/(1.03-.8*wide),sum(a[3] for a in stages)*440/(c+dr),residual,required,conservative,share(1,12),share(4,13,14,9)])
        assert len(rows)==6
        print(layout,workload, 'row narrow wide exclH select prefetch H terminal read drain needed speed calib residual other_required speed80_40 supply_read bind_emit_in_drop')
        for f in [min,st.median,max]:
            print(f.__name__,*(round(f(col),4) for col in zip(*rows)))
        print('pass .6625 narrow, wide, exclH',*[sum(x[k]>=.6625 for x in rows) for k in (1,2,3)])
