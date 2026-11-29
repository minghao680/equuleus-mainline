#!/usr/bin/env python3
"""Read an isolated MIUI gpspipe with a deadline and only emit NMEA statistics."""
import argparse
from contextlib import ExitStack, suppress
import errno
import fcntl
import json
import math
import os
import select
import signal
import stat
import sys
import time

from nmea_summary import MAX_LINE, Summary


class CaptureError(Exception):
    """An expected setup or I/O error, without raw NMEA in its message."""


class NmeaFramer:
    def __init__(self, summary):
        self.summary = summary
        self.pending = bytearray()
        self.oversize = False

    def feed(self, data):
        parts = data.split(b'\n')
        for i, part in enumerate(parts):
            if not self.oversize:
                # Retain at most a sentence plus the optional CR.
                if len(self.pending) + len(part) > MAX_LINE + 1:
                    self.pending.clear()
                    self.oversize = True
                    self.summary.ignored['oversize'] += 1
                else:
                    self.pending.extend(part)
            if i < len(parts) - 1:
                if not self.oversize:
                    self.summary.feed_line(bytes(self.pending))
                self.pending.clear()
                self.oversize = False

    def finish(self):
        if self.pending:
            # A checksum in a truncated live line is not a complete sentence.
            self.summary.ignored['incomplete'] += 1
        self.pending.clear()


def open_state_dir(path):
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    st = os.fstat(fd)
    if st.st_uid != os.geteuid() or st.st_mode & 0o077:
        os.close(fd)
        raise CaptureError('GPS state directory must be owned by the caller and private (0700)')
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as exc:
        os.close(fd)
        if exc.errno == errno.EWOULDBLOCK:
            raise CaptureError('another capture owns this GPS state directory') from None
        raise
    return fd


def open_fifo(dirfd, name, flags):
    before = os.stat(name, dir_fd=dirfd, follow_symlinks=False)
    if not stat.S_ISFIFO(before.st_mode) or before.st_uid != os.geteuid():
        raise CaptureError(f'{name} must be a FIFO owned by the caller (not a regular file or symlink)')
    fd = os.open(name, flags | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=dirfd)
    after = os.fstat(fd)
    if not stat.S_ISFIFO(after.st_mode) or (after.st_dev, after.st_ino) != (before.st_dev, before.st_ino):
        os.close(fd)
        raise CaptureError(f'{name} was replaced during open')
    return fd


def wait_for_fifo(dirfd, name, flags, deadline, cancelled):
    while not cancelled():
        try:
            return open_fifo(dirfd, name, flags)
        except OSError as exc:
            if exc.errno not in (errno.ENOENT, errno.ENXIO):
                raise
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise CaptureError(f'{name} did not become ready before the deadline') from None
            time.sleep(min(remaining, 0.05))
    raise CaptureError('interrupted before capture started')


def send_line(fd, line, cancelled):
    # Each fixed command is shorter than POSIX PIPE_BUF; a nonblocking write
    # is atomic, either writing the whole line or asking us to try again.
    deadline = time.monotonic() + 1
    while not cancelled():
        try:
            if os.write(fd, line) == len(line):
                return
            raise CaptureError('short control FIFO write')
        except BlockingIOError:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            time.sleep(min(remaining, 0.05))
    raise CaptureError('control command was not sent before timeout or cancellation')


def read_until(fd, feed, deadline, cancelled, progress=None, progress_seconds=0):
    poller = select.poll()
    poller.register(fd, select.POLLIN | select.POLLHUP)
    last_progress = time.monotonic()
    while not cancelled():
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return 'window_elapsed'
        if progress and progress_seconds and time.monotonic() - last_progress >= progress_seconds:
            progress()
            last_progress = time.monotonic()
        for _, event in poller.poll(math.ceil(min(remaining, 0.2) * 1000)):
            if event & (select.POLLERR | select.POLLNVAL):
                raise CaptureError('GPS FIFO read failed')
            try:
                data = os.read(fd, 4096)
            except BlockingIOError:
                continue
            if not data:
                return 'writer_closed'
            feed(data)
    return 'interrupted'


