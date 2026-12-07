#!/usr/bin/env python3
"""Upload receiver for copili by Ailuxy (HTTP destination).

Run this on a PC or NAS-like machine on your network, then enter the printed URL in the
payload's web UI under "HTTP server". Files arrive as PUT (or POST) requests and are written
into --dir, keeping the folder layout the payload sends. Uploads are written to a temporary
file first and only renamed into place when complete, so a cancelled backup never leaves a
half file under its real name.

    python3 receiver.py --dir ~/ps4-backups --port 8080
    python3 receiver.py --dir D:\\ps4-backups --user ps4 --password secret

Only the Python standard library is needed.
"""
import argparse
import os
import shutil
import socket
import sys
import threading
import time
import urllib.parse
import base64
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


def lan_ip():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("192.0.2.1", 9))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


class Receiver(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, root, user=None, password=None, strict_dav=False, faults=None):
        super().__init__(addr, Handler)
        self.root = os.path.realpath(root)
        self.user = user
        self.password = password
        self.strict_dav = strict_dav
        # Optional test hooks, ignored in normal use:
        #   reject_over: int      answer 413 and hang up for bodies larger than this
        #   status_for: dict      {substring: status} answer that status for matching paths (body not stored)
        #   store_short: str      store only half of the body for matching paths but answer 201
        #   slow_ms: int          sleep this long per 64 KiB read
        self.faults = faults or {}
        self.log = []
        self.lock = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "copili-receiver/1.0"

    def log_message(self, fmt, *args):  # quiet unless run by hand
        if getattr(self.server, "verbose", False):
            sys.stderr.write("%s %s\n" % (self.address_string(), fmt % args))

    # ------------------------------------------------------------------ helpers
    def _record(self):
        with self.server.lock:
            self.server.log.append((self.command, self.path, self.headers.get("X-File-Name")))

    def _auth_ok(self):
        if not self.server.user:
            return True
        hdr = self.headers.get("Authorization", "")
        if hdr.startswith("Basic "):
            try:
                user, _, pw = base64.b64decode(hdr[6:]).decode("utf-8").partition(":")
                return user == self.server.user and pw == self.server.password
            except Exception:
                return False
        return False

    def _reply(self, code, body=b"", headers=None, close=True):
        self.send_response(code)
        self.send_header("Content-Length", str(len(body)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        if close:
            self.send_header("Connection", "close")
            self.close_connection = True
        self.end_headers()
        if body and self.command != "HEAD":
            self.wfile.write(body)

    def _reject(self, code, body=b""):
        """Answers without reading the upload, then lingers like nginx/Apache so the client can
        still read the answer instead of getting a connection reset."""
        self._reply(code, body)
        try:
            self.connection.shutdown(socket.SHUT_WR)
            self.connection.settimeout(3)
            while self.connection.recv(65536):
                pass
        except OSError:
            pass

    def _target(self):
        """Maps the request path to a file inside root, or None if it escapes root."""
        path = urllib.parse.unquote(self.path.split("?", 1)[0])
        rel = os.path.normpath(path.lstrip("/"))
        if rel.startswith("..") or os.path.isabs(rel):
            return None
        full = os.path.realpath(os.path.join(self.server.root, rel))
        if full != self.server.root and not full.startswith(self.server.root + os.sep):
            return None
        return full

    def _gate(self):
        self._record()
        if not self._auth_ok():
            self._reply(401, b"login required", {"WWW-Authenticate": 'Basic realm="copili"'})
            return None
        target = self._target()
        if target is None:
            self._reply(403, b"outside the backup folder")
            return None
        return target

    # ------------------------------------------------------------------ methods
    def do_PUT(self):
        self._store()

    def do_POST(self):
        self._store()

    def _store(self):
        target = self._gate()
        if target is None:
            return
        length = int(self.headers.get("Content-Length", "0") or 0)
        faults = self.server.faults

        limit = faults.get("reject_over")
        if limit is not None and length > limit:
            self._reject(413, b"too large")  # answers without reading the body, like nginx does
            return
        for needle, status in faults.get("status_for", {}).items():
            if needle in self.path:
                self._reject(status, b"fault injected")
                return

        parent = os.path.dirname(target)
        if not os.path.isdir(parent):
            if self.server.strict_dav:
                self._reply(409, b"parent collection does not exist")
                return
            os.makedirs(parent, exist_ok=True)

        keep = length
        for needle in [faults.get("store_short")] if faults.get("store_short") else []:
            if needle in self.path:
                keep = length // 2

        tmp = target + ".uploading"
        received = 0
        slow = faults.get("slow_ms", 0)
        try:
            with open(tmp, "wb") as f:
                while received < length:
                    chunk = self.rfile.read(min(65536, length - received))
                    if not chunk:
                        break
                    if received < keep:
                        f.write(chunk[: keep - received])
                    received += len(chunk)
                    if slow:
                        time.sleep(slow / 1000.0)
            if received != length:
                os.unlink(tmp)  # client went away mid-upload: keep nothing
                self.close_connection = True
                return
            existed = os.path.exists(target)
            os.replace(tmp, target)
        except OSError as e:
            try:
                os.unlink(tmp)
            except OSError:
                pass
            self._reply(507 if e.errno == 28 else 500, str(e).encode())
            return
        self._reply(204 if existed else 201)

    def do_HEAD(self):
        # Advertise the real size without sending a body (the base class would say 0).
        target = self._gate()
        if target is None:
            return
        if os.path.isfile(target):
            size = os.path.getsize(target)
        elif os.path.isdir(target):
            size = 0
        else:
            self._reply(404)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(size))
        self.send_header("Connection", "close")
        self.close_connection = True
        self.end_headers()

    def do_MKCOL(self):
        target = self._gate()
        if target is None:
            return
        if os.path.exists(target):
            self._reply(405, b"already exists")
        elif not os.path.isdir(os.path.dirname(target)):
            self._reply(409, b"parent does not exist")
        else:
            os.mkdir(target)
            self._reply(201)

    def do_DELETE(self):
        target = self._gate()
        if target is None:
            return
        if os.path.isfile(target):
            os.unlink(target)
            self._reply(204)
        elif os.path.isdir(target):
            shutil.rmtree(target)
            self._reply(204)
        else:
            self._reply(404)

    def do_GET(self):
        self._record()
        self._reply(404, b"this is an upload receiver")

    do_OPTIONS = do_GET


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", default="ps4-backups", help="where to store the uploads (default: ./ps4-backups)")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--user", help="require this user name (HTTP Basic)")
    ap.add_argument("--password", help="password for --user")
    ap.add_argument("--strict-dav", action="store_true",
                    help="behave like a WebDAV server: no automatic folders, folders need MKCOL")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()
    if bool(args.user) != bool(args.password):
        ap.error("--user and --password go together")

    os.makedirs(args.dir, exist_ok=True)
    srv = Receiver((args.bind, args.port), args.dir, args.user, args.password, args.strict_dav)
    srv.verbose = args.verbose
    print("Storing uploads in %s" % srv.root)
    print("In the copili web UI choose HTTP server and enter:  http://%s:%d/" % (lan_ip(), srv.server_address[1]))
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print()


if __name__ == "__main__":
    main()
