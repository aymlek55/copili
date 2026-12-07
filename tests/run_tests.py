#!/usr/bin/env python3
"""End-to-end tests: runs the real payload code (host build) against a simulated console.

    python3 tests/run_tests.py build/copili-host            # whole suite
    python3 tests/run_tests.py build/copili-asan -k ftp      # only tests whose name contains "ftp"

Everything the payload does on a console is exercised for real: scanning /user/app, /user/patch and
/user/addcont, copying to a "USB drive" directory, to a mock FTP server and to an HTTP receiver, and
the web API in between. Destination trees are compared file-by-file with SHA-256.

The scratch folder (a gigabyte or more of generated packages) is deleted after a run in which every test
passed. After a failure it is kept, with the payload's log, so the failure can be looked at. Setting
PKGBK_TEST_TMP=<folder> uses that folder and always keeps it.
"""
import hashlib
import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(PROJECT, "tools"))
import make_fixture  # noqa: E402
import mock_ftp  # noqa: E402
from receiver import Receiver  # noqa: E402

SCRATCH = os.environ.get("PKGBK_TEST_TMP") or tempfile.mkdtemp(prefix="pkgbk-tests-")
BINARY = None
TESTS = []
SKIPPED = []


# ------------------------------------------------------------------ framework
def test(fn):
    TESTS.append(fn)
    return fn


class Skip(Exception):
    pass


def new_ftp(name, **kw):
    """A mock FTP server on an empty directory (scratch space survives between runs)."""
    root = os.path.join(SCRATCH, name)
    shutil.rmtree(root, ignore_errors=True)
    return mock_ftp.FtpServer(root, **kw)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Payload:
    """One running instance of the payload binary."""

    def __init__(self, root, env=None, binary=None):
        self.port = free_port()
        self.log_path = os.path.join(SCRATCH, "payload-%d.log" % self.port)
        e = dict(os.environ, PKGBK_ROOT=root, PKGBK_PORT=str(self.port),
                 ASAN_OPTIONS="detect_leaks=1:abort_on_error=0", UBSAN_OPTIONS="print_stacktrace=1")
        e.update(env or {})
        self.log = open(self.log_path, "wb")
        self.proc = subprocess.Popen([binary or BINARY], env=e, stderr=self.log, stdout=self.log)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", self.port), 0.2).close()
                return
            except OSError:
                if self.proc.poll() is not None:
                    raise RuntimeError("payload exited at start-up:\n" + open(self.log_path, errors="replace").read())
                time.sleep(0.05)
        raise RuntimeError("payload did not start")

    # raw HTTP -------------------------------------------------------------
    def raw(self, method, path, body=None, headers=None, timeout=30):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        try:
            c.request(method, path, body=body, headers=headers or {})
            r = c.getresponse()
            return r.status, r.read(), dict(r.getheaders())
        finally:
            c.close()

    def api(self, path, body=None, headers=None):
        """GET when body is None, otherwise POST JSON with the required header. -> (status, json)"""
        h = {"X-PKGBK": "1"}
        h.update(headers or {})
        if body is None:
            status, data, _ = self.raw("GET", path, headers=h)
        else:
            h["Content-Type"] = "application/json"
            status, data, _ = self.raw("POST", path, body=json.dumps(body), headers=h)
        try:
            return status, json.loads(data)
        except ValueError:
            return status, data

    def library(self, refresh=False):
        s, j = self.api("/api/library" + ("?refresh=1" if refresh else ""))
        assert s == 200, (s, j)
        return j

    def sanitizer_findings(self):
        if not self.log.closed:
            self.log.flush()
        text = open(self.log_path, errors="replace").read()
        return [l for l in text.splitlines() if "AddressSanitizer" in l or "runtime error" in l or "LeakSanitizer" in l]

    def stop(self):
        if self.proc.poll() is None:
            try:
                self.api("/api/quit", {})
            except Exception:
                pass
            try:
                self.proc.wait(timeout=4)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
        self.log.close()
        bad = self.sanitizer_findings()
        assert not bad, "sanitizer reported problems:\n" + "\n".join(bad[:8])
        assert self.proc.returncode in (0, -15, None), "payload exit code %r" % self.proc.returncode


# ---------------------------------------------------------------- environment
class Env:
    def __init__(self, big_mib=0):
        self.dir = os.path.join(SCRATCH, "console")
        shutil.rmtree(self.dir, ignore_errors=True)
        os.makedirs(self.dir)
        self.root = os.path.join(self.dir, "root")
        os.makedirs(self.root)
        self.m = make_fixture.build(self.root, big_mib)
        self.titles = self.m["titles"]
        self.usb = os.path.join(self.root, "mnt", "usb0")

    def wipe(self, path=None):
        path = path or self.usb
        for n in os.listdir(path):
            full = os.path.join(path, n)
            shutil.rmtree(full) if os.path.isdir(full) and not os.path.islink(full) else os.unlink(full)

    def entries(self, kinds=("base", "update", "dlc"), ok_only=True):
        return [e for e in self.m["files"] if "kind" in e and e["kind"] in kinds and (e["ok"] or not ok_only)
                and not e["path"].endswith("readme.txt")]


def sanitize(s):
    """Documented file-name rule: runs of anything but A-Z a-z 0-9 . + - become one underscore."""
    s = re.sub(r"[^A-Za-z0-9.+-]+", "_", s).lstrip("_.").rstrip("_.")
    return s or "unnamed"


def rel_for(env, e, per_game=True):
    cid = sanitize(e["cid"])
    if e["kind"] == "update":
        stem = "%s-update-v%s" % (cid, sanitize(e["ver"])) if e.get("ver") else cid + "-update"
    else:
        stem = cid
    name = env.titles["%s|%s" % (e["storage"], e["tid"])]
    folder = e["tid"] if name == e["tid"] else "%s_%s" % (sanitize(name), e["tid"])
    return ("%s/%s.pkg" % (folder, stem)) if per_game else stem + ".pkg"


def expected_tree(env, entries, per_game=True):
    out = {}
    for e in entries:
        out[rel_for(env, e, per_game)] = e["sha256"]
    return out


def tree(root):
    out = {}
    for dp, _, fns in os.walk(root):
        for f in fns:
            full = os.path.join(dp, f)
            out[os.path.relpath(full, root).replace(os.sep, "/")] = make_fixture.sha(full)
    return out


def assert_tree(actual, expected, what=""):
    missing = sorted(set(expected) - set(actual))
    extra = sorted(set(actual) - set(expected))
    wrong = sorted(k for k in expected if k in actual and actual[k] != expected[k])
    assert not (missing or extra or wrong), "%s: missing=%s extra=%s wrong_content=%s" % (what, missing, extra, wrong)


def keys_for(lib, entries):
    """Library keys matching the given manifest entries."""
    index = {}
    for t in lib["titles"]:
        for it in t["items"]:
            index[(t["storage"], t["tid"], it["kind"], it["label"], it["file"])] = it["key"]
    out = []
    for e in entries:
        k = (e["storage"], e["tid"], e["kind"], e["label"], os.path.basename(e["path"]))
        assert k in index, "library is missing %r" % (k,)
        out.append(index[k])
    return out


def wait_job(p, timeout=120):
    t0 = time.time()
    st = None
    while time.time() - t0 < timeout:
        s, st = p.api("/api/status")
        assert s == 200, (s, st)
        if st["state"] != "running":
            return st
        time.sleep(0.05)
    raise AssertionError("job did not finish: %r" % st)


def usb_dest(folder="PS4_PKG_BACKUP", usb="/mnt/usb0"):
    return {"type": "usb", "usb": usb, "folder": folder}


def run_job(p, dest, keys, per_game=True, verify=True, skip_existing=True, force=False, expect=200):
    body = {"dest": dest, "items": keys, "options": {"per_game": per_game, "verify": verify,
                                                      "skip_existing": skip_existing}}
    if force:
        body["force"] = True
    s, j = p.api("/api/start", body)
    assert s == expect, "start returned %s: %r" % (s, j)
    if expect != 200:
        return j
    return wait_job(p)


def find_task(st, needle):
    ts = [t for t in st["tasks"] if needle in t["label"] or needle in t["rel"]]
    assert len(ts) == 1, "expected one task matching %r, got %r" % (needle, [t["label"] for t in st["tasks"]])
    return ts[0]


# ===================================================================== tests
@test
def t01_ui_and_headers(env, p):
    s, body, h = p.raw("GET", "/")
    assert s == 200 and b"copili by Ailuxy" in body
    assert h["Content-Type"].startswith("text/html")
    assert "default-src 'none'" in h["Content-Security-Policy"]
    assert h["Cache-Control"] == "no-store"
    s, j = p.api("/api/info")
    assert s == 200 and j["pin_required"] is False and j["version"]
    assert p.raw("GET", "/favicon.ico")[0] == 204


@test
def t02_security_checks(env, p):
    # POST without the anti-CSRF header
    s, _, _ = p.raw("POST", "/api/cancel", body="{}")
    assert s == 403
    # DNS-rebinding style Host header
    for path in ("/", "/api/library"):
        s, _, _ = p.raw("GET", path, headers={"Host": "evil.example.com", "X-PKGBK": "1"})
        assert s == 403, path
    assert p.raw("GET", "/api/info", headers={"Host": "localhost:1234"})[0] == 200
    # no file serving, no traversal
    for path in ("/../../../etc/passwd", "/etc/passwd", "/%2e%2e/%2e%2e/etc/passwd", "/api/../etc/passwd", "/index.html"):
        s, body, _ = p.raw("GET", path)
        assert s == 404 and b"root:" not in body, path
    assert p.raw("PUT", "/api/start", body="{}", headers={"X-PKGBK": "1"})[0] == 405
    assert p.raw("DELETE", "/", headers={})[0] in (404, 405)
    # bodies: malformed, too big
    s, j = p.api("/api/start", None)  # GET on a POST route
    assert s == 404
    s, _, _ = p.raw("POST", "/api/start", body="{not json", headers={"X-PKGBK": "1"})
    assert s == 400
    c = socket.create_connection(("127.0.0.1", p.port), 5)
    c.sendall(b"POST /api/start HTTP/1.1\r\nHost: 127.0.0.1\r\nX-PKGBK: 1\r\nContent-Length: 5000000\r\n\r\n")
    assert b" 413 " in c.recv(200)
    c.close()
    # request that is just junk, and one with an endless header: server answers/ignores and lives on
    for junk in (b"\x00\xff\xfe garbage\r\n\r\n", b"GET / HTTP/9.9\r\n\r\n", b"A" * 70000):
        c = socket.create_connection(("127.0.0.1", p.port), 5)
        try:
            c.sendall(junk)
            c.settimeout(3)
            c.recv(300)
        except OSError:
            pass
        c.close()
    c = socket.create_connection(("127.0.0.1", p.port), 5)  # half a request, then hang up
    c.sendall(b"GET /api/lib")
    c.close()
    assert p.api("/api/info")[0] == 200


