import gzip,hashlib,json,random,re,shutil,subprocess,sys,time,resource,os,fcntl
from pathlib import Path
root=Path('/path/to/research'); here=root/'a677'; floor=24*1024**2
def digest(p):
 with p.open('rb') as f:return hashlib.file_digest(f,'sha256').hexdigest()
env={}
exec((root/'a674/run.py').read_text().split('manifest=')[0],{'__file__':str(root/'a674/run.py'),**env},loc:= {})
queries=[('boundedSelective2','MATCH (a:N {k:0})-[e:T]->(b:N)-[f:E]->(c:N) WHERE f.i=1 RETURN COUNT(*),MAX(f.i)'),('highRepeatControl','MATCH (a:N {k:0})-[e:E]->(b:N) RETURN COUNT(*),MAX(e.i)'),('projectionUnordered','MATCH (a:N)-[e:E]->(b:N) RETURN a.k,b.k,e.i')]
# The oracle has no closure over the globals of the previous exec.
oracle=loc['oracle']
src=root/'a578/first/small.gz'; base=here/'a578'; db=here/'trial.native'
assert f'{digest(src)}  ./first/small.gz' in (root/'a578/SHA256').read_text().splitlines()
with gzip.open(src,'rb') as f:
 hh=hashlib.sha256();n=0
 for b in iter(lambda:f.read(65536),b''):hh.update(b);n+=len(b)
want=hh.hexdigest()
assert f'tmp/small {want}' in (root/'a578/saved').read_text().splitlines()
assert shutil.disk_usage(here).free>floor+n+8*1024**2
with gzip.open(src,'rb') as f,base.open('xb') as o:shutil.copyfileobj(f,o)
assert digest(base)==want;base.chmod(0o700)
factor=root/'a675/driver'
assert digest(factor)==(root/'a653/restore').read_text().split()[0]
print(json.dumps({'a578':want,'a652':digest(factor),'kuzu':'A399 signed 0.11.3'}),flush=True)
def cleanup(p,sha):
 with p.open('r+b') as f:
  fcntl.fcntl(f,fcntl.F_SETLEASE,fcntl.F_WRLCK)
  assert p.stat().st_nlink==1 and hashlib.file_digest(f,'sha256').hexdigest()==sha
  p.unlink()
rng=random.Random(1677)
manifest=(root/'a559/SHA256').read_text().splitlines()
try:
 for hist in ('inter','sorted'):
  prefix=root/'a559'/f'{hist}16384'
  native=Path(str(prefix)+'u0.native'); kuzu=prefix.with_suffix('.kuzu'); inp=prefix.with_suffix('.in')
  sha,ksig,isig=map(digest,(native,kuzu,inp))
  for p,s in ((native,sha),(kuzu,ksig),(inp,isig)):assert f'{s}  ./{p.name}' in manifest
  expected=[[[1,1]],[[8254,220479]],oracle(inp)[0]]
  assert shutil.disk_usage(here).free>floor+native.stat().st_size+1024**2
  with native.open('rb') as f,db.open('xb') as o:shutil.copyfileobj(f,o)
  assert digest(db)==sha
  failed=set()
  try:
   order=list(range(len(queries)));rng.shuffle(order)
   for j in order:
    key,q=queries[j]; exp=expected[j]
    for rep in range(6 if key=='highRepeatControl' else 3):
     arms=['A652','A578','K'];rng.shuffle(arms)
     for arm in arms:
      if (key,arm) in failed:continue
      repeats='3' if key!='selective2' else '1'
      if arm=='K':args=[str(root/'zyx-tools/bin/python'),'-B',str(root/'a399/k.py'),str(prefix),'q',repeats,q]
      else:args=[str(factor if arm=='A652' else base),str(db),'q',q,repeats]
      begin=time.monotonic_ns()
      p=subprocess.run(['taskset','-c','2',*args],capture_output=True,text=True,timeout=100)
      if p.returncode:
       failed.add((key,arm));print(json.dumps([hist,key,rep,arm,'error',p.returncode,p.stderr]),flush=True);continue
      if arm=='K':
       rows=json.loads(p.stdout);assert all(v is None or type(v) is int for row in rows for v in row)
      else:
       rows=[]
       for line in p.stdout.splitlines():
        assert line.startswith('SDK fresh ')
        def decode(t):
         ty,v=t.split(':',1);assert ty in ('0','2');return None if ty=='0' else int(v)
        rows.append([decode(t) for t in line.split()[2:]])
      if key=='projectionUnordered':rows.sort(key=lambda row:row[2])
      if exp is None:
       assert len(rows)==5 and len({tuple(r) for r in rows})==5 and all(r in expected[0] for r in rows)
      else:assert rows==exp,(hist,key,arm,rows[:3],exp[:3])
      runs=[list(map(int,l.split()[1:])) for l in p.stderr.splitlines() if l.startswith('ns ')]
      phases=next(list(map(int,l.split()[1:])) for l in p.stderr.splitlines() if l.startswith('open_tx_ns '))
      assert len(runs)==int(repeats) and all(r[-1]==len(rows) for r in runs)
      sig=hashlib.sha256(json.dumps(rows).encode()).hexdigest()
      print(json.dumps([hist,key,rep,arm,'ok',len(rows),sig,phases,runs,time.monotonic_ns()-begin]),flush=True)
  finally:
   assert digest(native)==sha and digest(kuzu)==ksig and digest(inp)==isig
   cleanup(db,sha)
finally:cleanup(base,want)