def capture(state_dir, seconds, ready_seconds=10, cancelled=lambda: False, *, request=False,
            progress_seconds=0):
    if not 1 <= seconds <= 900 or not 1 <= ready_seconds <= 30:
        raise CaptureError('capture window must be 1–900 seconds and readiness timeout 1–30 seconds')
    with ExitStack() as close:
        directory = open_state_dir(state_dir)
        close.callback(os.close, directory)
        ready = time.monotonic() + ready_seconds
        fd = wait_for_fifo(directory, 'gpspipe', os.O_RDONLY, ready, cancelled)
        close.callback(os.close, fd)
        ctrl = None
        if request:
            # This requires the daemon to have opened its control FIFO to
            # read. The gpspipe reader is already in place before req_pos.
            ctrl = wait_for_fifo(directory, 'glgpsctrl', os.O_WRONLY, ready, cancelled)
            close.callback(os.close, ctrl)

        summary = Summary('miui')
        framer = NmeaFramer(summary)
        started = stopped = False
        try:
            if ctrl is not None:
                # Also request an upper bound from glgps if this client dies.
                start = f'$pglirm,req_pos,equuleus,period,1000,PeriodicTimeOutSec,{seconds + 2}\r\n'
                send_line(ctrl, start.encode('ascii'), cancelled)
                started = True
            def progress():
                report = summary.report()
                print('progress ' + json.dumps({
                    'gga': report['accepted_nmea'].get('GGA', 0),
                    'fixes': report['satellite_fix_reports'],
                    'gsv_groups': len(report['gsv']),
                    'bands': report['bands_with_reported_tracking'],
                    'agc': report['pglor_agc_floats']['last'] if report['pglor_agc_floats'] else None,
                }, sort_keys=True), file=sys.stderr, flush=True)

            try:
                ended = read_until(fd, framer.feed, time.monotonic() + seconds, cancelled,
                                   progress=progress if progress_seconds else None,
                                   progress_seconds=progress_seconds)
            except (OSError, CaptureError):
                ended = 'read_error'
        finally:
            if started:
                try:
                    send_line(ctrl, b'$pglirm,stop,equuleus\r\n', lambda: False)
                except (OSError, CaptureError):
                    pass
                else:
                    # Keep the reader open briefly; discard residual bytes.
                    stopped = True
                    with suppress(OSError, CaptureError):
                        read_until(fd, lambda _: None, time.monotonic() + 0.25, lambda: False)
        framer.finish()
        result = summary.report()
        result.update(capture_ended=ended, control_start_enqueued=started,
                      control_stop_enqueued=stopped)
        return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--state-dir', required=True,
                        help='the private runtime directory containing the stock gpspipe FIFO')
    parser.add_argument('--seconds', type=int, required=True, help='capture for at most this many seconds')
    parser.add_argument('--ready-seconds', type=int, default=10, help='deadline for FIFO readiness')
    parser.add_argument('--request', action='store_true',
                        help='request one fix session from an already running offline glgps')
    parser.add_argument('--progress-seconds', type=int, default=0,
                        help='print a compact progress line to stderr at this interval')
    args = parser.parse_args()
    interrupted = False

    def stop(*_):
        nonlocal interrupted
        interrupted = True

    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, stop)
    try:
        result = capture(args.state_dir, args.seconds, args.ready_seconds,
                         lambda: interrupted, request=args.request,
                         progress_seconds=args.progress_seconds)
    except CaptureError as exc:
        print(f'GNSS: {exc}', file=sys.stderr)
        return 130 if interrupted else 1
    except OSError as exc:
        print(f'GNSS: FIFO I/O failed ({exc.strerror})', file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True, indent=2))
    if interrupted:
        return 130
    if result['capture_ended'] == 'read_error' or (args.request and not result['control_stop_enqueued']):
        return 1
    return 0 if result['accepted_nmea'] else 1


if __name__ == '__main__':
    sys.exit(main())