@test
def t03_library_matches_console(env, p):
    lib = p.library()
    assert lib["hidden"] == env.m["hidden"] == 2
    got = {}
    for t in lib["titles"]:
        for it in t["items"]:
            got[(t["storage"], t["tid"], it["kind"], it["label"], it["file"])] = (t["name"], it)
    entries = env.entries(ok_only=False)
    assert len(got) == len(entries), (len(got), len(entries))
    for e in entries:
        k = (e["storage"], e["tid"], e["kind"], e["label"], os.path.basename(e["path"]))
        assert k in got, "not found: %r" % (k,)
        name, it = got[k]
        assert name == env.titles["%s|%s" % (e["storage"], e["tid"])], (name, e["tid"])
        assert it["size"] == e["size"] and it["ok"] == e["ok"], (it, e)
        assert it["cid"] == e["cid"], (it["cid"], e["cid"])
        assert it["ver"] == e.get("ver", ""), (e["path"], it["ver"])
        if e["kind"] == "dlc":
            assert it["name"] == e["dlcname"], it
    # title names: from the base's param.sfo, from the update's, and from appmeta when the base is broken
    names = {t["tid"]: t["name"] for t in lib["titles"]}
    assert names["CUSA00001"] == "Space Raiders: Ünïcode & Friends"
    assert names["CUSA00003"] == "Disc Game Patched"
    assert names["CUSA00004"] == "Broken Base"
    assert "CUSA00005" not in names and "NPXS20001" not in names  # nothing to back up
    assert [t["storage"] for t in lib["titles"] if t["tid"] == "PCAS00010"] == ["ext0"]
    # the odd-extension package is found by its magic, the readme next to it is not
    files = [it["file"] for t in lib["titles"] if t["tid"] == "CUSA00007" for it in t["items"]]
    assert files == ["game.bin"], files
    # keys never contain a real path
    assert all(env.root not in it["key"] for t in lib["titles"] for it in t["items"])


@test
def t04_library_refresh(env, p):
    new = os.path.join(env.root, "user/app/CUSA00099")
    os.makedirs(new)
    shutil.copy(os.path.join(env.root, "user/app/CUSA00002/app.pkg"), os.path.join(new, "app.pkg"))
    try:
        assert "CUSA00099" not in [t["tid"] for t in p.library()["titles"]]  # cached
        assert "CUSA00099" in [t["tid"] for t in p.library(refresh=True)["titles"]]
    finally:
        shutil.rmtree(new)
    assert "CUSA00099" not in [t["tid"] for t in p.library(refresh=True)["titles"]]


@test
def t05_usb_backup_each_scope(env, p):
    scopes = {"base only": ("base",), "update only": ("update",), "dlc only": ("dlc",),
              "everything at once": ("base", "update", "dlc")}
    lib = p.library()
    for name, kinds in scopes.items():
        env.wipe()
        entries = env.entries(kinds)
        assert entries, name
        st = run_job(p, usb_dest(), keys_for(lib, entries))
        assert st["state"] == "done", (name, st["state"], st["msg"], [t for t in st["tasks"] if t["err"]])
        assert st["files_done"] == len(entries) and st["files_failed"] == 0 and st["files_skipped"] == 0, name
        assert st["total_bytes"] == st["done_bytes"] == sum(e["size"] for e in entries), name
        assert_tree(tree(os.path.join(env.usb, "PS4_PKG_BACKUP")), expected_tree(env, entries), name)
        assert all(t["state"] == "done" and t["verified"] and len(t.get("crc", "")) == 8 for t in st["tasks"]), name
        # every task says what it is, so the UI can colour the progress bar
        by_rel = {rel_for(env, e): e["kind"] for e in entries}
        assert {t["rel"]: t["kind"] for t in st["tasks"]} == by_rel, (name, [(t["rel"], t["kind"]) for t in st["tasks"]])


@test
def t06_backup_is_byte_identical_pkg(env, p):
    """The backups must be the original packages: same bytes, still valid PKG files."""
    env.wipe()
    lib = p.library()
    entries = env.entries()
    st = run_job(p, usb_dest(), keys_for(lib, entries))
    assert st["state"] == "done", st["msg"]
    for e in entries:
        copy = os.path.join(env.usb, "PS4_PKG_BACKUP", rel_for(env, e))
        with open(copy, "rb") as a, open(os.path.join(env.root, e["path"]), "rb") as b:
            assert a.read() == b.read(), e["path"]
        with open(copy, "rb") as f:
            assert f.read(4) == b"\x7fCNT" and copy.endswith(".pkg"), copy


@test
def t07_flat_layout_and_nested_folder(env, p):
    env.wipe()
    lib = p.library()
    entries = env.entries()
    st = run_job(p, usb_dest("Backups/PS4 games"), keys_for(lib, entries), per_game=False)
    assert st["state"] == "done", st["msg"]
    assert_tree(tree(os.path.join(env.usb, "Backups", "PS4 games")), expected_tree(env, entries, per_game=False))
    env.wipe()
    st = run_job(p, usb_dest(""), keys_for(lib, entries[:2]))  # empty folder = root of the drive
    assert st["state"] == "done", st["msg"]
    assert_tree(tree(env.usb), expected_tree(env, entries[:2]))


@test
def t08_skip_existing_and_recopy_damaged(env, p):
    env.wipe()
    lib = p.library()
    entries = env.entries()
    keys = keys_for(lib, entries)
    st = run_job(p, usb_dest(), keys)
    assert st["files_done"] == len(entries)
    st = run_job(p, usb_dest(), keys)
    assert st["state"] == "done" and st["files_skipped"] == len(entries) and st["files_done"] == 0, st
    assert st["done_bytes"] == st["total_bytes"]
    # a truncated copy and a missing copy are redone, intact ones stay
    base = os.path.join(env.usb, "PS4_PKG_BACKUP")
    r0, r1 = rel_for(env, entries[0]), rel_for(env, entries[1])
    with open(os.path.join(base, r0), "r+b") as f:
        f.truncate(1000)
    os.unlink(os.path.join(base, r1))
    st = run_job(p, usb_dest(), keys)
    assert st["files_done"] == 2 and st["files_skipped"] == len(entries) - 2, st
    assert_tree(tree(base), expected_tree(env, entries))
    # with skipping off everything is copied again
    st = run_job(p, usb_dest(), keys, skip_existing=False)
    assert st["files_done"] == len(entries) and st["files_skipped"] == 0
    assert_tree(tree(base), expected_tree(env, entries))


@test
def t09_selecting_a_subset_and_duplicates(env, p):
    env.wipe()
    lib = p.library()
    one = [e for e in env.entries(("dlc",)) if e["label"] == "AC0002"]
    keys = keys_for(lib, one)
    st = run_job(p, usb_dest(), keys + keys + keys)  # duplicates collapse
    assert st["files_total"] == 1 and st["state"] == "done"
    assert_tree(tree(os.path.join(env.usb, "PS4_PKG_BACKUP")), expected_tree(env, one))


@test
def t10_invalid_requests_are_rejected(env, p):
    lib = p.library()
    good = keys_for(lib, env.entries(("base",)))[:1]
    broken = [it["key"] for t in lib["titles"] for it in t["items"] if not it["ok"]]
    assert broken
    cases = [
        ("unknown key", dict(dest=usb_dest(), items=["../../etc/passwd"])),
        ("invalid pkg", dict(dest=usb_dest(), items=broken)),
        ("nothing selected", dict(dest=usb_dest(), items=[])),
        ("no items field", dict(dest=usb_dest())),
        ("bad usb path", dict(dest=usb_dest(usb="/mnt/usb9"), items=good)),
        ("traversal usb path", dict(dest=usb_dest(usb="/mnt/usb0/../../etc"), items=good)),
        ("traversal folder", dict(dest=usb_dest("../escape"), items=good)),
        ("traversal folder 2", dict(dest=usb_dest("a/../../escape"), items=good)),
        ("backslash folder", dict(dest=usb_dest("a\\b"), items=good)),
        ("control char folder", dict(dest=usb_dest("a\nb"), items=good)),
        ("unknown destination", dict(dest={"type": "floppy"}, items=good)),
        ("no destination", dict(items=good)),
        ("ftp needs an IP", dict(dest={"type": "ftp", "host": "nas.local", "port": 21}, items=good)),
        ("ftp bad port", dict(dest={"type": "ftp", "host": "10.0.0.2", "port": 70000}, items=good)),
        ("ftp CRLF injection", dict(dest={"type": "ftp", "host": "10.0.0.2", "user": "u", "pass": "x\r\nDELE y"}, items=good)),
        ("ftp CRLF in user", dict(dest={"type": "ftp", "host": "10.0.0.2", "user": "u\r\nQUIT", "pass": "x"}, items=good)),
        ("ftp bad folder", dict(dest={"type": "ftp", "host": "10.0.0.2", "folder": "a/../../b"}, items=good)),
        ("https url", dict(dest={"type": "http", "url": "https://10.0.0.2/up"}, items=good)),
        ("hostname url", dict(dest={"type": "http", "url": "http://nas.local/up"}, items=good)),
        ("no scheme url", dict(dest={"type": "http", "url": "10.0.0.2/up"}, items=good)),
        ("query in url", dict(dest={"type": "http", "url": "http://10.0.0.2/up?x=1"}, items=good)),
        ("dot segments in url", dict(dest={"type": "http", "url": "http://10.0.0.2/a/../b"}, items=good)),
        ("bad http method", dict(dest={"type": "http", "url": "http://10.0.0.2/up", "method": "DELETE"}, items=good)),
    ]
    before = p.api("/api/status")[1]
    for name, body in cases:
        s, j = p.api("/api/start", body)
        assert s == 400 and j.get("error"), "%s: %s %r" % (name, s, j)
    assert p.api("/api/status")[1] == before, "a rejected request must not start or change a job"
    # same validation guards the connection test
    s, j = p.api("/api/test", {"dest": {"type": "ftp", "host": "not-an-ip"}})
    assert s == 400
    assert not os.path.exists(os.path.join(env.root, "escape")) and not os.path.exists(os.path.join(env.dir, "escape"))


