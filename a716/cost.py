from pathlib import Path
from math import ceil
import gzip, hashlib, bisect
def verified(path, manifest):
    with path.open('rb') as f: digest=hashlib.file_digest(f,'sha256').hexdigest()
    assert any(line.startswith(digest+' ') and line.endswith('/'+path.name) for line in manifest.read_text().splitlines())
    print(path,digest)
def key(v,rid):
    return (2<<128)|((v+(1<<63))<<64)|rid
def pages(entries):
    used=32
    n=0
    first=[]
    for k,r in entries:
        delta=(23 if n%8==0 else 2+((k^prev).bit_length()+7)//8)
        cost=delta+max(1,(r.bit_length()+6)//7)
        if used+cost>3864:
            used=32
            n=0
            cost=23+max(1,(r.bit_length()+6)//7)
        if not n:first.append(k)
        used+=cost
        prev=k
        n+=1
    return first
def report(label,first):
    # Conservative 10 byte child pointer and one extra first-key entry per parent
    levels=[len(first)]
    while len(first)>1:
        first=pages((x,2**64-1) for x in first)
        levels.append(len(first))
    total=sum(levels)
    print(label,levels,total,total*4096,ceil(total/31)*131072)
for history in ['inter','sorted']:
    p=Path('a559')/(history+'16384u0.rows.gz')
    verified(p,p.parent/'SHA256')
    with gzip.open(p,'rt') as f:
        vals=[(int(t[6][2:]),int(t[2][2:]),t[5]) for t in map(str.split,f)]
    assert len(vals)==16384
    vals.sort(key=lambda x:x[1]); assert len({x[1] for x in vals})==16384; print('first7',sorted(vals)[:7])
    keys=[(key(v,r),r) for v,r,t in vals]
    report(history,pages(sorted(keys)))
    for n in [128,512,2048]:
        first=pages(sorted(keys[:-n]))
        touched={max(0,bisect.bisect_right(first,k)-1) for k,r in keys[-n:]}
        print('last RID suffix',n,len(touched),len(first))
    for n in [1,128,512]:
        first=pages(sorted(keys))
        touched={max(0,bisect.bisect_right(first,k)-1) for k,r in keys[::len(keys)//n]}
        print('spread updates old keys',n,len(touched),len(first))
for history in ['hot','spread']:
    p=Path('/tmp/a280')/history/'input/E.csv'
    verified(p,p.parent.parent/'inputs')
    with p.open() as f:
        for i,line in enumerate(f):
            assert int(line.split(',')[2])==i
        assert i==999999
for label,offset in [('1M ordinal',0),('1M wide RID',1<<35)]:
    report(label,pages((key(i,offset+i+1),offset+i+1) for i in range(1000000)))
