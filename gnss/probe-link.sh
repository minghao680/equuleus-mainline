#!/bin/sh
# Equuleus only, on the GNSS link-test kernel. With no arguments this is read-only.
set -eu
export LC_ALL=C

mode=${1:---status}
case "$mode" in
    --status|--probe) [ "$#" -le 1 ] || exit 2 ;;
    *) printf 'usage: %s [--status|--probe]\n' "$0" >&2; exit 2 ;;
esac

fail() { printf 'GNSS: %s\n' "$*" >&2; exit 1; }

tree=/sys/firmware/devicetree/base
tr '\000' '\n' < "$tree/compatible" | grep -qx 'xiaomi,equuleus' ||
    fail 'wrong board'
spi=
for d in /sys/bus/spi/devices/*; do
    [ -r "$d/of_node/compatible" ] || continue
    tr '\000' '\n' < "$d/of_node/compatible" | grep -qx 'brcm,bcm47755-gnss' || continue
    case "$(readlink -f "$d")" in */890000.spi/*) ;; *) fail 'unexpected SPI controller' ;; esac
    [ -z "$spi" ] || fail 'ambiguous receiver'
    spi=$d
done
[ -n "$spi" ] && [ -L "$spi/driver" ] || fail 'BCM47755 not bound'
[ "$(basename "$(readlink "$spi/driver")")" = bcm4775x-gnss ] || fail 'wrong driver'
diag=/sys/kernel/debug/${spi##*/}
link_test=$spi/link_test
[ -r "$diag/pins" ] || fail 'GNSS pins status missing'
[ -r "$link_test" ] || fail 'lab link_test not available in this boot'

reg=
for d in /sys/class/regulator/regulator.*; do
    [ -r "$d/name" ] && [ "$(cat "$d/name")" = gnss-vdd ] || continue
    [ -z "$reg" ] || fail 'ambiguous regulator'
    reg=$d
done
[ -n "$reg" ] || fail 'GNSS regulator not registered'

show() {
    printf '%s driver=bcm4775x-gnss supply=%s users=%s\n' \
        "${spi##*/}" "$(cat "$reg/state")" "$(cat "$reg/num_users")"
    cat "$diag/pins" "$link_test"
}

require_off() {
    [ "$(cat "$reg/state")" = disabled ] || fail 'supply not disabled'
    [ "$(cat "$reg/num_users")" = 0 ] || fail 'supply still has users'
    snapshot=$(cat "$diag/pins")
    for state in 'supply_vote: 0' 'powered: 0' 'nstandby: 0' 'mcu_req: 0' 'irq_enabled: 0'; do
        printf '%s\n' "$snapshot" | grep -qx "$state" || fail "not idle: $state"
    done
}

[ "$mode" = --probe ] || { show; exit; }
[ "$(id -u)" = 0 ] || fail 'probe needs root'
ps=/sys/class/power_supply
[ "$(cat "$ps/pmi8998-charger/online")" = 1 ] || fail 'external USB input is offline'
[ "$(cat "$ps/qcom-battery/capacity")" -ge 30 ] || fail 'charge to at least 30% first'
[ "$(cat "$ps/qcom-battery/voltage_now")" -ge 3650000 ] || fail 'battery voltage below 3.65 V'
require_off
[ "$(cat "$link_test")" = 'not run' ] || fail 'test already attempted in this boot'
rc=0
# Exactly one explicit MCU wake followed by up to two SSI status reads.
# No lhd, patch upload, navigation session, modem changes, or network traffic.
printf '1\n' > "$link_test" || rc=$?
show
require_off
exit "$rc"
