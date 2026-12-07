#!/usr/bin/env python3
"""Browser tests for the web page: real Chromium, real payload code (host build), simulated console.

    pip install playwright && playwright install chromium        (once)
    python3 tests/ui_test.py build/copili-host                 # whole suite
    python3 tests/ui_test.py build/copili-asan -k ftp          # tests whose name contains "ftp"

Every test fails if the page logs a console error/warning or throws, so Content-Security-Policy
violations and script mistakes cannot slip through.
"""
import hashlib
import os
import re
import shutil
import signal
import subprocess
import sys
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_fixture  # noqa: E402
import run_tests as rt  # noqa: E402
from playwright.sync_api import expect, sync_playwright  # noqa: E402

TESTS = []
LONG = 60000


def ui(fn):
    TESTS.append(fn)
    return fn


def fmt_size(n):
    """Same wording as the page: 1024-based units, one decimal from KB upwards."""
    units = ["B", "KB", "MB", "GB", "TB"]
    i, v = 0, float(n)
    while v >= 1024 and i < 4:
        v /= 1024
        i += 1
    return ("%d" % n if i == 0 else "%.1f" % v) + " " + units[i]


class Session:
    """A fresh simulated console + payload + browser page."""

    def __init__(self, browser, big_mib=0, penv=None, binary=None, viewport=(1280, 900), scheme="light",
                 setup=None, allow=(), goto=True):
        self.browser, self.allow, self.problems = browser, allow, []
        self.env = rt.Env(big_mib=big_mib)
        if setup:
            setup(self.env)
        self.p = rt.Payload(self.env.root, penv, binary)
        self.url = "http://127.0.0.1:%d/" % self.p.port
        self.ctx = browser.new_context(viewport={"width": viewport[0], "height": viewport[1]}, color_scheme=scheme)
        self.page = self.ctx.new_page()
        self.page.set_default_timeout(20000)
        self.page.on("console", self._console)
        self.page.on("pageerror", lambda e: self.problems.append("pageerror: %s" % e))
        if goto:
            self.open()

    def _console(self, m):
        if m.type in ("error", "warning"):
            self.problems.append("console %s: %s" % (m.type, m.text))

    def open(self, page=None):
        page = page or self.page
        page.goto(self.url)
        page.wait_for_selector('.row, #rows .state:not([role="status"]), #fatal:not([hidden]), #scrim:not([hidden])')
        return page

    def __enter__(self):
        return self

    def __exit__(self, et, ev, tb):
        try:
            self.ctx.close()
        finally:
            try:
                self.p.stop()
            finally:
                shutil.rmtree(os.path.join(rt.SCRATCH, "console"), ignore_errors=True)
        if et is None:
            bad = [x for x in self.problems if not any(a in x for a in self.allow)]
            assert not bad, "the page reported problems:\n" + "\n".join(bad[:6])


# -------------------------------------------------------------------- helpers
def row(page, title):
    return page.locator(".row").filter(has=page.locator(".n", has_text=title))


def cell(page, title, kind):
    return row(page, title).locator(".cell.k-%s" % kind)


def visible_titles(page):
    return [t for t in page.locator(".row:not([hidden]) .n").all_inner_texts()]


def finish(page, timeout=LONG):
    """Waits until the backup ended (the Close button only shows then); returns the headline."""
    page.locator("#run-close").wait_for(state="visible", timeout=timeout)
    return page.inner_text("#run-state")


def start(page):
    expect(page.locator("#start")).to_be_enabled()
    page.click("#start")
    page.locator("#run").wait_for(state="visible")


def total_text(page):
    return " ".join(page.inner_text("#total").split())


def n_entries(env, kind):
    return [e for e in env.entries((kind,))]


def usb_tree(env):
    return rt.tree(os.path.join(env.usb, "PS4_PKG_BACKUP"))


# ===================================================================== tests
@ui
def u01_page_loads_and_shows_the_library(b):
    with Session(b) as s:
        page, env = s.page, s.env
        assert page.title() == "copili by Ailuxy"
        version = re.search(r'PKGBK_VERSION "([^"]+)"', open(os.path.join(HERE, "..", "src", "pkgbk.h")).read()).group(1)
        expect(page.locator("#ver")).to_have_text("v" + version)
        n = len(env.titles)
        expect(page.locator(".row")).to_have_count(n)
        expect(page.locator("#m-sub")).to_have_text("%d titles on this console" % n)
        expect(page.locator("#hidden-note")).to_contain_text("2 installed titles have no package file")
        # column headers count what each column would select
        for kind in ("base", "update", "dlc"):
            expect(page.locator("#tc-" + kind)).to_have_text(str(len(n_entries(env, kind))))
            expect(page.locator("#th-" + kind)).to_have_text(fmt_size(sum(e["size"] for e in n_entries(env, kind))))
        # unreadable and missing packages are marked
        expect(cell(page, "Broken Base", "base")).to_contain_text("Unreadable")
        expect(row(page, "Disc Game Patched").locator(".cell.none")).to_have_count(1)
        expect(row(page, "Extended Storage Game")).to_contain_text("Extended storage")
        # nothing is selected by default; Start explains why it is off
        expect(page.locator("#total")).to_have_text("Nothing selected")
        expect(page.locator("#start")).to_be_disabled()
        expect(page.locator("#why")).to_contain_text("Select at least one package")
        # only the drive that is plugged in is offered
        expect(page.locator(".drive")).to_have_count(1)
        expect(page.locator(".drive")).to_contain_text("usb0")


