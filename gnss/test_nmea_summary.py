"""Synthetic input only. No receiver, device node, or true coordinates."""
import io
import json
import unittest

from nmea_summary import MAX_LINE, Summary, consume


def sentence(body):
    data = body.encode('ascii')
    checksum = 0
    for octet in data:
        checksum ^= octet
    return b'$' + data + f'*{checksum:02X}\r\n'.encode('ascii')


class NmeaSummaryTest(unittest.TestCase):
    def test_miui_vendor_numbering(self):
        s = Summary('miui')
        cases = (
            ('GPGSV,1,1,01,14,40,230,38,8', 'GPS', 'L5', 8),      # GPS L5
            ('GPGSV,1,1,01,14,40,230,38,1', 'GPS', 'L1', 1),      # GPS L1
            ('GAGSV,1,1,01,03,40,230,38,1', 'Galileo', 'E5a', 1),
            ('GAGSV,1,1,01,03,40,230,38,7', 'Galileo', 'E1', 7),
            ('GAGSV,1,1,01,03,40,230,38,2', 'Galileo', 'E5b', 2),
            ('QZGSV,1,1,01,193,40,230,38,8', 'QZSS', 'L5', 8),
            ('GLGSV,1,1,01,65,40,230,38,1', 'GLONASS', 'L1', 1),
            # BeiDou 8 is the vendor's third carrier slot, but no band is proven.
            ('BDGSV,1,1,01,08,40,230,38,8', 'BeiDou', None, 8),
            ('BDGSV,1,1,01,08,40,230,38,1', 'BeiDou', 'B1', 1),
            # GLONASS 0 means "all signals", never a specific band.
            ('GLGSV,1,1,01,65,40,230,38,0', 'GLONASS', None, 0),
            # MIUI's IM talker (NavIC) has no band mapping and stays raw.
            ('IMGSV,1,1,01,03,40,230,38,0', 'NavIC', None, 0),
        )
        for body, system, band, sig in cases:
            with self.subTest(body=body):
                single = Summary('miui')
                single.feed_line(sentence(body))
                entry = single.report()['gsv'][0]
                self.assertEqual((entry['system'], entry['band'], entry['gsv_signal_id']),
                                 (system, band, sig))

    def test_miui_missing_trailing_id_is_single_band_default(self):
        s = Summary('miui')
        s.feed_line(sentence('GPGSV,1,1,01,14,40,230,38'))
        s.feed_line(sentence('GAGSV,1,1,01,03,40,230,38'))
        got = s.report()
        self.assertEqual(got['bands_with_reported_tracking'], ['GPS L1', 'Galileo E1'])
        self.assertEqual(got['bands_inferred_from_missing_id'], 2)
        self.assertNotIn('GPS L5', got['bands_with_reported_tracking'])

    def test_miui_tracking_needs_signal(self):
        s = Summary('miui')
        # An L5 signal slot with an empty C/N0 is not tracking evidence.
        s.feed_line(sentence('GPGSV,1,1,01,14,40,230,,8'))
        self.assertEqual(s.report()['bands_with_reported_tracking'], [])

    def test_fix_status_never_contains_position_fields(self):
        readings = iter((100.0, 102.25))
        s = Summary(clock=lambda: next(readings))
        s.feed_line(sentence('GPGGA,030004.00,1111.11111,N,02222.22222,E,0,00,9.9,,,,,,'))
        s.feed_line(sentence('GPGGA,030004.00,1111.11111,N,02222.22222,E,6,04,9.9,,,,,,'))
        s.feed_line(sentence('GNRMC,030004.00,A,1111.11111,N,02222.22222,E,,,,,,S'))
        self.assertEqual(s.report()['satellite_fix_reports'], 0)
        s.feed_line(sentence('GNGNS,030004.00,1111.11111,N,02222.22222,E,AN,04,1.8,,,,,'))
        got = s.report()
        self.assertEqual(got['satellite_fix_reports'], 1)
        self.assertEqual(got['first_fix_report_after_seconds'], 2.25)
        self.assertEqual(got['peak_satellites_in_fix_report'], 4)
        result = json.dumps(got)
        for data in ('030004.00', '1111.11111', '02222.22222', '$GNGNS'):
            self.assertNotIn(data, result)

    def test_standard_explicit_bands(self):
        s = Summary('nmea-4.11')
        for talker, sv, sig in (('GP', '14', '1'), ('GP', '14', '7'),
                                ('GA', '03', '7'), ('GA', '03', '1'),
                                ('GL', '65', '1'), ('GB', '08', '1'),
                                ('GQ', '193', '1'), ('GQ', '193', '8')):
            s.feed_line(sentence(f'{talker}GSV,1,1,01,{sv},40,230,38,{sig}'))
        got = s.report()
        self.assertEqual(set(got['bands_with_reported_tracking']), {
            'GPS L1', 'GPS L5', 'Galileo E1', 'Galileo E5a', 'GLONASS L1',
            'BeiDou B1', 'QZSS L1', 'QZSS L5',
        })
        self.assertEqual(got['satellite_fix_reports'], 0)
        self.assertEqual(got['band_used_in_solution'], 'not established by GSV')

    def test_default_keeps_raw_sigid_and_legacy_never_guesses_bands(self):
        s = Summary()
        s.feed_line(sentence('GPGSV,1,1,01,18,61,270,40,07'))
        self.assertEqual(s.report()['gsv'][0]['gsv_signal_id'], 7)
        self.assertEqual(s.report()['bands_with_reported_tracking'], [])
        s = Summary('nmea-4.11')
        s.feed_line(sentence('GPGSV,1,1,01,18,61,270,40'))
        s.feed_line(sentence('GNGSV,1,1,01,18,61,270,40,7'))
        s.feed_line(sentence('GPGSV,1,1,01,193,61,270,40,7'))
        s.feed_line(sentence('GAGSV,1,1,01,08,61,270,,1'))
        self.assertEqual(s.report()['bands_with_reported_tracking'], [])
        self.assertEqual(len(s.report()['gsv']), 4)

    def test_multipart_svids_only_count_after_matching_cycle(self):
        s = Summary('nmea-4.11')
        tail = sentence('GPGSV,2,2,05,11,22,047,35,7')
        s.feed_line(tail)
        self.assertFalse(s.report()['gsv'])
        s.feed_line(sentence('GPGSV,2,1,05,02,60,281,31,04,37,002,,06,55,041,38,09,33,251,40,7'))
        s.feed_line(sentence('GPGSV,2,1,05,02,60,281,31,04,37,002,,06,55,041,38,09,33,251,40,1'))
        self.assertFalse(s.report()['gsv'])
        s.feed_line(tail)
        got = s.report()
        self.assertEqual(got['unfinished_gsv_groups'], 1)
        self.assertEqual(got['bands_with_reported_tracking'], ['GPS L5'])
        self.assertEqual(got['gsv'][0]['peak_satellites_reported'], 5)
        self.assertEqual(got['gsv'][0]['peak_satellites_with_cn0'], 4)
        self.assertEqual(got['gsv'][0]['max_cn0_db_hz'], 40)

    def test_pglor_counts_only_subtypes_and_agc_numbers(self):
        s = Summary()
        s.feed_line(sentence('PGLOR,0,AGC,45,62,51'))
        s.feed_line(sentence('PGLOR,0,AGC,1.5,-2.25'))
        s.feed_line(sentence('PGLOR,7,SAT,1,2,3'))
        s.feed_line(sentence('PGLOR,3,FIX,1111.11111,02222.22222'))
        got = s.report()
        self.assertEqual(got['pglor_types'], {'AGC': 2, 'FIX': 1, 'SAT': 1})
        self.assertEqual(got['pglor_agc'], {'reports': 1, 'min': 45, 'max': 62, 'last': [45, 62, 51]})
        self.assertEqual(got['pglor_agc_shapes'], {'ddd': 1, 'ff': 1})
        self.assertEqual(got['pglor_agc_floats'], {'reports': 1, 'min': -2.25, 'max': 1.5, 'last': [1.5, -2.25]})
        self.assertNotIn('1111.11111', json.dumps(got))

    def test_unknown_tags_are_counted_without_payload(self):
        s = Summary()
        s.feed_line(sentence('PGLOR,3,SAT,1,2,3'))
        s.feed_line(sentence('PQVER,1,2,3'))
        s.feed_line(sentence('GPXYZ,1111.11111,N'))
        got = s.report()
        self.assertEqual(got['unknown_sentence_types'], {'PQVER': 1, 'GPXYZ': 1})
        self.assertEqual(got['pglor_types'], {'SAT': 1})
        self.assertNotIn('1111.11111', json.dumps(got))

    def test_bad_crc_padding_and_oversize_do_not_create_evidence(self):
        s = Summary('nmea-4.11')
        good = sentence('GAGSV,1,1,01,08,61,270,40,1')
        bad = good[:-4] + (b'00' if good[-4:-2] != b'00' else b'FF') + b'\r\n'
        padded = sentence('GLGSV,1,1,01,65,50,147,35,,,,,,,,,,,,,1')
        consume(io.BytesIO(bad + b'x' * (MAX_LINE + 8) + good + padded), s)
        got = s.report()
        self.assertEqual(got['ignored'], {'checksum': 1, 'oversize': 1})
        self.assertEqual(got['bands_with_reported_tracking'], ['GLONASS L1'])


if __name__ == '__main__':
    unittest.main()
