#!/usr/bin/env python3
"""Summarize a private GNSS NMEA stream from stdin without emitting locations."""
import argparse
from collections import Counter, defaultdict
from dataclasses import dataclass, field
import json
import re
import sys
import time


MAX_LINE = 512  # Tolerate longer vendor sentences without unbounded reads.
TALKERS = {
    b'GP': 'GPS', b'GA': 'Galileo', b'GL': 'GLONASS',
    b'GB': 'BeiDou', b'BD': 'BeiDou',
    b'GQ': 'QZSS', b'GZ': 'QZSS', b'QZ': 'QZSS', b'PQ': 'QZSS',
    b'GI': 'NavIC', b'IM': 'NavIC', b'GN': 'mixed',
}
# Only use these when the receiver's signal numbering has been established.
# https://gpsd.gitlab.io/gpsd/NMEA.html#_nmea_4_11_system_id_and_signal_id
STANDARD_BANDS = {
    'GPS': {1: 'L1', 2: 'L1', 3: 'L1', 7: 'L5', 8: 'L5'},
    'Galileo': {1: 'E5a', 6: 'E1', 7: 'E1'},
    'GLONASS': {1: 'L1', 2: 'L1'},
    'BeiDou': {1: 'B1', 2: 'B1', 3: 'B1', 4: 'B1'},
    'QZSS': {1: 'L1', 2: 'L1', 3: 'L1', 4: 'L1', 7: 'L5', 8: 'L5'},
}
# Verified from the QECCNXM vendor glgps by static analysis, not executed:
# GetNmeaSignalID tables are GP/QZ/BD [1,6,8], GA [7,2,1], GL [1,0,0].
# GetCarrierBandStr numbers carrier slots 0/1/2 as L1/L2/L5, and slot 2 is
# 1176.45 MHz, so printed 8 on GPS/QZSS is L5 and printed 1 on Galileo is E5a.
# The daemon omits the default ID (GP/QZ/BD/GL 1, GA 7), so absent means
# single-band. BeiDou 6/8 have no established band yet; do not borrow GPS's.
MIUI_BANDS = {
    'GPS': {1: 'L1', 6: 'L2', 8: 'L5'},
    'Galileo': {7: 'E1', 2: 'E5b', 1: 'E5a'},
    'GLONASS': {1: 'L1'},
    'BeiDou': {1: 'B1'},
    'QZSS': {1: 'L1', 6: 'L2', 8: 'L5'},
}
MIUI_DEFAULT_SIGNAL = {'GPS': 1, 'Galileo': 7, 'GLONASS': 1, 'BeiDou': 1, 'QZSS': 1}
ASCII = re.compile(rb'[ -~]+')
CHECKSUM = re.compile(rb'[0-9a-fA-F]{2}')
SIGNAL = re.compile(rb'0?[0-9a-fA-F]')


def band_for(system, signal, id_map):
    """Return (band, implicit); implicit marks a vendor single-band default."""
    if id_map == 'raw':
        return None, False
    if id_map == 'nmea-4.11':
        return STANDARD_BANDS.get(system, {}).get(signal), False
    if signal is None:
        default = MIUI_DEFAULT_SIGNAL.get(system)
        if default is None:
            return None, False
        return MIUI_BANDS.get(system, {}).get(default), True
    return MIUI_BANDS.get(system, {}).get(signal), False


def number(text, max_value):
    if 1 <= len(text) <= 3 and text.isdigit():
        n = int(text)
        if n <= max_value:
            return n
    return None


def constellation(talker, sv):
    # GP can include SBAS and QZSS. GN is mixed and its numbering varies;
    # don't apply any system-specific signal ID to a mixed talker.
    if talker == b'GP' and not 1 <= sv <= 32:
        return 'GP-other'
    if talker == b'GA' and not (1 <= sv <= 36 or 301 <= sv <= 336):
        return 'GA-other'
    if talker == b'GL' and not (1 <= sv <= 32 or 65 <= sv <= 96):
        return 'GL-other'
    if talker in (b'GB', b'BD') and not (1 <= sv <= 64 or 401 <= sv <= 464):
        return 'BDS-other'
    if talker in (b'GQ', b'GZ', b'QZ', b'PQ') and not (1 <= sv <= 10 or 193 <= sv <= 202):
        return 'QZSS-other'
    return TALKERS[talker]


@dataclass
class GsvCycle:
    parts: int
    advertised: int
    next_part: int = 1
    # Satellite ID used only for deduplication; no bearings or coordinates.
    satellites: dict = field(default_factory=dict)