@ui
def u02_selection_by_column_row_and_cell(b):
    with Session(b) as s:
        page, env = s.page, s.env
        # a column header selects that kind everywhere
        page.click('.th[data-kind="update"]')
        ups = n_entries(env, "update")
        expect(page.locator("#total")).to_contain_text("%d files" % len(ups))
        expect(page.locator("#s-update")).to_contain_text(fmt_size(sum(e["size"] for e in ups)))
        expect(page.locator('.th[data-kind="update"]')).to_have_attribute("aria-pressed", "true")
        expect(page.locator('.th[data-kind="base"]')).to_have_attribute("aria-pressed", "false")
        assert total_text(page).startswith(fmt_size(sum(e["size"] for e in ups)))
        page.click('.th[data-kind="update"]')
        expect(page.locator("#total")).to_have_text("Nothing selected")

        # a cell toggles one package kind of one title; the row box shows "some"
        cell(page, "Only Base Game", "base").click()
        expect(cell(page, "Only Base Game", "base")).to_have_class(re.compile(r"\bon\b"))
        expect(row(page, "Only Base Game").locator(".r-main > .chk")).to_have_class(re.compile(r"\bon\b"))
        page.locator(".row").filter(has_text="Space Raiders").locator(".cell.k-dlc").click()
        expect(cell(page, "Space Raiders", "dlc")).to_have_class(re.compile(r"\bon\b"))
        expect(row(page, "Space Raiders").locator(".r-main > .chk")).to_have_class(re.compile(r"\bpart\b"))
        assert row(page, "Space Raiders").locator(".r-main > .chk input").evaluate("e => e.indeterminate")
        expect(page.locator("#total")).to_contain_text("3 files")

        # the row box selects everything of that title that can be copied, and clears it again
        box = row(page, "Space Raiders").locator(".r-main > .chk")
        box.click()
        for kind in ("base", "update", "dlc"):
            expect(cell(page, "Space Raiders", kind)).to_have_class(re.compile(r"\bon\b"))
        box.click()
        for kind in ("base", "update", "dlc"):
            expect(cell(page, "Space Raiders", kind)).to_have_class(re.compile(r"\boff\b"))

        # everything / nothing
        page.click("#sel-all")
        expect(page.locator("#total")).to_contain_text("%d files" % len(env.entries()))
        assert total_text(page).startswith(fmt_size(sum(e["size"] for e in env.entries())))
        expect(page.locator("#start")).to_be_enabled()
        page.click("#sel-none")
        expect(page.locator("#total")).to_have_text("Nothing selected")
        expect(page.locator("#start")).to_be_disabled()


@ui
def u03_search_filters_and_scopes_the_bulk_buttons(b):
    with Session(b) as s:
        page, env = s.page, s.env
        page.fill("#q", "space")
        assert visible_titles(page) == ["Space Raiders: Ünïcode & Friends"], visible_titles(page)
        n = len(env.titles)
        expect(page.locator("#m-sub")).to_have_text("1 of %d titles" % n)
        expect(page.locator("#sel-all")).to_have_text("Select these")
        page.click("#sel-all")                       # only what is shown
        expect(page.locator("#total")).to_contain_text("4 files")
        # header buttons count only what is shown
        expect(page.locator("#tc-base")).to_have_text("1")
        page.fill("#q", "cusa00003")                 # by title id, any case
        assert visible_titles(page) == ["Disc Game Patched"]
        page.fill("#q", "zzz")
        expect(page.locator("#nomatch")).to_be_visible()
        expect(page.locator("#nomatch")).to_contain_text("No title matches")
        page.fill("#q", "")
        expect(page.locator(".row:not([hidden])")).to_have_count(n)
        expect(page.locator("#total")).to_contain_text("4 files")      # selection survived the search
        page.fill("#q", "base")
        page.click("#sel-none")                      # "Clear these" leaves the other titles alone
        expect(page.locator("#total")).to_contain_text("4 files")
        page.fill("#q", "")
        page.click("#sel-none")
        expect(page.locator("#total")).to_have_text("Nothing selected")


@ui
def u04_single_packages_can_be_picked(b):
    with Session(b) as s:
        page, env = s.page, s.env
        row(page, "Space Raiders").locator(".chev").click()
        items = row(page, "Space Raiders").locator(".item")
        expect(items).to_have_count(4)
        row(page, "Space Raiders").locator(".r-main > .chk").click()
        expect(row(page, "Space Raiders").locator(".item.is-on")).to_have_count(4)
        row(page, "Space Raiders").locator(".item").filter(has_text="Costume Set").locator(".chk").click()
        expect(items.filter(has_text="Costume Set")).to_have_class(re.compile(r"is-off"))
        expect(cell(page, "Space Raiders", "dlc")).to_have_class(re.compile(r"\bpart\b"))
        expect(page.locator("#total")).to_contain_text("3 files")
        # an unreadable package is shown, explained and cannot be ticked
        row(page, "Broken Base").locator(".chev").click()
        bad = row(page, "Broken Base").locator(".item.bad")
        expect(bad).to_contain_text("Not a valid package file: app.pkg")
        expect(bad.locator("input")).to_be_disabled()
        row(page, "Broken Base").locator(".r-main > .chk").click()      # only the good DLC is taken
        expect(page.locator("#total")).to_contain_text("4 files")
        # the run really copies only what was ticked
        start(page)
        assert finish(page) == "Backup finished"
        got = usb_tree(env)
        names = sorted(k.split("/")[-1] for k in got)
        assert len(got) == 4 and not any("ADDCONTENT000002" in n for n in names), names
        assert any("GOODDLC" in n for n in names) and not any("BROKEN" in n for n in names)


@ui
def u05_usb_backup_every_scope(b):
    with Session(b) as s:
        page, env = s.page, s.env
        scopes = [("Game only", ["base"], ["base"]), ("Update only", ["update"], ["update"]),
                  ("DLC only", ["dlc"], ["dlc"]), ("everything at once", ["base", "update", "dlc"], ["base", "update", "dlc"])]
        for name, clicks, kinds in scopes:
            env.wipe()
            page.click("#sel-none")
            for k in clicks:
                page.click('.th[data-kind="%s"]' % k)
            entries = env.entries(tuple(kinds))
            expect(page.locator("#total")).to_contain_text("%d files" % len(entries))
            start(page)
            assert finish(page) == "Backup finished", name
            expect(page.locator("#run-pct")).to_have_text("100%")
            expect(page.locator(".fi.s-done")).to_have_count(len(entries))
            assert page.locator(".seg").count() == len(entries)
            rt.assert_tree(usb_tree(env), rt.expected_tree(env, entries), name)
            page.click("#run-close")
            expect(page.locator("#last")).to_contain_text("Last backup finished")
            expect(page.locator("#run")).to_be_hidden()


