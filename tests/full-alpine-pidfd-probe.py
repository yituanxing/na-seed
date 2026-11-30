#!/usr/bin/env python3
"""Stock Alpine Python's real Linux waitid(P_PIDFD) child-identity ABI."""
import errno
import os

assert hasattr(os,"P_PIDFD") and os.P_PIDFD==3
assert hasattr(os,"pidfd_open")
read_fd,write_fd=os.pipe()
child=os.fork()
if child==0:
    os.close(write_fd)
    assert os.read(read_fd,1)==b"x"
    os.close(read_fd)
    os._exit(42)
os.close(read_fd)
pfd=os.pidfd_open(child)
try:
    try:
        os.waitid(os.P_PIDFD,write_fd,os.WEXITED|os.WNOHANG)
    except OSError as ex:
        assert ex.errno==errno.EINVAL,ex
    else:
        raise AssertionError("a non-pidfd was accepted as waitid pidfd")
    assert os.waitid(os.P_PIDFD,pfd,os.WEXITED|os.WNOHANG) is None
    assert os.write(write_fd,b"x")==1
    first=os.waitid(os.P_PIDFD,pfd,os.WEXITED|os.WNOWAIT)
    assert (first.si_pid,first.si_status)==(child,42),first
    second=os.waitid(os.P_PIDFD,pfd,os.WEXITED)
    assert (second.si_pid,second.si_status)==(child,42),second
    try:
        os.waitid(os.P_PIDFD,pfd,os.WEXITED|os.WNOHANG)
    except ChildProcessError:
        pass
    else:
        raise AssertionError("already reaped child returned twice")
finally:
    os.close(write_fd)
    os.close(pfd)
print("NASEED_REAL_PIDFD_WAITID_CHILD_ABI_PASS",flush=True)
