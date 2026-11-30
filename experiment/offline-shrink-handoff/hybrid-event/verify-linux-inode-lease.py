"""Test a kernel lease as a candidate Linux-only guard on detached files."""
import errno
import fcntl
import mmap
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

here=Path(__file__).resolve().parent
signals=[]
signal.signal(signal.SIGIO,lambda signum,frame:signals.append(time.monotonic()))
break_time=int(Path('/proc/sys/fs/lease-break-time').read_text())


def lease(fd,kind):
    return fcntl.fcntl(fd,fcntl.F_SETLEASE,kind)


def locked(path):
    fd=os.open(path,os.O_RDWR|os.O_CLOEXEC)
    fcntl.fcntl(fd,fcntl.F_SETOWN,os.getpid())
    lease(fd,fcntl.F_WRLCK)
    return fd


def unavailable_before_admission(path, active, tag):
    fd=os.open(path,os.O_RDWR|os.O_CLOEXEC)
    try:
        lease(fd,fcntl.F_WRLCK)
    except OSError as e:
        assert e.errno in (errno.EAGAIN,errno.EACCES),e
        print(tag,'existing access prevents write lease',flush=True)
    else:
        lease(fd,fcntl.F_UNLCK)
        raise AssertionError((tag,'unexpected lease'))
    finally:
        os.close(fd)


def holders(path, alias):
    for flags,tag in ((os.O_RDONLY,'existing reader'),(os.O_RDWR,'existing writer')):
        active=os.open(alias,flags|os.O_CLOEXEC)
        try: unavailable_before_admission(path,active,tag)
        finally: os.close(active)
    f=os.open(alias,os.O_RDONLY|os.O_CLOEXEC)
    with mmap.mmap(f,4096,access=mmap.ACCESS_READ) as mm:
        os.close(f)
        assert mm[:4]==b'zzzz'
        unavailable_before_admission(path,mm,'existing mapping after fd close')


def nonblocking(path,alias):
    for flags,name in ((os.O_RDONLY,'read'),(os.O_RDWR,'write')):
        fd=locked(path)
        try:
            signals.clear()
            child=subprocess.run([sys.executable,'-c',
                'import errno,os,sys\ntry: os.open(sys.argv[1],int(sys.argv[2])|os.O_NONBLOCK)\nexcept OSError as e: print(e.errno)',
                alias,str(flags)],capture_output=True,text=True,check=True,timeout=10)
            assert child.stdout.strip()==str(errno.EAGAIN) and signals, (name,child.stdout,signals)
            print('nonparticipating',name,'through alias refused and break signalled;', 'F_GETLEASE returns',
                  fcntl.fcntl(fd,fcntl.F_GETLEASE),flush=True)
        finally:
            lease(fd,fcntl.F_UNLCK)
            os.close(fd)


def process_waits_with_legacy_sdk(file):
    cli=here/'build/marker_sdk_probe'
    subprocess.run([cli,'create',file],check=True,capture_output=True,timeout=15)
    for cmd in ([here/'build/hybrid_census','frames-only',file],[cli,'view',file]):
        fd=locked(file)
        try:
            signals.clear()
            with subprocess.Popen(cmd,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True) as p:
                try:
                    p.wait(timeout=0.35)
                    raise AssertionError(('native open did not wait',cmd,p.returncode,p.communicate()))
                except subprocess.TimeoutExpired: pass
                assert signals
                lease(fd,fcntl.F_UNLCK)
                stdout,stderr=p.communicate(timeout=15)
                assert p.returncode==0,(cmd,stderr)
                print(Path(cmd[0]).name,cmd[1], 'waited outside kernel open then succeeded only after release',flush=True)
        finally: os.close(fd)


with tempfile.TemporaryDirectory(dir=here,prefix='lease-test-') as d:
    d=Path(d);path=d/'scratch'; alias=d/'alias'
    path.write_bytes(b'z'*4096);alias.hardlink_to(path)
    holders(path,alias)
    nonblocking(path,alias)
    process_waits_with_legacy_sdk(d/'stock.db')
    fd=locked(path)
    try:
        replacement=d/'replacement'; replacement.write_bytes(b'z'*4096)
        os.replace(replacement,path)
        with path.open('rb') as b: assert os.fstat(b.fileno()).st_ino!=os.fstat(fd).st_ino
        print('path replacement was allowed; original inode still leased',flush=True)
        # Deliberately ignore the break in this additional disposable control.
        if '--forced-break' in sys.argv:
            signals.clear()
            start=time.monotonic()
            p=subprocess.run([sys.executable,'-c','import os,sys;fd=os.open(sys.argv[1],os.O_RDWR);print(os.fstat(fd).st_ino)',
                              alias],capture_output=True,text=True,check=True,timeout=break_time+15)
            delta=time.monotonic()-start
            assert int(p.stdout)==os.fstat(fd).st_ino and signals and delta>=break_time-2
            print(f'kernel broke ignored lease after {delta:.2f}s; contender entered before holder closed',flush=True)
    finally:
        if fcntl.fcntl(fd,fcntl.F_GETLEASE)!=fcntl.F_UNLCK: lease(fd,fcntl.F_UNLCK)
        os.close(fd)
