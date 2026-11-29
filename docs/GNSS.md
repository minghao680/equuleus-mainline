# Equuleus stock dual-frequency GNSS bring-up

This work ports the independent Broadcom GNSS receiver, not modem QMI LOC.
It is merged into `main`. CI images include the driver and the enabled
device-tree nodes, so the receiver is ready at boot but stays powered off
until something opens it; normal images are otherwise unchanged.
The stock configuration selects the L1/L5 RF paths. Target reception to verify:
GPS L1/L5, Galileo E1/E5a, QZSS L1/L5, GLONASS L1, and BeiDou B1. A reported
position or a constellation prefix is not evidence of a frequency; check
per-satellite signal IDs or raw carrier frequencies. Do not save or publish
position coordinates in test logs.

## Status as of 2026-11-29

| Capability | State | Evidence |
|---|---|---|
| QUPv3 SE4 SPI controller and driver bind | Verified | `spi4.0` bound to `bcm4775x-gnss`; rail idle at bind |
| Xiaomi SSI transport (0x58/0x70) | Verified | 4729/4729-byte ACK, 2534 RX bytes, zero TX failures |
| Stock `lhd` + patch upload on mainline | Verified | Android 10 runtime ran natively; opened `ttyBCM`, `bbd_control`, `SensorHub.patch` |
| Stock `glgps` and local NMEA | Verified | GGA/RMC/GSA at ~1 Hz over a private `gpspipe` |
| Real position fix | Verified | 101 fix reports, peak 4 satellites, first fix 380.7 s |
| GPS L1 | Verified tracking | GSV group with C/N0 up to 36 dB-Hz |
| GLONASS L1 | Verified tracking | GSV group with C/N0 up to 31 dB-Hz |
| QZSS L1 | Verified tracking | GSV group with C/N0 up to 24 dB-Hz |
| GPS L5 | Not observed | No GSV signal 8 with C/N0 |
| Galileo E1 / E5a | Not observed | No GA GSV at all |
| QZSS L5 | Not observed | No QZSS signal 8 with C/N0 |
| BeiDou B1 | Not observed | No BD GSV at all |
| Offline capture without network | Verified | `equuleus-gnss start` private netns; 15-minute run |

The position result comes from one 15-minute run with a partially obstructed
sky view (first fix after 6 min 20 s, only 4 satellites in the solution).
The missing bands are therefore "not yet observed", not "unsupported".
A longer open-sky run is the next test.

## Evidence and scope

- Original Equuleus V12.5.2.0 vendor data names ASIC `0x004775B0`, and `glgps`
  identifies `47755 B0 ASIC`. This identifies the target of the stock software,
  not a chip ID read from the handset.
- The stock `ssp,bcm4775` SPI child is CS0 on QUPv3 wrapper 0 SE4 at
  `0x890000`, mode 3, 12 MHz. TLMM 89–92 are QUP4; GPIO129 is HOST_REQ/IRQ,
  132 is MCU_RESP, 143 is MCU_REQ, and 133 is active-high nstandby. PM8998
  GPIO19 enables the receiver's supply; GPIO16 mux `func1` is the stock
  GPS reference clock setup. The stock 26 MHz frequency plan alone is not
  a measurement of the GPIO output rate or of the supply voltage.
