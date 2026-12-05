#!/usr/bin/env python3
"""serial_pair.py - a virtual null-modem cable: two raw PTYs whose bytes cross over. POSIX only,
Python 3 standard library only.

Prints the two slave paths on one line ("A B") and runs until SIGTERM or SIGINT, or until EOF on
stdin when stdin is a pipe (a terminal or a background job's /dev/null is ignored).
Bytes written to A come out of B and the other way round, so a mogbus server in rtu-device or
ascii-device mode on A talks to a client in the same mode on B (the C suite tests/serial_pair.c reads them
from MOGBUS_TEST_SERIAL_PAIR="A,B").

  ./tools/serial_pair.py                          print "/dev/pts/N /dev/pts/M", bridge them
  ./tools/serial_pair.py --wine-prefix ~/.wine --com 5,6
                                                  also link DIR/dosdevices/com5 and com6 to them,
                                                  so Windows programs under Wine see COM5/COM6;
                                                  the links are removed on exit

Example:
  python3 tools/serial_pair.py > pair.txt & sleep 0.5
  MOGBUS_TEST_SERIAL_PAIR="$(tr ' ' , < pair.txt)" ./mogbus-tests -s tests/serial_pair.c
"""
import argparse
import os
import select
import signal
import stat
import sys
import tty


def main():
    ap = argparse.ArgumentParser(description="bridge two PTYs as a null-modem cable")
    ap.add_argument("--wine-prefix", metavar="DIR", help="Wine prefix to link the COM ports into")
    ap.add_argument("--com", metavar="N,M", help="COM port numbers for A and B (needs --wine-prefix)")
    args = ap.parse_args()
    if bool(args.wine_prefix) != bool(args.com):
        ap.error("--wine-prefix and --com go together")

    # The slave descriptors stay open: a master whose slave nobody holds reads EIO.
    pairs = [os.openpty() for _ in range(2)]
    for _, slave in pairs:
        tty.setraw(slave)
    names = [os.ttyname(slave) for _, slave in pairs]

    links = []
    if args.wine_prefix:
        dosdevices = os.path.join(args.wine_prefix, "dosdevices")
        os.makedirs(dosdevices, exist_ok=True)
        for num, name in zip(args.com.split(","), names):
            link = os.path.join(dosdevices, "com%d" % int(num))
            if os.path.islink(link):
                os.unlink(link)
            os.symlink(name, link)
            links.append(link)

    def stop(*_):
        raise SystemExit(0)
    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)

    print(names[0], names[1], flush=True)
    a, b = pairs[0][0], pairs[1][0]
    other = {a: b, b: a}
    watch = [a, b]
    stdin = sys.stdin.fileno()
    if stat.S_ISFIFO(os.fstat(stdin).st_mode):
        watch.append(stdin)
    try:
        while True:
            ready, _, _ = select.select(watch, [], [])
            for fd in ready:
                if fd == stdin:
                    if not os.read(fd, 4096):
                        return
                    continue
                try:
                    data = os.read(fd, 4096)
                except OSError:
                    continue
                while data:
                    data = data[os.write(other[fd], data):]
    finally:
        for link in links:
            if os.path.islink(link):
                os.unlink(link)


if __name__ == "__main__":
    main()
