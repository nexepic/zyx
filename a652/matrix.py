import gzip, hashlib, json, os, shutil, subprocess, fcntl
from pathlib import Path
p=Path('matrix.native').absolute()
baseline={}
for log in ('matrix.log','dyn.log'):
    for line in Path('../a638',log).read_text().splitlines():
        if not line.startswith('['): continue
        exe, name, args, env, rc, out, err=json.loads(line)
        if exe.endswith('ctrlnative.run') and args[0]=='q':
            baseline.setdefault(name,[]).append((args,rc,out,err))
manifest=dict(line.split()[::-1] for line in Path('../a638/packed').read_text().splitlines())
def error(msg):
    return next((line for line in msg.splitlines() if line.startswith('error ')),None)
for name,cases in baseline.items():
    if name=='mix.native': cases=cases[-1:]
    data=gzip.decompress(Path('../a638',name+'.gz').read_bytes())
    assert hashlib.sha256(data).hexdigest()==manifest[name]
    assert shutil.disk_usage('.').free>len(data)+24*1024**2+131072
    with p.open('xb') as f:f.write(data)
    for args,rc,out,err in cases:
        r=subprocess.run(['taskset','-c','2','tmp/small',str(p),*args],capture_output=True,text=True)
        assert (r.returncode,r.stdout,error(r.stderr))==(rc,out,error(err)),(name,args,r.stderr)
    with p.open('r+b') as fd:
        fcntl.fcntl(fd,fcntl.F_SETLEASE,fcntl.F_WRLCK)
        assert fd.read()==data and p.stat().st_nlink==1
        p.unlink()
    print(name,len(cases),'typed / error match',flush=True)
