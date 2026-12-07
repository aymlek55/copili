"""A small, strict FTP server for testing the payload's FTP client.

Implements the commands a real upload needs (USER PASS TYPE PASV STOR SIZE MKD RNFR RNTO DELE
NOOP PWD QUIT) the way RFC 959 describes them, and records every command so tests can assert on
the exact conversation. Fault switches let tests provoke the failures real servers produce.
"""
import os
import socket
import threading


class FtpServer:
    def __init__(self, root, user="ps4", password="secret", anonymous=False):
        self.root = os.path.realpath(root)
        os.makedirs(self.root, exist_ok=True)
        self.user, self.password, self.anonymous = user, password, anonymous
        # fault switches (tests flip these)
        self.deny_stor = None          # substring: STOR of a matching path answers 550
        self.drop_after = None         # (substring, nbytes): cut the data connection after nbytes
        self.no_size = False           # SIZE answers 502 (not implemented)
        self.rnto_overwrite = True     # False: RNTO onto an existing file answers 553
        self.wrong_size_for = None     # substring: SIZE lies by +1 for matching paths
        self.slow_ms = 0               # sleep per 64 KiB received
        self.die_after_renames = None  # after this many finished uploads the whole server disappears
        self.kill_ctl_during_stor = None  # substring: the control connection is cut right after "150" (data flows on)
        self.renames_done = 0
        self.conns = []
        self.commands = []             # every command received, in order
        self.lock = threading.Lock()
        self.logins = 0

        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.alive = True
        self.thread = threading.Thread(target=self._accept, daemon=True)
        self.thread.start()

    def close(self):
        self.alive = False
        for s in [self.sock] + self.conns:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                s.close()
            except OSError:
                pass

    def cmds(self, verb=None):
        with self.lock:
            c = list(self.commands)
        return [x for x in c if verb is None or x.split(" ", 1)[0] == verb]

    # ------------------------------------------------------------------ server
    def _accept(self):
        while self.alive:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            self.conns.append(c)
            threading.Thread(target=self._session, args=(c,), daemon=True).start()

    def _resolve(self, cwd, arg):
        p = arg if arg.startswith("/") else cwd.rstrip("/") + "/" + arg
        rel = os.path.normpath(p.lstrip("/"))
        if rel.startswith(".."):
            return None
        full = os.path.realpath(os.path.join(self.root, rel))
        if full != self.root and not full.startswith(self.root + os.sep):
            return None
        return full

    def _session(self, c):
        f = c.makefile("rwb", buffering=0)
        cwd, user_ok, authed, pasv = "/", None, False, None

        def send(line):
            f.write((line + "\r\n").encode())

        try:
            send("220 mock FTP server ready")
            while True:
                raw = f.readline()
                if not raw:
                    break
                line = raw.decode("utf-8", "replace").rstrip("\r\n")
                verb, _, arg = line.partition(" ")
                verb = verb.upper()
                with self.lock:
                    # never record passwords
                    self.commands.append(verb if verb == "PASS" else line)

                if verb == "USER":
                    if self.anonymous and arg.lower() in ("anonymous", "ftp"):
                        authed = True
                        send("230 anonymous access granted")
                    else:
                        user_ok = arg == self.user
                        send("331 password required")
                elif verb == "PASS":
                    if user_ok and arg == self.password:
                        authed = True
                        self.logins += 1
                        send("230 login ok")
                    else:
                        send("530 Login incorrect.")
                        break
                elif verb == "QUIT":
                    send("221 bye")
                    break
                elif not authed:
                    send("530 Please login with USER and PASS.")
                elif verb == "TYPE":
                    send("200 Type set to " + arg)
                elif verb == "NOOP":
                    send("200 NOOP ok")
                elif verb == "PWD":
                    send('257 "%s" is the current directory' % cwd)
                elif verb in ("CWD", "CDUP"):
                    full = self._resolve(cwd, ".." if verb == "CDUP" else arg)
                    if full and os.path.isdir(full):
                        rel = os.path.relpath(full, self.root).replace(os.sep, "/")
                        cwd = "/" if rel == "." else "/" + rel
                        send("250 Directory successfully changed.")
                    else:
                        send("550 Failed to change directory.")
                elif verb == "MKD":
                    full = self._resolve(cwd, arg)
                    if full is None or os.path.exists(full):
                        send("550 Cannot create directory (exists or not allowed)")
                    elif not os.path.isdir(os.path.dirname(full)):
                        send("550 Parent directory does not exist")
                    else:
                        os.mkdir(full)
                        send('257 "%s" created' % arg)
                elif verb == "PASV":
                    if pasv:
                        pasv.close()
                    pasv = socket.socket()
                    pasv.bind(("127.0.0.1", 0))
                    pasv.listen(1)
                    pasv.settimeout(10)
                    port = pasv.getsockname()[1]
                    # a NAT'd/dockerised server advertises an address the client can't reach;
                    # the payload must ignore it and use the address it was given
                    send("227 Entering Passive Mode (10,255,255,1,%d,%d)." % (port >> 8, port & 255))
                elif verb == "STOR":
                    self._stor(c, f, send, cwd, arg, pasv)
                    pasv = None
                elif verb == "SIZE":
                    full = self._resolve(cwd, arg)
                    if self.no_size:
                        send("502 SIZE not implemented")
                    elif full and os.path.isfile(full):
                        n = os.path.getsize(full)
                        if self.wrong_size_for and self.wrong_size_for in arg:
                            n += 1
                        send("213 %d" % n)
                    else:
                        send("550 No such file")
                elif verb == "RNFR":
                    full = self._resolve(cwd, arg)
                    if full and os.path.isfile(full):
                        rn_from = full
                        send("350 Ready for RNTO")
                    else:
                        rn_from = None
                        send("550 No such file")
                elif verb == "RNTO":
                    full = self._resolve(cwd, arg)
                    if not rn_from or not full:
                        send("503 RNFR required first")
                    elif os.path.exists(full) and not self.rnto_overwrite:
                        send("553 Could not rename: target exists")
                    else:
                        os.replace(rn_from, full)
                        send("250 Rename successful")
                        self.renames_done += 1
                        if self.die_after_renames is not None and self.renames_done >= self.die_after_renames:
                            self.close()
                    rn_from = None
                elif verb == "DELE":
                    full = self._resolve(cwd, arg)
                    if full and os.path.isfile(full):
                        os.unlink(full)
                        send("250 Deleted")
                    else:
                        send("550 No such file")
                else:
                    send("502 Command not implemented.")
        except (OSError, ConnectionError):
            pass
        finally:
            try:
                c.close()
            except OSError:
                pass

    def _stor(self, c, f, send, cwd, arg, pasv):
        def send_(line):
            f.write((line + "\r\n").encode())

        if pasv is None:
            send_("425 Use PASV first.")
            return
        full = self._resolve(cwd, arg)
        if self.deny_stor and self.deny_stor in arg:
            pasv.close()
            send_("550 Permission denied.")
            return
        if full is None or not os.path.isdir(os.path.dirname(full)):
            pasv.close()
            send_("550 Directory does not exist.")
            return
        try:
            data, _ = pasv.accept()
        except OSError:
            send_("425 Can't open data connection.")
            return
        finally:
            pasv.close()
        send_("150 Ok to send data.")
        if self.kill_ctl_during_stor and self.kill_ctl_during_stor in arg:
            try:
                c.shutdown(socket.SHUT_RDWR)   # idle-timeout / NAT table expiry: control channel gone, data goes on
            except OSError:
                pass
        drop = None
        if self.drop_after and self.drop_after[0] in arg:
            drop = self.drop_after[1]
        got = 0
        try:
            with open(full, "wb") as out:
                while True:
                    chunk = data.recv(65536)
                    if not chunk:
                        break
                    out.write(chunk)
                    got += len(chunk)
                    if self.slow_ms:
                        import time
                        time.sleep(self.slow_ms / 1000.0)
                    if drop is not None and got >= drop:
                        data.close()
                        send_("426 Connection closed; transfer aborted.")
                        return
            data.close()
            send_("226 Transfer complete.")
        except OSError:
            send_("426 Connection closed; transfer aborted.")
