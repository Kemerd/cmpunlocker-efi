#!/usr/bin/env bash
# Bring a CMP 170HX back to PCIe Gen4 after the NVIDIA driver has loaded.
#
# CMPBOOT.EFI (pcie=0x4) trains Gen4 before the OS starts, but the driver can drop the
# link to Gen3 when it attaches. This only uses standard PCIe config registers: it sets
# the target speed on both ends and retrains once. The lane count is whatever the slot
# gives. Nothing is burned, and a power-off or card reset undoes it.
#
# Usage: cmp-gen4.sh [--wait SECONDS] [0000:01:00.0 ...]   (default: every 10de:2082)
set -uo pipefail
PATH=/usr/sbin:/usr/bin:/sbin:/bin
[[ $EUID == 0 ]] || { echo "Run as root" >&2; exit 1; }
command -v setpci >/dev/null || { echo "setpci not found; install pciutils" >&2; exit 1; }

wait_s=0
if [[ ${1:-} == --wait ]]; then
    [[ ${2:-} =~ ^[0-9]{1,3}$ ]] || { echo "--wait needs a number of seconds" >&2; exit 1; }
    wait_s=$2; shift 2
fi
S=/sys/bus/pci/devices
# Both readers print a decimal number, or fail if the device doesn't answer.
word() { local v; v=$(setpci -s "$1" "$2.w" 2>/dev/null) && [[ $v =~ ^[0-9a-f]{4}$ && $v != ffff ]] && echo $((16#$v)); }
dword() { local v; v=$(setpci -s "$1" "$2.l" 2>/dev/null) && [[ $v =~ ^[0-9a-f]{8}$ && $v != ffffffff ]] && echo $((16#$v)); }
target() { setpci -s "$1" "CAP_EXP+30.w=000$2:000f"; }
errors() { awk '/^TOTAL_ERR/{n+=$2} END{print n+0}' "$S/$1"/aer_dev_{fatal,nonfatal} "$S/$2"/aer_dev_{fatal,nonfatal} 2>/dev/null; }

retrain() { # $1 = upstream port; waits up to 2 s for training to end
    local i s
    setpci -s "$1" CAP_EXP+10.w=0020:0020 || return 1
    for ((i = 0; i < 20; i++)); do
        sleep 0.1
        s=$(word "$1" CAP_EXP+12) || continue
        (( s & 0x0800 )) || return 0
    done
    return 1
}

restore() { # $1 = card
    local bdf=${1,,} up i s cap upcap width before
    [[ $bdf =~ ^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7]$ && -e $S/$bdf ]] || { echo "$1: no such device"; return 1; }
    [[ $(<"$S/$bdf/vendor") == 0x10de && $(<"$S/$bdf/device") == 0x2082 ]] || { echo "$bdf: not a 10de:2082"; return 1; }
    up=$(basename "$(dirname "$(readlink -f "$S/$bdf")")")
    [[ -e $S/$up && $(<"$S/$up/class") == 0x0604* ]] || { echo "$bdf: no upstream PCIe port"; return 1; }

    for ((i = 0; i < wait_s; i++)); do [[ -e $S/$bdf/driver ]] && break; sleep 1; done
    [[ -e $S/$bdf/driver ]] || { echo "$bdf: no driver attached"; return 1; }
    # Opening the card makes the driver finish starting it, which is when the link can drop.
    if command -v nvidia-smi >/dev/null; then timeout 60 nvidia-smi -i "$bdf" >/dev/null 2>&1; sleep 1; fi

    s=$(word "$bdf" CAP_EXP+12) && cap=$(dword "$bdf" CAP_EXP+2c) && upcap=$(dword "$up" CAP_EXP+2c) ||
        { echo "$bdf: can't read the link"; return 1; }
    width=$(( (s >> 4) & 63 ))
    (( (s & 15) == 4 )) && { echo "$bdf: already Gen4 x$width"; return 0; }
    (( cap & 16 )) || { echo "$bdf: the card isn't offering Gen4; boot through CMPBOOT.EFI with pcie=0x4"; return 1; }
    (( upcap & 16 )) || { echo "$bdf: this slot doesn't support Gen4"; return 1; }
    (( (s & 15) == 3 )) || { echo "$bdf: link is Gen$((s & 15)), expected Gen3; left alone"; return 1; }

    before=$(errors "$bdf" "$up")
    target "$up" 4 && target "$bdf" 4 && retrain "$up"
    sleep 0.5
    if s=$(word "$bdf" CAP_EXP+12) && (( (s & 15) == 4 && ((s >> 4) & 63) == width )) &&
       [[ $(errors "$bdf" "$up") == "$before" ]]; then
        echo "$bdf: Gen4 x$width"
        return 0
    fi
    echo "$bdf: Gen4 didn't hold, going back to Gen3"
    target "$up" 3; target "$bdf" 3; retrain "$up"
    return 1
}

if (( $# == 0 )); then
    for d in "$S"/*; do
        [[ $(<"$d/vendor") == 0x10de && $(<"$d/device") == 0x2082 ]] && set -- "$@" "$(basename "$d")"
    done
fi
(( $# )) || { echo "No CMP 170HX (10de:2082) found"; exit 1; }
rc=0
for card in "$@"; do restore "$card" || rc=1; done
exit $rc
