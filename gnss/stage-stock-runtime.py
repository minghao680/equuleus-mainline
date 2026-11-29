#!/usr/bin/env python3
"""Stage the exact QECCNXM GNSS runtime from user's raw ext4 stock images.

No mount, network, or vendor executable is used. The result is only a
filesystem template; do not run it outside a dedicated offline sandbox.
"""
import argparse
import csv
import hashlib
from pathlib import Path, PurePosixPath
import re
import struct
import subprocess
import tarfile
import tempfile
import xml.etree.ElementTree as ET


MANIFEST = Path(__file__).with_name('stock-qeccnxm.tsv')
NAMESPACE = '{http://www.glpals.com/}'
HAL_OFFLINE = {
    'SuplEnable': 'false', 'HttpSyncLto': 'false', 'LbsSyncLto': 'false',
    'RtiEnable': 'false', 'ReAidingOnHotStart': 'false', 'SensorsEnable': 'false',
    'SensorsMask': '0x0', 'CtrlPipeEnabled': 'true', 'LogEnabled': 'false',
    'NmeaToLogCat': 'false',
}


def local_path(value):
    path = PurePosixPath(value)
    if not re.fullmatch(r'/[a-zA-Z0-9_./@+-]+', value) or '..' in path.parts or str(path) != value:
        raise ValueError(f'invalid path in manifest: {value!r}')
    return Path(*path.parts[1:])


def raw_ext4(path):
    p = path.resolve(strict=True)
    if not p.is_file():
        raise ValueError('input must be a regular raw image')
    with p.open('rb') as f:
        f.seek(1024 + 56)
        if f.read(2) != b'\x53\xef':
            raise ValueError('input is not raw ext4 (convert sparse images first)')
    return p


def load_file(image, source, size, digest):
    local_path(source)  # debugfs receives only a literal path from the lockfile.
    run = subprocess.run(['debugfs', '-R', f'cat {source}', str(image)],
                         check=True, timeout=20, capture_output=True)
    data = run.stdout
    if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f'{source}: size/hash mismatch; expected the matched QECCNXM build')
    return data


def check_elf(data, entry=False):
    if data[:6] != b'\x7fELF\x02\x01' or struct.unpack_from('<H', data, 18)[0] != 183:
        raise ValueError('expected a little-endian AArch64 ELF')
    if not entry:
        return
    phoff = struct.unpack_from('<Q', data, 32)[0]
    entsize, n = struct.unpack_from('<HH', data, 54)
    for pos in range(phoff, phoff + n * entsize, entsize):
        if struct.unpack_from('<I', data, pos)[0] == 3:  # PT_INTERP
            off = struct.unpack_from('<Q', data, pos + 8)[0]
            count = struct.unpack_from('<Q', data, pos + 32)[0]
            if data[off:off + count] == b'/system/bin/linker64\0':
                return
            break
    raise ValueError('unexpected Android interpreter')


def offline_gps_xml(data):
    text = data.decode('utf-8')
    stock = ET.fromstring(text)
    tag = re.findall(r'<hal\b[^>]*?/>', text, flags=re.DOTALL)
    if len(tag) != 1:
        raise ValueError('expected one stock HAL configuration element')
    updated = tag[0]
    for key, value in HAL_OFFLINE.items():
        updated, n = re.subn(rf'(\b{key}\s*=\s*")[^"]*(")', rf'\g<1>{value}\2', updated)
        if n > 1:
            raise ValueError(f'duplicate HAL setting: {key}')
        if n == 0:
            updated = updated[:-2] + f'  {key}="{value}"\n  />'
    patched = text.replace(tag[0], updated, 1)
    output = ET.fromstring(patched)
    hal = output.find(NAMESPACE + 'hal')
    if hal is None or any(hal.get(k) != v for k, v in HAL_OFFLINE.items()):
        raise ValueError('offline defaults were not applied')
    if hal.get('PortName') != 'lhd' or hal.get('NmeaOutName') != '/data/vendor/gps/gpspipe':
        raise ValueError('unexpected stock transport paths')
    old_gll = stock.find(NAMESPACE + 'gll')
    new_gll = output.find(NAMESPACE + 'gll')
    if (old_gll is None or new_gll is None or old_gll.attrib != new_gll.attrib
            or new_gll.get('MultiCarrRFMode') != 'GL_MULTI_CARR_RF_MODE_L1_L5'):
        raise ValueError('unexpected stock radio configuration')
    return patched.encode('utf-8')


def offline_lhd_conf(data):
    text = data.decode('utf-8')
    text, n = re.subn(r'^GpioNStdbyPath=.*$', 'GpioNStdbyPath=/run/equuleus-gnss/nstandby',
                      text, flags=re.MULTILINE)
    if n != 1:
        raise ValueError('unexpected stock standby control path')
    text, n = re.subn(r'^LogEnabled=true$', 'LogEnabled=false', text, flags=re.MULTILINE)
    if n != 1:
        raise ValueError('unexpected stock logging setting')
    text = re.sub(r'^(?:LheFailSafe|Lhe477xDebugFlags)=.*\n', '', text, flags=re.MULTILINE)
    # Preserve the LHE protocol, patch and 255 ms startup delay.
    return text.encode('utf-8')