@dataclass
class SignalStats:
    peak_reported: int = 0
    peak_with_cn0: int = 0
    best_cn0: int = 0

    def observe(self, cn0_values):
        self.peak_reported = max(self.peak_reported, len(cn0_values))
        self.peak_with_cn0 = max(self.peak_with_cn0, sum(c > 0 for c in cn0_values))
        self.best_cn0 = max(self.best_cn0, max(cn0_values, default=0))


class Summary:
    def __init__(self, id_map='raw', clock=time.monotonic):
        self.clock = clock
        self.start = clock()
        self.id_map = id_map
        self.good = Counter()
        self.ignored = Counter()
        self.fix_reports = 0
        self.fix_elapsed = None
        self.peak_in_fix = 0
        self.cycles = {}
        self.signals = defaultdict(SignalStats)
        self.unknown = Counter()
        self.pglor = Counter()
        self.agc = []
        self.agc_float = []
        self.agc_shape = Counter()

    def feed_line(self, line):
        line = line.rstrip(b'\r\n')
        if len(line) > MAX_LINE:
            self.ignored['oversize'] += 1
            return
        body, marker, given = line[1:].partition(b'*')
        if not line.startswith(b'$') or not marker or not CHECKSUM.fullmatch(given) or not ASCII.fullmatch(body):
            self.ignored['framing'] += 1
            return
        cs = 0
        for octet in body:
            cs ^= octet
        if cs != int(given, 16):
            self.ignored['checksum'] += 1
            return
        fields = body.split(b',')
        tag = fields[0]
        if tag == b'PGLOR':
            self.proprietary(fields)
            return
        talker, kind = tag[:2], tag[2:]
        if talker not in TALKERS or kind not in (b'GGA', b'GNS', b'GSV', b'GSA', b'RMC'):
            # Count only the 5-character tag; never retain the payload.
            if len(tag) == 5 and tag.isalnum():
                self.unknown[tag.decode('ascii')] += 1
            self.ignored['other'] += 1
            return
        self.good[kind.decode('ascii')] += 1
        if kind == b'GSV':
            self.gsv(talker, fields)
        elif kind in (b'GGA', b'GNS'):
            self.fix(kind, fields)
        # RMC and GSA are counted, but alone cannot prove a band or fix.

    def proprietary(self, fields):
        """Count PGLOR message types; never keep its payload or coordinates."""
        if len(fields) < 3:
            self.ignored['proprietary_shape'] += 1
            return
        subtype = fields[2] if fields[1].isdigit() else fields[1]
        if not subtype.isalpha() or len(subtype) > 4:
            self.ignored['proprietary_shape'] += 1
            return
        self.pglor[subtype.decode('ascii')] += 1
        if subtype == b'AGC':
            # Accept signed integers only; never retain any other field.
            values = [int(v) for v in fields[3:] if re.fullmatch(rb'[+-]?\d{1,6}', v)]
            if values:
                self.agc.append(values)
            floats = [float(v) for v in fields[3:] if re.fullmatch(rb'[+-]?\d+\.\d+', v)]
            if floats:
                self.agc_float.append(floats)
            shape = ''.join('d' if v.isdigit() else 'f' if re.fullmatch(rb'[+-]?\d+\.\d+', v)
                            else 'e' if not v else 'x' for v in fields[3:])
            self.agc_shape[shape] += 1

    def fix(self, kind, fields):
        if len(fields) < 8:
            self.ignored['fix_shape'] += 1
            return
        sat_count = number(fields[7], 128)
        if kind == b'GGA':
            # Exclude DR, manual and simulated reports (quality 6–8).
            satellite = fields[6] in (b'1', b'2', b'3', b'4', b'5')
        else:
            satellite = any(mode in b'ADPRF' for mode in fields[6])
        # Check presence only. Never decode, keep, or output coordinates.
        if (satellite and sat_count and fields[2] and fields[4]
                and fields[3] in (b'N', b'S') and fields[5] in (b'E', b'W')):
            self.fix_reports += 1
            self.peak_in_fix = max(self.peak_in_fix, sat_count)
            if self.fix_elapsed is None:
                self.fix_elapsed = round(self.clock() - self.start, 2)

    def gsv(self, talker, fields):
        if len(fields) < 4:
            self.ignored['gsv_shape'] += 1
            return
        parts, current, declared = (number(s, 128) for s in fields[1:4])
        data = fields[4:]
        signal = None
        if len(data) % 4 == 1:
            raw = data.pop()
            if raw:
                if not SIGNAL.fullmatch(raw):
                    self.ignored['gsv_shape'] += 1
                    return
                signal = int(raw, 16)
        if (parts is None or current is None or declared is None
                or not 1 <= current <= parts <= 32 or len(data) % 4 or len(data) > 16):
            self.ignored['gsv_shape'] += 1
            return
        key = talker, signal
        if current == 1:
            if key in self.cycles:
                self.ignored['gsv_sequence'] += 1
            self.cycles[key] = GsvCycle(parts, declared)
        cycle = self.cycles.get(key)
        if (cycle is None or (cycle.parts, cycle.next_part, cycle.advertised)
                != (parts, current, declared)):
            self.cycles.pop(key, None)
            self.ignored['gsv_sequence'] += 1
            return
        for pos in range(0, len(data), 4):
            sv = number(data[pos], 999)
            if not sv:
                continue  # Empty padding / no satellite.
            power = number(data[pos + 3], 99) or 0
            cycle.satellites[sv] = max(cycle.satellites.get(sv, 0), power)
        cycle.next_part += 1
        if current != parts:
            return
        del self.cycles[key]
        if len(cycle.satellites) != declared:
            self.ignored['gsv_sequence'] += 1
            return
        groups = defaultdict(list)
        for sv, power in cycle.satellites.items():
            groups[constellation(talker, sv)].append(power)
        for label, powers in groups.items():
            self.signals[(talker.decode('ascii'), label, signal)].observe(powers)

    def report(self):
        signals = []
        bands = set()
        implicit = 0
        for (talker, system, signal), stats in sorted(self.signals.items(),
                key=lambda item: (item[0][0], item[0][1], -1 if item[0][2] is None else item[0][2])):
            band, assumed = band_for(system, signal, self.id_map)
            implicit += assumed
            signals.append({
                'talker': talker, 'system': system, 'gsv_signal_id': signal,
                'band': band, 'band_from_vendor_default': assumed,
                'peak_satellites_reported': stats.peak_reported,
                'peak_satellites_with_cn0': stats.peak_with_cn0,
                'max_cn0_db_hz': stats.best_cn0 or None,
            })
            if band and stats.peak_with_cn0:
                bands.add((system, band))
        return {
            'accepted_nmea': dict(self.good), 'ignored': dict(self.ignored),
            'unfinished_gsv_groups': len(self.cycles),
            'satellite_fix_reports': self.fix_reports,
            'first_fix_report_after_seconds': self.fix_elapsed,
            'peak_satellites_in_fix_report': self.peak_in_fix,
            'gsv_id_map': self.id_map, 'gsv': signals,
            'unknown_sentence_types': dict(sorted(self.unknown.items())),
            'pglor_types': dict(sorted(self.pglor.items())),
            'pglor_agc': ({'reports': len(self.agc), 'min': min(map(min, self.agc)),
                           'max': max(map(max, self.agc)), 'last': self.agc[-1]}
                          if self.agc else None),
            'pglor_agc_shapes': dict(self.agc_shape),
            'pglor_agc_floats': ({'reports': len(self.agc_float),
                                  'min': min(map(min, self.agc_float)),
                                  'max': max(map(max, self.agc_float)),
                                  'last': self.agc_float[-1]}
                                 if self.agc_float else None),
            'bands_inferred_from_missing_id': implicit,
            'bands_with_reported_tracking': [f'{s} {b}' for s, b in sorted(bands)],
            'band_used_in_solution': 'not established by GSV',
        }


def consume(stream, summary):
    # Skip the rest of a huge line instead of parsing a suffix as a sentence.
    dropping = False
    while chunk := stream.readline(MAX_LINE + 3):
        if dropping:
            dropping = not chunk.endswith(b'\n')
        elif len(chunk) > MAX_LINE + 2 or len(chunk.rstrip(b'\r\n')) > MAX_LINE:
            dropping = not chunk.endswith(b'\n')
            summary.ignored['oversize'] += 1
        else:
            summary.feed_line(chunk)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--id-map', choices=('raw', 'miui', 'nmea-4.11'), default='raw',
                        help='miui: the verified QECCNXM vendor numbering; raw never assigns bands')
    args = parser.parse_args()
    summary = Summary(args.id_map)
    consume(sys.stdin.buffer, summary)
    print(json.dumps(summary.report(), sort_keys=True, indent=2))


if __name__ == '__main__':
    main()
