#!/usr/bin/env python3
"""PC-only benchmark for the USB-backup copy pipeline.

This measures the effect of two things, against a *simulated* source and
destination speed, entirely on this machine:

  1. Overlapping the read from the console disk with the write to the USB
     drive, instead of doing them strictly one at a time.
  2. "Check every copy after saving" (verify), which reads the whole file
     back from the destination after writing it.

It is a simulation, not a measurement of a real PS4 or a real USB drive --
PKGBK_BENCH_READ_BPS / PKGBK_BENCH_WRITE_BPS insert an artificial delay after
each simulated read/write so the two host builds can be compared under
identical, repeatable conditions. The point is to show the mechanism works
and by roughly how much, not to predict your hardware's exact numbers.

    python3 tools/overlap_bench.py build/copili-host \\
        --serial-binary /path/to/a/build/with/the/old/serial/loop

Both binaries must already exist (built with `make`). Without --serial-binary
only the new binary's verify-on vs verify-off comparison runs.
"""
import argparse
import os
import shutil
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(PROJECT, "tests"))
sys.path.insert(0, HERE)
import make_fixture  # noqa: E402
import run_tests as rt  # noqa: E402


def one_run(binary, root, entries, *, read_bps, write_bps, verify, tag):
    env = {}
    if read_bps:
        env["PKGBK_BENCH_READ_BPS"] = str(int(read_bps))
    if write_bps:
        env["PKGBK_BENCH_WRITE_BPS"] = str(int(write_bps))
    p = rt.Payload(root, env=env, binary=binary)
    try:
        lib = p.library()
        keys = rt.keys_for(lib, entries)
        t0 = time.time()
        st = rt.run_job(p, rt.usb_dest(usb="/mnt/usb0", folder="BENCH_" + tag), keys, verify=verify)
        dt = time.time() - t0
        if st["state"] != "done":
            raise RuntimeError("job did not finish cleanly: %r" % st)
    finally:
        p.stop()
    return dt


def fmt(size_mib, dt):
    mbps = size_mib / dt if dt > 0 else float("inf")
    return "%6.2fs  (%7.1f MB/s effective)" % (dt, mbps)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("binary", help="the current (pipelined) host binary, e.g. build/copili-host")
    ap.add_argument("--serial-binary", help="optional: a binary built from the old one-chunk-at-a-time loop")
    ap.add_argument("--size-mib", type=int, default=256)
    args = ap.parse_args()

    scratch = os.path.join(rt.SCRATCH, "overlap-bench")
    root = os.path.join(scratch, "root")
    shutil.rmtree(scratch, ignore_errors=True)
    os.makedirs(root)
    m = make_fixture.build(root, big_mib=args.size_mib)
    entries = [e for e in m["files"] if e.get("tid") == "CUSA00006"]
    assert len(entries) == 1, "expected exactly the one big fixture file"
    size_mib = args.size_mib

    print("Simulated file: %d MiB. Every number below is this machine simulating the\n"
          "named drive speeds -- not a real console or a real USB drive.\n" % size_mib)

    scenarios = [
        ("equal, 60/60 MB/s",       60e6, 60e6),
        ("uneven, 120 read / 60 write MB/s", 120e6, 60e6),
    ]

    for label, rbps, wbps in scenarios:
        print("--- %s ---" % label)
        dt_new_noverify = one_run(args.binary, root, entries, read_bps=rbps, write_bps=wbps,
                                   verify=False, tag="new_nv_%d" % int(rbps))
        print("  new pipeline, verify off: %s" % fmt(size_mib, dt_new_noverify))

        dt_new_verify = one_run(args.binary, root, entries, read_bps=rbps, write_bps=wbps,
                                 verify=True, tag="new_v_%d" % int(rbps))
        print("  new pipeline, verify on:  %s" % fmt(size_mib, dt_new_verify))

        if args.serial_binary:
            dt_old_noverify = one_run(args.serial_binary, root, entries, read_bps=rbps, write_bps=wbps,
                                       verify=False, tag="old_nv_%d" % int(rbps))
            print("  old serial loop, verify off: %s" % fmt(size_mib, dt_old_noverify))
            dt_old_verify = one_run(args.serial_binary, root, entries, read_bps=rbps, write_bps=wbps,
                                     verify=True, tag="old_v_%d" % int(rbps))
            print("  old serial loop, verify on:  %s" % fmt(size_mib, dt_old_verify))
        print()


if __name__ == "__main__":
    main()
