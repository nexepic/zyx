import gzip, hashlib, os, shutil, subprocess, fcntl
from pathlib import Path
p=Path('test.native').absolute()
q='MATCH (a:N {k:0})-[e:E]->(b:N)-[f:T]->(c:N) RETURN COUNT(*),MAX(f.i)'
manifest=dict(line.split()[::-1] for line in Path('../a638/packed').read_text().splitlines())
def check(name, data, cases):
    assert not p.exists() and shutil.disk_usage('.').free>len(data)+24*1024**2+131072
    with p.open('xb') as f: f.write(data)
    for mode, cap in cases:
        env=dict(os.environ)
        if cap is not None: env['QCAP']=str(cap)
        r=subprocess.run(['taskset','-c','2','tmp/small',str(p),mode,q]+(['3'] if mode=='q' else []),env=env,capture_output=True,text=True)
        print(name,mode,cap,r.returncode,repr(r.stdout),repr(r.stderr),flush=True)
        assert r.returncode==0
        if mode=='guard' and cap is not None and name!='512':
            assert r.stdout.startswith('1 OK') == (cap in (204679,449009,150107))
    with p.open('r+b') as fd:
        fcntl.fcntl(fd,fcntl.F_SETLEASE,fcntl.F_WRLCK)
        assert fd.read()==data and p.stat().st_nlink==1
        p.unlink()
for name,limit in [('dynfive',204679),('dynrotate',449009),('dynone',150107)]:
    b=gzip.decompress(Path('../a638',name+'.native.gz').read_bytes())
    assert hashlib.sha256(b).hexdigest()==manifest[name+'.native']
    check(name,b,[('guard',limit-1),('guard',limit),('many',None)])
b=gzip.decompress(Path('../a561/512r.gz').read_bytes())
check('512',b,[('guard',573545),('many',None)])
for k in ('inter4096','sorted4096','inter16384','sorted16384'):
    f=Path('../a559',k+'u0.native')
    b=f.read_bytes()
    assert hashlib.sha256(b).hexdigest()+'  ./'+f.name in Path('../a559/SHA256').read_text()
    if shutil.disk_usage('.').free <= len(b)+24*1024**2+131072:
        print(k,'space gate',len(b),flush=True); continue
    check(k,b,[('many',None),('guard',None),('q',None)])
q=q.replace('f.i','f.v')
for i in range(6):
    name='dyn'+str(i)
    b=gzip.decompress(Path('../a638',name+'.native.gz').read_bytes())
    assert hashlib.sha256(b).hexdigest()==manifest[name+'.native']
    check(name,b,[('q',None)])
