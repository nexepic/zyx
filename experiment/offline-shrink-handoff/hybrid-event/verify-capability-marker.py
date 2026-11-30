"""Detached compatibility gates for one unsupported A/B record."""
from pathlib import Path
import hashlib
import os
import re
import shutil
import struct
import subprocess
import tempfile
import zlib

here=Path(__file__).resolve().parent
out=here/'marker-evidence'
out.mkdir(exist_ok=True)
sdk=here/'build/marker_sdk_probe'
native=here/'build/hybrid_census'
cli=here/'build/marker_source_cli'
SIZE=4096
CRC=116


def image(path):
    with path.open('rb') as f:
        s=path.stat()
        return s.st_size,s.st_blocks,hashlib.file_digest(f,'sha256').hexdigest()


def header_slots(db):
    with db.open('rb') as f: return [f.read(SIZE),f.read(SIZE)]


def generation(h):
    return struct.unpack_from('<Q',h,16)[0]


def patch(db,slot,kind):
    a,b=header_slots(db)
    target=(a,b)[slot]
    # For the publication collision use the supported root's contents as a
    # test-only next generation. No deployed format or production DB is changed.
    h=bytearray(max((a,b),key=generation) if kind=='transition' else target)
    n=struct.unpack_from('<H',h,6)[0]
    orig=struct.unpack_from('<I',h,CRC)[0]
    struct.pack_into('<I',h,CRC,0)
    assert zlib.crc32(h[:n])==orig and zlib.crc32(h[n:])==struct.unpack_from('<I',h,112)[0]
    if kind!='flag':
        struct.pack_into('<H',h,4,struct.unpack_from('<H',h,4)[0]+1)
    else:
        struct.pack_into('<I',h,8,struct.unpack_from('<I',h,8)[0]|(1<<31))
    if kind=='transition':
        struct.pack_into('<Q',h,16,generation(h)+1)
        struct.pack_into('<Q',h,24,struct.unpack_from('<Q',h,24)[0]+1)
    struct.pack_into('<I',h,CRC,zlib.crc32(h[:n]))
    with db.open('r+b') as f:
        f.seek(slot*SIZE)
        f.write(h[:CRC] if kind=='torn' else h)
        f.flush()
        os.fsync(f.fileno())


def run(label,*argv,codes=(0,)):
    r=subprocess.run(argv,text=True,capture_output=True,timeout=60)
    (out/(label+'.log')).write_text(r.stdout+r.stderr)
    assert r.returncode in codes,(label,r.returncode,r.stderr)
    return r


def opens(db,tag,unsupported):
    saved=image(db)
    r=run(tag+'-native',native,'frames-only',db,codes=(1,) if unsupported else (0,))
    x=run(tag+'-sdk',sdk,'view',db,codes=(3,) if unsupported else (0,))
    assert ('COUNT ' in x.stdout)!=unsupported
    if unsupported:
        assert re.search(r'unsupported|reserved',r.stderr,re.I)
        assert image(db)==saved
    if cli.exists():
        # CLI's own exec handler can print error while returning zero.
        case=run(tag+'-cli',cli,'database','exec',db,out/'count.cypher',codes=(0,1,3))
        if unsupported:
            assert re.search(r'unsupported|reserved|complete relocatable',case.stderr,re.I)
            assert image(db)==saved
        else: assert not case.stderr
    return x.stdout.strip()


with tempfile.TemporaryDirectory(dir=out,prefix='marker-') as d:
    d=Path(d)
    clean=d/'clean.db'
    run('seed',sdk,'create',clean)
    saved=image(clean)
    (out/'count.cypher').write_text('MATCH (n:MarkerLab) RETURN count(n);\n')
    plain=d/'clean-copy.db'
    shutil.copyfile(clean,plain)
    assert opens(plain,'backup-restore-clean',False)=='COUNT 1'
    results=[]
    for slot in (0,1):
        for kind in ('version','flag','torn'):
            tag=f'{kind}-{slot}'
            file=d/(tag+'.db')
            shutil.copyfile(clean,file)
            patch(file,slot,kind)
            backup=d/(tag+'-backup.db')
            shutil.copyfile(file,backup)
            expectation=''
            if kind=='torn':
                reference=d/(tag+'-reference.db')
                shutil.copyfile(clean,reference)
                with reference.open('r+b') as f: f.seek(SIZE*slot); f.write(b'\0')
                expectation=run(tag+'-reference',sdk,'view',reference).stdout.strip()
            observed=opens(file,tag,kind!='torn')
            restored=opens(backup,tag+'-fresh-restore',kind!='torn')
            if kind=='torn': assert restored==observed==expectation
            print(tag,'fallback '+observed if kind=='torn' else 'fresh refused, restored copy refused, no writes',flush=True)

    for mode in ('open-idle','prepared','pinned','publishing'):
        file=d/(mode+'.db')
        shutil.copyfile(clean,file)
        with subprocess.Popen([sdk,mode,file],stdin=subprocess.PIPE,stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE,text=True) as p:
            line=p.stdout.readline().strip()
            assert line.startswith({'open-idle':'SDK_OPEN','prepared':'SDK_STAGED',
                                    'pinned':'PINNED 1','publishing':'WRITE_PENDING slot '}[mode]),(mode,line,p.communicate())
            slots=header_slots(file)
            slot=int(line.split()[-1]) if mode=='publishing' else min(range(2),key=lambda i:generation(slots[i]))
            patch(file,slot,'transition')
            stored=image(file)
            refused=run(mode+'-marker-live',native,'frames-only',file,codes=(1,))
            assert 'unsupported' in refused.stderr and image(file)==stored
            stdout,stderr=p.communicate('continue\n',timeout=60)
            (out/(mode+'-held.log')).write_text(line+'\n'+stdout+stderr)
            assert p.returncode==0,(mode,stdout,stderr)
        if mode=='publishing':
            assert 'COMMIT_ACK' in stdout and opens(file,'post-collision-fresh',False)=='COUNT 2'
        elif mode=='pinned':
            assert 'AFTER_PIN_REFUSED' in stdout and 'unsupported' in stdout and image(file)==stored
        else:
            assert 'WRITE_REFUSED' in stdout and 'COMMIT_ACK' not in stdout and image(file)==stored,(mode,stdout)
        print(mode,stdout.strip().replace('\n','; '),flush=True)
    assert image(clean)==saved