@test
def t11_unmounted_usb_needs_confirmation(env, p):
    env.wipe()
    lib = p.library()
    keys = keys_for(lib, env.entries(("base",)))[:1]
    j = run_job(p, usb_dest(usb="/mnt/usb1"), keys, expect=409)
    assert j.get("needs_confirm") is True and "No USB drive" in j["error"]
    assert not os.path.exists(os.path.join(env.root, "mnt/usb1/PS4_PKG_BACKUP"))
    st = run_job(p, usb_dest(usb="/mnt/usb1"), keys, force=True)  # user said "continue anyway"
    assert st["state"] == "done", st["msg"]
    shutil.rmtree(os.path.join(env.root, "mnt/usb1/PS4_PKG_BACKUP"))
    # the drive list marks slots without a drive
    s, j = p.api("/api/usb")
    d = {x["path"]: x for x in j["drives"]}
    assert d["/mnt/usb0"]["mounted"] is True and d["/mnt/usb1"]["mounted"] is False, d
    assert "/mnt/usb5" not in d


@test
def t12_missing_drive_fails_cleanly(env, p):
    lib = p.library()
    keys = keys_for(lib, env.entries(("base",)))[:2]
    st = run_job(p, usb_dest(usb="/mnt/usb5"), keys, force=True)
    assert st["state"] == "failed" and "No USB drive" in st["msg"], st
    assert all(t["state"] == "not_run" for t in st["tasks"])


@test
def t13_status_fields_and_log(env, p):
    env.wipe()
    lib = p.library()
    entries = env.entries()
    st = run_job(p, usb_dest(), keys_for(lib, entries))
    assert st["state"] == "done" and st["elapsed_ms"] >= 0 and st["speed"] == 0 and st["eta_s"] == -1
    assert st["dest"].startswith("USB drive /mnt/usb0/PS4_PKG_BACKUP"), st["dest"]
    assert st["current"] == -1 and st["verify"] is True
    assert any("Started" in l for l in st["log"]) and any(l.startswith("Done:") for l in st["log"])
    assert "Finished" in st["msg"]
    labels = [t["label"] for t in st["tasks"]]
    assert any(l.endswith("- Base game") for l in labels) and any("- Update v01.05" in l for l in labels)
    assert any("- DLC: Mega Pack 1" in l for l in labels), labels
    for t in st["tasks"]:
        assert t["done"] == t["size"] and not t["err"]


@test
def t14_source_changed_since_listing(env, p):
    env.wipe()
    lib = p.library()
    e = [x for x in env.entries(("base",)) if x["tid"] == "CUSA00002"][0]
    src = os.path.join(env.root, e["path"])
    with open(src, "ab") as f:
        f.write(b"grown")
    try:
        st = run_job(p, usb_dest(), keys_for(lib, [e]))
        assert st["state"] == "done_with_errors" and st["files_failed"] == 1, st
        assert "changed" in st["tasks"][0]["err"], st["tasks"][0]
        assert not tree(env.usb)
    finally:
        with open(src, "r+b") as f:
            f.truncate(e["size"])


@test
def t15_json_edge_cases(env, p):
    env.wipe()
    lib = p.library()
    keys = keys_for(lib, env.entries(("base",)))[:1]
    # \u escapes, surrogate pairs and odd (but legal) folder names
    body = '{"dest":{"type":"usb","usb":"/mnt/usb0","folder":"caf\\u00e9 \\ud83d\\ude00 backup"},"items":["%s"]}' % keys[0]
    s, data, _ = p.raw("POST", "/api/start", body=body, headers={"X-PKGBK": "1"})
    assert s == 200, data
    st = wait_job(p)
    assert st["state"] == "done", st["msg"]
    assert os.path.isdir(os.path.join(env.usb, "café \U0001F600 backup"))
    env.wipe()
    deep = "[" * 40 + "]" * 40
    s, _, _ = p.raw("POST", "/api/start", body='{"items":%s}' % deep, headers={"X-PKGBK": "1"})
    assert s == 400
    s, _, _ = p.raw("POST", "/api/start", body='{"dest":{"type":"usb"},"items":["a"]} trailing', headers={"X-PKGBK": "1"})
    assert s == 400
    many = json.dumps({"dest": usb_dest(), "items": ["x%d" % i for i in range(4001)]})
    s, j = p.api("/api/start", json.loads(many))
    assert s == 400 and "Too many" in j["error"]
    # big port numbers and strings where numbers are expected
    s, j = p.api("/api/test", {"dest": {"type": "ftp", "host": "127.0.0.1", "port": "21x"}})
    assert s in (200, 400)


@test
def t16_concurrent_requests_survive(env, p):
    def hit(i):
        try:
            return p.api("/api/status")[0] if i % 2 else p.raw("GET", "/")[0]
        except Exception as e:  # noqa: BLE001
            return repr(e)

    with ThreadPoolExecutor(40) as ex:
        res = list(ex.map(hit, range(120)))
    assert all(r in (200, 503) for r in res), [r for r in res if r not in (200, 503)][:5]
    assert res.count(200) > 100
    assert p.api("/api/info")[0] == 200


# ------------------------------------------------------------- USB: faults
@test
def t20_verification_catches_corruption(env, _):
    q = Payload(env.root, {"PKGBK_FAULT": "corrupt"})
    try:
        env.wipe()
        lib = q.library()
        entries = env.entries(("base", "update", "dlc"))
        st = run_job(q, usb_dest(), keys_for(lib, entries))
        assert st["state"] == "done_with_errors", st["state"]
        assert st["files_failed"] == len(entries) and st["files_done"] == 0, st
        assert all("verification failed" in t["err"] for t in st["tasks"]), [t["err"] for t in st["tasks"]]
        assert tree(env.usb) == {}, "a copy that failed verification must not stay behind: %r" % list(tree(env.usb))
        # with verification off the same corruption goes unnoticed - which is exactly why it defaults to on
        st = run_job(q, usb_dest(), keys_for(lib, entries[:1]), verify=False)
        assert st["state"] == "done"
        got = tree(os.path.join(env.usb, "PS4_PKG_BACKUP"))
        assert list(got) == list(expected_tree(env, entries[:1])) and got != expected_tree(env, entries[:1])
    finally:
        q.stop()
        env.wipe()


@test
def t21_cancel_mid_file_leaves_nothing(env, _):
    q = Payload(env.root, {"PKGBK_FAULT": "slow"})
    try:
        env.wipe()
        lib = q.library()
        big = [e for e in env.entries(("base",)) if e["tid"] == "CUSA00006"]
        small = [e for e in env.entries(("dlc",))][:1]
        keys = keys_for(lib, small + big + env.entries(("update",))[:1])
        s, j = q.api("/api/start", {"dest": usb_dest(), "items": keys, "options": {"verify": True}})
        assert s == 200, j
        t0 = time.time()
        while True:
            st = q.api("/api/status")[1]
            if st["state"] == "running" and st["tasks"][1]["done"] > 0:
                break
            assert time.time() - t0 < 20 and st["state"] == "running", st
            time.sleep(0.02)
        assert st["tasks"][0]["state"] in ("done", "verifying") or st["tasks"][0]["state"] == "done"
        s, j = q.api("/api/cancel", {})
        assert s == 200
        st = wait_job(q)
        assert st["state"] == "cancelled", st
        states = [t["state"] for t in st["tasks"]]
        assert states[0] == "done" and states[1:] == ["cancelled", "cancelled"], states
        left = tree(env.usb)
        assert list(left) == ["PS4_PKG_BACKUP/" + rel_for(env, small[0])], \
            "only the finished file may remain: %r" % list(left)
        assert not [f for f in left if f.endswith(".part")]
        assert st["done_bytes"] == small[0]["size"], "progress must not count the cancelled file"
        # cancelling when nothing runs is harmless, and a new job can start right after
        assert q.api("/api/cancel", {})[0] == 200
        st = run_job(q, usb_dest(), keys_for(lib, small))
        assert st["state"] == "done" and st["files_skipped"] == 1
    finally:
        q.stop()
        env.wipe()


@test
def t22_only_one_job_at_a_time_and_quit(env, _):
    q = Payload(env.root, {"PKGBK_FAULT": "slow"})
    try:
        env.wipe()
        lib = q.library()
        big = keys_for(lib, [e for e in env.entries(("base",)) if e["tid"] == "CUSA00006"])
        s, j = q.api("/api/start", {"dest": usb_dest(), "items": big})
        assert s == 200
        s, j = q.api("/api/start", {"dest": usb_dest(), "items": big})
        assert s == 409 and "already running" in j["error"], (s, j)
        s, j = q.api("/api/test", {"dest": usb_dest()})
        assert s == 200 and j["ok"] is False and "running" in j["message"]
        s, j = q.api("/api/quit", {})
        assert s == 409, "must not stop the payload during a copy"
        assert q.api("/api/info")[1]["running"] is True
        q.api("/api/cancel", {})
        assert wait_job(q)["state"] == "cancelled"
        s, j = q.api("/api/quit", {})
        assert s == 200
        q.proc.wait(timeout=5)
        assert q.proc.returncode == 0
    finally:
        q.stop()
        env.wipe()


@test
def t23_usb_connection_test_button(env, p):
    env.wipe()
    s, j = p.api("/api/test", {"dest": usb_dest()})
    assert s == 200 and j["ok"] is True and "test file" in j["message"], j
    assert os.listdir(env.usb) == ["PS4_PKG_BACKUP"] and os.listdir(os.path.join(env.usb, "PS4_PKG_BACKUP")) == []
    s, j = p.api("/api/test", {"dest": usb_dest(usb="/mnt/usb6")})
    assert j["ok"] is False and "No USB drive" in j["message"]
    env.wipe()


