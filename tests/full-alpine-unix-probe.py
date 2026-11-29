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
print("NASEED_REAL_AF_UNIX_STREAM_SEQPACKET_DGRAM_PASS",flush=True)
