from collections import defaultdict
import json,statistics as s
g=defaultdict(dict)
for name in ('matrix.jsonl','follow.jsonl'):
 for l in open(name):
  a=json.loads(l)
  if not isinstance(a,list):continue
  h,q,r,arm,status=a[:5]
  g[h,q,arm][r]=a
print('| 语句 | 布局 | A652 首 / 热 ms | A578 首 / 热 ms | K 首 / 热 ms | A652/A578 热配对中位 |')
print('|---|---|---:|---:|---:|---:|')
def f(x):return f'{x:.3f}'
for q,h in sorted({(q,h) for h,q,a in g}):
 cols=[];hotall={};sh=set()
 for arm in ('A652','A578','K'):
  r=g[h,q,arm]
  if not r or any(a[4]!='ok' for a in r.values()):
   cols.append('超时或失败' if r else '缺项')
   continue
  def full(t):return (sum(t[:3]) if arm=='K' else t[2])/1e6
  first=s.median(full(a[8][0]) for a in r.values())
  hh={i:s.median(full(t) for t in a[8][1:]) for i,a in r.items() if len(a[8])>1}
  hotall[arm]=hh
  cols.append(f(first)+' / '+(f(s.median(hh.values())) if hh else '—'))
  sh|={a[6] for a in r.values()}
 x=hotall.get('A652',{}); y=hotall.get('A578',{})
 ratios=[x[k]/y[k] for k in x.keys()&y.keys()]
 print('| '+ ' | '.join([q,h,*cols,f(s.median(ratios)) if ratios and len(sh)==1 else '—'])+' |')