@test
def t24_free_space_check(env, p):
    if os.geteuid() != 0:
        raise Skip("needs root to mount a tiny tmpfs")
    mnt = os.path.join(env.root, "mnt", "usb2")
    os.makedirs(mnt, exist_ok=True)
    r = subprocess.run(["mount", "-t", "tmpfs", "-o", "size=2m", "tmpfs", mnt], capture_output=True, text=True)
    if r.returncode != 0:
        raise Skip("cannot mount a tmpfs here: " + r.stderr.strip())
    try:
        lib = p.library()
        big = env.entries(("base",))
        total = sum(e["size"] for e in big)
        assert total > 2 * 1024 * 1024
        s, j = p.api("/api/usb")
        d = {x["path"]: x for x in j["drives"]}["/mnt/usb2"]
        assert 1.5e6 < d["total"] < 2.5e6 and d["free"] > 0, d
        st = run_job(p, usb_dest(usb="/mnt/usb2"), keys_for(lib, big))
        assert st["state"] == "failed" and "Not enough free space" in st["msg"], st
        assert not os.listdir(os.path.join(mnt, "PS4_PKG_BACKUP")), "nothing may be written when it cannot fit"
        small = [e for e in env.entries(("dlc",)) if e["size"] < 400000][:2]
        st = run_job(p, usb_dest(usb="/mnt/usb2"), keys_for(lib, small))
        assert st["state"] == "done", st["msg"]
    finally:
        subprocess.run(["umount", mnt])


# -------------------------------------------------------------------- FTP
def ftp_dest(srv, folder="ps4/backups", user="ps4", pw="secret", port=None):
    return {"type": "ftp", "host": "127.0.0.1", "port": port or srv.port, "user": user, "pass": pw, "folder": folder}


@test
def t30_ftp_backup_everything(env, p):
    srv = new_ftp("ftp1")
    try:
        lib = p.library()
        entries = env.entries()
        st = run_job(p, ftp_dest(srv), keys_for(lib, entries))
        assert st["state"] == "done", (st["msg"], [t["err"] for t in st["tasks"] if t["err"]])
        assert st["files_done"] == len(entries) and st["files_failed"] == 0
        assert_tree(tree(os.path.join(srv.root, "ps4/backups")), expected_tree(env, entries))
        # protocol: binary mode, uploads go to .part and are renamed, nothing left behind
        stors = srv.cmds("STOR")
        assert len(stors) == len(entries) and all(c.endswith(".part") for c in stors), stors
        assert len(srv.cmds("RNTO")) == len(entries) and "TYPE I" in srv.cmds("TYPE")
        assert not [f for f in tree(srv.root) if f.endswith(".part")]
        # one login for the whole job, password never logged by the mock but must have been sent
        assert srv.logins == 1 and "PASS" in srv.cmds("PASS")[0]
        # each part of the game is in the right place
        for scope in ("base", "update", "dlc"):
            srv2 = new_ftp("ftp-" + scope)
            try:
                part = env.entries((scope,))
                st = run_job(p, ftp_dest(srv2, folder=""), keys_for(lib, part), per_game=False)
                assert st["state"] == "done", (scope, st["msg"])
                assert_tree(tree(srv2.root), expected_tree(env, part, per_game=False), scope)
            finally:
                srv2.close()
    finally:
        srv.close()
        shutil.rmtree(os.path.join(SCRATCH, "ftp1"), ignore_errors=True)


@test
def t31_ftp_login_and_connection_errors(env, p):
    srv = new_ftp("ftp2")
    try:
        lib = p.library()
        keys = keys_for(lib, env.entries(("base",)))[:2]
        st = run_job(p, ftp_dest(srv, pw="wrong"), keys)
        assert st["state"] == "failed" and "FTP login failed" in st["msg"] and "530" in st["msg"], st["msg"]
        assert all(t["state"] == "not_run" for t in st["tasks"])
        s, j = p.api("/api/test", {"dest": ftp_dest(srv, pw="wrong")})
        assert j["ok"] is False and "login failed" in j["message"]
        s, j = p.api("/api/test", {"dest": ftp_dest(srv)})
        assert j["ok"] is True, j
        assert srv.cmds("DELE") and tree(srv.root).get("ps4/backups/.copili-test") is None
        dead = free_port()
        t0 = time.time()
        st = run_job(p, ftp_dest(srv, port=dead), keys)
        assert st["state"] == "failed" and "cannot connect" in st["msg"], st["msg"]
        assert time.time() - t0 < 5, "an unreachable server must fail fast"
        # something that accepts the connection but is not an FTP server
        mute = socket.socket()
        mute.bind(("127.0.0.1", 0))
        mute.listen(4)
        threading.Thread(target=lambda: [mute.accept()[0].close() for _ in range(2)], daemon=True).start()
        st = run_job(p, ftp_dest(srv, port=mute.getsockname()[1]), keys)
        mute.close()
        assert st["state"] == "failed" and "does not look like an FTP server" in st["msg"], st["msg"]
    finally:
        srv.close()


@test
def t32_ftp_anonymous_absolute_folder_and_server_quirks(env, p):
    srv = new_ftp("ftp3", anonymous=True)
    try:
        lib = p.library()
        entries = env.entries(("update", "dlc"))
        keys = keys_for(lib, entries)
        st = run_job(p, ftp_dest(srv, folder="/pub/ps4", user="", pw=""), keys)
        assert st["state"] == "done", st["msg"]
        assert_tree(tree(os.path.join(srv.root, "pub/ps4")), expected_tree(env, entries))

        # a server without SIZE: uploads still work (just cannot be verified or skipped)
        srv.no_size = True
        st = run_job(p, ftp_dest(srv, folder="/pub/ps4", user="", pw=""), keys)
        assert st["state"] == "done" and st["files_skipped"] == 0, st
        # a server that refuses RNTO over an existing file: payload deletes the old one first
        srv.rnto_overwrite = False
        before = len(srv.cmds("DELE"))
        st = run_job(p, ftp_dest(srv, folder="/pub/ps4", user="", pw=""), keys)
        assert st["state"] == "done", (st["msg"], [t["err"] for t in st["tasks"]])
        assert len(srv.cmds("DELE")) > before
        assert_tree(tree(os.path.join(srv.root, "pub/ps4")), expected_tree(env, entries))
    finally:
        srv.close()


@test
def t33_ftp_skip_existing_and_size_verification(env, p):
    srv = new_ftp("ftp4")
    try:
        lib = p.library()
        entries = env.entries(("base", "dlc"))
        keys = keys_for(lib, entries)
        st = run_job(p, ftp_dest(srv), keys)
        assert st["state"] == "done"
        n = len(srv.cmds("STOR"))
        st = run_job(p, ftp_dest(srv), keys)
        assert st["files_skipped"] == len(entries) and len(srv.cmds("STOR")) == n, "nothing may be uploaded again"
        # a server that reports the wrong size after upload: caught, bad file removed
        shutil.rmtree(os.path.join(srv.root, "ps4"))
        srv.wrong_size_for = "ADDCONTENT000001"
        st = run_job(p, ftp_dest(srv), keys, skip_existing=False)
        bad = find_task(st, "ADDCONTENT000001")
        assert bad["state"] == "failed" and "verification failed" in bad["err"], bad
        assert st["state"] == "done_with_errors" and st["files_failed"] == 1
        assert not [f for f in tree(srv.root) if "ADDCONTENT000001" in f], "failed copy must be removed"
        # verification off: the same server is accepted
        srv.wrong_size_for = None
        st = run_job(p, ftp_dest(srv), keys, verify=False, skip_existing=False)
        assert st["state"] == "done"
    finally:
        srv.close()


@test
def t34_ftp_one_file_refused_others_continue(env, p):
    srv = new_ftp("ftp5")
    try:
        srv.deny_stor = "ADDCONTENT000002"
        lib = p.library()
        entries = env.entries()
        st = run_job(p, ftp_dest(srv), keys_for(lib, entries))
        assert st["state"] == "done_with_errors" and st["files_failed"] == 1, st["msg"]
        bad = find_task(st, "ADDCONTENT000002")
        assert bad["state"] == "failed" and "550" in bad["err"], bad
        ok = [e for e in entries if e["cid"] != "UP0001-CUSA00001_00-ADDCONTENT000002"]
        assert_tree(tree(os.path.join(srv.root, "ps4/backups")), expected_tree(env, ok))
    finally:
        srv.close()


@test
def t35_ftp_connection_drops_mid_file(env, p):
    srv = new_ftp("ftp6")
    try:
        srv.drop_after = ("SPACERAIDERS0000.pkg", 1024 * 1024)
        lib = p.library()
        entries = env.entries(("base", "dlc"))
        st = run_job(p, ftp_dest(srv), keys_for(lib, entries))
        assert st["state"] == "done_with_errors" and st["files_failed"] == 1, st["msg"]
        bad = find_task(st, "SPACERAIDERS0000.pkg")
        assert bad["state"] == "failed" and bad["err"], bad
        ok = [e for e in entries if e["cid"] != "UP0001-CUSA00001_00-SPACERAIDERS0000"]
        # no .part leftovers either: the tree must be exactly the other files
        assert_tree(tree(os.path.join(srv.root, "ps4/backups")), expected_tree(env, ok), "after a dropped upload")
    finally:
        srv.close()


@test
def t38_ftp_control_connection_lost_during_upload(env, p):
    """Servers and routers drop idle control connections during multi-hour uploads. The data still arrives,
    so the payload must reconnect, confirm the size and finish instead of repeating the whole file."""
    srv = new_ftp("ftp10")
    try:
        srv.kill_ctl_during_stor = "SPACERAIDERS0000.pkg"
        lib = p.library()
        entries = env.entries(("base", "update", "dlc"))
        st = run_job(p, ftp_dest(srv), keys_for(lib, entries))
        assert st["state"] == "done", (st["msg"], [t for t in st["tasks"] if t["err"]])
        assert_tree(tree(os.path.join(srv.root, "ps4/backups")), expected_tree(env, entries), "after losing the control connection")
        assert srv.logins >= 2, "the payload must have reconnected"
        # the base game was uploaded once, not twice
        assert len([c for c in srv.cmds("STOR") if "SPACERAIDERS0000.pkg.part" in c]) == 1
    finally:
        srv.close()


@test
def t36_ftp_server_vanishes_mid_job(env, p):
    srv = new_ftp("ftp7")
    try:
        srv.die_after_renames = 1
        lib = p.library()
        entries = env.entries(("base",))
        t0 = time.time()
        st = run_job(p, ftp_dest(srv), keys_for(lib, entries), verify=False)
        assert st["state"] == "failed" and "cannot connect" in st["msg"], st["msg"]
        states = [t["state"] for t in st["tasks"]]
        assert states[0] == "done" and states[1] == "failed" and set(states[2:]) == {"not_run"} and len(states) >= 3, states
        assert time.time() - t0 < 8
    finally:
        srv.close()


