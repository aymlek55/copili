#!/usr/bin/env python3
"""Regenerates the pictures in docs/ from a made-up console.

The real payload code (host build) serves the real page; a few invented titles stand in for the
console's library. Big files are sparse, so the page shows realistic sizes without using the disk.

    pip install playwright && playwright install chromium        (once)
    python3 tools/screenshots.py build/copili-host
"""
import http.client
import os
import re
import shutil
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, "tests"))
os.environ.setdefault("PKGBK_TEST_TMP", tempfile.mkdtemp(prefix="pkgbk-shots-"))
import make_fixture as mf  # noqa: E402
import run_tests as rt  # noqa: E402
from playwright.sync_api import sync_playwright  # noqa: E402

MiB = 1024 * 1024

# (title id, name, storage, [(kind, label, version, size in MiB, entitlement label)])
LIBRARY = [
    ("CUSA10001", "Starlight Drifters", "int",
     [("base", "01.00", 29100, ""), ("update", "01.07", 3170, ""),
      ("dlc", "Season Pass", 1430, "SEASON"), ("dlc", "Neon Livery Pack", 120, "LIVERY")]),
    ("CUSA10002", "Harbor Quest", "int", [("base", "01.00", 13100, ""), ("update", "01.03", 640, "")]),
    ("CUSA10003", "Paper Kingdoms", "int",
     [("base", "01.00", 380, ""), ("update", "01.02", 85, ""), ("dlc", "Sky Realm", 210, "SKY"),
      ("dlc", "Bonus Soundtrack", 96, "OST")]),
    ("CUSA10004", "Iron Meridian", "int", [("base", "01.00", 55400, ""), ("update", "02.11", 8100, "")]),
    ("CUSA10005", "Tiny Orchard", "int", [("base", "01.00", 310, "")]),
    ("CUSA10006", "Echo Circuit", "int", [("update", "01.11", 420, ""), ("dlc", "Night Tracks", 160, "NIGHT")]),
    ("CUSA10007", "Frostbound Tales", "ext0",
     [("base", "01.02", 7900, ""), ("dlc", "Chapter Two", 1900, "CH2"), ("dlc", "Chapter Three", 2100, "CH3")]),
]


def build_console(root):
    for tid, name, storage, items in LIBRARY:
        base = root if storage == "int" else os.path.join(root, "mnt", storage)
        for n, (kind, label, size, ent) in enumerate(items):
            cid = "UP%04d-%s_00-%s" % (int(tid[4:]) % 10000, tid, (ent or "GAME").ljust(16, "0")[:16])
            main = "UP%04d-%s_00-%s" % (int(tid[4:]) % 10000, tid, "GAME".ljust(16, "0"))
            if kind == "base":
                path = os.path.join(base, "user/app", tid, "app.pkg")
                fields = {"TITLE": name, "TITLE_ID": tid, "CATEGORY": "gd", "APP_VER": label, "VERSION": "01.00"}
                cid = main
            elif kind == "update":
                path = os.path.join(base, "user/patch", tid, "patch.pkg")
                fields = {"TITLE": name, "TITLE_ID": tid, "CATEGORY": "gp", "APP_VER": label, "VERSION": "01.00"}
                cid = main
            else:
                path = os.path.join(base, "user/addcont", tid, ent, "ac.pkg")
                fields = {"TITLE": label, "CATEGORY": "ac"}
            os.makedirs(os.path.dirname(path), exist_ok=True)
            head = mf.pkg(cid, fields, 0x3000, 100 + n)
            with open(path, "wb") as f:
                f.write(head)
                f.truncate(size * MiB)          # sparse: the page sees the full size, the disk keeps nothing
    for tid in ("CUSA10090", "CUSA10091"):      # installed from disc: no package file on the console
        os.makedirs(os.path.join(root, "user/app", tid, "sce_sys"), exist_ok=True)
    os.makedirs(os.path.join(root, "mnt/usb0"), exist_ok=True)
    os.makedirs(os.path.join(root, "mnt/usb1"), exist_ok=True)
    open(os.path.join(root, "mnt/usb1/.nomount"), "w").close()


def open_page(browser, payload, **ctx):
    c = browser.new_context(device_scale_factor=2, **ctx)
    page = c.new_page()
    page.goto("http://127.0.0.1:%d/" % payload.port)
    page.wait_for_selector(".row")
    time.sleep(0.4)             # let the drive list arrive
    return c, page


def row(page, name):
    return page.locator(".row").filter(has=page.locator(".n", has_text=name))


