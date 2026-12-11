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

#ifndef ZENOH_PICO_LINK_TRANSPORT_CAN_CODEC_H
#define ZENOH_PICO_LINK_TRANSPORT_CAN_CODEC_H

// Wire format of the Zenoh CAN FD link: identifiers, segmentation and
// reassembly, the bus router beacon and node ID allocation messages.
//
// This is a pure codec, with no I/O and no dependency on the rest of
// zenoh-pico, so that it can be unit-tested against the specification's test
// vectors.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "zenoh-pico/config.h"

#ifdef __cplusplus
extern "C" {
#endif

#if Z_FEATURE_LINK_CAN == 1

/*------------------ Constants ------------------*/
#define _Z_CAN_MTU 2048u            // Largest datagram, and the multicast batch size
#define _Z_CAN_FRAME_MAX 64u        // Largest CAN FD frame
#define _Z_CAN_SINGLE_MAX 62u       // Largest single-frame datagram
#define _Z_CAN_FIRST_PAYLOAD 59u    // Payload bytes in the first frame of a multi-frame datagram
#define _Z_CAN_NEXT_PAYLOAD 63u     // Payload bytes in a middle or last frame
#define _Z_CAN_UID_SIZE 16u         // Unique device ID
#define _Z_CAN_PROTOCOL_VERSION 1u  // Link protocol version, carried in the beacon

#define _Z_CAN_NODE_ROUTER 127u     // Static node ID of the bus router
#define _Z_CAN_NODE_DYN_MIN 1u      // Dynamic pool
#define _Z_CAN_NODE_DYN_MAX 63u     //
#define _Z_CAN_NODE_STATIC_MIN 64u  // Static pool
#define _Z_CAN_NODE_MAX 127u

#define _Z_CAN_PRIO_CONTROL 0u  // Zenoh Control priority
#define _Z_CAN_PRIO_DATA 5u     // Zenoh Data priority, used when the priority is unknown
#define _Z_CAN_PRIO_LOWEST 7u

/*------------------ Identifiers ------------------*/
// An identifier is a uint32_t holding the 11-bit or 29-bit CAN identifier,
// with _Z_CAN_ID_EXT set for a 29-bit one. This matches Linux SocketCAN's
// `can_id` (CAN_EFF_FLAG), and makes the format part of the identifier, so
// that reassembly is keyed by both.
#define _Z_CAN_ID_EXT 0x80000000u
#define _Z_CAN_ID_STD_MASK 0x000007FFu
#define _Z_CAN_ID_EXT_MASK 0x1FFFFFFFu

// 11-bit fields
#define _Z_CAN_STD_PRIO_SHIFT 8u
#define _Z_CAN_STD_UNICAST 0x080u
#define _Z_CAN_STD_DIR 0x040u
#define _Z_CAN_STD_SRC_MASK 0x07Fu
#define _Z_CAN_STD_CLIENT_MASK 0x03Fu

// 29-bit fields
#define _Z_CAN_EXT_PRIO_SHIFT 26u
#define _Z_CAN_EXT_KIND_SHIFT 23u
#define _Z_CAN_EXT_KIND_MASK (0x7u << _Z_CAN_EXT_KIND_SHIFT)
#define _Z_CAN_EXT_DIR (1u << 22u)
#define _Z_CAN_EXT_RESERVED_MASK (0xFFu << 14u)
#define _Z_CAN_EXT_SRC_SHIFT 7u
#define _Z_CAN_EXT_NODE_MASK 0x7Fu
#define _Z_CAN_EXT_DISCRIMINATOR_MASK 0x003FFFFFu

#define _Z_CAN_KIND_SESSION 0u
#define _Z_CAN_KIND_ALLOC 1u
#define _Z_CAN_KIND_BEACON 2u

typedef enum {
    _Z_CAN_FRAME_MULTICAST = 0,  // 11-bit multicast
    _Z_CAN_FRAME_COMPACT = 1,    // 11-bit compact unicast
    _Z_CAN_FRAME_UNICAST = 2,    // 29-bit unicast session (Kind 000)
    _Z_CAN_FRAME_ALLOC = 3,      // 29-bit ID allocation (Kind 001)
    _Z_CAN_FRAME_BEACON = 4,     // 29-bit bus router beacon (Kind 010)
} _z_can_frame_type_t;

typedef struct {
    uint8_t _type;            // _z_can_frame_type_t
    uint8_t _priority;        // 0-7
    bool _dir;                // Direction bit: set on frames sent by the accepting side (or allocation responses)
    uint8_t _src;             // Sender node ID, 0 if the identifier carries none (allocation request)
    uint8_t _dst;             // Receiver node ID, 0 for multicast, beacon and allocation response
    uint32_t _discriminator;  // Allocation request only
} _z_can_id_fields_t;

uint32_t _z_can_id_multicast(uint8_t priority, uint8_t src);
uint32_t _z_can_id_compact(uint8_t priority, bool router_to_client, uint8_t client);
uint32_t _z_can_id_unicast(uint8_t priority, bool dir, uint8_t src, uint8_t dst);
uint32_t _z_can_id_beacon(void);
uint32_t _z_can_id_alloc_request(const uint8_t uid[_Z_CAN_UID_SIZE]);
uint32_t _z_can_id_alloc_response(uint8_t allocator);

// Returns the identifier with its priority replaced.
uint32_t _z_can_id_with_priority(uint32_t id, uint8_t priority);

// Parses an identifier. Returns false for an identifier that receivers must
// ignore: a 29-bit one with an unknown Kind or with reserved bits set.
// For a compact unicast frame, _src and _dst are the actual sender and
// receiver (the bus router being 127).
bool _z_can_id_parse(uint32_t id, _z_can_id_fields_t *out);

/*------------------ CRCs ------------------*/
uint16_t _z_can_crc16(const uint8_t *data, size_t len);  // CRC-16/CCITT-FALSE
uint32_t _z_can_crc32(const uint8_t *data, size_t len);  // CRC-32 (IEEE 802.3)

/*------------------ Segmentation ------------------*/
#define _Z_CAN_HDR_SOT 0x80u
#define _Z_CAN_HDR_EOT 0x40u
#define _Z_CAN_HDR_INDEX_MASK 0x3Fu

// Smallest valid CAN FD data length that holds `len` bytes (len <= 64).
uint8_t _z_can_fd_len(size_t len);

// Number of frames a datagram of `len` bytes takes, 0 if it exceeds the MTU.
size_t _z_can_frame_count(size_t len);

// Writes frame `index` of a datagram into `out` (64 bytes), padding included,
// and returns its length. `crc` is _z_can_crc16() of the datagram, only used
// for a multi-frame datagram. Returns 0 if `index` is out of range.
size_t _z_can_encode_frame(const uint8_t *dgram, size_t len, uint16_t crc, size_t index, uint8_t out[_Z_CAN_FRAME_MAX]);

/*------------------ Reassembly ------------------*/
// A reassembly slot holds one multi-frame datagram in progress, and costs
// about _Z_CAN_MTU bytes. Single-frame datagrams need none. A receiver that
// runs out of slots evicts the datagram idle the longest.
//
// Z_CAN_RX_SLOTS is the number of slots of a link that hears many senders: the
// multicast transport, and a unicast listener while it accepts sessions.
#ifndef Z_CAN_RX_SLOTS
#define Z_CAN_RX_SLOTS 4
#endif
// Z_CAN_RX_SLOTS_UNICAST is the number of slots of a unicast session, which
// hears one sender (for a compact client, the bus router). A sender sends one
// datagram at a time per identifier, but may interleave priorities.
#ifndef Z_CAN_RX_SLOTS_UNICAST
#define Z_CAN_RX_SLOTS_UNICAST 1
#endif

typedef struct {
    uint32_t _id;    // Identifier of the datagram in progress
    uint32_t _last;  // Tick of the last frame received, for eviction
    uint16_t _len;   // Declared length
    uint16_t _got;   // Bytes received
    uint16_t _crc;   // Declared CRC
    uint8_t _next;   // Next expected index
    bool _active;
    uint8_t _buf[_Z_CAN_MTU];
} _z_can_rx_slot_t;

typedef struct {
    _z_can_rx_slot_t *_slots;
    uint8_t _nslots;
    uint8_t _own;  // Own node ID: frames from it are dropped. 0 to keep all
    uint32_t _tick;
} _z_can_rx_t;

typedef enum {
    _Z_CAN_RX_PENDING = 0,  // Frame accepted, the datagram is not complete yet
    _Z_CAN_RX_DONE = 1,     // A datagram is complete
    _Z_CAN_RX_DROPPED = 2,  // Frame ignored or a datagram discarded
} _z_can_rx_result_t;

void _z_can_rx_init(_z_can_rx_t *rx, _z_can_rx_slot_t *slots, uint8_t nslots, uint8_t own);
void _z_can_rx_reset(_z_can_rx_t *rx);

// Feeds one received frame. On _Z_CAN_RX_DONE, `*out` and `*out_len` give the
// datagram, valid until the next call. They point into `data` for a
// single-frame datagram, and into the reassembly state otherwise.
_z_can_rx_result_t _z_can_rx_frame(_z_can_rx_t *rx, uint32_t id, const uint8_t *data, size_t len, const uint8_t **out,
                                   size_t *out_len);

/*------------------ Link-level messages ------------------*/
#define _Z_CAN_MSG_ALLOC_REQUEST 0x01u
#define _Z_CAN_MSG_ALLOC_RESPONSE 0x02u
#define _Z_CAN_MSG_BEACON 0x03u

#define _Z_CAN_BEACON_SIZE 3u
#define _Z_CAN_BEACON_FLAG_ALLOCATOR 0x01u
#define _Z_CAN_ALLOC_SIZE 19u

size_t _z_can_beacon_encode(uint8_t out[_Z_CAN_BEACON_SIZE], uint8_t flags);
bool _z_can_beacon_decode(const uint8_t *data, size_t len, uint8_t *version, uint8_t *flags);

size_t _z_can_alloc_encode(uint8_t out[_Z_CAN_ALLOC_SIZE], uint8_t msg, const uint8_t uid[_Z_CAN_UID_SIZE],
                           uint16_t node);
bool _z_can_alloc_decode(const uint8_t *data, size_t len, uint8_t *msg, uint8_t uid[_Z_CAN_UID_SIZE], uint16_t *node);

/*------------------ Allocator ------------------*/
// The bus's node ID allocator, as a state machine with the time passed in, in
// milliseconds from any origin (wrapping is handled).
//
// A node ID is in use from when it is assigned or heard until nothing has been
// heard from it for _Z_CAN_ID_HOLD_MS. Only dynamic IDs are handed out, never
// one in use. A repeated request from a unique ID whose node ID has not been
// heard yet gets the same ID; one whose node ID has been heard is a restarted
// device and gets another.
#define _Z_CAN_ID_HOLD_MS 30000u

typedef struct {
    uint32_t _last;  // When last heard or assigned
    bool _active;    // Heard or assigned at least once
    bool _heard;     // Heard since assigned
    bool _has_uid;   // Assigned to _uid by this allocator, not yet superseded
    uint8_t _uid[_Z_CAN_UID_SIZE];
} _z_can_alloc_entry_t;

typedef struct {
    _z_can_alloc_entry_t _nodes[_Z_CAN_NODE_MAX + 1u];
    uint8_t _own;  // The allocator's own node ID, always in use
} _z_can_allocator_t;

void _z_can_allocator_init(_z_can_allocator_t *a, uint8_t own);
// Records that a frame from `node` was heard on the bus.
void _z_can_allocator_heard(_z_can_allocator_t *a, uint8_t node, uint32_t now_ms);
bool _z_can_allocator_in_use(const _z_can_allocator_t *a, uint8_t node, uint32_t now_ms);
// Handles a request. Returns true and the node ID to answer with, or false
// when no node ID is free (the allocator does not answer).
bool _z_can_allocator_request(_z_can_allocator_t *a, const uint8_t uid[_Z_CAN_UID_SIZE], uint16_t preferred,
                              uint32_t now_ms, uint8_t *node);

#endif /* Z_FEATURE_LINK_CAN == 1 */

#ifdef __cplusplus
}
#endif

#endif /* ZENOH_PICO_LINK_TRANSPORT_CAN_CODEC_H */
