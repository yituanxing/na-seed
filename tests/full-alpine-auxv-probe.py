#!/usr/bin/env python3
"""Original Alpine/musl ELF auxv must reflect real credential transitions."""
import ctypes
import os
import sys

libc = ctypes.CDLL(None)
getauxval = libc.getauxval
getauxval.argtypes = [ctypes.c_ulong]
getauxval.restype = ctypes.c_ulong
AT_UID, AT_EUID, AT_GID, AT_EGID, AT_SECURE = 11, 12, 13, 14, 23

def check_ids(ruid, euid, rgid, egid, secure):
    want=(ruid,euid,rgid,egid,secure)
    actual=tuple(int(getauxval(tag)) for tag in
                 (AT_UID,AT_EUID,AT_GID,AT_EGID,AT_SECURE))
    runtime=(os.getuid(),os.geteuid(),os.getgid(),os.getegid())
    assert runtime==want[:4],(runtime,want)
    assert actual==want,(actual,want)
    print("ELF_AUXV_REAL_CREDENTIALS_PASS",actual,flush=True)

check_ids(0,0,0,0,0)
probe_src = """
import ctypes,os,sys
L=ctypes.CDLL(None)
F=L.getauxval
F.argtypes=[ctypes.c_ulong]
F.restype=ctypes.c_ulong
want=tuple(map(int,sys.argv[1:]))
got=tuple(int(F(tag)) for tag in (11,12,13,14,23))
identity=(os.getuid(),os.geteuid(),os.getgid(),os.getegid())
assert got==want,(got,want)
assert identity==want[:4],(identity,want)
print('ELF_AUXV_REAL_CREDENTIALS_CHILD_PASS',got,flush=True)
"""
for uidpair,gidpair,secure in (
    ((101,101,101),(101,101,101),0),
    ((101,0,0),(101,0,0),1),
):
    child=os.fork()
    if child==0:
        try:
            os.setresgid(*gidpair)
            os.setresuid(*uidpair)
            argv=[sys.executable,"-c",probe_src,
                  str(uidpair[0]),str(uidpair[1]),
                  str(gidpair[0]),str(gidpair[1]),str(secure)]
            os.execve(sys.executable,argv,{"PATH":"/usr/bin:/bin"})
        except BaseException as exc:
            print("ELF_AUXV_PROBE_CHILD_ERROR",repr(exc),flush=True)
            os._exit(99)
    waited,status=os.waitpid(child,0)
    assert waited==child and os.WIFEXITED(status) and os.WEXITSTATUS(status)==0,(child,status)
print("NASEED_STOCK_ALPINE_ELF_AUXV_ABI_PASS",flush=True)