def slow_download(port, url, want, stop, got):
    """Downloads `want` bytes of one package at roughly 40 MB/s, then waits (still connected) until `stop` is set."""
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    conn.request("GET", url)
    resp = conn.getresponse()
    n = 0
    while n < want and not stop.is_set():
        chunk = resp.read(256 * 1024)
        if not chunk:
            break
        n += len(chunk)
        got[0] = n
        time.sleep(0.005)
    stop.wait(60)
    resp.close()
    conn.close()


def main():
    rt.BINARY = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "build/copili-host"))
    out = os.path.join(ROOT, "docs")
    os.makedirs(out, exist_ok=True)
    work = tempfile.mkdtemp(prefix="pkgbk-console-")
    root = os.path.join(work, "root")
    os.makedirs(root)
    build_console(root)
    still = rt.Payload(root)
    slow = rt.Payload(root, {"PKGBK_FAULT": "slow"})      # ~30 MB/s so a run stays on screen
    try:
        with sync_playwright() as p:
            b = p.chromium.launch()

            # 1. the library, desktop, light
            c, page = open_page(b, still, viewport={"width": 1280, "height": 880}, color_scheme="light")
            page.click('.th[data-kind="update"]')
            row(page, "Starlight Drifters").locator(".cell.k-dlc").click()
            row(page, "Frostbound Tales").locator(".cell.k-base").click()
            row(page, "Starlight Drifters").locator(".chev").click()
            page.mouse.move(2, 2)
            time.sleep(0.3)
            page.screenshot(path=os.path.join(out, "ui-library.png"))
            c.close()

            # 2. a backup in progress, desktop, dark
            c, page = open_page(b, slow, viewport={"width": 1280, "height": 880}, color_scheme="dark")
            for n in ("Paper Kingdoms", "Tiny Orchard", "Echo Circuit"):
                row(page, n).locator(".r-main > .chk").click()
            page.click("#start")
            page.locator("#run").wait_for(state="visible")
            deadline = time.time() + 90
            while time.time() < deadline:
                m = re.match(r"(\d+)%", page.inner_text("#run-pct").strip())
                if m and int(m.group(1)) >= 35:
                    break
                time.sleep(0.25)
            page.evaluate("window.scrollTo(0, 0)")
            page.mouse.move(2, 2)
            time.sleep(0.3)
            page.screenshot(path=os.path.join(out, "ui-running.png"))
            page.click("#run-cancel")
            page.locator("#run-close").wait_for(state="visible", timeout=30000)
            c.close()

            # 3. a phone, dark
            c, page = open_page(b, still, viewport={"width": 390, "height": 844}, color_scheme="dark",
                                is_mobile=True, has_touch=True)
            row(page, "Echo Circuit").locator(".r-main > .chk").click()
            row(page, "Frostbound Tales").locator(".cell.k-base").click()
            row(page, "Harbor Quest").locator(".cell.k-update").click()
            page.mouse.move(2, 2)
            page.evaluate("window.scrollTo(0, 0)")
            time.sleep(0.3)
            page.screenshot(path=os.path.join(out, "ui-phone.png"))
            c.close()

            # 4. downloading to this device, desktop, light
            c, page = open_page(b, still, viewport={"width": 1280, "height": 900}, color_scheme="light")
            page.click('#seg button[data-type="dl"]')
            for n in ("Paper Kingdoms", "Tiny Orchard", "Echo Circuit"):
                row(page, n).locator(".r-main > .chk").click()
            page.click("#start")
            page.locator("#dl").wait_for(state="visible")
            status, info = still.api("/api/dl")
            assert status == 200 and info["files"], (status, info)
            big = max(info["files"], key=lambda f: f["size"])
            want = int(big["size"] * 0.45)
            stop, got = threading.Event(), [0]
            worker = threading.Thread(target=slow_download, args=(still.port, big["url"], want, stop, got), daemon=True)
            worker.start()
            deadline = time.time() + 90
            while got[0] < want and time.time() < deadline:
                time.sleep(0.1)
            time.sleep(2.2)             # the page asks the console for its numbers once a second
            page.evaluate("window.scrollTo(0, 0)")
            page.mouse.move(2, 2)
            time.sleep(0.3)
            page.screenshot(path=os.path.join(out, "ui-download.png"))
            stop.set()
            worker.join(10)
            still.api("/api/dl/cancel", {})
            c.close()
            b.close()
    finally:
        still.stop()
        slow.stop()
        shutil.rmtree(work, ignore_errors=True)
    for n in sorted(os.listdir(out)):
        print("%-18s %6.0f KB" % (n, os.path.getsize(os.path.join(out, n)) / 1024))


if __name__ == "__main__":
    main()