@test
def t37_ftp_cancel_removes_partial(env, _):
    q = Payload(env.root)
    srv = new_ftp("ftp8")
    srv.slow_ms = 25
    try:
        lib = q.library()
        big = keys_for(lib, [e for e in env.entries(("base",)) if e["tid"] == "CUSA00006"])
        s, j = q.api("/api/start", {"dest": ftp_dest(srv), "items": big})
        assert s == 200
        t0 = time.time()
        while q.api("/api/status")[1]["tasks"][0]["done"] < 1024 * 1024:
            assert time.time() - t0 < 30
            time.sleep(0.02)
        q.api("/api/cancel", {})
        st = wait_job(q)
        assert st["state"] == "cancelled", st
        time.sleep(0.3)
        assert tree(srv.root) == {}, "cancelled upload left files on the server: %r" % list(tree(srv.root))
    finally:
        srv.close()
        q.stop()


# -------------------------------------------------------------------- HTTP
class HttpFixture:
    def __init__(self, name, **kw):
        self.root = os.path.join(SCRATCH, name)
        shutil.rmtree(self.root, ignore_errors=True)
        os.makedirs(self.root)
        self.srv = Receiver(("127.0.0.1", 0), self.root, **kw)
        self.port = self.srv.server_address[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def dest(self, path="/upload", method="PUT", user="", pw=""):
        return {"type": "http", "url": "http://127.0.0.1:%d%s" % (self.port, path), "method": method,
                "user": user, "pass": pw}

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


@test
def t40_http_put_everything(env, p):
    h = HttpFixture("http1")
    try:
        lib = p.library()
        entries = env.entries()
        st = run_job(p, h.dest(), keys_for(lib, entries))
        assert st["state"] == "done", (st["msg"], [t["err"] for t in st["tasks"] if t["err"]])
        assert_tree(tree(os.path.join(h.root, "upload")), expected_tree(env, entries))
        puts = [x for x in h.srv.log if x[0] == "PUT"]
        assert len(puts) == len(entries) and all(x[1].endswith(".pkg") for x in puts)
        for scope in ("base", "update", "dlc"):
            h2 = HttpFixture("http-" + scope)
            try:
                part = env.entries((scope,))
                st = run_job(p, h2.dest("/"), keys_for(lib, part), per_game=False)
                assert st["state"] == "done", (scope, st["msg"])
                assert_tree(tree(h2.root), expected_tree(env, part, per_game=False), scope)
            finally:
                h2.close()
    finally:
        h.close()


@test
def t41_http_post_mode_and_url_encoding(env, p):
    h = HttpFixture("http2")
    try:
        lib = p.library()
        entries = env.entries(("base", "update"))
        st = run_job(p, h.dest("/my backups/ps 4", "POST"), keys_for(lib, entries))
        assert st["state"] == "done", st["msg"]
        assert_tree(tree(os.path.join(h.root, "my backups", "ps 4")), expected_tree(env, entries))
        posts = [x for x in h.srv.log if x[0] == "POST"]
        assert len(posts) == len(entries) and all(x[2] and x[2].endswith(".pkg") for x in posts), posts
        assert "%20" in posts[0][1], "spaces in the URL must be percent-encoded: %r" % posts[0][1]
    finally:
        h.close()


@test
def t42_http_basic_auth(env, p):
    h = HttpFixture("http3", user="ps4", password="p@ss:word")
    try:
        lib = p.library()
        keys = keys_for(lib, env.entries(("base",)))[:2]
        st = run_job(p, h.dest(user="ps4", pw="nope"), keys)
        assert st["state"] == "failed" and "wrong username or password" in st["msg"], st["msg"]
        st = run_job(p, h.dest(), keys)
        assert st["state"] == "failed" and "username and password" in st["msg"], st["msg"]
        s, j = p.api("/api/test", {"dest": h.dest(user="ps4", pw="p@ss:word")})
        assert j["ok"] is True, j
        st = run_job(p, h.dest(user="ps4", pw="p@ss:word"), keys)
        assert st["state"] == "done", st["msg"]
        assert len(tree(os.path.join(h.root, "upload"))) == 2
    finally:
        h.close()


@test
def t43_http_webdav_style_server_needs_mkcol(env, p):
    h = HttpFixture("http4", strict_dav=True)
    try:
        os.makedirs(os.path.join(h.root, "dav"))
        lib = p.library()
        entries = env.entries(("base", "update", "dlc"))
        st = run_job(p, h.dest("/dav"), keys_for(lib, entries))
        assert st["state"] == "done", (st["msg"], [t["err"] for t in st["tasks"] if t["err"]])
        assert_tree(tree(os.path.join(h.root, "dav")), expected_tree(env, entries))
        assert any(x[0] == "MKCOL" for x in h.srv.log)
    finally:
        h.close()


@test
def t44_http_skip_and_size_verification(env, p):
    h = HttpFixture("http5")
    try:
        lib = p.library()
        entries = env.entries(("base", "dlc"))
        keys = keys_for(lib, entries)
        st = run_job(p, h.dest(), keys)
        assert st["state"] == "done"
        n = len([x for x in h.srv.log if x[0] == "PUT"])
        st = run_job(p, h.dest(), keys)
        assert st["files_skipped"] == len(entries) and len([x for x in h.srv.log if x[0] == "PUT"]) == n
        # server keeps only half of an upload but says 201: HEAD shows it, copy is rejected and removed
        shutil.rmtree(os.path.join(h.root, "upload"))
        h.srv.faults["store_short"] = "ADDCONTENT000001"
        st = run_job(p, h.dest(), keys, skip_existing=False)
        bad = find_task(st, "ADDCONTENT000001")
        assert bad["state"] == "failed" and "verification failed" in bad["err"], bad
        assert not [f for f in tree(h.root) if "ADDCONTENT000001" in f]
        assert st["files_failed"] == 1 and st["files_done"] == len(entries) - 1
    finally:
        h.close()


@test
def t45_http_server_rejections(env, p):
    h = HttpFixture("http6")
    try:
        lib = p.library()
        entries = env.entries()
        # early 413 for anything over 1 MiB (the server answers without reading the body)
        h.srv.faults["reject_over"] = 1024 * 1024
        # insufficient storage for one particular file
        h.srv.faults["status_for"] = {"ADDCONTENT000002": 507}
        st = run_job(p, h.dest(), keys_for(lib, entries))
        assert st["state"] == "done_with_errors", st["msg"]
        big = [e for e in entries if e["size"] > 1024 * 1024]
        assert big
        for e in big:
            t = find_task(st, os.path.basename(rel_for(env, e)))
            assert t["state"] == "failed" and ("413" in t["err"] or "too large" in t["err"]), t
        t = find_task(st, "ADDCONTENT000002")
        assert t["state"] == "failed" and "507" in t["err"], t
        okset = [e for e in entries if e["size"] <= 1024 * 1024 and e["cid"] != "UP0001-CUSA00001_00-ADDCONTENT000002"]
        assert_tree(tree(os.path.join(h.root, "upload")), expected_tree(env, okset))
        assert not [f for f in tree(h.root) if f.endswith(".uploading")]
    finally:
        h.close()


@test
def t46_http_unreachable_and_not_http(env, p):
    lib = p.library()
    keys = keys_for(lib, env.entries(("base",)))[:1]
    t0 = time.time()
    st = run_job(p, {"type": "http", "url": "http://127.0.0.1:%d/up" % free_port(), "method": "PUT"}, keys)
    assert st["state"] == "failed" and "cannot connect" in st["msg"], st["msg"]
    assert time.time() - t0 < 5
    srv = new_ftp("ftp9")  # speaks FTP, not HTTP
    try:
        st = run_job(p, {"type": "http", "url": "http://127.0.0.1:%d/up" % srv.port, "method": "PUT"}, keys)
        assert st["state"] == "failed" and "did not answer like an HTTP server" in st["msg"], st["msg"]
    finally:
        srv.close()


@test
def t47_http_cancel(env, _):
    q = Payload(env.root)
    h = HttpFixture("http7")
    h.srv.faults["slow_ms"] = 20
    try:
        lib = q.library()
        big = keys_for(lib, [e for e in env.entries(("base",)) if e["tid"] == "CUSA00006"])
        s, j = q.api("/api/start", {"dest": h.dest(), "items": big})
        assert s == 200
        t0 = time.time()
        while q.api("/api/status")[1]["tasks"][0]["done"] < 1024 * 1024:
            assert time.time() - t0 < 30
            time.sleep(0.02)
        q.api("/api/cancel", {})
        st = wait_job(q)
        assert st["state"] == "cancelled", st
        t1 = time.time()
        while tree(h.root) and time.time() - t1 < 20:   # receiver drains buffered data, then drops the stub
            time.sleep(0.1)
        assert tree(h.root) == {}, list(tree(h.root))  # receiver throws away short uploads
    finally:
        h.close()
        q.stop()


# ---------------------------------------------------- download to the browser
def wait_for(fn, timeout=15, what="condition"):
    """Polls fn() until it returns something truthy; returns that value."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        v = fn()
        if v:
            return v
        time.sleep(0.03)
    raise AssertionError("timed out waiting for " + what)


def dl_start(p, keys, expect=200):
    s, j = p.api("/api/dl/start", {"items": keys})
    assert s == expect, (s, j)
    return j


def dl_status(p):
    s, j = p.api("/api/dl")
    assert s == 200, (s, j)
    return j


def dl_idle(p):
    """The session status once no transfer is running any more (a transfer ends a moment after its last byte)."""
    return wait_for(lambda: (lambda st: st if st["streams"] == 0 else None)(dl_status(p)), what="transfers to end")


def open_download(port, url, headers=None):
    """Sends the request and reads the headers, but leaves the body unread so the server stays busy sending."""
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
    c.request("GET", url, headers=headers or {})
    return c, c.getresponse()


def drop_download(c, r):
    """Hangs up for real: the response object keeps the socket open until it is closed too."""
    r.close()
    c.close()


def base_entry(env, tid):
    return [e for e in env.entries(("base",)) if e["tid"] == tid][0]


@test
def t60_download_every_package_byte_exact(env, p):
    ents = env.entries()
    assert len(ents) >= 10
    lib = p.library()
    j = dl_start(p, keys_for(lib, ents))
    assert j["active"] is True and len(j["files"]) == len(ents)
    # one flat list, names are the same as in a backup without per-game folders
    want = {rel_for(env, e, per_game=False): e for e in ents}
    got = {f["name"]: f for f in j["files"]}
    assert set(got) == set(want), (sorted(got), sorted(want))
    assert all("/" not in n and n.endswith(".pkg") for n in got)
    for name, f in got.items():
        e = want[name]
        assert f["kind"] == e["kind"] and f["size"] == e["size"] and f["label"]
        s, body, h = p.raw("GET", f["url"])
        assert s == 200 and len(body) == e["size"], (name, s, len(body))
        assert hashlib.sha256(body).hexdigest() == e["sha256"], name
        assert h["Content-Type"] == "application/octet-stream"
        assert h["Content-Disposition"] == 'attachment; filename="%s"' % name
        assert h["Accept-Ranges"] == "bytes" and h["ETag"].startswith('"') and not h["ETag"].startswith("W/")
        assert h["Content-Length"] == str(e["size"]) and h["Cache-Control"] == "no-store"
        assert "Access-Control-Allow-Origin" not in h
    st = dl_idle(p)
    assert all(f["state"] == "sent" and f["got"] == f["size"] for f in st["files"]), st
    assert st["sent"] == sum(e["size"] for e in ents) == st["total"]
    p.api("/api/dl/cancel", {})


@test
def t61_download_ranges_and_resume(env, p):
    lib = p.library()
    e = base_entry(env, "CUSA00001")
    full = open(os.path.join(env.root, e["path"]), "rb").read()
    size = len(full)
    url = dl_start(p, keys_for(lib, [e]))["files"][0]["url"]

    def get(rng=None, method="GET", **h):
        if rng is not None:
            h["Range"] = rng
        return p.raw(method, url, headers=h)

    s, b, h = get("bytes=10-99")
    assert s == 206 and b == full[10:100] and h["Content-Range"] == "bytes 10-99/%d" % size and h["Content-Length"] == "90"
    s, b, h = get("bytes=%d-" % (size - 5))
    assert s == 206 and b == full[-5:]
    s, b, h = get("bytes=-100")
    assert s == 206 and b == full[-100:] and h["Content-Range"] == "bytes %d-%d/%d" % (size - 100, size - 1, size)
    s, b, h = get("bytes=-%d" % (size * 2))
    assert s == 206 and b == full                       # a suffix longer than the file is the whole file
    s, b, h = get("bytes=0-%d" % (size * 5))
    assert s == 206 and b == full                       # an end past the file is cut back
    s, b, h = get("bytes=%d-" % size)
    assert s == 416 and h["Content-Range"] == "bytes */%d" % size
    assert get("bytes=-0")[0] == 416
    for odd in ("bytes=5-2", "bytes=abc", "items=0-5", "bytes=0-5,10-20", "bytes=", "bytes=-", "bytes= 5 - 7", ""):
        s, b, h = get(odd)                              # not understood: the whole file, which HTTP allows
        assert s == 200 and b == full, odd

    etag = get()[2]["ETag"]
    s, b, h = get("bytes=0-9", **{"If-Range": etag})
    assert s == 206 and b == full[:10]
    for other in ('"other"', "W/" + etag, "Wed, 21 Oct 2015 07:28:00 GMT"):
        s, b, h = get("bytes=0-9", **{"If-Range": other})   # not the file the client started with: all of it again
        assert s == 200 and b == full, other
    s, b, h = get(method="HEAD")
    assert s == 200 and b == b"" and h["Content-Length"] == str(size) and h["ETag"] == etag
    s, b, h = get("bytes=5-9", method="HEAD")
    assert s == 206 and b == b"" and h["Content-Length"] == "5"
    dl_idle(p)

    # a transfer that breaks off half way and is continued where it stopped, as browsers and curl -C - do
    big = base_entry(env, "CUSA00006")
    bigfile = open(os.path.join(env.root, big["path"]), "rb")
    url = dl_start(p, keys_for(lib, [big]))["files"][0]["url"]
    c, r = open_download(p.port, url)
    first = r.read(10 * 1024 * 1024)
    assert len(first) == 10 * 1024 * 1024
    drop_download(c, r)
    st = dl_idle(p)["files"][0]
    assert st["state"] == "partial" and 0 < st["got"] < st["size"], st
    s, b, h = p.raw("GET", url, headers={"Range": "bytes=%d-" % len(first), "If-Range": h_etag(p, url)})
    assert s == 206 and h["Content-Range"].startswith("bytes %d-" % len(first))
    assert hashlib.sha256(first + b).hexdigest() == big["sha256"]
    assert dl_idle(p)["files"][0]["state"] == "sent"
    bigfile.close()
    p.api("/api/dl/cancel", {})


def h_etag(p, url):
    return p.raw("HEAD", url)[2]["ETag"]


@test
def t62_download_ranges_beyond_4_gib(env, _):
    root = os.path.join(SCRATCH, "hugeroot")
    shutil.rmtree(root, ignore_errors=True)
    d = os.path.join(root, "user", "app", "CUSA00099")
    os.makedirs(d)
    head = make_fixture.pkg("UP0099-CUSA00099_00-HUGEGAME00000000", {"TITLE": "Huge Game", "APP_VER": "01.00"}, 64 * 1024, 5)
    size = 5 * 1024 ** 3 + 4097
    path = os.path.join(d, "app.pkg")
    with open(path, "wb") as f:
        f.write(head)
        f.seek(size - 1)          # a hole: the file system stores nothing for the middle
        f.write(b"\x5a")
    if os.stat(path).st_blocks * 512 > 256 * 1024 * 1024:
        shutil.rmtree(root, ignore_errors=True)
        raise Skip("this file system does not make sparse files")
    q = Payload(root)
    try:
        lib = q.library()
        item = lib["titles"][0]["items"][0]
        assert item["size"] == size and item["ok"]
        f = dl_start(q, [item["key"]])["files"][0]
        assert f["size"] == size
        url = f["url"]
        s, b, h = q.raw("HEAD", url)
        assert s == 200 and h["Content-Length"] == str(size)
        edge = 2 ** 32
        s, b, h = q.raw("GET", url, headers={"Range": "bytes=%d-%d" % (edge - 10, edge + 9)})
        assert s == 206 and b == b"\0" * 20, (s, len(b))
        assert h["Content-Range"] == "bytes %d-%d/%d" % (edge - 10, edge + 9, size)
        s, b, h = q.raw("GET", url, headers={"Range": "bytes=-1"})
        assert s == 206 and b == b"\x5a" and h["Content-Range"] == "bytes %d-%d/%d" % (size - 1, size - 1, size)
        s, b, h = q.raw("GET", url, headers={"Range": "bytes=%d-" % (size - 3)})
        assert s == 206 and b == b"\0\0\x5a"
        s, b, h = q.raw("GET", url, headers={"Range": "bytes=%d-" % size})
        assert s == 416 and h["Content-Range"] == "bytes */%d" % size
        s, b, h = q.raw("GET", url, headers={"Range": "bytes=0-99"})
        assert s == 206 and b == head[:100]
        st = dl_idle(q)["files"][0]
        assert st["state"] == "partial" and 0 < st["got"] < size and st["size"] == size
    finally:
        q.stop()
        shutil.rmtree(root, ignore_errors=True)


@test
def t63_download_links_are_protected(env, p):
    lib = p.library()
    e = env.entries(("update",))[0]
    f = dl_start(p, keys_for(lib, [e]))["files"][0]
    url = f["url"]
    _, _, tok, idx, name = url.split("/")
    assert re.fullmatch(r"[0-9a-f]{32}", tok) and idx == "0" and name == f["name"]
    assert p.raw("GET", url)[0] == 200
    flipped = tok[:-1] + ("0" if tok[-1] != "0" else "1")
    for bad in ("/dl/%s/0/%s" % (flipped, name), "/dl/%s/0/%s" % ("0" * 32, name), "/dl/%s/0/%s" % (tok[:31], name),
                "/dl/%s/0/%s" % (tok.upper(), name), "/dl/%s/1/%s" % (tok, name), "/dl/%s/99999/%s" % (tok, name),
                "/dl/%s/0/%sx" % (tok, name), "/dl/%s/0/other.pkg" % tok, "/dl/%s/0/" % tok, "/dl/%s/0" % tok,
                "/dl/%s" % tok, "/dl/", "/dl", "/dl/%s/0/..%%2f..%%2fetc%%2fpasswd" % tok,
                "/dl/%s/0/%%2e%%2e/%%2e%%2e/etc/passwd" % tok, "/dl/%s/0/../../etc/passwd" % tok):
        s, body, h = p.raw("GET", bad)
        assert s == 404, (bad, s)
        assert b"Traceback" not in body and b"/user/" not in body
    assert b"no longer valid" in p.raw("GET", "/dl/%s/0/%s" % (flipped, name))[1]
    for method in ("POST", "PUT", "DELETE", "PATCH"):
        assert p.raw(method, url, body="x")[0] == 405, method
    assert p.raw("GET", url, headers={"Host": "evil.example"})[0] == 403     # DNS rebinding guard also covers links
    assert p.raw("GET", url, headers={"Host": "127.0.0.1:%d" % p.port})[0] == 200

    # closing the session revokes the link at once; a new session has a new token
    assert p.api("/api/dl/cancel", {})[0] == 200
    assert dl_status(p) == {"active": False}
    assert p.raw("GET", url)[0] == 404
    f2 = dl_start(p, keys_for(lib, [e]))["files"][0]
    assert f2["url"] != url and p.raw("GET", f2["url"])[0] == 200 and p.raw("GET", url)[0] == 404
    f3 = dl_start(p, keys_for(lib, [e]))["files"][0]             # starting again replaces the session too
    assert f3["url"] not in (url, f2["url"]) and p.raw("GET", f2["url"])[0] == 404 and p.raw("GET", f3["url"])[0] == 200
    p.api("/api/dl/cancel", {})


@test
def t64_download_start_is_validated(env, p):
    lib = p.library()
    good = keys_for(lib, env.entries(("base",))[:1])
    for body in ({}, {"items": []}, {"items": "x"}, {"items": [1, 2]}, {"items": ["nope"]}, {"items": {"a": 1}}):
        s, j = p.api("/api/dl/start", body)
        assert s == 400 and j["error"], (body, s, j)
    s, j = p.api("/api/dl/start", {"items": keys_for(lib, [e for e in env.entries(("base",), ok_only=False) if not e["ok"]])})
    assert s == 400 and "not a valid" in j["error"], (s, j)
    assert len(dl_start(p, good + good)["files"]) == 1               # a package selected twice is offered once
    hdr = {"Content-Type": "application/json"}
    assert p.raw("POST", "/api/dl/start", body=json.dumps({"items": good}), headers=hdr)[0] == 403   # needs the X-PKGBK header
    assert p.raw("POST", "/api/dl/cancel", body="{}", headers=hdr)[0] == 403
    assert p.raw("POST", "/api/dl/start", body="{not json", headers=dict(hdr, **{"X-PKGBK": "1"}))[0] == 400
    assert p.raw("GET", "/api/dl/start", headers={"X-PKGBK": "1"})[0] == 404
    assert p.raw("GET", "/api/dl")[0] == 200
    p.api("/api/dl/cancel", {})
    assert dl_status(p) == {"active": False}

    # a file that changed after the list was loaded is refused rather than served wrongly
    e = env.entries(("dlc",))[1]
    path = os.path.join(env.root, e["path"])
    orig = open(path, "rb").read()
    try:
        with open(path, "ab") as fh:
            fh.write(b"x" * 10)
        s, j = p.api("/api/dl/start", {"items": keys_for(lib, [e])})
        assert s == 400 and "changed" in j["error"], (s, j)
        os.unlink(path)
        s, j = p.api("/api/dl/start", {"items": keys_for(lib, [e])})
        assert s == 400 and "can no longer be read" in j["error"], (s, j)
    finally:
        with open(path, "wb") as fh:
            fh.write(orig)

    # a file that changes after the session started is refused when its link is opened
    e = env.entries(("dlc",))[0]
    path = os.path.join(env.root, e["path"])
    orig = open(path, "rb").read()
    url = dl_start(p, keys_for(lib, [e]))["files"][0]["url"]
    try:
        with open(path, "ab") as fh:
            fh.write(b"x" * 10)
        s, body, h = p.raw("GET", url)
        assert s == 409 and b"changed" in body, (s, body)
    finally:
        with open(path, "wb") as fh:
            fh.write(orig)
    assert p.raw("GET", url)[0] == 200
    p.api("/api/dl/cancel", {})


@test
def t65_download_file_limit(env, _):
    root = os.path.join(SCRATCH, "manyroot")
    shutil.rmtree(root, ignore_errors=True)
    for i in range(300):
        d = os.path.join(root, "user", "app", "CUSA%05d" % i)
        os.makedirs(d)
        with open(os.path.join(d, "app.pkg"), "wb") as fh:
            fh.write(make_fixture.pkg("UP%04d-CUSA%05d_00-MANYFILES%07d" % (i, i, i),
                                      {"TITLE": "Many %d" % i, "APP_VER": "01.00"}, 8192, i))
    q = Payload(root)
    try:
        lib = q.library()
        keys = [it["key"] for t in lib["titles"] for it in t["items"]]
        assert len(keys) == 300
        s, j = q.api("/api/dl/start", {"items": keys})
        assert s == 400 and "300" in j["error"] and "256" in j["error"], (s, j)
        assert dl_status(q) == {"active": False}
        t0 = time.time()
        j = dl_start(q, keys[:256])
        assert len(j["files"]) == 256 and time.time() - t0 < 5
        names = [f["name"] for f in j["files"]]
        assert len(set(names)) == 256
        for f in (j["files"][0], j["files"][255]):
            s, body, h = q.raw("GET", f["url"])
            assert s == 200 and len(body) == f["size"] >= 8192
    finally:
        q.stop()
        shutil.rmtree(root, ignore_errors=True)


@test
def t66_download_streams_are_capped_and_guard_quit(env, p):
    lib = p.library()
    big = base_entry(env, "CUSA00006")
    url = dl_start(p, keys_for(lib, [big]))["files"][0]["url"]
    conns = []
    try:
        for _ in range(4):
            c, r = open_download(p.port, url)     # the body stays unread, so the server blocks in send()
            assert r.status == 200
            conns.append((c, r))
        st = wait_for(lambda: (lambda s: s if s["streams"] == 4 else None)(dl_status(p)), what="four transfers")
        assert st["files"][0]["state"] == "sending"
        s, body, h = p.raw("GET", url)             # a fifth is turned away at once instead of waiting
        assert s == 503 and h.get("Retry-After") == "3", (s, h)
        assert p.api("/api/info")[0] == 200       # the page itself is not locked out
        s, j = p.api("/api/dl/start", {"items": keys_for(lib, [big])})
        assert s == 409 and "in progress" in j["error"], (s, j)
        s, j = p.api("/api/quit", {})
        assert s == 409 and "download" in j["error"], (s, j)
        assert p.api("/api/dl/cancel", {})[0] == 200   # closing the session cuts every transfer off
        assert dl_status(p) == {"active": False}
        assert p.raw("GET", url)[0] == 404
        for c, r in conns:
            total = 0
            try:
                while True:
                    chunk = r.read(1 << 20)
                    if not chunk:
                        break
                    total += len(chunk)
            except http.client.IncompleteRead as err:
                total += len(err.partial)
            assert total < big["size"], total      # the server hung up before the end
    finally:
        for c, r in conns:
            drop_download(c, r)
    f = dl_start(p, keys_for(lib, [env.entries(("update",))[0]]))["files"][0]   # and a new session can start again
    assert p.raw("GET", f["url"])[0] == 200
    p.api("/api/dl/cancel", {})


@test
def t67_download_progress_follows_byte_ranges(env, p):
    lib = p.library()
    e = base_entry(env, "CUSA00001")
    size = e["size"]
    f = dl_start(p, keys_for(lib, [e]))["files"][0]
    third = size // 3

    def fetch(a, b=None):
        s, body, h = p.raw("GET", f["url"], headers={"Range": "bytes=%d-%s" % (a, "" if b is None else b)})
        assert s == 206
        return dl_idle(p)["files"][0]

    st = fetch(0, third - 1)
    assert st["state"] == "partial" and st["got"] == third
    st = fetch(2 * third)                      # a gap in the middle is remembered
    assert st["state"] == "partial" and st["got"] == third + (size - 2 * third)
    st = fetch(third - 100, 2 * third + 100)   # overlaps on both sides and closes the gap
    assert st["state"] == "sent" and st["got"] == size
    st = fetch(0, 99)                          # fetched from the start again: counted from zero once more
    assert st["state"] == "partial" and st["got"] == 100

    # ... but not while another transfer of the same file is still running (parallel downloads)
    big = base_entry(env, "CUSA00006")
    url = dl_start(p, keys_for(lib, [big]))["files"][0]["url"]
    c, r = open_download(p.port, url)          # reads nothing: the server stays busy sending the start of the file
    try:
        busy = wait_for(lambda: (lambda s: s["files"][0] if s["files"][0]["got"] > 0 else None)(dl_status(p)), what="progress")
        assert busy["state"] == "sending"
        time.sleep(0.3)
        before = dl_status(p)["files"][0]["got"]
        s, body, h = p.raw("GET", url, headers={"Range": "bytes=0-99"})
        assert s == 206 and len(body) == 100
        after = dl_status(p)["files"][0]
        assert after["state"] == "sending" and after["got"] >= before, (before, after)
    finally:
        drop_download(c, r)
    p.api("/api/dl/cancel", {})


@test
def t68_download_needs_the_pin_to_start_but_links_use_a_token(env, _):
    q = Payload(env.root, binary=build_pin_binary())
    try:
        hdr = {"X-Pin": "4321"}
        lib = q.api("/api/library", headers=hdr)[1]
        e = env.entries(("update",))[0]
        keys = keys_for(lib, [e])
        assert q.api("/api/dl/start", {"items": keys})[0] == 401
        assert q.api("/api/dl")[0] == 401
        assert q.api("/api/dl/cancel", {})[0] == 401
        assert q.api("/api/dl/start", {"items": keys}, headers={"X-Pin": "0000"})[0] == 401
        s, j = q.api("/api/dl/start", {"items": keys}, headers=hdr)
        assert s == 200
        assert q.api("/api/dl")[0] == 401 and q.api("/api/dl", headers=hdr)[0] == 200
        url = j["files"][0]["url"]
        s, body, h = q.raw("GET", url)             # the link works without a header: the token is the credential
        assert s == 200 and hashlib.sha256(body).hexdigest() == e["sha256"]
        assert q.raw("GET", url[:-8] + "zzzzzzzz")[0] == 404
        assert q.api("/api/dl/cancel", {}, headers=hdr)[0] == 200
        assert q.raw("GET", url)[0] == 404
    finally:
        q.stop()


@test
def t69_backup_and_download_can_run_together(env, p):
    env.wipe()
    lib = p.library()
    big = base_entry(env, "CUSA00006")
    small = env.entries(("update", "dlc"))[:3]
    s, j = p.api("/api/start", {"dest": usb_dest(), "items": keys_for(lib, [big]),
                                "options": {"per_game": True, "verify": True, "skip_existing": False}})
    assert s == 200, (s, j)
    files = dl_start(p, keys_for(lib, small))["files"]
    for f, e in zip(files, small):
        s, body, h = p.raw("GET", f["url"])
        assert s == 200 and hashlib.sha256(body).hexdigest() == e["sha256"]
    st = wait_job(p)
    assert st["state"] == "done", st
    assert_tree(tree(os.path.join(env.usb, "PS4_PKG_BACKUP")), expected_tree(env, [big]), "backup next to a download")
    p.api("/api/dl/cancel", {})
    env.wipe()


# --------------------------------------------------------------------- PIN
def build_pin_binary():
    """The payload built with PIN 4321 (same sources, same sanitizer setting as the binary under test)."""
    pin_bin = os.path.join(PROJECT, "build", "copili-pin")
    cmd = ["cc", "-std=gnu11", "-O1", "-DPKGBK_HOST", "-pthread", "-DPKGBK_PIN=\"4321\"", "-o", pin_bin] + \
          sorted(os.path.join(PROJECT, "src", f) for f in os.listdir(os.path.join(PROJECT, "src")) if f.endswith(".c"))
    if "asan" in os.path.basename(BINARY):
        cmd[2:2] = ["-fsanitize=address,undefined", "-g"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return pin_bin


@test
def t50_pin_protection(env, _):
    q = Payload(env.root, binary=build_pin_binary())
    try:
        assert q.raw("GET", "/")[0] == 200  # the page itself loads, it asks for the PIN
        s, j = q.api("/api/info")
        assert s == 200 and j["pin_required"] is True
        t0 = time.time()
        s, j = q.api("/api/library")
        assert s == 401 and time.time() - t0 >= 0.25, "wrong guesses should be slowed down"
        assert q.api("/api/library", headers={"X-Pin": "0000"})[0] == 401
        assert q.api("/api/status", headers={"X-Pin": "43210"})[0] == 401
        assert q.api("/api/library", headers={"X-Pin": "4321"})[0] == 200
        assert q.api("/api/cancel", {})[0] == 401
        assert q.api("/api/cancel", {}, headers={"X-Pin": "4321"})[0] == 200
    finally:
        q.stop()


# ------------------------------------------------- the web server and the console's network
LAST_INFO_ERR = [""]


def info_of(q):
    """The payload's /api/info answer, or None while it does not answer (LAST_INFO_ERR says how)."""
    try:
        s, j = q.api("/api/info")
    except OSError as e:
        LAST_INFO_ERR[0] = "%s: %s" % (type(e).__name__, e)
        return None
    if s == 200 and isinstance(j, dict):
        return j
    LAST_INFO_ERR[0] = "status %r: %r" % (s, j)
    return None


def wait_info(q, timeout=5):
    """Waits until the payload answers /api/info again (it may be busy with connections that just ended)."""
    t0 = time.time()
    while True:
        j = info_of(q)
        if j is not None:
            return j
        assert time.time() - t0 < timeout, "no answer in %ds (%s)" % (timeout, LAST_INFO_ERR[0])
        time.sleep(0.05)


def wait_restarts(q, n, timeout=12):
    """Waits until the payload says its web server was replaced at least n times. -> the /api/info answer."""
    t0 = time.time()
    j = None
    while time.time() - t0 < timeout:
        j = info_of(q)
        if j and j["restarts"] >= n:
            return j
        time.sleep(0.05)
    raise AssertionError("the web server was not replaced %d time(s) in %ds: %r" % (n, timeout, j))


def stays_at(q, n, seconds):
    """The server keeps answering for `seconds` and its restart counter stays at n."""
    t0 = time.time()
    while time.time() - t0 < seconds:
        j = info_of(q)
        assert j is not None, "the server stopped answering (%s)" % LAST_INFO_ERR[0]
        assert j["restarts"] == n, "unexpected restart: %r" % j
        time.sleep(0.1)


def write_ip(path, text):
    """Replaces the file in one step: the payload must never see it half written."""
    tmp = path + ".new"
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, path)


