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

#include "zenoh-pico/link/transport/can_codec.h"

#include <string.h>

#if Z_FEATURE_LINK_CAN == 1

/*------------------ Identifiers ------------------*/
uint32_t _z_can_id_multicast(uint8_t priority, uint8_t src) {
    return ((uint32_t)(priority & 0x7u) << _Z_CAN_STD_PRIO_SHIFT) | ((uint32_t)src & _Z_CAN_STD_SRC_MASK);
}

uint32_t _z_can_id_compact(uint8_t priority, bool router_to_client, uint8_t client) {
    return ((uint32_t)(priority & 0x7u) << _Z_CAN_STD_PRIO_SHIFT) | _Z_CAN_STD_UNICAST |
           (router_to_client ? _Z_CAN_STD_DIR : 0u) | ((uint32_t)client & _Z_CAN_STD_CLIENT_MASK);
}

static uint32_t _z_can_id_ext(uint8_t priority, uint8_t kind, bool dir, uint32_t low) {
    return _Z_CAN_ID_EXT | ((uint32_t)(priority & 0x7u) << _Z_CAN_EXT_PRIO_SHIFT) |
           ((uint32_t)(kind & 0x7u) << _Z_CAN_EXT_KIND_SHIFT) | (dir ? _Z_CAN_EXT_DIR : 0u) | low;
}

static uint32_t _z_can_id_nodes(uint8_t src, uint8_t dst) {
    return (((uint32_t)src & _Z_CAN_EXT_NODE_MASK) << _Z_CAN_EXT_SRC_SHIFT) | ((uint32_t)dst & _Z_CAN_EXT_NODE_MASK);
}

uint32_t _z_can_id_unicast(uint8_t priority, bool dir, uint8_t src, uint8_t dst) {
    return _z_can_id_ext(priority, _Z_CAN_KIND_SESSION, dir, _z_can_id_nodes(src, dst));
}

uint32_t _z_can_id_beacon(void) {
    return _z_can_id_ext(_Z_CAN_PRIO_LOWEST, _Z_CAN_KIND_BEACON, true, _z_can_id_nodes(_Z_CAN_NODE_ROUTER, 0));
}

uint32_t _z_can_id_alloc_request(const uint8_t uid[_Z_CAN_UID_SIZE]) {
    uint32_t disc = _z_can_crc32(uid, _Z_CAN_UID_SIZE) & _Z_CAN_EXT_DISCRIMINATOR_MASK;
    return _z_can_id_ext(_Z_CAN_PRIO_LOWEST, _Z_CAN_KIND_ALLOC, false, disc);
}

uint32_t _z_can_id_alloc_response(uint8_t allocator) {
    return _z_can_id_ext(_Z_CAN_PRIO_LOWEST, _Z_CAN_KIND_ALLOC, true, _z_can_id_nodes(allocator, 0));
}

uint32_t _z_can_id_with_priority(uint32_t id, uint8_t priority) {
    if ((id & _Z_CAN_ID_EXT) != 0u) {
        return (id & ~(0x7u << _Z_CAN_EXT_PRIO_SHIFT)) | ((uint32_t)(priority & 0x7u) << _Z_CAN_EXT_PRIO_SHIFT);
    }
    return (id & ~(0x7u << _Z_CAN_STD_PRIO_SHIFT)) | ((uint32_t)(priority & 0x7u) << _Z_CAN_STD_PRIO_SHIFT);
}