@ui
def u06_settings_flat_folder_and_skip(b):
    with Session(b) as s:
        page, env = s.page, s.env
        page.click('.th[data-kind="base"]')
        page.fill("#f-usb-folder", "My Games/PS4")
        page.uncheck("#o-folder")
        start(page)
        assert finish(page) == "Backup finished"
        entries = env.entries(("base",))
        rt.assert_tree(rt.tree(os.path.join(env.usb, "My Games", "PS4")), rt.expected_tree(env, entries, per_game=False), "flat")
        # the same again: everything is already there
        page.click("#run-close")
        start(page)
        assert finish(page) == "Backup finished"
        expect(page.locator(".fi.s-skipped")).to_have_count(len(entries))
        expect(page.locator("#run-now")).to_contain_text("%d skipped" % len(entries))
        expect(page.locator(".seg.skipped")).to_have_count(len(entries))
        # settings come back after a reload; passwords never do
        page.reload()
        page.wait_for_selector(".row")
        expect(page.locator("#f-usb-folder")).to_have_value("My Games/PS4")
        expect(page.locator("#o-folder")).not_to_be_checked()


@ui
def u07_progress_and_cancel(b):
    with Session(b, big_mib=300, penv={"PKGBK_FAULT": "slow"}) as s:
        page, env = s.page, s.env
        page.click('.th[data-kind="base"]')
        start(page)
        expect(page.locator("#run-cancel")).to_be_visible()
        expect(page.locator(".seg.running")).to_have_count(1, timeout=30000)
        expect(page.locator("#run-pct")).not_to_have_text("0%", timeout=30000)
        expect(page.locator("#run-now")).to_contain_text("Big Game")
        expect(page.locator("#run-line")).to_contain_text("Copied")
        assert "%" in page.title(), page.title()                 # progress in the tab title
        expect(page.locator("#start")).to_be_disabled()
        expect(page.locator("#why")).to_contain_text("A backup is running")
        page.click("#run-cancel")
        expect(page.locator("#run-cancel")).to_have_text("Cancelling…")
        assert finish(page) == "Backup cancelled"
        assert page.title() == "copili by Ailuxy"
        left = usb_tree(env)
        assert not any(k.endswith(".part") for k in left), left
        assert not any("BIGGAME" in k for k in left), "the cancelled file must not be left behind"
        page.click("#run-close")
        expect(page.locator("#last")).to_contain_text("cancelled")


@ui
def u08_reload_during_a_backup_picks_it_up(b):
    with Session(b, big_mib=300, penv={"PKGBK_FAULT": "slow"}) as s:
        page, env = s.page, s.env
        page.click('.th[data-kind="base"]')
        start(page)
        expect(page.locator(".seg.running")).to_have_count(1, timeout=30000)
        other = s.ctx.new_page()                               # a second device opening the page
        other.on("console", s._console)
        other.set_default_timeout(20000)
        s.open(other)
        expect(other.locator("#run")).to_be_visible()
        expect(other.locator("#run-cancel")).to_be_visible()
        expect(other.locator("#start")).to_be_disabled()
        other.click("#run-cancel")                             # and cancels from there
        other.locator("#run-close").wait_for(state="visible", timeout=LONG)
        expect(other.locator("#run-state")).to_have_text("Backup cancelled")
        # the first page notices too
        expect(page.locator("#run-state")).to_have_text("Backup cancelled", timeout=10000)
        other.close()


@ui
def u09_ftp_through_the_page(b):
    srv = rt.new_ftp("ui-ftp")
    try:
        with Session(b) as s:
            page, env = s.page, s.env
            page.click('#seg button[data-type="ftp"]')
            expect(page.locator("#pane-ftp")).to_be_visible()
            expect(page.locator("#pane-usb")).to_be_hidden()
            page.click("#sel-all")
            expect(page.locator("#start")).to_be_disabled()
            expect(page.locator("#why")).to_contain_text("FTP server")
            page.fill("#f-ftp-host", "127.0.0.1")
            page.fill("#f-ftp-port", str(srv.port))
            page.fill("#f-ftp-user", "ps4")
            page.fill("#f-ftp-pass", "wrong")
            page.fill("#f-ftp-folder", "ps4/backups")
            page.click("#test")
            expect(page.locator("#test-msg.bad")).to_be_visible()
            page.fill("#f-ftp-pass", "secret")
            expect(page.locator("#test-msg")).to_have_text("")        # an edit clears the old result
            page.click("#test")
            expect(page.locator("#test-msg.ok")).to_be_visible()
            start(page)
            assert finish(page) == "Backup finished"
            entries = env.entries()
            rt.assert_tree(rt.tree(os.path.join(srv.root, "ps4/backups")), rt.expected_tree(env, entries), "ftp")
            # the password stays in this tab only
            stored = page.evaluate("() => JSON.stringify(localStorage) + JSON.stringify(sessionStorage)")
            assert "secret" not in stored and "wrong" not in stored, stored
            page.reload()
            page.wait_for_selector(".row")
            expect(page.locator("#pane-ftp")).to_be_visible()
            expect(page.locator("#f-ftp-host")).to_have_value("127.0.0.1")
            expect(page.locator("#f-ftp-pass")).to_have_value("")
    finally:
        srv.close()