@test
def t70_server_comes_back_while_a_backup_keeps_running(env, _):
    """The network dropping can leave the listening socket useless. The copy must not care, and the page must
    answer again without anyone sending the payload a second time."""
    q = Payload(env.root, {"PKGBK_FAULT": "slow", "PKGBK_T_WATCH": "200"})
    try:
        env.wipe()
        lib = q.library()
        entries = [e for e in env.entries(("base",)) if e["tid"] == "CUSA00006"]
        s, j = q.api("/api/start", {"dest": usb_dest(), "items": keys_for(lib, entries)})
        assert s == 200, j
        t0 = time.time()
        while True:
            st = q.api("/api/status")[1]
            if st["state"] == "running" and st["done_bytes"] > 0:
                break
            assert time.time() - t0 < 20 and st["state"] == "running", st
            time.sleep(0.02)
        assert info_of(q)["restarts"] == 0
        os.kill(q.proc.pid, signal.SIGUSR1)       # the listening socket stops being a socket
        j = wait_restarts(q, 1)
        assert "server socket" in j["restart_why"], j
        t_first = time.time()
        # the same page, same address, answers again; the copy did not notice
        st = q.api("/api/status")[1]
        assert st["state"] in ("running", "done"), st
        # and again, straight away: repaired too, but not in a storm (never sooner than 3 s after the first time)
        os.kill(q.proc.pid, signal.SIGUSR1)
        j = wait_restarts(q, 2)
        gap = time.time() - t_first
        assert 2.7 <= gap < 6, "second repair after %.2f s" % gap
        st = wait_job(q)
        assert st["state"] == "done" and st["files_failed"] == 0, st
        assert tree(os.path.join(env.usb, "PS4_PKG_BACKUP")) == expected_tree(env, entries)
        assert q.library()["titles"], "the page works as before"
        # both repairs are in the log, but the screen is told once: same address, same news, within 30 s
        lines = open(q.log_path, errors="replace").read().splitlines()
        assert len([l for l in lines if "web server: the server socket failed" in l]) == 2, lines
        assert len([l for l in lines if "notify:" in l and "server socket failed" in l]) == 1, lines
        # a started browser connection that then vanishes cannot hurt either
        for _ in range(30):
            c = socket.create_connection(("127.0.0.1", q.port), 2)
            c.sendall(b"GET /api/info HTTP/1.1\r\nHost: 127.0.0.1\r\n")
            c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\x01\x00\x00\x00\x00\x00\x00\x00")  # reset, not close
            c.close()
        j = wait_info(q)                          # a handful of the 30 may have been turned away: 24 at a time
        assert j["restarts"] == 2, j
    finally:
        q.stop()
        env.wipe()


