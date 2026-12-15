#!/usr/bin/env bash
#
# Copyright (c) 2026 ZettaScale Technology
#
# This program and the accompanying materials are made available under the
# terms of the Eclipse Public License 2.0 which is available at
# http://www.eclipse.org/legal/epl-2.0, or the Apache License, Version 2.0
# which is available at https://www.apache.org/licenses/LICENSE-2.0.
#
# SPDX-License-Identifier: EPL-2.0 OR Apache-2.0
#
# Contributors:
#   ZettaScale Zenoh Team, <zenoh@zettascale.tech>
#
# Runs the gateway router tests in a network namespace of their own, so that they need no root
# privileges and leave the host alone: two CAN FD buses (vcan0, vcan1) and zenohd on the loopback.
#
# Usage: router_vcan.sh <z_router_vcan_test>
# zenohd is taken from $ZENOHD, else from PATH.
# Exits 77 (skipped) when user namespaces, the vcan module or zenohd are unavailable.

set -u

ZENOHD="${ZENOHD:-$(command -v zenohd || true)}"
if [ -z "$ZENOHD" ] || [ ! -x "$ZENOHD" ]; then
    echo "SKIP: zenohd not found (set ZENOHD or put it in PATH)"
    exit 77
fi

if [ -z "${ROUTER_VCAN_NS:-}" ]; then
    if [ "$(id -u)" = 0 ]; then
        UNSHARE="unshare -n"
    else
        UNSHARE="unshare -rn"
    fi
    if ! $UNSHARE true 2>/dev/null; then
        echo "SKIP: cannot create a network namespace"
        exit 77
    fi
    ROUTER_VCAN_NS=1 ZENOHD="$ZENOHD" exec $UNSHARE bash "$0" "$@"
fi

ip link set lo up
if ! ip link add dev vcan0 type vcan 2>/dev/null; then
    echo "SKIP: cannot create a vcan interface (is the vcan module loaded? 'modprobe vcan')"
    exit 77
fi
ip link set vcan0 mtu 72 up
ip link add dev vcan1 type vcan
ip link set vcan1 mtu 72 up

LOCATOR="tcp/127.0.0.1:7447"
LOG="$(mktemp -t zenohd.router.XXXXXX.log)"
"$ZENOHD" --no-multicast-scouting -l "$LOCATOR" > "$LOG" 2>&1 &
ZPID=$!
trap 'kill -9 $ZPID 2>/dev/null' EXIT
sleep 2

"$1" vcan0 vcan1 "$LOCATOR"
RET=$?

if [ "$RET" -ne 0 ]; then
    echo "> zenohd log:"
    tail -n 50 "$LOG"
fi
rm -f "$LOG"
exit "$RET"
