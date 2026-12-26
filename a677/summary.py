from collections import defaultdict
from pathlib import Path
import json,statistics as s
g=defaultdict(list)
for line in (Path('matrix.jsonl').read_text() + (Path('follow.jsonl').read_text() if Path('follow.jsonl').exists() else '')).splitlines():
 try:a=json.loads(line)
 except ValueError:continue
 if isinstance(a,list):g[a[0],a[1]].append(a)
def f(x):return '-' if x is None else f'{x:.3f}'
def med(x):return s.median(x) if x else None
for (h,q),rows in sorted(g.items()):
 relation={};sigs=set()
 for arm in ('A652','A578','K'):
  rr=[r for r in rows if r[3]==arm and r[4]=='ok']
  if not rr:
   print(h,q,arm,0,'errors',sum(r[3]==arm for r in rows))
   continue
  sigs|={r[6] for r in rr}
  def full(t):return (sum(t[:3]) if arm=='K' else t[2])/1e6
  def hot(r):return med([full(t) for t in r[8][1:]])
  hotmap={r[2]:hot(r) for r in rr if hot(r) is not None}
  relation[arm]=hotmap
  print(h,q,arm,len(rr),'rows',rr[0][5],
        'open/begin/first/hot/minmax',*(f(v) for v in (
            med([r[7][0]/1e6 for r in rr]),med([r[7][1]/1e6 for r in rr]),
            med([full(r[8][0]) for r in rr]),med(list(hotmap.values())),
            min(hotmap.values(),default=None),max(hotmap.values(),default=None))),
        'hot execute/drain',*(f(med([t[i]/1e6 for r in rr for t in r[8][1:]])) for i in ((1,2) if arm=='K' else (0,1))))
 for arm in ('A578','K'):
  a=relation.get('A652',{});b=relation.get(arm,{})
  vals=[a[k]/b[k] for k in sorted(a.keys()&b.keys()) if b[k]]
  if vals and len(sigs)==1:
   print(h,q,'A652/'+arm,'paired',len(vals),'faster',sum(x<1 for x in vals),'median/min/max',*(f(x) for x in (med(vals),min(vals),max(vals))))
 if len(sigs)>1:print(h,q,'different ordered row digests',len(sigs),'speed ratios omitted')