@test
def t71_a_server_that_stopped_answering_is_replaced_once(env, _):
    # one failed check is no reason: the next one works
    q = Payload(env.root, {"PKGBK_T_WATCH": "100", "PKGBK_T_PROBE_FAILS": "1"})
    try:
        time.sleep(1.5)                           # the server's own checks have succeeded by now
        for _ in range(3):
            os.kill(q.proc.pid, signal.SIGUSR2)   # the next check finds nothing there
            stays_at(q, 0, 1.2)
    finally:
        q.stop()
    # checks that keep failing are
    q = Payload(env.root, {"PKGBK_T_WATCH": "100"})
    try:
        time.sleep(1.5)
        assert info_of(q)["restarts"] == 0
        os.kill(q.proc.pid, signal.SIGUSR2)
        j = wait_restarts(q, 1)
        assert "stopped answering" in j["restart_why"], j
        # the failing checks that are left over are not trusted until one has worked again: no restart storm
        stays_at(q, 1, 4)
    finally:
        q.stop()


@test
def t72_network_lost_back_and_a_new_address(env, _):
    ipf = os.path.join(SCRATCH, "fake-ip.txt")
    write_ip(ipf, "127.0.0.1\n")
    q = Payload(env.root, {"PKGBK_T_WATCH": "200", "PKGBK_FAKE_IP_FILE": ipf})
    try:
        stays_at(q, 0, 2)                         # a healthy network: the checks never restart anything
        write_ip(ipf, "none\n")                   # the console loses its address
        stays_at(q, 0, 1.5)                       # nothing to do, and the page still answers locally
        write_ip(ipf, "127.0.0.1\n")              # ... and has it again
        j = wait_restarts(q, 1)
        assert j["restart_why"] == "the network came back", j
        time.sleep(3.2)                           # the server does not restart more often than every 3 s
        write_ip(ipf, "127.0.0.2\n")              # the router gave it another address
        j = wait_restarts(q, 2)
        assert j["restart_why"] == "the console's address changed", j
        notes = [l for l in open(q.log_path, errors="replace") if "notify:" in l]
        assert any("http://127.0.0.1:%d" % q.port in l for l in notes), notes
        assert any("http://127.0.0.2:%d" % q.port in l and "address changed" in l for l in notes), notes
        assert q.raw("GET", "/")[0] == 200
        # blips that are over before the second look are ignored (80 ms against a look every 200 ms, so a
        # server that acted on one look would be caught by one of these 15 almost every time)
        time.sleep(3.2)
        for _ in range(15):
            write_ip(ipf, "none\n")
            time.sleep(0.08)
            write_ip(ipf, "127.0.0.2\n")
            time.sleep(0.3)
        stays_at(q, 2, 1.0)
    finally:
        q.stop()


