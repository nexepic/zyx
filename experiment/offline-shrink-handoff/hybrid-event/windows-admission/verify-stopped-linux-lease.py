"""Admit no new source changes; check forced expiry while holder cannot run."""
import errno
import fcntl
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time

holder_code = r'''
import fcntl, os, signal, sys
p=sys.argv[1]
signal.signal(signal.SIGIO, lambda *_: None)
fd=os.open(p,os.O_RDWR)
fcntl.fcntl(fd,fcntl.F_SETOWN,os.getpid())
fcntl.fcntl(fd,fcntl.F_SETLEASE,fcntl.F_WRLCK)
print(f'HELD {os.fstat(fd).st_ino}',flush=True)
assert sys.stdin.readline().strip()=='check'
assert fcntl.fcntl(fd,fcntl.F_GETLEASE)==fcntl.F_UNLCK
print('OLD_FD_STILL_OPEN_KERNEL_LEASE_GONE',flush=True)
'''
contender_code = 'import os,sys; print(os.fstat(os.open(sys.argv[1],os.O_RDWR)).st_ino,flush=True)'
lease_time=int(Path('/proc/sys/fs/lease-break-time').read_text())
assert lease_time>0,'this is only a positive-deadline control'
with tempfile.TemporaryDirectory() as d:
    path=Path(d)/'data'
    path.write_bytes(b'untouched')
    alias=Path(d)/'alias';alias.hardlink_to(path)
    with subprocess.Popen([sys.executable,'-c',holder_code,path],text=True,
         stdin=subprocess.PIPE, stdout=subprocess.PIPE,stderr=subprocess.PIPE) as holder:
        assert holder.stdout.readline().strip()==f'HELD {path.stat().st_ino}'
        os.kill(holder.pid,signal.SIGSTOP)
        try:
            state_file=Path(f'/proc/{holder.pid}/status')
            is_stopped=lambda: any(s.startswith('State:') and '\tT' in s for s in state_file.read_text().splitlines())
            for _ in range(100):
                if is_stopped(): break
                time.sleep(.01)
            assert is_stopped()
            t=time.monotonic()
            r=subprocess.run([sys.executable,'-c',contender_code,alias],capture_output=True,
                             text=True,check=True,timeout=lease_time+15)
            delta=time.monotonic()-t
            assert is_stopped() and int(r.stdout)==path.stat().st_ino and delta>=lease_time-2
            assert alias.read_bytes()==b'untouched'
            print(f'STOPPED_HOLDER contender opened same inode after {delta:.2f}s; owner could not run',flush=True)
        finally:
            os.kill(holder.pid,signal.SIGCONT)
            stdout,stderr=holder.communicate('check\n',timeout=10)
        assert holder.returncode==0 and 'OLD_FD_STILL_OPEN_KERNEL_LEASE_GONE' in stdout,(stdout,stderr)
        print(stdout.strip(),flush=True)
