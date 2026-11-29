"""Linux FIFO fixtures only: never run the receiver or the vendor daemons."""
from pathlib import Path
import json
import os
import queue
import tempfile
import threading
import time
import unittest

from capture_nmea import CaptureError, NmeaFramer, capture, open_state_dir
from nmea_summary import MAX_LINE, Summary
from test_nmea_summary import sentence


class CaptureTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.state = Path(tmp.name)
        self.pipe = self.state / 'gpspipe'
        self.ctrl = self.state / 'glgpsctrl'

    def test_partial_nonempty_lines_and_oversize(self):
        summary = Summary('miui')
        framer = NmeaFramer(summary)
        line = sentence('GPGSV,1,1,01,14,40,230,38,8')
        for data in (line[:5], line[5:], b'x' * MAX_LINE, b'xxx', b'\n', line[:-2]):
            framer.feed(data)
        framer.finish()
        self.assertEqual(summary.report()['bands_with_reported_tracking'], ['GPS L5'])
        self.assertEqual(summary.good, {'GSV': 1})
        self.assertEqual(summary.ignored, {'oversize': 1, 'incomplete': 1})

    def test_passive_writer_disconnect(self):
        os.mkfifo(self.pipe, 0o600)

        def writer():
            with self.pipe.open('wb', buffering=0) as data:
                data.write(sentence('QZGSV,1,1,01,193,40,230,38,8'))

        thread = threading.Thread(target=writer, daemon=True)
        thread.start()
        result = capture(self.state, seconds=2)
        thread.join(timeout=2)
        self.assertFalse(thread.is_alive())
        self.assertEqual(result['capture_ended'], 'writer_closed')
        self.assertEqual(result['bands_with_reported_tracking'], ['QZSS L5'])
        self.assertFalse(result['control_start_enqueued'])

    def test_silent_pipe_has_a_deadline(self):
        os.mkfifo(self.pipe, 0o600)
        start = time.monotonic()
        result = capture(self.state, seconds=1)
        self.assertLess(time.monotonic() - start, 3)
        self.assertEqual(result['capture_ended'], 'window_elapsed')
        self.assertFalse(result['accepted_nmea'])

    def test_stale_control_fifo_with_no_reader_times_out(self):
        os.mkfifo(self.pipe, 0o600)
        os.mkfifo(self.ctrl, 0o600)
        start = time.monotonic()
        with self.assertRaisesRegex(CaptureError, 'glgpsctrl did not become ready'):
            capture(self.state, seconds=2, ready_seconds=1, request=True)
        self.assertLess(time.monotonic() - start, 3)

    def test_reject_regular_files_and_symlinks(self):
        self.pipe.write_text('fake data')
        with self.assertRaisesRegex(CaptureError, 'must be a FIFO'):
            capture(self.state, seconds=1)
        self.pipe.unlink()
        os.mkfifo(self.ctrl, 0o600)
        self.pipe.symlink_to(self.ctrl)
        with self.assertRaisesRegex(CaptureError, 'must be a FIFO'):
            capture(self.state, seconds=1)

    def test_reject_shared_directory_and_second_reader(self):
        self.state.chmod(0o755)
        with self.assertRaisesRegex(CaptureError, 'private'):
            capture(self.state, seconds=1)
        self.state.chmod(0o700)
        fd = open_state_dir(self.state)
        try:
            with self.assertRaisesRegex(CaptureError, 'another capture'):
                capture(self.state, seconds=1)
        finally:
            os.close(fd)

    def request_round_trip(self, interrupt):
        os.mkfifo(self.pipe, 0o600)
        os.mkfifo(self.ctrl, 0o600)
        cancelled = threading.Event()
        control = queue.Queue()
        lines = (sentence('GPGSV,1,1,01,14,40,230,38,8') +
                 sentence('GNGGA,030004.00,1111.11111,N,02222.22222,E,1,04,1.8,,,,,'))

        def daemon():
            with self.ctrl.open('rb') as commands:
                control.put(commands.readline())
                with self.pipe.open('wb', buffering=0) as data:
                    data.write(lines[:11])
                    data.write(lines[11:])
                    if interrupt:
                        time.sleep(0.1)
                        cancelled.set()
                    control.put(commands.readline())

        thread = threading.Thread(target=daemon, daemon=True)
        thread.start()
        result = capture(self.state, seconds=1, cancelled=cancelled.is_set, request=True)
        thread.join(timeout=2)
        self.assertFalse(thread.is_alive())
        self.assertEqual(control.get_nowait(),
                         b'$pglirm,req_pos,equuleus,period,1000,PeriodicTimeOutSec,3\r\n')
        self.assertEqual(control.get_nowait(), b'$pglirm,stop,equuleus\r\n')
        self.assertTrue(result['control_start_enqueued'])
        self.assertTrue(result['control_stop_enqueued'])
        self.assertEqual(result['capture_ended'], 'interrupted' if interrupt else 'window_elapsed')
        self.assertEqual(result['satellite_fix_reports'], 1)
        self.assertEqual(result['bands_with_reported_tracking'], ['GPS L5'])
        output = json.dumps(result)
        for sample in ('1111.11111', '02222.22222', '030004.00', '$GNGGA'):
            self.assertNotIn(sample, output)

    def test_one_request_one_stop_without_raw_output(self):
        self.request_round_trip(interrupt=False)

    def test_interrupted_request_still_sends_stop(self):
        self.request_round_trip(interrupt=True)


if __name__ == '__main__':
    unittest.main()