bool _z_can_id_parse(uint32_t id, _z_can_id_fields_t *out) {
    memset(out, 0, sizeof(*out));
    if ((id & _Z_CAN_ID_EXT) == 0u) {
        uint32_t v = id & _Z_CAN_ID_STD_MASK;
        out->_priority = (uint8_t)(v >> _Z_CAN_STD_PRIO_SHIFT);
        if ((v & _Z_CAN_STD_UNICAST) == 0u) {
            out->_type = _Z_CAN_FRAME_MULTICAST;
            out->_src = (uint8_t)(v & _Z_CAN_STD_SRC_MASK);
        } else {
            uint8_t client = (uint8_t)(v & _Z_CAN_STD_CLIENT_MASK);
            out->_type = _Z_CAN_FRAME_COMPACT;
            out->_dir = (v & _Z_CAN_STD_DIR) != 0u;
            out->_src = out->_dir ? (uint8_t)_Z_CAN_NODE_ROUTER : client;
            out->_dst = out->_dir ? client : (uint8_t)_Z_CAN_NODE_ROUTER;
        }
        return true;
    }

    uint32_t v = id & _Z_CAN_ID_EXT_MASK;
    uint8_t kind = (uint8_t)((v & _Z_CAN_EXT_KIND_MASK) >> _Z_CAN_EXT_KIND_SHIFT);
    out->_priority = (uint8_t)(v >> _Z_CAN_EXT_PRIO_SHIFT);
    out->_dir = (v & _Z_CAN_EXT_DIR) != 0u;
    if ((kind == _Z_CAN_KIND_ALLOC) && !out->_dir) {
        // An allocation request carries a discriminator instead of node IDs.
        out->_type = _Z_CAN_FRAME_ALLOC;
        out->_discriminator = v & _Z_CAN_EXT_DISCRIMINATOR_MASK;
        return true;
    }
    if ((v & _Z_CAN_EXT_RESERVED_MASK) != 0u) {
        return false;
    }
    switch (kind) {
        case _Z_CAN_KIND_SESSION:
            out->_type = _Z_CAN_FRAME_UNICAST;
            break;
        case _Z_CAN_KIND_ALLOC:
            out->_type = _Z_CAN_FRAME_ALLOC;
            break;
        case _Z_CAN_KIND_BEACON:
            out->_type = _Z_CAN_FRAME_BEACON;
            break;
        default:
            return false;
    }
    out->_src = (uint8_t)((v >> _Z_CAN_EXT_SRC_SHIFT) & _Z_CAN_EXT_NODE_MASK);
    out->_dst = (uint8_t)(v & _Z_CAN_EXT_NODE_MASK);
    return true;
}

