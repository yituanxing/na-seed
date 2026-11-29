#!/usr/bin/env python3
"""Real AF_NETLINK protocol 15 group-2 multicast and SCM provenance."""
import os
import socket
import struct

assert hasattr(socket, "AF_NETLINK")
assert hasattr(socket, "SCM_CREDENTIALS")
receiver=socket.socket(socket.AF_NETLINK,socket.SOCK_RAW,15)
sender=socket.socket(socket.AF_NETLINK,socket.SOCK_RAW,15)
try:
    receiver.setsockopt(socket.SOL_SOCKET,socket.SO_PASSCRED,1)
    receiver.bind((0,2))
    receiver.settimeout(8)
    # This tests userspace multicast TRANSPORT, not a fabricated hotplug
    # or an impersonation of libudev's original payload encoding.
    payload=b"NASEED_KOBJECT_USERSPACE_TRANSPORT_PROBE"
    assert sender.sendto(payload,(0,2))==len(payload)
    data,control,flags,address=receiver.recvmsg(2048,128)
    assert data==payload, "group-2 payload altered"
    assert not flags, "unexpected truncation"
    assert address[0]==os.getpid() and address[1]==2, ("source",address)
    authentic=[struct.unpack("3i",buf[:12]) for level,typ,buf in control
               if level==socket.SOL_SOCKET and typ==socket.SCM_CREDENTIALS]
    assert len(authentic)==1, ("missing kernel-authenticated ancillary",control)
    assert authentic[0]==(os.getpid(),os.getuid(),os.getgid()), authentic
    try:
        sender.sendto(payload,(0,1))
    except OSError:
        pass
    else:
        raise AssertionError("unprivileged event origin could impersonate kernel group 1")
finally:
    sender.close()
    receiver.close()
print("NASEED_REAL_LIBUDEV_GROUP2_MULTICAST_PASS",flush=True)