@ui
def u10_http_through_the_page(b):
    h = rt.HttpFixture("ui-http", user="ps4", password="p@ss:word")
    try:
        with Session(b) as s:
            page, env = s.page, s.env
            page.click('#seg button[data-type="http"]')
            page.click("#sel-all")
            page.fill("#f-http-url", "http://127.0.0.1:%d/upload" % h.port)
            page.click("#test")
            expect(page.locator("#test-msg.bad")).to_be_visible()                 # needs a password
            page.fill("#f-http-user", "ps4")
            page.fill("#f-http-pass", "p@ss:word")
            page.click("#test")
            expect(page.locator("#test-msg.ok")).to_be_visible()
            page.select_option("#f-http-method", "POST")
            h.srv.log[:] = []
            start(page)
            assert finish(page) == "Backup finished"
            rt.assert_tree(rt.tree(os.path.join(h.root, "upload")), rt.expected_tree(env, env.entries()), "http")
            assert all(x[0] == "POST" for x in h.srv.log if x[0] in ("PUT", "POST")), "the chosen method is used"
    finally:
        h.close()


@ui
def u11_form_validation_explains_what_is_missing(b):
    with Session(b) as s:
        page = s.page
        page.click("#sel-all")
        page.click('#seg button[data-type="ftp"]')
        expect(page.locator("#why")).to_contain_text("IP address")
        page.fill("#f-ftp-host", "ftp.example.com")                  # names are not supported
        expect(page.locator("#start")).to_be_disabled()
        page.fill("#f-ftp-host", "192.168.1.50")
        page.fill("#f-ftp-port", "70000")
        expect(page.locator("#why")).to_contain_text("port")
        page.fill("#f-ftp-port", "")
        expect(page.locator("#start")).to_be_enabled()
        page.click('#seg button[data-type="http"]')
        page.fill("#f-http-url", "https://192.168.1.50/up")
        expect(page.locator("#why")).to_contain_text("HTTPS is not supported")
        page.fill("#f-http-url", "http://192.168.1.50:8080/up")
        expect(page.locator("#start")).to_be_enabled()
        page.click("#test")                                            # unreachable: answers, does not hang
        page.locator("#test-msg:not(:empty)").wait_for(timeout=30000)


@ui
def u12_failures_are_visible(b):
    srv = rt.new_ftp("ui-ftp-fail")
    srv.deny_stor = "ADDCONTENT"
    try:
        with Session(b) as s:
            page, env = s.page, s.env
            page.click('#seg button[data-type="ftp"]')
            page.fill("#f-ftp-host", "127.0.0.1")
            page.fill("#f-ftp-port", str(srv.port))
            page.fill("#f-ftp-user", "ps4")
            page.fill("#f-ftp-pass", "secret")
            page.click('.th[data-kind="dlc"]')
            page.click('.th[data-kind="update"]')
            start(page)
            assert finish(page) == "Finished with errors"
            dlc = len([e for e in n_entries(env, "dlc") if "ADDCONTENT" in e["cid"]])     # what the server refuses
            assert dlc == 2
            expect(page.locator(".fi.s-failed")).to_have_count(dlc)
            expect(page.locator(".seg.failed")).to_have_count(dlc)
            expect(page.locator("#run-fail")).to_be_visible()
            expect(page.locator("#run-fail")).to_contain_text("Permission denied")
            expect(page.locator("#lg-fail")).to_be_visible()
            page.click("#run-files summary")
            page.check("#only-problems")
            expect(page.locator(".fi:not([hidden])")).to_have_count(dlc)
            page.click("#run-close")
            expect(page.locator("#last")).to_contain_text("finished with errors")
            # a destination that is simply not there stops the whole backup with a reason
            page.click("#last-show")
            page.click("#run-close")
            page.fill("#f-ftp-port", "1")
            start(page)
            assert finish(page) == "Backup stopped"
            expect(page.locator("#run-fail")).to_contain_text("cannot connect")
    finally:
        srv.close()


@ui
def u13_unplugged_drive_asks_before_writing_to_the_console(b):
    with Session(b, allow=("status of 409",)) as s:
        page, env = s.page, s.env
        page.click('.th[data-kind="update"]')
        open(os.path.join(env.usb, ".nomount"), "w").close()          # the drive is pulled after the page loaded
        page.click("#start")
        dlg = page.locator("#scrim")
        expect(dlg).to_be_visible()
        expect(page.locator("#dlg-title")).to_have_text("No USB drive found")
        page.keyboard.press("Escape")
        expect(dlg).to_be_hidden()
        assert s.p.api("/api/status")[1]["state"] == "idle", "cancelling must not start anything"
        page.click("#start")
        page.click("#dlg-ok")                                          # "Continue anyway"
        assert finish(page) == "Backup finished"
        os.unlink(os.path.join(env.usb, ".nomount"))


@ui
def u14_pin_protected_payload(b):
    pin_bin = rt.build_pin_binary()
    with Session(b, binary=pin_bin, allow=("401",)) as s:
        page = s.page
        expect(page.locator("#scrim")).to_be_visible()
        expect(page.locator("#dlg-title")).to_have_text("Enter the PIN")
        page.fill("#dlg-input", "0000")
        page.press("#dlg-input", "Enter")
        expect(page.locator("#dlg-err")).to_contain_text("not right")  # asked once, even though three requests failed
        page.fill("#dlg-input", "4321")
        page.click("#dlg-ok")
        n = len(s.env.titles)
        expect(page.locator(".row")).to_have_count(n)
        expect(page.locator("#scrim")).to_be_hidden()
        # remembered for this tab
        page.reload()
        expect(page.locator(".row")).to_have_count(n)
        expect(page.locator("#scrim")).to_be_hidden()
        # a new tab has no PIN yet: saying no leaves a clear message, not a blank page or a second prompt
        other = s.ctx.new_page()
        other.on("console", s._console)
        other.goto(s.url)
        expect(other.locator("#scrim")).to_be_visible()
        other.keyboard.press("Escape")
        expect(other.locator("#fatal")).to_contain_text("PIN required")
        expect(other.locator("#scrim")).to_be_hidden()
        # an out-of-date PIN is asked for again, and refusing shows why nothing loaded
        other.evaluate("() => sessionStorage.setItem('pkgbk.pin', '9999')")
        other.reload()
        expect(other.locator("#dlg-err")).to_contain_text("not right")
        other.keyboard.press("Escape")
        expect(other.locator("#rows .state")).to_contain_text("Could not read the library")
        other.close()