/*------------------ CRCs ------------------*/
uint16_t _z_can_crc16(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (uint8_t b = 0; b < 8u; b++) {
            crc = ((crc & 0x8000u) != 0u) ? (uint16_t)((uint16_t)(crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

uint32_t _z_can_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (uint8_t b = 0; b < 8u; b++) {
            crc = ((crc & 1u) != 0u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

/*------------------ Segmentation ------------------*/
uint8_t _z_can_fd_len(size_t len) {
    static const uint8_t lens[] = {8, 12, 16, 20, 24, 32, 48, 64};
    if (len <= 8u) {
        return (uint8_t)len;
    }
    for (size_t i = 0; i < sizeof(lens); i++) {
        if (len <= lens[i]) {
            return lens[i];
        }
    }
    return 0;
}

size_t _z_can_frame_count(size_t len) {
    if (len > _Z_CAN_MTU) {
        return 0;
    }
    if (len <= _Z_CAN_SINGLE_MAX) {
        return 1;
    }
    size_t rest = len - _Z_CAN_FIRST_PAYLOAD;
    return 1u + (rest + _Z_CAN_NEXT_PAYLOAD - 1u) / _Z_CAN_NEXT_PAYLOAD;
}

size_t _z_can_encode_frame(const uint8_t *dgram, size_t len, uint16_t crc, size_t index,
                           uint8_t out[_Z_CAN_FRAME_MAX]) {
    size_t count = _z_can_frame_count(len);
    if (index >= count) {
        return 0;
    }
    size_t n;
    if (count == 1u) {
        out[0] = _Z_CAN_HDR_SOT | _Z_CAN_HDR_EOT;
        out[1] = (uint8_t)len;
        if (len > 0u) {
            memcpy(&out[2], dgram, len);
        }
        n = len + 2u;
    } else if (index == 0u) {
        out[0] = _Z_CAN_HDR_SOT;
        out[1] = (uint8_t)(len & 0xFFu);
        out[2] = (uint8_t)(len >> 8);
        out[3] = (uint8_t)(crc & 0xFFu);
        out[4] = (uint8_t)(crc >> 8);
        memcpy(&out[5], dgram, _Z_CAN_FIRST_PAYLOAD);
        n = _Z_CAN_FRAME_MAX;
    } else {
        size_t off = _Z_CAN_FIRST_PAYLOAD + (index - 1u) * _Z_CAN_NEXT_PAYLOAD;
        size_t chunk = len - off;
        if (chunk > _Z_CAN_NEXT_PAYLOAD) {
            chunk = _Z_CAN_NEXT_PAYLOAD;
        }
        out[0] = (uint8_t)(index & _Z_CAN_HDR_INDEX_MASK);
        if (index == count - 1u) {
            out[0] |= _Z_CAN_HDR_EOT;
        }
        memcpy(&out[1], &dgram[off], chunk);
        n = chunk + 1u;
    }
    size_t padded = _z_can_fd_len(n);
    if (padded > n) {
        memset(&out[n], 0, padded - n);
    }
    return padded;
}

/*------------------ Reassembly ------------------*/
void _z_can_rx_init(_z_can_rx_t *rx, _z_can_rx_slot_t *slots, uint8_t nslots, uint8_t own) {
    rx->_slots = slots;
    rx->_nslots = nslots;
    rx->_own = own;
    rx->_tick = 0;
    _z_can_rx_reset(rx);
}

void _z_can_rx_reset(_z_can_rx_t *rx) {
    for (uint8_t i = 0; i < rx->_nslots; i++) {
        rx->_slots[i]._active = false;
    }
}

static _z_can_rx_slot_t *_z_can_rx_find(_z_can_rx_t *rx, uint32_t id) {
    for (uint8_t i = 0; i < rx->_nslots; i++) {
        if (rx->_slots[i]._active && (rx->_slots[i]._id == id)) {
            return &rx->_slots[i];
        }
    }
    return NULL;
}

// A free slot, or the one whose datagram has been idle the longest.
static _z_can_rx_slot_t *_z_can_rx_take(_z_can_rx_t *rx) {
    _z_can_rx_slot_t *victim = NULL;
    for (uint8_t i = 0; i < rx->_nslots; i++) {
        _z_can_rx_slot_t *s = &rx->_slots[i];
        if (!s->_active) {
            return s;
        }
        if ((victim == NULL) || ((uint32_t)(rx->_tick - s->_last) > (uint32_t)(rx->_tick - victim->_last))) {
            victim = s;
        }
    }
    return victim;
}

_z_can_rx_result_t _z_can_rx_frame(_z_can_rx_t *rx, uint32_t id, const uint8_t *data, size_t len, const uint8_t **out,
                                   size_t *out_len) {
    _z_can_id_fields_t f;
    if ((len == 0u) || (len > _Z_CAN_FRAME_MAX) || !_z_can_id_parse(id, &f)) {
        return _Z_CAN_RX_DROPPED;
    }
    if ((rx->_own != 0u) && (f._src == rx->_own)) {
        return _Z_CAN_RX_DROPPED;
    }
    rx->_tick++;

    uint8_t hdr = data[0];
    uint8_t index = hdr & _Z_CAN_HDR_INDEX_MASK;
    _z_can_rx_slot_t *slot = _z_can_rx_find(rx, id);

    if ((hdr & _Z_CAN_HDR_SOT) != 0u) {
        // A new datagram on this identifier discards any incomplete one.
        if (slot != NULL) {
            slot->_active = false;
        }
        if (index != 0u) {
            return _Z_CAN_RX_DROPPED;
        }
        if ((hdr & _Z_CAN_HDR_EOT) != 0u) {
            // Single-frame datagram
            if ((len < 2u) || (data[1] > _Z_CAN_SINGLE_MAX) || ((size_t)data[1] + 2u > len)) {
                return _Z_CAN_RX_DROPPED;
            }
            *out = &data[2];
            *out_len = data[1];
            return _Z_CAN_RX_DONE;
        }
        // First frame of a multi-frame datagram
        if (len < 5u) {
            return _Z_CAN_RX_DROPPED;
        }
        uint16_t dlen = (uint16_t)(data[1] | ((uint16_t)data[2] << 8));
        if ((dlen <= _Z_CAN_SINGLE_MAX) || (dlen > _Z_CAN_MTU)) {
            return _Z_CAN_RX_DROPPED;
        }
        size_t chunk = len - 5u;
        if (chunk > _Z_CAN_FIRST_PAYLOAD) {
            chunk = _Z_CAN_FIRST_PAYLOAD;
        }
        if (rx->_nslots == 0u) {
            return _Z_CAN_RX_DROPPED;
        }
        slot = _z_can_rx_take(rx);
        slot->_id = id;
        slot->_len = dlen;
        slot->_crc = (uint16_t)(data[3] | ((uint16_t)data[4] << 8));
        slot->_got = (uint16_t)chunk;
        slot->_next = 1;
        slot->_last = rx->_tick;
        slot->_active = true;
        memcpy(slot->_buf, &data[5], chunk);
        return _Z_CAN_RX_PENDING;
    }

    // Middle or last frame
    if (slot == NULL) {
        return _Z_CAN_RX_DROPPED;
    }
    if (index != slot->_next) {
        slot->_active = false;
        return _Z_CAN_RX_DROPPED;
    }
    size_t remaining = (size_t)slot->_len - slot->_got;
    size_t chunk = len - 1u;
    if ((hdr & _Z_CAN_HDR_EOT) != 0u) {
        // Trailing bytes beyond the declared length are padding.
        slot->_active = false;
        if ((remaining == 0u) || (chunk < remaining)) {
            return _Z_CAN_RX_DROPPED;
        }
        memcpy(&slot->_buf[slot->_got], &data[1], remaining);
        if (_z_can_crc16(slot->_buf, slot->_len) != slot->_crc) {
            return _Z_CAN_RX_DROPPED;
        }
        *out = slot->_buf;
        *out_len = slot->_len;
        return _Z_CAN_RX_DONE;
    }
    if (chunk >= remaining) {
        // A middle frame cannot complete the datagram.
        slot->_active = false;
        return _Z_CAN_RX_DROPPED;
    }
    memcpy(&slot->_buf[slot->_got], &data[1], chunk);
    slot->_got = (uint16_t)(slot->_got + chunk);
    slot->_next = (uint8_t)(slot->_next + 1u);
    slot->_last = rx->_tick;
    if (slot->_next > _Z_CAN_HDR_INDEX_MASK) {
        slot->_active = false;
        return _Z_CAN_RX_DROPPED;
    }
    return _Z_CAN_RX_PENDING;
}

/*------------------ Link-level messages ------------------*/
size_t _z_can_beacon_encode(uint8_t out[_Z_CAN_BEACON_SIZE], uint8_t flags) {
    out[0] = _Z_CAN_MSG_BEACON;
    out[1] = _Z_CAN_PROTOCOL_VERSION;
    out[2] = flags;
    return _Z_CAN_BEACON_SIZE;
}

bool _z_can_beacon_decode(const uint8_t *data, size_t len, uint8_t *version, uint8_t *flags) {
    if ((len < _Z_CAN_BEACON_SIZE) || (data[0] != _Z_CAN_MSG_BEACON)) {
        return false;
    }
    *version = data[1];
    *flags = data[2];
    return true;
}

size_t _z_can_alloc_encode(uint8_t out[_Z_CAN_ALLOC_SIZE], uint8_t msg, const uint8_t uid[_Z_CAN_UID_SIZE],
                           uint16_t node) {
    out[0] = msg;
    memcpy(&out[1], uid, _Z_CAN_UID_SIZE);
    out[17] = (uint8_t)(node & 0xFFu);
    out[18] = (uint8_t)(node >> 8);
    return _Z_CAN_ALLOC_SIZE;
}

bool _z_can_alloc_decode(const uint8_t *data, size_t len, uint8_t *msg, uint8_t uid[_Z_CAN_UID_SIZE], uint16_t *node) {
    if ((len < _Z_CAN_ALLOC_SIZE) ||
        ((data[0] != _Z_CAN_MSG_ALLOC_REQUEST) && (data[0] != _Z_CAN_MSG_ALLOC_RESPONSE))) {
        return false;
    }
    *msg = data[0];
    memcpy(uid, &data[1], _Z_CAN_UID_SIZE);
    *node = (uint16_t)(data[17] | ((uint16_t)data[18] << 8));
    return true;
}

/*------------------ Allocator ------------------*/
void _z_can_allocator_init(_z_can_allocator_t *a, uint8_t own) {
    memset(a, 0, sizeof(*a));
    a->_own = own;
}

void _z_can_allocator_heard(_z_can_allocator_t *a, uint8_t node, uint32_t now_ms) {
    if ((node == 0u) || (node > _Z_CAN_NODE_MAX)) {
        return;
    }
    _z_can_alloc_entry_t *e = &a->_nodes[node];
    e->_active = true;
    e->_heard = true;
    e->_last = now_ms;
}

bool _z_can_allocator_in_use(const _z_can_allocator_t *a, uint8_t node, uint32_t now_ms) {
    if (node == a->_own) {
        return true;
    }
    const _z_can_alloc_entry_t *e = &a->_nodes[node];
    return e->_active && ((uint32_t)(now_ms - e->_last) < _Z_CAN_ID_HOLD_MS);
}

bool _z_can_allocator_request(_z_can_allocator_t *a, const uint8_t uid[_Z_CAN_UID_SIZE], uint16_t preferred,
                              uint32_t now_ms, uint8_t *node) {
    for (uint8_t n = _Z_CAN_NODE_DYN_MIN; n <= _Z_CAN_NODE_DYN_MAX; n++) {
        _z_can_alloc_entry_t *e = &a->_nodes[n];
        if (!e->_has_uid || (memcmp(e->_uid, uid, _Z_CAN_UID_SIZE) != 0)) {
            continue;
        }
        if (!e->_heard && _z_can_allocator_in_use(a, n, now_ms)) {
            // A repeat: the response was lost.
            e->_last = now_ms;
            *node = n;
            return true;
        }
        // A restarted device (or a stale assignment): its old node ID stays in
        // use until it has been quiet for the hold time.
        e->_has_uid = false;
    }

    uint8_t chosen = 0;
    if ((preferred >= _Z_CAN_NODE_DYN_MIN) && (preferred <= _Z_CAN_NODE_DYN_MAX) &&
        !_z_can_allocator_in_use(a, (uint8_t)preferred, now_ms)) {
        chosen = (uint8_t)preferred;
    }
    for (uint8_t n = _Z_CAN_NODE_DYN_MIN; (chosen == 0u) && (n <= _Z_CAN_NODE_DYN_MAX); n++) {
        if (!_z_can_allocator_in_use(a, n, now_ms)) {
            chosen = n;
        }
    }
    if (chosen == 0u) {
        return false;
    }
    _z_can_alloc_entry_t *e = &a->_nodes[chosen];
    e->_active = true;
    e->_heard = false;
    e->_last = now_ms;
    e->_has_uid = true;
    memcpy(e->_uid, uid, _Z_CAN_UID_SIZE);
    *node = chosen;
    return true;
}

#endif /* Z_FEATURE_LINK_CAN == 1 */
