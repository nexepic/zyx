from pathlib import Path as P
import os,sys,subprocess as sp,hashlib,gzip,shutil
sha=lambda p:hashlib.sha256(p.read_bytes()).hexdigest()
def stat(k):
 s=p.stat();print(id,k,s.st_size,s.st_blocks*512,sha(p),shutil.disk_usage('.').free,flush=True)
for n in sys.argv[1:]:
 for g in ('inter','sorted'):
  name=g+n
  data=P('/tmp/a399/'+name+'.in')
  ref=P('../a399/'+name+'.rows').read_bytes().splitlines()
  assert len(ref)==int(n)
  assert data.read_bytes().splitlines()==[b' '.join([x[2:]for x in l.split()[2:7]]+[l.split()[7][:1],l.split()[7][2:]]) for l in ref]
  for u in [0,1]:
   id=name+'u'+str(u);p=P(id+'.native')
   assert not p.exists() and shutil.disk_usage('.').free>38000000
   env=dict(os.environ);env.pop('WITHOUT',None)
   if not u:env['WITHOUT']='1'
   def call(*args):
    with open(id+'.log','ab')as err:return sp.check_output(['taskset','-c','2','./ctrlnative.run',p,*args],env=env,stderr=err)
   call('seed',data);stat('close')
   r=call('read');stat('reopen')
   assert [x.split()[3:]for x in r.splitlines()]==[x.split()[3:]for x in ref]
   if not u:out=r
   else:assert r==out
   with gzip.open(id+'.rows.gz','wb')as f:f.write(r)
   print(id,'typed',hashlib.sha256(r).hexdigest(),len(ref),flush=True)