def stage(images, parent):
    base = Path(tempfile.mkdtemp(prefix='equuleus-gnss-runtime.', dir=parent))
    print(f'stage: {base}', flush=True)
    root = base / 'root'
    root.mkdir()
    verify_links = []
    files = elfs = 0
    with MANIFEST.open(newline='', encoding='utf-8') as f:
        for row in csv.DictReader(f, delimiter='\t'):
            dest = root / local_path(row['destination'])
            dest.parent.mkdir(parents=True, exist_ok=True)
            source = row['source']
            if row['image'] == 'link':
                verify_links.append((dest, source, root / local_path(source)))
                continue
            if row['image'] not in images:
                raise ValueError('unknown image in lockfile')
            data = load_file(images[row['image']], source, int(row['bytes']), row['sha256'])
            binary = row['destination'] in ('/vendor/bin/lhd', '/vendor/bin/glgps')
            if binary or dest.name == 'linker64' or dest.suffix == '.so':
                check_elf(data, entry=binary)
                elfs += 1
            if dest.name == 'gpsconfig.xml':
                data = offline_gps_xml(data)
            elif dest.name == 'lhd.conf':
                data = offline_lhd_conf(data)
            with dest.open('xb') as output:
                output.write(data)
            if binary or dest.name == 'linker64':
                dest.chmod(0o755)
            files += 1
    for dest, target, resolved in verify_links:
        if not resolved.is_file() or resolved.is_symlink():
            raise ValueError('missing in-root target for the Android symlink')
        dest.symlink_to(target)
    for dest in ('dev', 'data/vendor/gps', 'run/equuleus-gnss'):
        (root / dest).mkdir(parents=True, exist_ok=True, mode=0o700)
    # The Android 10 linker opens ld.config.txt with O_NOFOLLOW. The manifest
    # materializes it from the same stock bytes as ld.config.29.txt.
    if files != 39 or elfs != 33 or len(verify_links) != 4:
        raise ValueError('staged runtime closure is incomplete')
    (root / 'run/equuleus-gnss/nstandby').touch(exist_ok=False, mode=0o600)
    (base / 'VERIFIED').write_text('equuleus V12.5.2.0.QECCNXM; offline template only\n')
    print(f'root: {root}\nverified files: {files} ({elfs} AArch64 ELF), links: {len(verify_links)}')
    return base


# Not in lhd's audited DT_NEEDED closure. Keeping glgps out of this package
# also makes it impossible for the lhd-only trial to start a position session.
GLGPS_ONLY = {
    '/system/lib64/libandroid_net.so', '/system/lib64/libnetd_client.so',
    '/system/lib64/vndk-29/android.frameworks.sensorservice@1.0.so',
    '/system/lib64/vndk-29/android.hardware.sensors@1.0.so',
    '/system/lib64/vndk-29/libcrypto.so', '/system/lib64/vndk-29/libssl.so',
    '/system/lib64/vndk-29/libxml2.so', '/vendor/bin/glgps', '/vendor/bin/gps.cer',
    '/vendor/etc/gpsconfig.xml',
}


def pack_lhd_archive(base):
    """Pack a freshly verified stage without running any of its executables."""
    with MANIFEST.open(newline='', encoding='utf-8') as f:
        names = {row['destination'] for row in csv.DictReader(f, delimiter='\t')}
    selected = names - GLGPS_ONLY
    if not GLGPS_ONLY <= names or len(selected) != 33:
        raise ValueError('unexpected lhd archive manifest')
    paths = {Path('root') / local_path(name) for name in selected}
    paths.update(Path(name) for name in ('VERIFIED', 'root/dev', 'root/data/vendor/gps',
                                        'root/run/equuleus-gnss/nstandby'))
    for path in tuple(paths):
        paths.update(p for p in path.parents if p != Path('.'))

    target = base / 'lhd-only.tar.gz'
    with tarfile.open(target, mode='x:gz', dereference=False) as archive:
        for path in sorted(paths, key=lambda p: (len(p.parts), p.as_posix())):
            archive.add(base / path, arcname=path.as_posix(), recursive=False)
    with target.open('rb') as f:
        digest = hashlib.file_digest(f, 'sha256').hexdigest()
    print(f'lhd-only archive: {target}\narchive bytes: {target.stat().st_size}\narchive SHA-256: {digest}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--system', type=Path, required=True, help='raw Equuleus Android system image')
    parser.add_argument('--vendor', type=Path, required=True, help='raw matching Equuleus vendor image')
    parser.add_argument('--parent', type=Path, default=Path.home(), help='existing directory for private scratch')
    parser.add_argument('--lhd-archive', action='store_true', help='also make a private lhd-only transfer archive')
    args = parser.parse_args()
    base = stage({'system': raw_ext4(args.system), 'vendor': raw_ext4(args.vendor)},
                 args.parent.resolve(strict=True))
    if args.lhd_archive:
        pack_lhd_archive(base)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError, ET.ParseError) as exc:
        raise SystemExit(f'GNSS staging failed: {exc}') from None