@ui
def u15_names_from_the_console_are_never_html(b):
    evil_title = '<img src=x onerror="window.__pwned=1"> & <b>bold</b>'
    evil_dlc = '</div><script>window.__pwned=2</script>'

    def setup(env):
        root = env.root
        for rel, data in (
            ("user/app/CUSA09999/app.pkg", make_fixture.pkg("UP9999-CUSA09999_00-EVIL000000000000",
                {"TITLE": evil_title, "TITLE_ID": "CUSA09999", "APP_VER": "01.00"}, 300 * 1024, 77)),
            ("user/addcont/CUSA09999/AC01/ac.pkg", make_fixture.pkg("UP9999-CUSA09999_00-EVILDLC000000001",
                {"TITLE": evil_dlc}, 100 * 1024, 78)),
        ):
            full = os.path.join(root, rel)
            os.makedirs(os.path.dirname(full), exist_ok=True)
            open(full, "wb").write(data)

    with Session(b, setup=setup) as s:
        page = s.page
        r = page.locator(".row").filter(has=page.locator(".n", has_text="onerror"))
        expect(r.locator(".n")).to_have_text(evil_title)
        assert page.locator(".row img, .row script, #rows script").count() == 0
        r.locator(".chev").click()
        expect(r.locator(".item")).to_have_count(2)
        expect(r.locator(".i-main b").nth(1)).to_have_text("DLC: " + evil_dlc)
        r.locator(".r-main > .chk").click()
        start(page)
        assert finish(page) == "Backup finished"
        expect(page.locator(".fi .nm").first).to_contain_text("<img")
        assert page.evaluate("() => typeof window.__pwned") == "undefined"
        assert page.locator("#flist img, #flist script").count() == 0
        # the folder name on the drive is a safe file name
        for k in usb_tree(s.env):
            assert re.match(r"^[A-Za-z0-9._+/-]+$", k), k


@ui
def u16_phone_layout(b):
    for w, h in ((360, 740), (390, 844)):
        with Session(b, viewport=(w, h), big_mib=0) as s:
            page = s.page
            page.click("#sel-all")
            assert page.evaluate("() => document.documentElement.scrollWidth") <= w, "page scrolls sideways at %d" % w
            # three cells share one line under the title, the chevron sits beside the title
            r = row(page, "Space Raiders")
            ys = [r.locator(".cell").nth(i).bounding_box()["y"] for i in range(3)]
            assert max(ys) - min(ys) < 2, ys
            name_y = r.locator(".n").bounding_box()["y"]
            assert abs(r.locator(".chev").bounding_box()["y"] - name_y) < 30
            assert r.locator(".cell").nth(0).bounding_box()["y"] > name_y + 20
            # the start bar stays on screen while the list scrolls
            page.mouse.wheel(0, 600)
            time.sleep(0.2)
            box = page.locator("#start").bounding_box()
            assert 0 <= box["y"] and box["y"] + box["height"] <= h, box
            for sel in (".cell", ".chev", ".chk", "#start"):
                for i in range(min(3, page.locator(sel).count())):
                    bb = page.locator(sel).nth(i).bounding_box()
                    assert bb is None or bb["height"] >= 30, (sel, bb)


@ui
def u17_dark_and_light(b):
    for scheme, dark in (("dark", True), ("light", False)):
        with Session(b, scheme=scheme) as s:
            bg = s.page.evaluate("() => getComputedStyle(document.body).backgroundColor")
            r, g, bl = [int(x) for x in re.findall(r"\d+", bg)[:3]]
            lum = (0.2126 * r + 0.7152 * g + 0.0722 * bl) / 255
            assert (lum < 0.15) if dark else (lum > 0.8), (scheme, bg)


@ui
def u18_keyboard_use(b):
    with Session(b) as s:
        page = s.page
        page.focus('.row:has-text("Only Base Game") .cell.k-base input')
        page.keyboard.press("Space")
        expect(cell(page, "Only Base Game", "base")).to_have_class(re.compile(r"\bon\b"))
        expect(page.locator("#total")).to_contain_text("1 file")
        page.keyboard.press("Space")
        expect(page.locator("#total")).to_have_text("Nothing selected")
        # dialogs trap Escape and give focus back
        page.click("#quit")
        expect(page.locator("#scrim")).to_be_visible()
        expect(page.locator("#dlg-ok")).to_be_focused()
        page.keyboard.press("Escape")
        expect(page.locator("#scrim")).to_be_hidden()
        assert s.p.api("/api/info")[0] == 200, "Escape must not stop the payload"
        # every control has an accessible name
        unnamed = page.evaluate("""() => Array.prototype.filter.call(document.querySelectorAll('button, input, select'), function (e) {
            if (e.hidden || e.type === 'hidden' || !e.getClientRects().length) return false;
            var l = e.getAttribute('aria-label') || (e.labels && e.labels.length && e.labels[0].textContent.trim()) || e.textContent.trim() || e.getAttribute('title');
            return !l; }).map(function (e) { return e.outerHTML.slice(0, 80); })""")
        assert not unnamed, unnamed


