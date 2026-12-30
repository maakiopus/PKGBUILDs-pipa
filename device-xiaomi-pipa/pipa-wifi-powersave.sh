#!/bin/sh
# TuneD script plugin: keep ath11k power save off on pipa.
# Power save breaks the WPA 4-way handshake on this platform.
set -u
[ "${1:-}" = "start" ] || exit 0
iface=${WIFI_IFACE:-$(iw dev 2>/dev/null | awk '$1 == "Interface" { print $2; exit }')}
[ -n "$iface" ] || exit 0
iw dev "$iface" set power_save off
