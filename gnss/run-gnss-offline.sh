#!/bin/bash
# Offline GNSS capture on the Xiaomi Mi 8 Pro. Installed as
# /usr/local/lib/equuleus-gnss/run.sh and started by equuleus-gnss(8).
set -euo pipefail
umask 077
ulimit -c 0
export LC_ALL=C

lib=/usr/local/lib/equuleus-gnss
root=$lib/root
minutes=${1:?minutes required}
[[ $minutes =~ ^[0-9]{1,2}$ ]] && (( minutes >= 1 && minutes <= 60 ))
seconds=$((minutes * 60))
state=/var/lib/equuleus-gnss
run=/run/equuleus-gnss-offline

spi=/sys/bus/spi/devices/spi4.0
standby=$spi/nstandby
reg=/sys/class/regulator/regulator.11
ps=/sys/class/power_supply

mkdir -p "$state" "$run"
chmod 700 "$state" "$run"

write_status() {
    local result=$1
    {
        printf 'result=%s\n' "$result"
        printf 'started=%s\n' "${started:-}"
        printf 'ended=%s\n' "$(date -Is)"
        printf 'minutes=%s\n' "$minutes"
        printf 'regulator=%s users=%s standby=%s\n' \
            "$(cat "$reg/state" 2>/dev/null || echo unknown)" \
            "$(cat "$reg/num_users" 2>/dev/null || echo unknown)" \
            "$(cat "$standby" 2>/dev/null || echo unknown)"
        printf 'daemons=%s\n' "$(pgrep -x 'lhd|glgps' 2>/dev/null | wc -l)"
    } > "$state/last.status"
}

fail() {
    printf 'GNSS: %s\n' "$*" >&2
    write_status "refused: $*"
    exit 1
}

[[ $EUID == 0 ]] || fail 'must run as root'
# Require the driver and nodes rather than one trial boot id, so the same
# runtime works on any kernel built from this tree with GNSS enabled.
[[ $(readlink -f /sys/bus/spi/devices/spi4.0/driver 2>/dev/null) == */bcm4775x-gnss ]] ||
    fail 'the BCM4775x GNSS driver is not bound (kernel built without it?)'
[[ -c /dev/ttyBCM && -c /dev/bbd_control ]] || fail 'GNSS device nodes are missing'
[[ -x $root/vendor/bin/lhd && -x $root/vendor/bin/glgps ]] || fail 'runtime missing'
[[ -f $root/system/etc/ld.config.txt && ! -L $root/system/etc/ld.config.txt ]] || fail 'linker config missing'
[[ $(cat "$ps/pmi8998-charger/online") == 1 ]] || fail 'plug in USB power before starting'
(( $(cat "$ps/qcom-battery/capacity") >= 30 )) || fail 'battery below 30%'
(( $(cat "$ps/qcom-battery/voltage_now") >= 3650000 )) || fail 'battery below 3.65 V'
[[ $(cat "$reg/name") == gnss-vdd ]] || fail 'unexpected regulator'
[[ $(cat "$reg/state") == disabled && $(cat "$reg/num_users") == 0 ]] || fail 'GNSS regulator busy'
[[ $(cat "$standby") == 0 ]] || fail 'GNSS standby is not low'
! pgrep -x 'lhd|glgps' >/dev/null || fail 'a GNSS daemon is already running'

started=$(date -Is)
write_status running

rc=0
timeout -k 10s "$((seconds + 300))"s unshare -mpfn --kill-child=SIGKILL --propagation private \
    bash -euc '
    root=$1; standby=$2; state=$3; seconds=$4
    ip link set lo up
    [[ $(ip -o link show up | cut -d: -f2 | tr -d " ") == lo ]] || exit 20
    [[ -z $(ip -o route show default) && -z $(ip -o -6 route show default) ]] || exit 21
    mount -t proc -o ro,nosuid,nodev,noexec proc "$root/proc"
    mount -t tmpfs -o rw,nosuid,nodev,noexec,mode=0700,size=8m tmpfs "$root/data/vendor/gps"
    mkfifo -m 0600 "$root/data/vendor/gps/gpspipe"
    for n in null urandom zero ttyBCM bbd_control bbd_patch; do
        mount --bind "/dev/$n" "$root/dev/$n"
    done
    mount --bind "$standby" "$root/run/equuleus-gnss/nstandby"
    l=; g=
    cleanup() {
        [[ -n $g ]] && kill -TERM "$g" 2>/dev/null || :
        [[ -n $l ]] && kill -TERM "$l" 2>/dev/null || :
        sleep 1
        [[ -n $g ]] && kill -KILL "$g" 2>/dev/null || :
        [[ -n $l ]] && kill -KILL "$l" 2>/dev/null || :
        wait 2>/dev/null || :
    }
    trap cleanup EXIT
    trap "exit 124" INT TERM
    env -i PATH=/system/bin:/vendor/bin LC_ALL=C \
        /usr/sbin/chroot "$root" /vendor/bin/lhd /vendor/etc/lhd.conf >/dev/null 2>&1 &
    l=$!
    sleep 6
    kill -0 "$l" 2>/dev/null || exit 22
    env -i PATH=/system/bin:/vendor/bin LC_ALL=C \
        /usr/sbin/chroot "$root" /vendor/bin/glgps -c /vendor/etc/gpsconfig.xml >/dev/null 2>&1 &
    g=$!
    python3 -B /usr/local/lib/equuleus-gnss/tools/capture_nmea.py \
        --state-dir "$root/data/vendor/gps" --seconds "$seconds" \
        --ready-seconds 20 --request --progress-seconds 10 > "$state/last.json"
    ' bash "$root" "$standby" "$state" "$seconds" || rc=$?

# Record that capture itself finished before the slower cleanup checks, so a
# stop request during cleanup cannot leave a stale "running" status.
write_status "capture-done:$rc"

if [[ $(cat "$standby" 2>/dev/null || echo 1) != 0 ]]; then
    timeout -k 1s 2s sh -c 'printf "0\n" > "$1"' sh "$standby" 2>/dev/null || :
fi
if pgrep -x 'lhd|glgps' >/dev/null; then
    pkill -KILL -x lhd 2>/dev/null || :
    pkill -KILL -x glgps 2>/dev/null || :
fi
if [[ $rc == 0 ]] && grep -q '"satellite_fix_reports": [1-9]' "$state/last.json" 2>/dev/null; then
    result=fix
elif [[ $rc == 0 ]]; then
    result=no-fix
else
    result="failed:$rc"
fi
write_status "$result"
[[ $(cat "$reg/state") == disabled && $(cat "$reg/num_users") == 0 && $(cat "$standby") == 0 ]]
exit "$rc"