@ui
def u19_empty_library_and_errors_and_rescan(b):
    def setup(env):
        shutil.rmtree(os.path.join(env.root, "user"))
        shutil.rmtree(os.path.join(env.root, "mnt", "ext0"))
        for d in ("app", "patch", "addcont"):                # a console with nothing installed
            os.makedirs(os.path.join(env.root, "user", d))

    with Session(b, setup=setup, allow=("status of 500",)) as s:
        page, env = s.page, s.env
        expect(page.locator("#rows .state")).to_contain_text("No package files found")
        expect(page.locator("#start")).to_be_disabled()
        # a title appears on the console; Rescan finds it
        full = os.path.join(env.root, "user/app/CUSA00555/app.pkg")
        os.makedirs(os.path.dirname(full))
        open(full, "wb").write(make_fixture.pkg("UP0555-CUSA00555_00-NEWGAME000000000", {"TITLE": "Brand New Game"}, 200 * 1024, 5))
        page.click("#rescan")
        expect(page.locator(".row")).to_have_count(1)
        expect(page.locator(".row .n")).to_have_text("Brand New Game")
        page.click("#sel-all")
        expect(page.locator("#total")).to_contain_text("1 file")
        # a failing library request shows the reason and a way to retry
        page.route("**/api/library*", lambda route: route.fulfill(status=500, content_type="application/json",
                                                                  body='{"error":"disk on fire"}'))
        page.click("#rescan")
        expect(page.locator("#rows .state")).to_contain_text("disk on fire")
        page.unroute("**/api/library*")
        page.click("#rows .state .btn")
        expect(page.locator(".row")).to_have_count(1)
        expect(page.locator("#total")).to_contain_text("1 file")       # the selection survived the failed rescan


@ui
def u20_lost_connection_is_reported(b):
    with Session(b, big_mib=300, penv={"PKGBK_FAULT": "slow"}) as s:
        page = s.page
        page.click('.th[data-kind="base"]')
        start(page)
        expect(page.locator(".seg.running")).to_have_count(1, timeout=30000)
        s.p.proc.terminate()                                          # the console goes away
        expect(page.locator("#lost")).to_be_visible(timeout=20000)
        expect(page.locator("#lost")).to_contain_text("Lost contact")
        s.allow = ("ERR_CONNECTION_REFUSED", "Failed to load resource")


@ui
def u21_stop_payload_button(b):
    with Session(b) as s:
        page = s.page
        page.click("#quit")
        page.click("#dlg-ok")
        expect(page.locator(".fatal")).to_contain_text("The payload has stopped")
        s.p.proc.wait(timeout=10)
        assert s.p.proc.returncode == 0


# ------------------------------------------------- direct download, credit line
def select_space_raiders(page):
    """Selects every package of Space Raiders (game, update, two add-ons) and returns the expected files by name."""
    row(page, "Space Raiders").locator(".r-main > .chk").click()
    expect(page.locator("#total")).to_contain_text("4 files")


def space_raiders_files(env):
    return {rt.rel_for(env, e, per_game=False): e for e in env.entries() if e["tid"] == "CUSA00001"}


@ui
def u22_name_and_credit_line_are_visible_on_phone_and_desktop(b):
    for w, h in ((1280, 900), (1024, 768), (390, 844), (320, 640)):
        with Session(b, viewport=(w, h)) as s:
            page = s.page
            name = page.locator("h1.brand .name")
            expect(name).to_have_text("copili by Ailuxy")
            expect(name).to_be_visible()
            nb = name.bounding_box()         # the whole name fits on screen, on one line
            assert nb["x"] >= 0 and nb["x"] + nb["width"] <= w and nb["height"] < 36, (w, nb)
            assert page.inner_text("h1.brand").replace("\n", " ").startswith("copili by Ailuxy"), w
            credit = page.get_by_text("made by Ailuxy -shura-", exact=True)
            expect(credit).to_have_count(1)
            expect(credit).to_be_visible()
            assert page.inner_text("#credit") == "made by Ailuxy -shura-"
            box = credit.bounding_box()      # in the first screen, without scrolling, and not cut off
            assert box["x"] >= 0 and box["x"] + box["width"] <= w and 0 <= box["y"] < 140, (w, box)
            assert page.evaluate("() => document.documentElement.scrollWidth") <= w, "page scrolls sideways at %d" % w
            assert page.title() == "copili by Ailuxy"


@ui
def u23_this_device_option_changes_the_form(b):
    with Session(b) as s:
        page = s.page
        expect(page.locator("#seg button")).to_have_count(4)
        expect(page.locator('#seg button[data-type="dl"]')).to_have_text("This device")
        select_space_raiders(page)
        expect(page.locator("#start")).to_have_text("Start backup")
        expect(page.locator("#opts-wrap")).to_be_visible()
        page.click('#seg button[data-type="dl"]')
        expect(page.locator('#seg button[data-type="dl"]')).to_have_attribute("aria-pressed", "true")
        expect(page.locator("#pane-dl")).to_be_visible()
        expect(page.locator("#pane-dl")).to_contain_text("phone or PC you are using now")
        for sel in ("#pane-usb", "#pane-ftp", "#pane-http", "#test-wrap", "#opts-wrap"):
            expect(page.locator(sel)).to_be_hidden()
        expect(page.locator("#start")).to_have_text("Download to this device")
        expect(page.locator("#start")).to_be_enabled()             # nothing to fill in
        page.click("#sel-none")
        expect(page.locator("#start")).to_be_disabled()            # but something has to be selected
        expect(page.locator("#why")).to_contain_text("Select at least one package")
        select_space_raiders(page)
        # remembered for next time
        page.reload()
        page.wait_for_selector(".row")
        expect(page.locator("#pane-dl")).to_be_visible()
        expect(page.locator("#start")).to_have_text("Download to this device")
        page.click('#seg button[data-type="usb"]')                 # and back to copying
        expect(page.locator("#pane-usb")).to_be_visible()
        expect(page.locator("#opts-wrap")).to_be_visible()
        expect(page.locator("#test-wrap")).to_be_visible()
        expect(page.locator("#start")).to_have_text("Start backup")


