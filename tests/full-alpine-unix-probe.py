#!/usr/bin/env python3
"""Real original Python AF_UNIX ABI acceptance; no synthetic kernel sockets."""
import errno
import os
import socket
import tempfile

with tempfile.TemporaryDirectory(prefix="naseed-unix-",dir="/tmp") as directory:
    for kind, name in ((socket.SOCK_STREAM,"stream"),
                       (socket.SOCK_SEQPACKET,"seqpacket")):
        path=os.path.join(directory,name)
        server=socket.socket(socket.AF_UNIX,kind)
        client=socket.socket(socket.AF_UNIX,kind)
        try:
            assert server.getsockopt(socket.SOL_SOCKET,socket.SO_TYPE)==kind
            server.bind(path)
            # Linux permits listen(fd, 0); this is required by stock eudevd.
            server.listen(0)
            client.connect(path)
            accepted,_=server.accept()
            try:
                client.sendall(b"first")
                client.sendall(b"second")
                if kind==socket.SOCK_SEQPACKET:
                    assert accepted.recv(64)==b"first", "seqpacket boundary 1"
                    assert accepted.recv(64)==b"second", "seqpacket boundary 2"
                else:
                    received=b""
                    while len(received)<11:
                        piece=accepted.recv(11-len(received))
                        assert piece, "premature stream EOF"
                        received+=piece
                    assert received==b"firstsecond", "stream contents"
            finally:
                accepted.close()
        finally:
            client.close()
            server.close()
    receiver=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
    sender=socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM)
    try:
        path=os.path.join(directory,"dgram")
        receiver.bind(path)
        assert sender.sendto(b"first",path)==5
        assert sender.sendto(b"second",path)==6
        assert receiver.recv(64)==b"first", "datagram boundary 1"
        assert receiver.recv(64)==b"second", "datagram boundary 2"
    finally:
        sender.close()
        receiver.close()
# Stock sd-bus binds a binary abstract source address before its first
# nonblocking connect to the filesystem system-bus socket.
with tempfile.TemporaryDirectory(prefix="naseed-bound-connect-",dir="/tmp") as directory:
    path=os.path.join(directory,"bus-socket")
    source=b"\0naseed-sdbus-"+str(os.getpid()).encode()+b"\0source"
    missing=os.path.join(directory,"missing-socket")
    with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as server:
        with socket.socket(socket.AF_UNIX,socket.SOCK_STREAM) as client:
            server.bind(path)
            server.listen(4)
            client.setblocking(False)
            client.bind(source)
            try:
                client.connect(missing)
            except OSError as exc:
                assert exc.errno==errno.ENOENT, exc
            else:
                raise AssertionError("missing UNIX listener unexpectedly connected")
            assert client.getsockname()==source
            client.connect(path)
            accepted,_=server.accept()
            with accepted:
                assert client.getsockname()==source
                assert client.getpeername()==path
                assert accepted.getpeername()==source
                client.sendall(b"AUTH")
                assert accepted.recv(4)==b"AUTH"
                try:
                    client.connect(path)
                except OSError as exc:
                    assert exc.errno==errno.EISCONN, exc
                else:
                    raise AssertionError("second connect unexpectedly succeeded")
print("NASEED_REAL_BOUND_AF_UNIX_STREAM_CONNECT_PASS",flush=True)

# Original eudevd uses internal Unix IPC socketpair(), not just bound
# listener sockets. Verify the same kernel ABI with real Python sockets.
for kind in (socket.SOCK_STREAM,socket.SOCK_DGRAM,socket.SOCK_SEQPACKET):
    left,right=socket.socketpair(socket.AF_UNIX,kind)
    try:
        assert left.getsockopt(socket.SOL_SOCKET,socket.SO_TYPE)==kind
        left.sendall(b"one")
        left.sendall(b"two")
        if kind==socket.SOCK_STREAM:
            received=b""
            while len(received)<6:
                chunk=right.recv(6-len(received))
                assert chunk, "stream socketpair premature EOF"
                received+=chunk
            assert received==b"onetwo"
        else:
            assert right.recv(64)==b"one", "socketpair record one"
            assert right.recv(64)==b"two", "socketpair record two"
    finally:
        left.close()
        right.close()
# Unmodified eudevd 3.2.14 worker_send_message() writes a GNU C empty
# struct worker_message (sizeof==0). Linux delivers one zero-length DGRAM,
# including real SCM_CREDENTIALS, so the manager can mark its worker idle.
# A successful zero-byte write WITHOUT an enqueued datagram is a broken ABI.
import struct
zero_sender,zero_receiver=socket.socketpair(socket.AF_UNIX,socket.SOCK_DGRAM)
try:
    zero_receiver.setsockopt(socket.SOL_SOCKET,socket.SO_PASSCRED,1)
    zero_receiver.settimeout(6)
    for send in (lambda: os.write(zero_sender.fileno(),b""),
                 lambda: zero_sender.send(b""),
                 lambda: zero_sender.sendmsg([b""])):
        assert send()==0, "zero-record return value"
        empty,anc,flags,_=zero_receiver.recvmsg(64,64)
        assert empty==b"" and not flags, "zero record was not delivered"
        cred=[struct.unpack("3i",data[:12]) for level,typ,data in anc
              if level==socket.SOL_SOCKET and typ==socket.SCM_CREDENTIALS]
        assert cred==[(os.getpid(),os.getuid(),os.getgid())], cred
    # Python's socket timeout wrapper can call poll() before recvmsg()
    # even when MSG_DONTWAIT is set; make the socket itself nonblocking.
    zero_receiver.setblocking(False)
    try:
        zero_receiver.recvmsg(64,64)
    except BlockingIOError:
        pass
    else:
        raise AssertionError("consumed zero-record still in receive queue")
finally:
    zero_receiver.close()
    zero_sender.close()
# Linux read(2) of a zero-length record, with a nonzero requested byte
# count, consumes exactly one packet on DGRAM and SEQPACKET socketpairs.
# This is distinct from recvmsg() and must never return a permanent EOF.
for kind in (socket.SOCK_DGRAM,socket.SOCK_SEQPACKET):
    read_sender,read_receiver=socket.socketpair(socket.AF_UNIX,kind)
    try:
        read_receiver.setblocking(False)
        assert read_sender.send(b"")==0
        assert os.read(read_receiver.fileno(),64)==b""
        try:
            os.read(read_receiver.fileno(),64)
        except BlockingIOError:
            pass
        else:
            raise AssertionError("zero record was not consumed by read(2)")
    finally:
        read_receiver.close()
        read_sender.close()
print("NASEED_REAL_EMPTY_RECORD_READ_CONSUME_PASS",flush=True)
print("NASEED_REAL_EMPTY_EUDEV_WORKER_DATAGRAM_PASS",flush=True)
print("NASEED_REAL_AF_UNIX_STREAM_SEQPACKET_DGRAM_PASS",flush=True)