- [Xiaomi's GPL 4.9 implementation](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/tree/dipper-q-oss/drivers/gps)
  and [LineageOS import](https://review.lineageos.org/c/LineageOS/android_kernel_xiaomi_sdm845/+/263597)
  describe the transport. In the local stock driver, the default Xiaomi SSI
  sends command `0x58` with a two-byte accepted-length trailer, and reads
  with `0x70`. Do not treat the Google variant's `0x50` plus PZC as equivalent.
- The GPL transport baseline was imported from the pinned
  [Omamobile kernel tree](https://github.com/derekross/linux-omamobile/tree/2d5eb0512e1ba7fbe3b6b6f146e6ee6e5c2f8291/drivers/misc/bcm4775x)
  with original copyright notices and its matching schema. Git blob IDs were
  checked against the source tree. Its three AArch64 objects build under
  Linux 7.1 with `W=1`. This is not yet the Equuleus-adapted driver or an
  end-to-end GNSS test.

## First device test: SE4 only

On 2026-11-27, an image assembled with the unchanged deployed kernel `#72`,
initramfs and boot parameters changed only the status of
`/soc@0/geniqup@8c0000/spi@890000`. The original ext4 root mounted and the system
registered `spi4` under `890000.spi` bound to `geni_spi`. TLMM GPIO89–92 were
muxed to QUP4; the GPIOs for handshake, power and the GPS refclock remained
unclaimed. There was no instantiated SPI child, no deliberate receiver power
or SPI transaction, and no firmware change. USB serial and NCM still worked.
The image was started with `fastboot boot`, never flashed. It is the local
`boot-gnss-se4-only.img`, SHA-256
`0c717d5f910031294d64d64892c9977c8d70fe694dcdc4a5ac40e900fb5f272e`.
The trial boot ID was `191502e5-c721-42cf-8284-946f865270b0`; two USB NCM ping
replies were received. Battery voltage sampled during the boot was 3.515 V,
so no receiver enable was attempted in this round.

## Offline board groundwork

The BCM47755-specific binding and DTS describe the single switched supply,
GPIO handshake and separate PM8998 reference-clock pin states. The driver
selects the clock only after requesting the supply and parks it on shutdown.
The Xiaomi SSI transport accounts for the two-byte accepted count and retries
only the unaccepted part of a frame. It keeps the pre-open `nstandby` order
used by `lhd`, but drops power if no process opens the link in time. The
adapted three driver objects compile with `W=1` against the 7.1 tree.

The normal branch still keeps the GNSS child and supply disabled, and it
leaves the driver deselected. The link trial builds with those two nodes and
`CONFIG_BCM4775X_GNSS` enabled in a separate build directory. It does not use
an always-on or boot-on supply: driver bind holds nstandby and wake request
low, parks the clock and does not enable the rail. The first link image
`boot-gnss-bcm47755-link-r1.img` was built and passed boot header, appended DTB,
initramfs byte comparison and root UUID checks. Its SHA-256 is
`d01727734e27768a3070e10f0db56986b0726dfc9e891bd25f0bbef9c56a3275`.
On 2026-11-29, `fastboot boot` started that image (`#77`) and the original
ext4 root mounted. USB serial and NCM returned. The receiver bound to
`bcm4775x-gnss` as `spi4.0` at `890000.spi`. The regulator reported
`disabled` with zero users; `powered`, `supply_vote`, `nstandby`, `mcu_req`,
`mcu_resp`, `host_req` and `irq_enabled` all read 0. The compatibility nodes
`/dev/ttyBCM` and `/dev/bbd_*` were present. The kernel's `integrity` lockdown
refused even a read of the writable `debugfs` probe (`openat` returned
`EPERM`); no power-up was attempted with r1.

`CONFIG_BCM4775X_GNSS_LINK_TEST` is off by default. In a link-test build it
adds a root-only `link_test` sysfs attribute on the Xiaomi SPI device. A read
shows cached status and makes no transaction. An explicit `1` starts the
fixed test once per driver binding. It wakes the MCU, reads up to two SSI
status registers and follows the same power-off path even on failure. It
cannot take an arbitrary address or payload, and the kernel stays in
`integrity` mode. Read-only debugfs `pins` remains available. The local r2
image has SHA-256
`c28136bb4a4de743d1d6f5fbc8a114edb27109e4fbd73b100739ff5333cd416f`. The DTB,
initramfs and boot command line are byte-identical to r1.

On 2026-11-29, r2 (`#78`) booted temporarily with the original ext4 root and
working USB ACM/NCM. `integrity` was still active, `link_test` read
`not run`, and the rail was disabled with zero users. One explicit test
observed MCU_RESP high after asserting MCU_REQ. The controller completed two
SPI transfers (3 + 4 bytes, 0 controller errors or timeouts), but the first
SSI debug read did not return a valid header: the length and register echo
for `HSI_STATUS` at `0x30` were both `0x00`, producing `-EPROTO`. The cached
`0xff` status fields are sentinels, not register values. GPIO132 was still
high in the post-test snapshot, so this does not establish a complete MCU
request/response transition. The rail returned to `disabled`, with zero
users, and nstandby and MCU_REQ both read low. The next transport check must
exercise Xiaomi's stock stream protocol (`0x70`/`0x58`): the debug-register
test was inherited from a different receiver and is not proof of a failed
stock transport. No vendor daemons or location session ran.

[`probe-link.sh`](../gnss/probe-link.sh) reports cached state by default.
`--probe` checks the charger, battery and idle state before starting that
one test. It verifies that the supply vote and GPIO request are cleared on
return. No vendor daemons, patch upload, navigation session, or network
assistance are part of that step. A valid reply establishes the link, not
RF reception or a position.

## Offline runtime template

[`stage-stock-runtime.py`](../gnss/stage-stock-runtime.py) uses `debugfs` in
read-only mode and [a size/SHA-256 allowlist](../gnss/stock-qeccnxm.tsv) to
stage the exact V12.5.2.0.QECCNXM vendor daemons, firmware and Android 10 ELF
namespace layout from matching raw system/vendor images. The extraction and
hash check passed: 39 regular files (33 AArch64 ELFs) and 4 in-root symlinks.
No blobs are checked into this repository. Staging does not launch a binary
or mount any devices. The program changes only known local configuration
settings, turning off network aiding, vendor logging, and `NmeaToLogCat`
while leaving the radio and L1/L5 settings intact. The Android 10 linker
opens `ld.config.txt` with `O_NOFOLLOW`, so the fallback file must be a
regular file containing the exact verified stock `ld.config.29.txt` bytes.

`--lhd-archive` packages the audited `lhd` closure from a freshly verified
stage (25 AArch64 ELF files). It omits `glgps`, its configuration, its SUPL
certificate and its extra libraries. The handset stage was delivered over
USB serial and verified by size and SHA-256 before extraction onto `/run`
(tmpfs). No boot partition, root filesystem, or firmware file in the stock
images was changed.

### `lhd` and Xiaomi SSI verified on-device

On 2026-11-29, the original Xiaomi `lhd` ran directly on trial kernel #78
in the staged Android directory tree, with a private `/proc`, the required
GNSS device nodes and no external network interface. The first startup
aborted before opening any GNSS nodes without `/proc/self/exe`. With `/proc`
mounted, the linker rejected the `ld.config.txt` symlink (`ELOOP`) and could
not find `libutils.so`. Using the same config as a regular file resolved
that failure: the linker loaded VNDK-SP `libutils.so`, and `lhd` opened
`nstandby`, `/dev/bbd_control`, `/dev/ttyBCM` and `SensorHub.patch`.

During a 12-second capped run, SPI went from 2 to 730 messages (728 new,
no new controller errors or timeouts). More importantly, the chip returned
Xiaomi SSI acknowledgments, including **36/36** and **4729/4729** bytes, and
valid streaming RX frames. The driver delivered **2534 RX payload bytes**
with zero TX failures. These results establish bidirectional Xiaomi SSI;
the earlier Pixel-style debug read is not needed to prove the link. After
timeout the process count was zero and the driver logged `power off`; the
regulator reported `disabled` and zero users, and `nstandby` was low. No
`glgps` or location request ran. Patch completion, the navigation engine,
and individual constellation/frequency reception remain to be verified.

### First offline navigation attempt

On the same boot, the full QECCNXM runtime (`lhd` plus `glgps`, 39 files) was
transferred to `/run` and started inside one private network namespace with
only loopback up and a volatile `/data/vendor/gps` tmpfs. `glgps` created
`glgpsctrl` and the `.pipe.gpsd_to_lhd` pair, and both daemons stayed alive
for the whole capture. `lhd` handed out NMEA at 1 Hz: a 180-second run
produced 178 GGA, 178 RMC and 1246 GSA sentences; a 30-second run produced
27/27/189. The driver logged no TX failures and the whole SPI exchange
stayed error-free.

**No satellite fix and no GSV appeared**: every GGA had an invalid-fix
quality, and the proprietary `$PGLOR` diagnostics showed AGC reports but no
satellite-tracking data. The AGC values were about 46.3, 60.1, 18.5 and
0.0 dB, which shows the RF front end is powered and reporting gain but does
not prove a usable sky view. The next attempt needs the handset near a
window or outdoors for several minutes. The capture tool never wrote raw
NMEA or coordinates to disk; only aggregate counts and the AGC numbers were
printed.

### Offline capture script

The trial runtime is also installed persistently so a capture can run with
no PC and no network:

```sh
equuleus-gnss start 15     # 1-60 minutes; refuses below 30% or 3.65 V
equuleus-gnss status       # unit state and last status line
equuleus-gnss report       # aggregate JSON and status of the last run
equuleus-gnss check        # per-band PASS/FAIL against the last result
equuleus-gnss logs         # follow the journal while USB is attached
equuleus-gnss stop         # stop the current run
```

`start` launches a transient systemd unit that private-namespaces the runtime,
opens only the GNSS devices, captures from the private `gpspipe` and writes
the coordinate-free summary to `/var/lib/equuleus-gnss/last.json` and
`last.status`. At the end it kills both daemons, forces standby low and
checks the regulator is disabled with zero users. It can be started while
USB is attached and then unplugged; the run continues on battery. It refuses
unless the driver is bound and `/dev/ttyBCM` exists, so it also refuses on a
kernel built without `CONFIG_BCM4775X_GNSS`.

### 15-minute outdoor capture: first real fix

On 2026-11-29 the handset was carried outdoors during the second half of a
15-minute capture. The result was a real position fix:

```
GGA 897   RMC 897   GSA 6279   GSV 2301
satellite_fix_reports 101   peak satellites in fix 4
first fix after 380.7 s (~6 min 20 s)
bands with reported tracking: GPS L1, GLONASS L1, QZSS L1
```

The GSV entries carried no explicit signal ID, so all three are the
vendor's single-band default (L1); none is L5. Galileo and BeiDou were not
reported at all. AGC settled near 44.5/45.4/18.5/20.4 dB. The run ended
with zero daemons, the regulator `disabled` with zero users and `nstandby`
low.

This establishes **real positioning through the stock Broadcom stack on
mainline Linux**. It does not yet establish L5/E5a or Galileo/BeiDou
reception; those need a longer outdoor run with a clear sky view. The
summary contains no coordinates; only counts, satellite numbers, C/N0
values and AGC gains were printed.

`equuleus-gnss check` turns the last result into the acceptance table. On
this 15-minute run it returned:

```
GPS L1      PASS  max C/N0 36 dB-Hz
GPS L5      FAIL  no explicit signal with C/N0
Galileo E1  FAIL  no explicit signal with C/N0
Galileo E5a FAIL  no explicit signal with C/N0
QZSS L1     PASS  max C/N0 24 dB-Hz
QZSS L5     FAIL  no explicit signal with C/N0
GLONASS L1  PASS  max C/N0 31 dB-Hz
BeiDou B1   FAIL  no explicit signal with C/N0
position    PASS  101 fix report(s)
```

## Coordinate-free acceptance checks

[`nmea_summary.py`](../gnss/nmea_summary.py) reads only from stdin and emits
an aggregate JSON report. It verifies sentence checksums, counts satellite
fix reports and assembles complete GSV sequences. It does not decode or
output latitude, longitude, UTC timestamps, or raw sentences. Pass live
NMEA via an anonymous pipe/FIFO in a bounded session; do not use `tee` or
save the input stream. The elapsed time is measured from capture start and
is not necessarily the receiver's time to first fix.

The default `raw` ID map does not assign bands. `--id-map miui` applies the
numbering verified by static analysis of this exact QECCNXM `glgps`: the
`GetNmeaSignalID` tables are `GP`/`QZ`/`BD` `[1,6,8]`, `GA` `[7,2,1]`,
`GL` `[1,0,0]`. `GetCarrierBandStr` numbers carrier slots 0/1/2 as L1/L2/L5
and slot 2 is 1176.45 MHz, so a trailing `8` on `GPGSV`/`QZGSV` means L5 and
a trailing `1` on `GAGSV` means E5a. The daemon omits the default ID
(`GP`/`QZ`/`BD`/`GL` 1, `GA` 7), so an absent field is reported as the
single-band default and counted in `bands_inferred_from_missing_id`, never
as L5. BeiDou `6`/`8` and `IM` (NavIC) carry no established band here. The
optional `nmea-4.11` map uses [standard signal IDs](https://gpsd.gitlab.io/gpsd/NMEA.html#_nmea_4_11_system_id_and_signal_id)
and is appropriate only for receivers that follow that convention. Do not
use it to interpret this MIUI build.

A mapped signal with nonzero C/N0 is evidence of tracking, not proof that
that band was used in the position solution. In this MIUI build, second-band
tracking requires the explicit corresponding GSV signal ID. A valid GGA
or GNS fix report alone does not prove a second frequency. Missing QZSS in
one sky view does not mean the signal is unsupported.

Synthetic tests are in [`test_nmea_summary.py`](../gnss/test_nmea_summary.py):
privacy, checksum rejection, legacy versus explicit-band GSV, multipart
consistency, vendor `miui` numbering including the omitted default and
C/N0 requirement, and the five requested constellations. All eight passed
against generated input only.

[`capture_nmea.py`](../gnss/capture_nmea.py) is the bounded FIFO client for
an **already isolated** MIUI runtime. The supervisor must set up an owned,
private `0700` directory on tmpfs and pre-create `gpspipe` as a `0600` FIFO
under it; `glgps` normally creates its own `glgpsctrl`. The stock
`NmeaOutName` `/data/vendor/gps/gpspipe` maps to that directory inside the
runtime. Start with a passive capture. Use `--request` only for an intended
location test: it opens the NMEA reader before sending a single `req_pos`
with a timeout to `glgpsctrl`, then sends the matching `stop` on timeout or
interruption. Enqueuing `stop` is not proof of a powered-down receiver; the
supervisor still has to bound and stop the daemons and verify power-off.

```sh
# Already isolated runtime and FIFO; keep raw data out of files and logs.
python3 gnss/capture_nmea.py --state-dir "$GPS_STATE_DIR" --seconds 120
# Explicit standalone request, only after lhd/glgps were verified offline:
python3 gnss/capture_nmea.py --state-dir "$GPS_STATE_DIR" --seconds 120 --request
```

[`test_capture_nmea.py`](../gnss/test_capture_nmea.py) passed eight additional
Linux FIFO tests using synthetic streams only: privacy, fragmented input,
timeout, disconnect, regular-file/symlink rejection, exclusive reader, and
stop on both normal timeout and cancellation. Nothing in the launcher
tests communicated with the receiver or executed either vendor daemon.

The power-up gate stays at 30% and 3.65 V. The existing boot and userdata
remain the recovery path; no permanent installation is planned.
