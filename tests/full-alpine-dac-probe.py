#!/usr/bin/env python3
"""Fail-closed runtime checks for actual non-root credential and VFS DAC enforcement."""
import os
import stat
import sys

target_uid=101
target_gid=101
assert os.getuid()==os.geteuid()==0
secret="/root/naseed-private-dac-probe"
with open(secret,"w",encoding="ascii") as f:
    f.write("unreadable to nonroot\n")
os.chmod(secret,0o600)
stamp="/tmp/naseed-uid101-owned"
pid=os.fork()
if pid==0:
    try:
        os.setgroups([])
        os.setgid(target_gid)
        os.setuid(target_uid)
        assert os.getuid()==os.geteuid()==target_uid
        assert os.getgid()==os.getegid()==target_gid
        for path in (secret,"/etc/shadow"):
            try:
                with open(path,"rb") as f:
                    f.read(1)
            except PermissionError:
                pass
            else:
                raise AssertionError("nonroot read root-only file "+path)
        try:
            os.kill(1,0)
        except PermissionError:
            pass
        else:
            raise AssertionError("nonroot can signal root PID1")
        with open(stamp,"w",encoding="ascii") as f:
            f.write("created by real uid 101\n")
        os._exit(0)
    except BaseException as exc:
        print("REAL_DAC_FAIL",repr(exc),flush=True)
        os._exit(99)
child,status=os.waitpid(pid,0)
assert child==pid and os.WIFEXITED(status) and os.WEXITSTATUS(status)==0,hex(status)
st=os.stat(stamp)
assert st.st_uid==target_uid and st.st_gid==target_gid,(st.st_uid,st.st_gid)
assert stat.S_ISREG(st.st_mode)
print("REAL_NONROOT_DAC_AND_FORK_PASS",flush=True)