@test
def t73_probes_that_never_worked_cannot_cause_restarts(env, _):
    """On a console where connecting to its own network address never works, the checks must stay quiet."""
    ipf = os.path.join(SCRATCH, "fake-ip2.txt")
    write_ip(ipf, "192.0.2.77\n")
    q = Payload(env.root, {"PKGBK_T_WATCH": "250", "PKGBK_FAKE_IP_FILE": ipf, "PKGBK_T_LAN_PROBE": "dead"})
    try:
        stays_at(q, 0, 6)                         # a dozen failed rounds in a row, none of them trusted
        assert q.raw("GET", "/")[0] == 200
    finally:
        q.stop()


# ---------------------------------------------------------------------- run
def main():
    global BINARY
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    BINARY = os.path.abspath(args[0])
    flt = args[args.index("-k") + 1] if "-k" in args else None
    assert os.path.exists(BINARY), "build the payload first (make): " + BINARY

    env = Env(big_mib=96)
    p = Payload(env.root)
    failed = []
    t_all = time.time()
    print("payload: %s\nscratch: %s\n" % (BINARY, SCRATCH))
    for fn in TESTS:
        if flt and flt not in fn.__name__:
            continue
        t0 = time.time()
        try:
            fn(env, p)
            print("  PASS  %-52s %5.1fs" % (fn.__name__, time.time() - t0))
        except Skip as e:
            SKIPPED.append((fn.__name__, str(e)))
            print("  SKIP  %-52s %s" % (fn.__name__, e))
        except Exception:  # noqa: BLE001
            failed.append(fn.__name__)
            print("  FAIL  %-52s %5.1fs" % (fn.__name__, time.time() - t0))
            traceback.print_exc()
            print()
    try:
        p.stop()
    except AssertionError as e:
        failed.append("sanitizer/exit check")
        print("  FAIL  default payload shutdown\n   ", e)
    print("\n%d tests, %d failed, %d skipped, %.0fs" % (len([f for f in TESTS if not flt or flt in f.__name__]),
                                                         len(failed), len(SKIPPED), time.time() - t_all))
    if failed:
        print("FAILED:", ", ".join(failed))
        sys.exit(1)
    drop_scratch()


def drop_scratch():
    """Deletes the scratch folder of a run in which everything passed (never one the caller named)."""
    if not os.environ.get("PKGBK_TEST_TMP"):
        shutil.rmtree(SCRATCH, ignore_errors=True)


if __name__ == "__main__":
    main()