@ui
def u24_download_a_file_to_this_device(b):
    with Session(b) as s:
        page, env = s.page, s.env
        page.click('#seg button[data-type="dl"]')
        select_space_raiders(page)
        page.click("#start")
        panel, rows = page.locator("#dl"), page.locator("#dl-list .dl-row")
        expect(panel).to_be_visible()
        expect(rows).to_have_count(4)
        expect(page.locator("#dl-state")).to_have_text("Ready to download")
        expect(page.locator("#dl-pct")).to_have_text("0%")
        expect(page.locator("#dl-all")).to_have_text("Download all")
        want = space_raiders_files(env)
        names = [rows.nth(i).locator(".dl-file").inner_text() for i in range(4)]
        assert sorted(names) == sorted(want), names                  # same names a backup would give
        first = rows.first
        name = first.locator(".dl-file").inner_text()
        href = first.locator("a.dl-get").get_attribute("href")
        assert re.fullmatch(r"/dl/[0-9a-f]{32}/\d+/" + re.escape(name), href), href
        with page.expect_download() as info:                         # the browser's own download of the file
            first.locator("a.dl-get").click()
        d = info.value
        assert d.suggested_filename == name
        with open(d.path(), "rb") as fh:
            assert hashlib.sha256(fh.read()).hexdigest() == want[name]["sha256"]
        expect(first).to_have_class(re.compile(r"\bs-sent\b"))
        expect(first.locator(".dl-st")).to_have_text("Sent")
        expect(first.locator("a.dl-get")).to_have_text("Download again")
        expect(page.locator("#dl-pct")).not_to_have_text("0%")
        expect(page.locator("#dl-state")).to_have_text("Ready for the rest")
        expect(page.locator("#dl-all")).to_have_text("Download the rest")
        assert [f["state"] for f in s.p.api("/api/dl")[1]["files"]].count("sent") == 1
        # closing the panel revokes the links
        page.click("#dl-close")
        expect(panel).to_be_hidden()
        assert s.p.api("/api/dl")[1] == {"active": False}
        assert s.p.raw("GET", href)[0] == 404


@ui
def u25_download_all_goes_one_file_after_the_other(b):
    with Session(b) as s:
        page, env = s.page, s.env
        page.click('#seg button[data-type="dl"]')
        select_space_raiders(page)
        page.click("#start")
        expect(page.locator("#dl-list .dl-row")).to_have_count(4)
        want = space_raiders_files(env)
        got = []
        page.on("download", lambda d: got.append(d))
        page.click("#dl-all")
        deadline = time.time() + 45
        while len(got) < 4 and time.time() < deadline:
            page.wait_for_timeout(100)
        assert len(got) == 4, [d.suggested_filename for d in got]
        seen = {}
        for d in got:
            with open(d.path(), "rb") as fh:
                seen[d.suggested_filename] = hashlib.sha256(fh.read()).hexdigest()
        assert seen == {n: e["sha256"] for n, e in want.items()}
        expect(page.locator("#dl-state")).to_have_text("All files sent")
        expect(page.locator("#dl-pct")).to_have_text("100%")
        expect(page.locator("#dl-all")).to_be_hidden()
        expect(page.locator("#dl-hint")).to_be_hidden()
        expect(page.locator("#dl-close")).to_have_text("Close")
        expect(page.locator("#dl-list .dl-row.s-sent")).to_have_count(4)


@ui
def u26_progress_is_shown_and_stop_cuts_the_transfer_off(b):
    with Session(b, big_mib=96) as s:
        page = s.page
        page.click('#seg button[data-type="dl"]')
        row(page, "Big Game").locator(".r-main > .chk").click()
        page.click("#start")
        expect(page.locator("#dl-list .dl-row")).to_have_count(1)
        href = page.locator("#dl-list a.dl-get").get_attribute("href")
        c, r = rt.open_download(s.p.port, href)       # reads nothing, so the console keeps sending
        try:
            line = page.locator("#dl-list .dl-row").first
            expect(page.locator("#dl-state")).to_have_text("Sending to this device")
            expect(line).to_have_class(re.compile(r"\bs-sending\b"))
            expect(line.locator(".dl-st")).to_contain_text("Sending,")
            expect(page.locator("#dl-line")).to_contain_text("Sent")
            expect(page.locator("#dl-close")).to_have_text("Stop downloads")
            expect(page.locator("#start")).to_be_disabled()
            expect(page.locator("#why")).to_contain_text("in progress")
            # stopping asks first
            page.click("#dl-close")
            expect(page.locator("#scrim")).to_be_visible()
            page.click("#dlg-cancel")
            expect(page.locator("#scrim")).to_be_hidden()
            assert s.p.api("/api/dl")[1]["active"] is True
            page.click("#dl-close")
            page.click("#dlg-ok")
            expect(page.locator("#dl")).to_be_hidden()
            assert s.p.api("/api/dl")[1] == {"active": False}
            expect(page.locator("#start")).to_be_enabled()
            # the transfer really ended: the console hangs up before the end of the file
            total = 0
            try:
                while True:
                    chunk = r.read(1 << 20)
                    if not chunk:
                        break
                    total += len(chunk)
            except rt.http.client.IncompleteRead as err:
                total += len(err.partial)
            assert total < 96 * 1024 * 1024, total
        finally:
            rt.drop_download(c, r)


@ui
def u27_download_session_survives_a_reload_and_follows_other_pages(b):
    with Session(b) as s:
        page = s.page
        page.click('#seg button[data-type="dl"]')
        row(page, "Only Base Game").locator(".r-main > .chk").click()
        page.click("#start")
        expect(page.locator("#dl-list .dl-row")).to_have_count(1)
        href = page.locator("#dl-list a.dl-get").get_attribute("href")
        page.reload()
        page.wait_for_selector(".row")
        expect(page.locator("#dl")).to_be_visible()
        expect(page.locator("#dl-list .dl-row")).to_have_count(1)
        assert page.locator("#dl-list a.dl-get").get_attribute("href") == href
        # another page (say, the phone) sees the same session
        other = s.ctx.new_page()
        other.on("console", s._console)
        s.open(other)
        expect(other.locator("#dl")).to_be_visible()
        assert other.locator("#dl-list a.dl-get").get_attribute("href") == href
        # closing it on one page is noticed by the other
        page.click("#dl-close")
        expect(other.locator("#dl")).to_be_hidden(timeout=10000)
        expect(other.locator("#why")).to_contain_text("no longer valid")
        other.close()


