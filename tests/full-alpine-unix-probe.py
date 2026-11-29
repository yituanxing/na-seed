#!/usr/bin/env python3
"""Real original Python AF_UNIX ABI acceptance; no synthetic kernel sockets."""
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
print("NASEED_REAL_AF_UNIX_STREAM_SEQPACKET_DGRAM_PASS",flush=True)
