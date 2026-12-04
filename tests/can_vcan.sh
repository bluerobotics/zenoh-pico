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
# Runs the CAN link tests on virtual CAN interfaces in a network namespace of
# their own, so that they need no root privileges and leave the host alone:
#   vcan0  CAN FD (MTU 72)
#   vcanc  classic CAN (MTU 16), which the link must reject
#
# Usage: can_vcan.sh <z_can_vcan_test>
# Exits 77 (skipped) when user namespaces or the vcan module are unavailable.

set -u

if [ -z "${CAN_VCAN_NS:-}" ]; then
    if [ "$(id -u)" = 0 ]; then
        UNSHARE="unshare -n"
    else
        UNSHARE="unshare -rn"
    fi
    if ! $UNSHARE true 2>/dev/null; then
        echo "SKIP: cannot create a network namespace"
        exit 77
    fi
    CAN_VCAN_NS=1 exec $UNSHARE bash "$0" "$@"
fi

if ! ip link add dev vcan0 type vcan 2>/dev/null; then
    echo "SKIP: cannot create a vcan interface (is the vcan module loaded? 'modprobe vcan')"
    exit 77
fi
ip link set vcan0 mtu 72 up
ip link add dev vcanc type vcan
ip link set vcanc mtu 16 up

exec "$1" vcan0 vcanc