@ui
def u28_download_with_a_pin(b):
    with Session(b, binary=rt.build_pin_binary(), allow=("401",)) as s:
        page, env = s.page, s.env
        page.fill("#dlg-input", "4321")
        page.click("#dlg-ok")
        expect(page.locator(".row")).to_have_count(len(env.titles))
        page.click('#seg button[data-type="dl"]')
        row(page, "Only Base Game").locator(".r-main > .chk").click()
        page.click("#start")
        expect(page.locator("#dl-list .dl-row")).to_have_count(1)
        want = [e for e in env.entries() if e["tid"] == "CUSA00002"][0]
        with page.expect_download() as info:        # a plain link cannot carry the PIN; its token stands in for it
            page.locator("#dl-list a.dl-get").click()
        with open(info.value.path(), "rb") as fh:
            assert hashlib.sha256(fh.read()).hexdigest() == want["sha256"]
        expect(page.locator("#dl-state")).to_have_text("All files sent")
        page.click("#dl-close")
        expect(page.locator("#dl")).to_be_hidden()


@ui
def u29_layout_between_phone_and_wide_desktop(b):
    for w, h in ((800, 900), (1024, 768), (1099, 800)):          # single column with the bar at the bottom
        with Session(b, viewport=(w, h)) as s:
            page = s.page
            page.click("#sel-all")
            assert page.evaluate("() => document.documentElement.scrollWidth") <= w, w
            assert row(page, "Space Raiders").locator(".n").bounding_box()["width"] >= 140, w
            sb = page.locator("#start").bounding_box()
            assert 0 <= sb["y"] and sb["y"] + sb["height"] <= h, (w, sb)
            bar = page.locator(".summary").bounding_box()
            assert bar["x"] <= 1 and bar["x"] + bar["width"] >= w - 1, (w, bar)   # reaches both screen edges
    with Session(b, viewport=(1280, 900)) as s:                  # side by side
        page = s.page
        m, side = page.locator(".matrix").bounding_box(), page.locator(".dest").bounding_box()
        assert side["x"] >= m["x"] + m["width"] - 1 and abs(side["y"] - m["y"]) < 40, (m, side)
        assert row(page, "Space Raiders").locator(".n").bounding_box()["width"] >= 140



# ------------------------------------------------- the console's web server was replaced
@ui
def u30_page_says_when_the_console_replaced_its_web_server(b):
    meets_swap = ("ERR_CONNECTION_REFUSED", "ERR_CONNECTION_RESET")      # a request that arrives during the swap itself
    with Session(b, big_mib=300, penv={"PKGBK_FAULT": "slow", "PKGBK_T_WATCH": "200"}, allow=meets_swap) as s:
        page, env = s.page, s.env
        expect(page.locator("#net-note")).to_be_hidden()              # nothing happened yet: no note
        page.click('.th[data-kind="base"]')
        entries = env.entries(("base",))
        start(page)
        expect(page.locator(".seg.running")).to_have_count(1, timeout=30000)
        os.kill(s.p.proc.pid, signal.SIGUSR1)                         # the console's network trouble
        rt.wait_restarts(s.p, 1)
        # the backup in the open page goes on to the end as if nothing had happened
        assert finish(page) == "Backup finished"
        rt.assert_tree(usb_tree(env), rt.expected_tree(env, entries), "backup through a restart")
        # a page opened later (or reloaded) says what happened
        page.reload()
        page.wait_for_selector(".row")
        note = page.locator("#net-note")
        expect(note).to_be_visible()
        expect(note).to_contain_text("restarted its web server 1 time after the network dropped or changed")
        expect(note).to_contain_text("the server socket failed")
        expect(note).to_contain_text("A copy that was running is not affected")
        # and what the backup did is there for whoever comes back to the page later
        expect(page.locator("#last")).to_contain_text("Last backup finished: %d files copied" % len(entries))
    for w, h in ((1280, 900), (360, 740)):                           # the note fits every screen
        with Session(b, viewport=(w, h), penv={"PKGBK_T_WATCH": "200"}) as s:
            page = s.page
            os.kill(s.p.proc.pid, signal.SIGUSR1)
            rt.wait_restarts(s.p, 1)
            page.reload()
            page.wait_for_selector(".row")
            note = page.locator("#net-note")
            expect(note).to_be_visible()
            assert page.evaluate("() => document.documentElement.scrollWidth") <= w, "page scrolls sideways at %d" % w
            note.scroll_into_view_if_needed()
            box = note.bounding_box()
            assert box["x"] >= 0 and box["x"] + box["width"] <= w, box


# ---------------------------------------------------------------------- run
def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    rt.BINARY = os.path.abspath(args[0])
    flt = args[args.index("-k") + 1] if "-k" in args else None
    assert os.path.exists(rt.BINARY), "build the payload first (make): " + rt.BINARY
    expect.set_options(timeout=15000)
    failed, ran, t_all = [], 0, time.time()
    print("payload: %s\nscratch: %s\n" % (rt.BINARY, rt.SCRATCH))
    with sync_playwright() as pw:
        browser = pw.chromium.launch()
        for fn in TESTS:
            if flt and flt not in fn.__name__:
                continue
            ran += 1
            t0 = time.time()
            try:
                fn(browser)
                print("  PASS  %-58s %5.1fs" % (fn.__name__, time.time() - t0))
            except Exception:  # noqa: BLE001
                failed.append(fn.__name__)
                print("  FAIL  %-58s %5.1fs" % (fn.__name__, time.time() - t0))
                traceback.print_exc()
                print()
        browser.close()
    print("\n%d tests, %d failed, %.0fs" % (ran, len(failed), time.time() - t_all))
    if failed:
        print("FAILED:", ", ".join(failed))
        sys.exit(1)
    rt.drop_scratch()


if __name__ == "__main__":
    main()
