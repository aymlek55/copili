#!/usr/bin/env python3
"""Sends an ELF payload to a PS4 that is running an ELF loader (default port 9021).

    python3 tools/send.py 192.168.1.20 copili.elf
    python3 tools/send.py 192.168.1.20 9021 copili.elf

The loader reads the file from the connection until it is closed, then starts it. Only the
Python standard library is needed. Same job as `socat -t 99999999 - TCP:<ip>:9021 < file`.
"""
import os
import socket
import sys


def main(argv):
    if len(argv) == 2:
        host, port, path = argv[0], 9021, argv[1]
    elif len(argv) == 3:
        host, path = argv[0], argv[2]
        try:
            port = int(argv[1])
        except ValueError:
            return usage()
    else:
        return usage()
    if not 0 < port < 65536:
        return usage()
    try:
        size = os.path.getsize(path)
    except OSError as e:
        print("Cannot read %s: %s" % (path, e.strerror), file=sys.stderr)
        return 1
    if size == 0:
        print("%s is empty." % path, file=sys.stderr)
        return 1
    try:
        with socket.create_connection((host, port), timeout=10) as s, open(path, "rb") as f:
            s.settimeout(60)
            sent = 0
            while True:
                chunk = f.read(64 * 1024)
                if not chunk:
                    break
                s.sendall(chunk)
                sent += len(chunk)
            s.shutdown(socket.SHUT_WR)  # tells the loader the file is complete
    except OSError as e:
        print("Could not send to %s:%d: %s" % (host, port, e), file=sys.stderr)
        print("Is the console jailbroken, with an ELF loader waiting on that port?", file=sys.stderr)
        return 1
    print("Sent %s (%d bytes) to %s:%d." % (os.path.basename(path), sent, host, port))
    print("Next: open the address in the on-screen notification (http://%s:8088 unless built with PORT=)." % host)
    return 0


def usage():
    print(__doc__.strip().split("\n\n")[0], file=sys.stderr)
    print("usage: send.py <console-ip> [port] <file.elf>", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
