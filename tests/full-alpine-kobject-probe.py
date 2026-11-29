#!/usr/bin/env python3
"""Real original-eudev AF_NETLINK group-2 and worker-port unicast ABI."""
import os
import socket
import struct

assert hasattr(socket, "AF_NETLINK")
assert hasattr(socket, "SCM_CREDENTIALS")
listener=socket.socket(socket.AF_NETLINK,socket.SOCK_RAW,15)
sender=socket.socket(socket.AF_NETLINK,socket.SOCK_RAW,15)
worker=socket.socket(socket.AF_NETLINK,socket.SOCK_RAW,15)

def receive(sock,payload,port,group):
    data,control,flags,address=sock.recvmsg(2048,128)
    assert data==payload, ("payload",data,payload)
    assert not flags, ("truncation",flags)
    assert address==(port,group), ("origin",address,port,group)
    authentic=[struct.unpack("3i",buf[:12]) for level,typ,buf in control
               if level==socket.SOL_SOCKET and typ==socket.SCM_CREDENTIALS]
    assert authentic==[(os.getpid(),os.getuid(),os.getgid())], authentic

try:
    listener.setsockopt(socket.SOL_SOCKET,socket.SO_PASSCRED,1)
    listener.bind((0,2))
    listener.settimeout(8)
    worker.setsockopt(socket.SOL_SOCKET,socket.SO_PASSCRED,1)
    worker.bind((0,0))
    worker.settimeout(8)
    # Two different bound Netlink ports in one process have distinct
    # port IDs, although SCM_CREDENTIALS always contains the real pid.
    payload=b"NASEED_KOBJECT_USERSPACE_TRANSPORT_PROBE"
    assert sender.sendto(payload,(0,2))==len(payload)
    source_port=sender.getsockname()[0]
    assert source_port>0
    assert source_port!=listener.getsockname()[0]
    receive(listener,payload,source_port,2)
    # Original eudevd reuses idle workers through exactly this AF_NETLINK
    # unicast route (destination nl_pid, groups=0). This must NOT be
    # confused with the SCM PID, or with libudev's group-2 broadcast.
    target_port=worker.getsockname()[0]
    assert target_port!=source_port
    message=b"NASEED_REAL_UDEV_WORKER_UNICAST_PROBE"
    assert sender.sendto(message,(target_port,0))==len(message)
    receive(worker,message,source_port,0)
    try:
        sender.sendto(payload,(0,1))
    except OSError:
        pass
    else:
        raise AssertionError("userspace could impersonate kernel group 1")
finally:
    worker.close()
    sender.close()
    listener.close()
print("NASEED_REAL_EUDEV_WORKER_UNICAST_AND_MULTICAST_PASS",flush=True)
