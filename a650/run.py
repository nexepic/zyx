import fcntl, hashlib, os, signal, subprocess, shutil
p='/path/to/research/a648/isolated.native'
assert shutil.disk_usage('.').free > 24*1024**2+65536
fd=os.open(p,os.O_RDWR|os.O_NOFOLLOW)
try:
    signal.pthread_sigmask(signal.SIG_BLOCK,{signal.SIGIO})
    fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
    fcntl.fcntl(fd,fcntl.F_SETLEASE,fcntl.F_WRLCK)
    s=os.fstat(fd)
    assert (s.st_dev,s.st_ino,s.st_nlink,s.st_size)==(27,3847650,1,22020096)
    with os.fdopen(os.dup(fd),'rb') as f:
        assert hashlib.file_digest(f,'sha256').hexdigest()=='a4a14e8aac1b48baedd5bb74e8ac54dd7124981cf78b4aa163244bce79fbda6a'
    assert signal.SIGIO not in signal.sigpending()
    print('before',s.st_size,s.st_blocks*512,flush=True)
    result=subprocess.run(['tmp/driver',str(fd)], pass_fds=(fd,), timeout=20)
    a=os.fstat(fd)
    print('after',a.st_size,a.st_blocks*512,'decrease',s.st_size-a.st_size,s.st_blocks*512-a.st_blocks*512,flush=True)
    assert signal.SIGIO not in signal.sigpending()
    assert result.returncode==0 and a.st_size==21889024
finally:
    os.close(fd)
