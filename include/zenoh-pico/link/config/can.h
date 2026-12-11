//
// Copyright (c) 2026 ZettaScale Technology
//
// This program and the accompanying materials are made available under the
// terms of the Eclipse Public License 2.0 which is available at
// http://www.eclipse.org/legal/epl-2.0, or the Apache License, Version 2.0
// which is available at https://www.apache.org/licenses/LICENSE-2.0.
//
// SPDX-License-Identifier: EPL-2.0 OR Apache-2.0
//
// Contributors:
//   ZettaScale Zenoh Team, <zenoh@zettascale.tech>
//

#ifndef ZENOH_PICO_LINK_CONFIG_CAN_H
#define ZENOH_PICO_LINK_CONFIG_CAN_H

#include "zenoh-pico/collections/intmap.h"
#include "zenoh-pico/collections/string.h"
#include "zenoh-pico/config.h"
#include "zenoh-pico/utils/result.h"

#ifdef __cplusplus
extern "C" {
#endif

#if Z_FEATURE_LINK_CAN == 1

// Locators:
//   can/<iface>:<node>      connect: a unicast session to node <node> (1-127)
//   can/<iface>             listen: accept unicast sessions addressed to this node
//   can/<iface>:multicast   listen: join the bus's multicast transport
//
// A node that listens on can/<iface> with id=127 is the bus router: it sends
// the bus router beacon every second. A gateway is typically
//   listen can/<iface>#id=127;allocator=true
//
// Endpoint configuration, after '#':
//   id=auto|64-127   This node's ID: `auto` (default) requests a dynamic ID from
//                    the bus's allocator, 64-127 is a static ID
//   uid=<32 hex>     This node's 16 byte unique ID. Default: platform-specific
//   allocator=true   Make this node the bus's node ID allocator. Needs a static
//                    ID and Z_FEATURE_MULTI_THREAD. One node per bus.
//   bitrate=<n>      Arbitration bit rate, where the platform configures it
//   dbitrate=<n>     Data bit rate, where the platform configures it

#define CAN_CONFIG_ARGC 5

#define CAN_CONFIG_ID_KEY 0x01
#define CAN_CONFIG_ID_STR "id"

#define CAN_CONFIG_UID_KEY 0x02
#define CAN_CONFIG_UID_STR "uid"

#define CAN_CONFIG_ALLOCATOR_KEY 0x03
#define CAN_CONFIG_ALLOCATOR_STR "allocator"

#define CAN_CONFIG_BITRATE_KEY 0x04
#define CAN_CONFIG_BITRATE_STR "bitrate"

#define CAN_CONFIG_DBITRATE_KEY 0x05
#define CAN_CONFIG_DBITRATE_STR "dbitrate"

#define CAN_CONFIG_MAPPING_BUILD                     \
    _z_str_intmapping_t args[CAN_CONFIG_ARGC];       \
    args[0]._key = CAN_CONFIG_ID_KEY;                \
    args[0]._str = (char *)CAN_CONFIG_ID_STR;        \
    args[1]._key = CAN_CONFIG_UID_KEY;               \
    args[1]._str = (char *)CAN_CONFIG_UID_STR;       \
    args[2]._key = CAN_CONFIG_ALLOCATOR_KEY;         \
    args[2]._str = (char *)CAN_CONFIG_ALLOCATOR_STR; \
    args[3]._key = CAN_CONFIG_BITRATE_KEY;           \
    args[3]._str = (char *)CAN_CONFIG_BITRATE_STR;   \
    args[4]._key = CAN_CONFIG_DBITRATE_KEY;          \
    args[4]._str = (char *)CAN_CONFIG_DBITRATE_STR;

size_t _z_can_config_strlen(const _z_str_intmap_t *s);
void _z_can_config_onto_str(char *dst, size_t dst_len, const _z_str_intmap_t *s);
char *_z_can_config_to_str(const _z_str_intmap_t *s);
z_result_t _z_can_config_from_str(_z_str_intmap_t *strint, const char *s);
z_result_t _z_can_config_from_strn(_z_str_intmap_t *strint, const char *s, size_t n);

#endif

#ifdef __cplusplus
}
#endif

#endif /* ZENOH_PICO_LINK_CONFIG_CAN_H */
