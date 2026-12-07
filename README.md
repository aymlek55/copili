# copili by Ailuxy

copili is a payload for a jailbroken PS4 that backs up your installed FPKGs (the base game, the update, the DLC and add-ons) as `.pkg` files: to a USB drive, to an FTP server or an HTTP server, or straight to the phone or PC you are browsing with. You drive it from a web page that the console serves.

![The game list with a selection](docs/ui-library.png)

> **Read [Status](#status) first.** The first version, which backs up to USB, FTP and HTTP, was run on a real console by its owner, who reported that it works. The download-to-this-device option was added after that and has only been tested on a PC against a simulated console.

## What it does

- Lists every installed title that still has its `.pkg` files on the console: the game (`app.pkg`), the update (`patch.pkg`), and DLC and add-ons, on internal and extended storage.
- You choose the scope: **game only, update only, DLC only, or everything at once**. Pick a whole title, a whole column (all games, all updates, all DLC), or single packages.
- Saves to a **USB drive** (`usb0` to `usb7`), an **FTP server** or an **HTTP server**.
- Or sends the selection **directly to the phone or PC that has the page open** (*This device*): the console serves each `.pkg` and your browser saves it, with no USB drive or server needed.
- Every backup is the original package copied byte for byte. Nothing is decrypted, converted or rebuilt, so base game, update and DLC all stay `.pkg` files.
- Safe by default: each file is written as `name.pkg.part` and renamed when it is complete. USB copies are read back and checked (CRC32). FTP and HTTP uploads are checked by file size on the server. Files already at the destination with the same size are skipped, so you can run a backup again to finish one that was cancelled. (Downloads to your device are not checked: see [Download to your phone or PC](#download-to-your-phone-or-pc).) Untick **Check every copy after saving** for a faster USB backup if you trust the drive — see [Backup speed](#backup-speed).

It can only back up what is on the disk. A title installed from a disc or from a store has no `.pkg` file on the console; the page counts those and says so, rather than listing them.

## Quick start

`dist/copili.elf` is a ready-made build with the default options (its SHA-256 is in `dist/copili.elf.sha256`). Send it to a jailbroken console that has an ELF loader waiting on port 9021:

```sh
python3 tools/send.py 192.168.1.20 dist/copili.elf
```

The console shows a notification with the address. Open `http://<console-ip>:8088` in a browser on the same network. The SDK that the payload is built with only supports some firmware versions: see "Working firmwares" in the [SDK's README](https://github.com/ps4-payload-dev/sdk#working-firmwares).

### Build it yourself

You need this for options such as a PIN. On Linux, WSL or macOS, with clang 18 and lld 18:

```sh
sudo apt-get install bash clang-18 lld-18 make git     # Debian, Ubuntu; other systems: see the SDK's README
tools/build-ps4.sh                                     # builds copili.elf (builds the SDK into .sdk first if you have none)
tools/build-ps4.sh PIN=4821                            # the same, with an option
```

If the [PS4 payload SDK](https://github.com/ps4-payload-dev/sdk) is already installed (its release zip unpacks to `/opt/ps4-payload-sdk`):

```sh
export PS4_PAYLOAD_SDK=/opt/ps4-payload-sdk
make -f Makefile.ps4                                   # builds copili.elf
make -f Makefile.ps4 test PS4_HOST=192.168.1.20        # builds it and sends it to the console
```

No build tools? The workflow in `.github/workflows/build.yml` builds `copili.elf` on GitHub (upload the folder to a repository, open the Actions tab, download the `copili-elf` artifact). It has not been run yet.

### Build options

Put these on the `make` command line, for example `make -f Makefile.ps4 PIN=4821 PORT=9000`.

| Option | Effect |
| --- | --- |
| `PIN=4821` | The page asks for this PIN before it shows, copies or sends anything (4 to 32 letters or digits). Without it, anyone on your network can use the page. |
| `PORT=8088` | Port of the web page. |
| `NOTIFY=0` | No on-screen notification. |
| `STATVFS=1` | Check free space before copying and show drive sizes (uses `statvfs()` from the console's C library). |
| `FATCHECK=1` | Warn about FAT32 drives (4 GiB file limit) up front instead of when the first big file fails (uses `statfs()` from the SDK's C library). |

`STATVFS` and `FATCHECK` are off by default because neither has run on a console yet. Without them a full drive still stops the copy cleanly.

To send a file by hand instead: `python3 tools/send.py <console-ip> copili.elf`.

## Using the page

1. **Pick what to back up.** Tick a title to take everything it has. The `Game`, `Update` and `DLC` column buttons select that kind for every title shown, and a cell selects one kind of one title. The arrow opens a title to tick single packages. The search box filters by name or title ID, and `Select everything` only affects what is shown.
2. **Pick where to save it.**
   - *USB drive*: choose the drive and a folder name. If the drive is not listed, plug it in and press `Refresh drives`. Use exFAT: FAT32 cannot hold a file over 4 GiB, and many games are bigger.
   - *FTP server*: IP address, port, user and password, and a folder. Plain FTP in passive mode. Use the server's IP address, not a name.
   - *HTTP server*: a URL such as `http://192.168.1.50:8080/upload`, `PUT` or `POST`, and optional user and password. Plain `http://` only, again with an IP address.
   - `Test connection` logs in and writes and removes a tiny file, so you find a wrong password before you start a long copy.
   - *This device*: nothing to fill in. The files go to the phone or PC you are using now, see [Download to your phone or PC](#download-to-your-phone-or-pc).
3. **Press `Start backup`** (for *This device* the button reads `Download to this device`). The progress bar has one colour per kind (game, update, DLC). The backup runs on the console, so you can close the page and come back; it picks the running job up again. `Cancel backup` stops it and removes the unfinished file.

![A backup in progress](docs/ui-running.png)

The page also works on a phone:

<img src="docs/ui-phone.png" alt="The page on a phone" width="260">

### What ends up at the destination

```
PS4_PKG_BACKUP/
  Starlight_Drifters_CUSA10001/
    UP0001-CUSA10001_00-GAME000000000000.pkg                  game
    UP0001-CUSA10001_00-GAME000000000000-update-v01.07.pkg    update
    UP0001-CUSA10001_00-SEASON0000000000.pkg                  DLC
    UP0001-CUSA10001_00-LIVERY0000000000.pkg                  DLC
```

- `PS4_PKG_BACKUP` is only the default name of the top folder: type another one on the page if you like. It was not renamed with the payload, so backups made by earlier versions are still found, and their files skipped.
- Names come from the content ID inside each package. Runs of characters other than letters, digits, `.`, `+` and `-` become `_`. If two files would get the same name, the second gets `_2`.
- The folder is `<game name>_<title ID>` (the name is cut at 63 characters). Untick *Put each game in its own folder* to get all files in one folder.
- The files are identical to the originals. To check one: `sha256sum` the backup and the file on the console.

## Backup speed

Two things change how fast a backup to a USB drive goes:

- **"Check every copy after saving."** It is ticked by default (see [What ends up at the destination](#what-ends-up-at-the-destination)). For a USB drive, checking means reading the whole file back after writing it, so the drive does roughly twice the work per file. Untick it for a faster backup if you trust the drive. FTP and HTTP destinations only compare a file size either way, so this box does not change their speed.
- **Reading and writing used to happen one piece at a time:** read a piece from the console's disk, then write that piece to the destination, then read the next piece — never both at once. Version 1.2.0 overlaps them, so the next piece is read from the console's disk while the previous one is still being written out. When the two sides are evenly matched this roughly doubles the backup's speed; the slower side still sets the floor, and a lot of small files (many DLC and update packages instead of one big game) spend more time on the console disk seeking between files, which this change cannot do anything about.

**What this has been checked against:** a PC test (`tools/overlap_bench.py`) stands in for the console's disk and the USB drive with artificial, dialled-in speeds, and times the same backup with the old one-piece-at-a-time code and the new overlapped code. At two simulated drives both doing 60 MB/s, the old code managed about 27 MB/s and the new code about 51 MB/s; with the drives uneven (120 MB/s read, 60 MB/s write) the old code managed about 34 MB/s and the new code stayed near 51 MB/s, bounded by the slower side. **This is this machine simulating two drives, not a real PS4 Pro or a real USB SSD.** It shows the mechanism works and roughly by how much, not what your own hardware will do — which of the console's disk or your USB drive is the slower side, and so how much of this you will actually see, is not known.

## Download to your phone or PC

Choose **This device** under *Save to*, select what you want and press **Download to this device**. The console does not copy anything at that point: it prepares one download link per selected package and the page lists them. The browser does the downloading and saving.

![Downloading to this device](docs/ui-download.png)

- Press **Download** next to a file to save it, or **Download all** to get the files one after another. The browser saves them, usually in its Downloads folder. It may ask for permission to download several files: choose Allow.
- **Download all** starts the next file when the console reports the last one as sent, so one file is on its way at a time. Pressing **Download** on single files meanwhile works too; the console serves up to four transfers at once and turns a fifth away with "Too many downloads at once".
- Each row shows *Ready*, *Sending, 40%*, *Sent* or *Stopped at 40%*, and the bar at the top adds them up with a speed and a time left. The page asks the console for these numbers every second.
- If a transfer breaks off (Wi-Fi dropped, tab closed), the row says *Stopped*. The browser's own download list can usually **Resume** it, because the console supports HTTP range requests. Otherwise press **Try again**, which starts that file over.
- The files have the same names as the files of a USB backup (`UP0001-CUSA10001_00-GAME000000000000.pkg`, `...-update-v01.07.pkg`), all in one flat folder on your device.
- The files are sent unchanged and are **not checked** afterwards. *Sent* means the console has handed over every byte. The page cannot see whether your browser saved the file or whether the device had room, so compare the size in your Downloads folder, or compare `sha256sum` with the original.
- Keep the page open until the files are done: "Download all" is driven by the page. If you close the page, a transfer that is already running carries on, but the next file is not started. You can reload the page, or open it on another device, and it shows the same list again.
- Press **Stop downloads** (it reads **Close** when nothing is running) when you are finished. The links stop working then. They also stop when you press `Stop payload`, or when 12 hours pass with no transfer. At most 256 files per download.
- A backup to USB, FTP or HTTP can run at the same time as a download, but they share the console's network connection. If the console is on Wi-Fi, a network cable is usually faster.

## HTTP destination

The payload uploads each file with one `PUT` (or `POST` with `X-File-Name` and `X-File-Size` headers), tries `MKCOL` for each folder, checks the result with `HEAD`, and sends `DELETE` for a file that failed. Any server that accepts that works: WebDAV, nginx with `dav_methods PUT`, or the small receiver in this project:

```sh
python3 tools/receiver.py --dir ~/ps4-backups --port 8080
python3 tools/receiver.py --dir D:\ps4-backups --user ps4 --password secret
```

It prints the URL to type into the page and writes each upload to a temporary file that is renamed when the upload is complete. HTTP has no rename, so with other servers a cancelled upload can leave a partial file unless the server discards incomplete requests. Raise the server's upload size limit (for nginx: `client_max_body_size 0;`), because packages are large.

## FTP destination

Passive mode only; the data connection goes to the address you typed, not the one the server announces, which keeps servers behind NAT or in a container working. Each file is uploaded as `name.pkg.part` and renamed when the server confirms it. If the connection drops during a file, that file is reported as failed and its partial upload is removed; the payload reconnects for the next file. If the server stays unreachable or refuses the login, the backup stops.

## If the console's network drops

A copy to a USB drive does not use the network, so it carries on when the console loses Wi-Fi or the cable is pulled. The part that can fail is the page: the web server inside the payload has to be reachable again when you come back. Version 1.1.1 looks after that by itself, without touching a running copy or download:

- Every two seconds it looks at the console's own network address. Every few looks it also connects to its own web server, to see that it still answers.
- When the address comes back, when it changes, or when the server stops answering (two rounds of checks in a row), it opens a fresh web server socket on the same port. It does this at most once every 3 seconds. Connections that are already open, copies and downloads are not touched.
- Each time it shows a notification with the address to open, for example *the network came back. Open http://192.168.1.50:8088*. The same news is shown at most once every 30 seconds, but a new address is always shown.
- The page counts these restarts in a note at the bottom ("The console restarted its web server 1 time ..."), and `/api/info` has them as `restarts` and `restart_why`.

To use it: start the copy to USB, close the page, disconnect the console from the network and come back later. Open the address from the notification (or the one you used before). The page shows the copy's progress, or "Last backup finished: ..." with its result, and the files are on the drive either way.

What it cannot do:

- Keep anything running if the payload itself ends. Turning the console off ends the copy with it, and so may rest mode (what your setup does was not tested). Files that were finished stay on the drive, and starting again skips them. For a long copy, give *Settings > Power Save Settings > Set Time Until PS4 Turns Off* a long time, or *Do not turn off*, so the console does not decide for you.
- Bring the page back at an address the router changed without telling the console. When the console's address changes, the notification shows the new one. If you miss it, look at the router's list of devices.

## Security

- Anyone who can reach port 8088 can open the page, start a backup to a destination of their choice, and **download your game packages** to their own device. Run it on a network you trust, and build with `PIN=` if others share it. Press `Stop payload` at the bottom of the page when you are done.
- The payload reads only the package folders named above and writes only to the destination you choose (on USB, only inside the drive and folder you picked). It cannot browse the file system or send any file but the packages you selected: a download link names one of them by number, and the console looks the path up itself. Requests that start or stop anything must carry a custom header, and the `Host` must be a plain IP address, so a web page open in your browser cannot start a backup or a download on your behalf.
- Download links cannot carry the PIN (a browser sends a plain link without it), so each link has a random 128-bit token instead. Only the page shows the links, and only after the PIN was entered. Whoever gets hold of one link can fetch every file of that download (the token is shared by the whole selection) until you press **Stop downloads** or `Stop payload`, or 12 hours pass with no transfer. Pressing **Stop downloads** when you are finished closes the links.
- FTP and HTTP passwords travel in plain text on your network, because the transfers are plain FTP and HTTP. The page remembers the destination settings in your browser, but never the passwords. The PIN is kept only until the tab is closed.

## Status

**Run on a real console.** The first version of the payload, which backs up to USB, FTP and HTTP, was run on a console by its owner, who reported that it works. That run was not observed during development, so which firmware, which destinations and how big a library were involved is not known. The same owner then reported that after the console lost its network the copy to USB went on, but the page stopped answering and did not come back. The repair above was written for that report; the cause on the console was not confirmed (see below).

**Tested on a PC, with the same C code and the same web page** (`tests/`):

- 53 end-to-end tests against a simulated console file tree, a mock FTP server and an HTTP receiver: scanning; game-only, update-only, DLC-only and everything copies to USB; full backups over FTP and over HTTP (PUT, POST, Basic auth, WebDAV-style folders); a byte-for-byte comparison of every copied file; cancel; skipping files that are already there; a corrupted copy being caught; servers that refuse a file, drop the connection or disappear; free-space and unplugged-drive checks; PIN and request-validation checks. For the download feature: every selected kind comes back byte for byte; resume with `Range` and `If-Range`, including offsets beyond 4 GiB; progress that follows the byte ranges (also when a browser fetches one file in several parallel pieces); the cap on simultaneous transfers; the token and the PIN; starting a backup and a download together; refusing to stop the payload mid-download. For the network repair: the web server's socket is broken while a backup runs and the page answers again with the copy unharmed; the server is replaced when its own checks keep failing but not when one check fails or when connecting to itself never worked; the network address is lost, comes back or changes (with the notification text); short blips are ignored. The network events are simulated on the PC by test switches in the PC build only (a file that holds the console's address, signals that break the socket or make the checks fail). They pass on a normal build, on a build with AddressSanitizer and UBSan, and on a build with ThreadSanitizer, with no findings.
- 30 browser tests of the page in Chromium, including a phone-sized window, dark mode, keyboard use, a lost connection, and the note about restarted web servers (also on a phone-sized window). For downloads: the *This device* switch, the file list, real browser downloads checked byte for byte, "Download all" one file at a time, a transfer that breaks off, reloading the page mid-download, and a PIN. Same two builds.
- **The console build.** `copili.elf` compiles and links without warnings against the real PS4 payload SDK (built from source: `ps4-payload-dev/sdk` commit 573b4a0 of 2026-09-19, clang 18), with every option combination. It has the same structure as the SDK's own `hello_world` sample (a position-independent ELF that needs the same three system libraries), and each symbol it imports is exported by those libraries. The notification is the same call, with the same data layout, as in the SDK's sample.
- The mock FTP server was cross-checked with Python's `ftplib` and `curl`.

**Not tested, so expect to adjust something:**

- **The network repair has never run on a console.** The problem reported from a real console (the page gone while the copy goes on) could not be reproduced here, so the repair guards against the causes that fit it (the web server's socket becoming useless, the address changing or coming back) instead of a confirmed one. The PC tests break the socket and fake the address on purpose, which is not the same as the console's real network stack going away and coming back. If the page still does not come back, the notification and the restart note say what the payload saw: *the network came back*, *the console's address changed*, *the server socket failed (...)*, *the web page had stopped answering*, or none of these.
- **Download to this device has never run on a console.** The earlier version works there; this part is new, and it adds a random-number source for the link token (the SDK's `arc4random_buf`, which reads the kernel's generator), several simultaneous connections, and sends that run for a long time.
- Only Chromium was tried. Safari, Firefox and the browsers on Android and iOS may handle several downloads, a download that is started by a script, or a resumed download differently (see Troubleshooting).
- Download speed has only been reported for Wi-Fi, by the owner: about 3 MB/s over 2.4 GHz and about 25 MB/s over 5 GHz. A network cable was not tried, so the payload's own limit is unknown. It sends in 256 KiB pieces with the system's default socket buffers and has not been tuned; if a cable tops out well below what the console's disk can read, that is the place to look.
- **Backup-to-USB speed has never been measured on a console**, at any version. One owner reported that an early version's USB backup "works", with no numbers. Version 1.2.0's overlap fix (see [Backup speed](#backup-speed)) is checked only against a PC standing in for the console's disk and the USB drive at speeds this test dials in by hand.
- The folders (`/user/app`, `/user/patch`, `/user/addcont`, `/mnt/ext0`, `/mnt/usb0`) and the package header fields it reads come from community documentation. If your firmware keeps packages elsewhere, the page will say the library is empty or unreadable; `src/scan.c` is the only place to change.
- The FTP and HTTP clients were only run against the mock servers in `tests/` and `tools/receiver.py`, not against vsftpd, FileZilla Server, nginx or a NAS.
- The SDK's start-up code needs kernel offsets that exist only for some firmware versions (see its "Working firmwares" list).

## Troubleshooting

- **No notification and the page never opens**: the SDK's start-up code stopped before the payload began, usually because the firmware is not supported or the loader is not the right kind. Check the SDK's "Working firmwares" list.
- **"Cannot read /user/app"**: the payload is not running with full file system access. It needs a jailbroken console and an ELF loader that gives that.
- **Nothing opens at the address**: the console and your device must be on the same network. If the notification says the port is in use, the payload is already running: open the address it shows.
- **The page stopped answering after the console lost its network**: wait ten seconds, then open the address from the latest notification on the console (the address can change when the network comes back). The page's note at the bottom says if the payload replaced its web server. If nothing opens at all, the payload is probably gone (console turned off, in rest mode, or restarted): send it again; the files that were finished are skipped.
- **A game is missing from the list**: it has no `.pkg` file on the console (see above).
- **A USB drive is missing**: plug it in, wait a few seconds, press `Refresh drives`. Only mounted drives are listed.
- **"formatted as FAT32" or "File too large" on USB**: the drive is FAT32, which cannot hold a file of 4 GB or more. Reformat it as exFAT, or back up to FTP or HTTP.
- **Test connection fails for FTP**: use the server's IP address, check the user and password, and make sure passive mode is on and the server's passive port range is open.
- **HTTP upload rejected (413)**: raise the server's body size limit.
- **A backup stops with "no space"**: the destination is full. Files that were finished stay; run it again after freeing space and finished files are skipped.
- **Nothing is saved when I press Download** (or "Waiting for your browser…" stays on screen): the browser may have blocked the download or be waiting for you. Look for a prompt or a message in the address bar, choose Allow (or Download, in Safari on an iPhone or iPad), then press Download on that file. Browsers that block downloads which a page starts by itself still allow the Download button next to a file, because you press it.
- **"Too many downloads at once"**: the console serves four transfers at a time. Wait for one to finish, then press Download again. If you use a download manager that opens many connections per file, lower its connection count.
- **A download stops halfway**: the link only works while the payload runs and *Stop downloads* has not been pressed. If the page still shows the list, press **Try again** or use your browser's **Resume**. If the list is gone, prepare the files again; files that finished are on your device already.
- **"This download link is no longer valid"**: the downloads were closed (on this or another device), the payload was restarted, or 12 hours passed without a transfer. Go back to the page and press `Download to this device` again.
- **"This file changed on the console"**: the package was replaced or an update was installed after the list was made. Prepare the files again.
- **The download is slower than a copy to USB**: it goes over your network, so the link decides the speed. On the owner's console the same download ran at about 3 MB/s over 2.4 GHz Wi-Fi and about 25 MB/s over 5 GHz Wi-Fi. Use the 5 GHz network on both the console and your device, stay close to the router, or put a network cable on the console.
- **Not enough room on the phone or PC**: the browser stops with an error or saves part of the file. Free space first; a single game can be tens of gigabytes. The page does not know how much room your device has.

## Project layout

```
Makefile.ps4          console build (needs the SDK)
Makefile              PC build, used by the tests
dist/                 copili.elf, built with the default options, and its SHA-256
src/                  the payload in C
  scan.c              finds the packages            httpd.c   web server and API
  job.c               copy engine, progress         sink_fs.c / sink_ftp.c / sink_http.c   destinations
  dl.c                direct download to the browser (links, ranges, progress)
  pkgfile.c, sfo.c    reads package headers         web_index.c   the page, embedded (generated)
web/index.html        the web page (one file, no external resources)
tools/
  embed.py            web/index.html -> src/web_index.c (run after editing the page)
  build-ps4.sh        builds the SDK from source if needed, then copili.elf
  send.py             sends an ELF to the console's loader
  receiver.py         HTTP upload receiver for the PC or a NAS
  screenshots.py      regenerates docs/
  overlap_bench.py    PC-only: measures the backup copy pipeline against a simulated drive speed
tests/                run_tests.py (end to end), ui_test.py (browser), mock FTP server, fixture builder
```

Run the tests on a PC:

```sh
make && make test                                  # end-to-end (53 tests), needs Python 3
pip install playwright && playwright install chromium
python3 tests/ui_test.py build/copili-host      # browser tests (30 tests)
make asan && python3 tests/run_tests.py build/copili-asan
make tsan && python3 tests/run_tests.py build/copili-tsan      # threads
```

After editing `web/index.html`, run `make web` (or `python3 tools/embed.py web/index.html src/web_index.c`) and rebuild. `python3 tools/screenshots.py build/copili-host` redraws the pictures in `docs/`.

The backups are for games you own. The payload only copies files that are already on your console.

## License

[MIT](LICENSE).

made by Ailuxy -shura-
