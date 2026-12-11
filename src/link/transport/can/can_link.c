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

// The CAN link over a platform's raw frames: sockets for each mode, datagram
// segmentation and reassembly, accepting sessions, and this node's ID.

#include <stdlib.h>
#include <string.h>

#include "zenoh-pico/link/config/can.h"
#include "zenoh-pico/link/transport/can.h"
#include "zenoh-pico/protocol/definitions/core.h"
#include "zenoh-pico/protocol/definitions/transport.h"
#include "zenoh-pico/system/common/platform.h"
#include "zenoh-pico/utils/logging.h"

#if Z_FEATURE_LINK_CAN == 1

#define _Z_CAN_EXT_NO_PRIO_MASK (_Z_CAN_ID_EXT | (_Z_CAN_ID_EXT_MASK & ~(0x7u << _Z_CAN_EXT_PRIO_SHIFT)))
#define _Z_CAN_EXT_NO_SRC_MASK \
    (_Z_CAN_ID_EXT | _Z_CAN_EXT_KIND_MASK | _Z_CAN_EXT_DIR | _Z_CAN_EXT_RESERVED_MASK | _Z_CAN_EXT_NODE_MASK)
#define _Z_CAN_STD_NO_PRIO_MASK (_Z_CAN_ID_EXT | 0x0FFu)

/*------------------ Addresses and configuration ------------------*/
static bool _z_can_parse_u32(const char *s, size_t n, uint32_t *out) {
    if (n == 0u) {
        return false;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if ((s[i] < '0') || (s[i] > '9') || (v > 429496728u)) {
            return false;
        }
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    *out = v;
    return true;
}

z_result_t _z_can_parse_address(const _z_string_t *address, char iface[_Z_CAN_IFACE_MAX], uint8_t *kind,
                                uint8_t *node) {
    const char *s = _z_string_data(address);
    size_t len = _z_string_len(address);
    const char *colon = (s == NULL) ? NULL : (const char *)memchr(s, ':', len);
    size_t iface_len = (colon == NULL) ? len : (size_t)(colon - s);
    if ((iface_len == 0u) || (iface_len >= _Z_CAN_IFACE_MAX)) {
        _Z_ERROR("CAN: invalid interface in locator address '%.*s'", (int)len, (s == NULL) ? "" : s);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
    }
    memcpy(iface, s, iface_len);
    iface[iface_len] = '\0';
    *node = 0;
    if (colon == NULL) {
        *kind = _Z_CAN_ADDR_LISTEN;
        return _Z_RES_OK;
    }
    const char *rest = colon + 1;
    size_t rest_len = len - iface_len - 1u;
    if ((rest_len == 9u) && (strncmp(rest, "multicast", 9) == 0)) {
        *kind = _Z_CAN_ADDR_MULTICAST;
        return _Z_RES_OK;
    }
    uint32_t v = 0;
    if (!_z_can_parse_u32(rest, rest_len, &v) || (v < 1u) || (v > _Z_CAN_NODE_MAX)) {
        _Z_ERROR("CAN: invalid node in locator address '%.*s' (expected 1-127 or 'multicast')", (int)len, s);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
    }
    *kind = _Z_CAN_ADDR_NODE;
    *node = (uint8_t)v;
    return _Z_RES_OK;
}

static int _z_can_hex(char c) {
    if ((c >= '0') && (c <= '9')) {
        return c - '0';
    }
    if ((c >= 'a') && (c <= 'f')) {
        return c - 'a' + 10;
    }
    if ((c >= 'A') && (c <= 'F')) {
        return c - 'A' + 10;
    }
    return -1;
}

typedef struct {
    uint8_t _id;  // 0 for auto
    bool _has_uid;
    uint8_t _uid[_Z_CAN_UID_SIZE];
    bool _allocator;
    uint32_t _bitrate;
    uint32_t _dbitrate;
} _z_can_cfg_t;

static z_result_t _z_can_parse_config(const _z_str_intmap_t *config, _z_can_cfg_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    const char *v = _z_str_intmap_get(config, CAN_CONFIG_ID_KEY);
    if ((v != NULL) && (strcmp(v, "auto") != 0)) {
        uint32_t id = 0;
        if (!_z_can_parse_u32(v, strlen(v), &id) || (id < _Z_CAN_NODE_STATIC_MIN) || (id > _Z_CAN_NODE_MAX)) {
            _Z_ERROR("CAN: id must be 'auto' or a static node ID 64-127, not '%s'", v);
            _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
        }
        cfg->_id = (uint8_t)id;
    }
    v = _z_str_intmap_get(config, CAN_CONFIG_UID_KEY);
    if (v != NULL) {
        if (strlen(v) != 2u * _Z_CAN_UID_SIZE) {
            _Z_ERROR("CAN: uid must be 32 hex digits");
            _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
        }
        for (size_t i = 0; i < _Z_CAN_UID_SIZE; i++) {
            int hi = _z_can_hex(v[2u * i]);
            int lo = _z_can_hex(v[2u * i + 1u]);
            if ((hi < 0) || (lo < 0)) {
                _Z_ERROR("CAN: uid must be 32 hex digits");
                _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
            }
            cfg->_uid[i] = (uint8_t)((hi << 4) | lo);
        }
        cfg->_has_uid = true;
    }
    v = _z_str_intmap_get(config, CAN_CONFIG_ALLOCATOR_KEY);
    if ((v != NULL) && (strcmp(v, "true") == 0)) {
        if (cfg->_id == 0u) {
            _Z_ERROR("CAN: the bus's ID allocator needs a static node ID (id=64-127)");
            _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
        }
        cfg->_allocator = true;
    } else if ((v != NULL) && (strcmp(v, "false") != 0)) {
        _Z_ERROR("CAN: allocator must be 'true' or 'false', not '%s'", v);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
    }
    v = _z_str_intmap_get(config, CAN_CONFIG_BITRATE_KEY);
    if ((v != NULL) && !_z_can_parse_u32(v, strlen(v), &cfg->_bitrate)) {
        _Z_ERROR("CAN: invalid bitrate '%s'", v);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
    }
    v = _z_str_intmap_get(config, CAN_CONFIG_DBITRATE_KEY);
    if ((v != NULL) && !_z_can_parse_u32(v, strlen(v), &cfg->_dbitrate)) {
        _Z_ERROR("CAN: invalid dbitrate '%s'", v);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
    }
    return _Z_RES_OK;
}

/*------------------ Sockets ------------------*/
static _z_can_ctx_t *_z_can_ctx_new(const char *iface, _z_can_mode_t mode, uint8_t own, uint8_t nslots) {
    size_t size = sizeof(_z_can_ctx_t) + (size_t)nslots * sizeof(_z_can_rx_slot_t);
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)z_malloc(size);
    if (ctx == NULL) {
        return NULL;
    }
    memset(ctx, 0, sizeof(_z_can_ctx_t));
    _z_can_rx_init(&ctx->_rx, (_z_can_rx_slot_t *)(void *)(ctx + 1), nslots, own);
    ctx->_mode = (uint8_t)mode;
    ctx->_own = own;
    ctx->_blocking = true;
    (void)strncpy(ctx->_iface, iface, sizeof(ctx->_iface) - 1u);
    return ctx;
}

static void _z_can_service_release(const char *iface, uint8_t roles);

static void _z_can_ctx_free(_z_can_ctx_t *ctx) {
    if (ctx->_service_roles != 0u) {
        _z_can_service_release(ctx->_iface, ctx->_service_roles);
    }
    if (ctx->_listener != NULL) {
        ctx->_listener->_sessions[ctx->_peer] = 0;
    }
    if (ctx->_sessions != NULL) {
        z_free((void *)ctx->_sessions);
    }
    if (ctx->_pending != NULL) {
        z_free(ctx->_pending);
    }
    z_free(ctx);
}

static void _z_can_add_filter(_z_can_ctx_t *ctx, uint32_t id, uint32_t mask) {
    ctx->_filters[ctx->_nfilters]._id = id & mask;
    ctx->_filters[ctx->_nfilters]._mask = mask;
    ctx->_nfilters++;
}

static bool _z_can_matches(const _z_can_ctx_t *ctx, uint32_t id) {
    for (uint8_t i = 0; i < ctx->_nfilters; i++) {
        if ((id & ctx->_filters[i]._mask) == ctx->_filters[i]._id) {
            return true;
        }
    }
    return false;
}

static bool _z_can_is_compact(uint8_t client, uint8_t router) {
    return (router == _Z_CAN_NODE_ROUTER) && (client >= _Z_CAN_NODE_DYN_MIN) && (client <= _Z_CAN_NODE_DYN_MAX);
}

// Sets what a unicast session socket sends and hears. `accepted` is true on
// the side that accepted the session, which sets the Direction bit.
static void _z_can_setup_unicast(_z_can_ctx_t *ctx, uint8_t peer, bool accepted) {
    uint8_t own = ctx->_own;
    ctx->_peer = peer;
    ctx->_nfilters = 0;
    if (!accepted && _z_can_is_compact(own, peer)) {
        ctx->_tx_id = _z_can_id_compact(0, false, own);
        _z_can_add_filter(ctx, _z_can_id_compact(0, true, own), _Z_CAN_STD_NO_PRIO_MASK);
    } else if (accepted && _z_can_is_compact(peer, own)) {
        ctx->_tx_id = _z_can_id_compact(0, true, peer);
        _z_can_add_filter(ctx, _z_can_id_compact(0, false, peer), _Z_CAN_STD_NO_PRIO_MASK);
    } else {
        ctx->_tx_id = _z_can_id_unicast(0, accepted, own, peer);
        _z_can_add_filter(ctx, _z_can_id_unicast(0, !accepted, peer, own), _Z_CAN_EXT_NO_PRIO_MASK);
    }
}

static void _z_can_setup_listen(_z_can_ctx_t *ctx) {
    ctx->_nfilters = 0;
    _z_can_add_filter(ctx, _z_can_id_unicast(0, false, 0, ctx->_own), _Z_CAN_EXT_NO_SRC_MASK);
    if (ctx->_own == _Z_CAN_NODE_ROUTER) {
        _z_can_add_filter(ctx, _Z_CAN_STD_UNICAST, _Z_CAN_ID_EXT | _Z_CAN_STD_UNICAST | _Z_CAN_STD_DIR);
    }
}

static void _z_can_setup_multicast(_z_can_ctx_t *ctx) {
    ctx->_nfilters = 0;
    ctx->_tx_id = _z_can_id_multicast(0, ctx->_own);
    _z_can_add_filter(ctx, 0, _Z_CAN_ID_EXT | _Z_CAN_STD_UNICAST);
}

static z_result_t _z_can_ctx_open(_z_sys_net_socket_t *sock, _z_can_ctx_t *ctx, const _z_can_cfg_t *cfg) {
    memset(sock, 0, sizeof(*sock));
    sock->_can = ctx;
    z_result_t ret = _z_can_dev_open(sock, ctx->_iface, cfg->_bitrate, cfg->_dbitrate);
    if (ret != _Z_RES_OK) {
        sock->_can = NULL;
        _z_can_ctx_free(ctx);
    }
    return ret;
}

void _z_can_close(_z_sys_net_socket_t *sock) {
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock->_can;
    if (ctx == NULL) {
        return;
    }
    _z_can_dev_close(sock);
    sock->_can = NULL;
    _z_can_ctx_free(ctx);
}

void _z_can_set_blocking(const _z_sys_net_socket_t *sock, bool blocking) {
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock->_can;
    if (ctx != NULL) {
        ctx->_blocking = blocking;
    }
}

/*------------------ Datagrams ------------------*/
static z_result_t _z_can_send_datagram(const _z_sys_net_socket_t *sock, uint32_t id, const uint8_t *ptr, size_t len) {
    size_t count = _z_can_frame_count(len);
    if (count == 0u) {
        _Z_ERROR("CAN: datagram of %zu bytes exceeds the MTU", len);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_TX_FAILED);
    }
    uint16_t crc = (count > 1u) ? _z_can_crc16(ptr, len) : 0u;
    z_clock_t deadline = z_clock_now();
    z_clock_advance_ms(&deadline, Z_CAN_TX_TIMEOUT_MS);
    uint8_t frame[_Z_CAN_FRAME_MAX];
    for (size_t i = 0; i < count; i++) {
        size_t n = _z_can_encode_frame(ptr, len, crc, i, frame);
        z_result_t ret = _z_can_dev_send(sock, id, frame, n, &deadline);
        if (ret != _Z_RES_OK) {
            if (i > 0u) {
                _Z_WARN("CAN: gave up after %zu of %zu frames of a datagram", i, count);
            }
            return ret;
        }
    }
    return _Z_RES_OK;
}

// Transport messages that keep a session alive go out as Control. Only Frame
// and Fragment carry Zenoh traffic, at the batch's priority.
static uint8_t _z_can_datagram_priority(const uint8_t *ptr, size_t len, uint8_t priority) {
    if (len == 0u) {
        return priority;
    }
    uint8_t mid = _Z_MID(ptr[0]);
    if ((mid == _Z_MID_T_FRAME) || (mid == _Z_MID_T_FRAGMENT)) {
        return priority;
    }
    return _Z_CAN_PRIO_CONTROL;
}

size_t _z_can_write(const _z_sys_net_socket_t *sock, uint8_t priority, const uint8_t *ptr, size_t len) {
    const _z_can_ctx_t *ctx = (const _z_can_ctx_t *)sock->_can;
    if (ctx == NULL) {
        return SIZE_MAX;
    }
    uint32_t id = _z_can_id_with_priority(ctx->_tx_id, _z_can_datagram_priority(ptr, len, priority));
    if (_z_can_send_datagram(sock, id, ptr, len) != _Z_RES_OK) {
        return SIZE_MAX;
    }
    return len;
}

// Reads frames until one completes a datagram on `ctx`, or none is left.
// On success, `*out` points to the datagram and `*src` is its sender.
static z_result_t _z_can_next_datagram(const _z_sys_net_socket_t *sock, _z_can_ctx_t *ctx, int32_t timeout_ms,
                                       uint8_t *frame, const uint8_t **out, size_t *out_len, uint32_t *out_id) {
    for (;;) {
        uint32_t id = 0;
        size_t flen = _Z_CAN_FRAME_MAX;
        z_result_t ret = _z_can_dev_recv(sock, &id, frame, &flen, timeout_ms);
        if (ret != _Z_RES_OK) {
            return ret;
        }
        if (!_z_can_matches(ctx, id)) {
            continue;
        }
        if (ctx->_sessions != NULL) {
            // A listener ignores the nodes it already has a session with.
            _z_can_id_fields_t f;
            if (!_z_can_id_parse(id, &f) || (ctx->_sessions[f._src] != 0u)) {
                continue;
            }
        }
        if (_z_can_rx_frame(&ctx->_rx, id, frame, flen, out, out_len) == _Z_CAN_RX_DONE) {
            *out_id = id;
            return _Z_RES_OK;
        }
    }
}

size_t _z_can_read(const _z_sys_net_socket_t *sock, uint8_t *ptr, size_t len, _z_slice_t *addr) {
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock->_can;
    if (ctx == NULL) {
        return SIZE_MAX;
    }
    if (ctx->_pending != NULL) {
        size_t n = ctx->_pending_len;
        if (n <= len) {
            memcpy(ptr, ctx->_pending, n);
        }
        z_free(ctx->_pending);
        ctx->_pending = NULL;
        ctx->_pending_len = 0;
        if (n <= len) {
            return n;
        }
    }
    uint8_t frame[_Z_CAN_FRAME_MAX];
    for (;;) {
        const uint8_t *out = NULL;
        size_t out_len = 0;
        uint32_t id = 0;
        if (_z_can_next_datagram(sock, ctx, -1, frame, &out, &out_len, &id) != _Z_RES_OK) {
            return SIZE_MAX;
        }
        if (out_len > len) {
            _Z_WARN("CAN: dropping a %zu byte datagram that does not fit a %zu byte buffer", out_len, len);
            continue;
        }
        memcpy(ptr, out, out_len);
        if ((addr != NULL) && (addr->start != NULL) && (addr->len >= 1u)) {
            _z_can_id_fields_t f;
            (void)_z_can_id_parse(id, &f);
            *(uint8_t *)addr->start = f._src;
            addr->len = 1;
        }
        return out_len;
    }
}

z_result_t _z_can_accept(const _z_sys_net_socket_t *listener, _z_sys_net_socket_t *out) {
    _z_can_ctx_t *lctx = (_z_can_ctx_t *)listener->_can;
    if ((lctx == NULL) || (lctx->_mode != _Z_CAN_MODE_LISTEN)) {
        _Z_ERROR_RETURN(_Z_ERR_INVALID);
    }
    uint8_t frame[_Z_CAN_FRAME_MAX];
    for (;;) {
        const uint8_t *dgram = NULL;
        size_t dlen = 0;
        uint32_t id = 0;
        z_result_t ret = _z_can_next_datagram(listener, lctx, 0, frame, &dgram, &dlen, &id);
        if (ret == _Z_NO_DATA_PROCESSED) {
            return ret;
        } else if (ret != _Z_RES_OK) {
            _Z_ERROR_RETURN(_Z_ERR_INVALID);
        }
        _z_can_id_fields_t f;
        (void)_z_can_id_parse(id, &f);
        // A node uses compact unicast to the bus router exactly when its node ID
        // is dynamic. A session in the other format is not one we would answer.
        if (_z_can_is_compact(f._src, lctx->_own) != (f._type == _Z_CAN_FRAME_COMPACT)) {
            continue;
        }
        _z_can_ctx_t *ctx = _z_can_ctx_new(lctx->_iface, _Z_CAN_MODE_UNICAST, lctx->_own, Z_CAN_RX_SLOTS_UNICAST);
        if (ctx == NULL) {
            _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
        }
        _z_can_setup_unicast(ctx, f._src, true);
        ctx->_pending = (uint8_t *)z_malloc(dlen > 0u ? dlen : 1u);
        if (ctx->_pending == NULL) {
            _z_can_ctx_free(ctx);
            _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
        }
        memcpy(ctx->_pending, dgram, dlen);
        ctx->_pending_len = dlen;
        _z_can_cfg_t cfg = {0};
        _Z_RETURN_IF_ERR(_z_can_ctx_open(out, ctx, &cfg));
        ctx->_listener = lctx;
        lctx->_sessions[f._src] = 1;
        _Z_DEBUG("CAN: accepted a session from node %u", (unsigned)f._src);
        return _Z_RES_OK;
    }
}

/*------------------ This node's ID ------------------*/
// The node ID of this process on each interface, shared by all its links there.
typedef struct _z_can_service_t _z_can_service_t;

typedef struct {
    char _iface[_Z_CAN_IFACE_MAX];
    uint8_t _node;
    // The bus services this process runs on the interface, and how many links want each.
    _z_can_service_t *_service;
    uint8_t _allocator_refs;
    uint8_t _beacon_refs;
} _z_can_iface_t;

static _z_can_iface_t _z_can_ifaces[Z_CAN_MAX_IFACES];

static _z_can_iface_t *_z_can_iface_find(const char *iface) {
    for (size_t i = 0; i < Z_CAN_MAX_IFACES; i++) {
        if ((_z_can_ifaces[i]._node != 0u) && (strcmp(_z_can_ifaces[i]._iface, iface) == 0)) {
            return &_z_can_ifaces[i];
        }
    }
    return NULL;
}

static z_result_t _z_can_raw_open(_z_sys_net_socket_t *sock, const char *iface, const _z_can_cfg_t *cfg,
                                  uint32_t filter_id, uint32_t filter_mask) {
    _z_can_ctx_t *ctx = _z_can_ctx_new(iface, _Z_CAN_MODE_RAW, 0, 0);
    if (ctx == NULL) {
        _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
    }
    _z_can_add_filter(ctx, filter_id, filter_mask);
    return _z_can_ctx_open(sock, ctx, cfg);
}

static uint32_t _z_can_remaining_ms(z_clock_t *deadline) {
    z_clock_t now = z_clock_now();
    return (uint32_t)zp_clock_elapsed_ms_since(deadline, &now);
}

// Requests a dynamic node ID from the bus's allocator.
static z_result_t _z_can_allocate(const char *iface, const _z_can_cfg_t *cfg, const uint8_t uid[_Z_CAN_UID_SIZE],
                                  uint8_t *node) {
    _z_sys_net_socket_t sock;
    _Z_RETURN_IF_ERR(_z_can_raw_open(
        &sock, iface, cfg, _z_can_id_alloc_response(0),
        _Z_CAN_ID_EXT | _Z_CAN_EXT_KIND_MASK | _Z_CAN_EXT_DIR | _Z_CAN_EXT_RESERVED_MASK | _Z_CAN_EXT_NODE_MASK));
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock._can;
    uint8_t request[_Z_CAN_ALLOC_SIZE];
    size_t request_len = _z_can_alloc_encode(request, _Z_CAN_MSG_ALLOC_REQUEST, uid, 0);
    uint32_t request_id = _z_can_id_alloc_request(uid);

    z_result_t ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
    z_clock_t give_up = z_clock_now();
    z_clock_advance_ms(&give_up, Z_CAN_ALLOC_TIMEOUT_MS);
    while ((ret != _Z_RES_OK) && (_z_can_remaining_ms(&give_up) > 0u)) {
        if (_z_can_send_datagram(&sock, request_id, request, request_len) != _Z_RES_OK) {
            _Z_DEBUG("CAN: could not send a node ID request");
        }
        z_clock_t next = z_clock_now();
        z_clock_advance_ms(&next, 600u + (z_random_u32() % 400u));
        uint8_t frame[_Z_CAN_FRAME_MAX];
        uint32_t wait;
        while ((ret != _Z_RES_OK) && ((wait = _z_can_remaining_ms(&next)) > 0u)) {
            const uint8_t *dgram = NULL;
            size_t dlen = 0;
            uint32_t id = 0;
            if (_z_can_next_datagram(&sock, ctx, (int32_t)wait, frame, &dgram, &dlen, &id) != _Z_RES_OK) {
                continue;
            }
            uint8_t msg = 0;
            uint8_t ruid[_Z_CAN_UID_SIZE];
            uint16_t assigned = 0;
            if (_z_can_alloc_decode(dgram, dlen, &msg, ruid, &assigned) && (msg == _Z_CAN_MSG_ALLOC_RESPONSE) &&
                (memcmp(ruid, uid, _Z_CAN_UID_SIZE) == 0)) {
                if ((assigned >= _Z_CAN_NODE_DYN_MIN) && (assigned <= _Z_CAN_NODE_DYN_MAX)) {
                    *node = (uint8_t)assigned;
                    ret = _Z_RES_OK;
                } else {
                    // Only the dynamic pool may be allocated: keep requesting.
                    _Z_WARN("CAN: ignoring an allocation of node ID %u, outside the dynamic pool", (unsigned)assigned);
                }
            }
        }
    }
    _z_can_close(&sock);
    if (ret != _Z_RES_OK) {
        _Z_ERROR("CAN: no node ID from an allocator on '%s' after %u ms", iface, (unsigned)Z_CAN_ALLOC_TIMEOUT_MS);
    }
    return ret;
}

// Listens for another node already using a static node ID.
static z_result_t _z_can_check_static(const char *iface, const _z_can_cfg_t *cfg, uint8_t node) {
    _z_sys_net_socket_t sock;
    _Z_RETURN_IF_ERR(_z_can_raw_open(&sock, iface, cfg, 0, 0));
    z_result_t ret = _Z_RES_OK;
    z_clock_t deadline = z_clock_now();
    z_clock_advance_ms(&deadline, Z_CAN_STATIC_LISTEN_MS);
    uint32_t wait;
    while ((ret == _Z_RES_OK) && ((wait = _z_can_remaining_ms(&deadline)) > 0u)) {
        uint32_t id = 0;
        uint8_t frame[_Z_CAN_FRAME_MAX];
        size_t flen = sizeof(frame);
        if (_z_can_dev_recv(&sock, &id, frame, &flen, (int32_t)wait) != _Z_RES_OK) {
            continue;
        }
        _z_can_id_fields_t f;
        if (_z_can_id_parse(id, &f) && (f._src == node)) {
            _Z_ERROR("CAN: another node on '%s' uses node ID %u", iface, (unsigned)node);
            ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
        }
    }
    _z_can_close(&sock);
    return ret;
}

// This process's node ID on `iface`, requested or checked on first use.
static z_result_t _z_can_node_id(const char *iface, const _z_can_cfg_t *cfg, uint8_t *node) {
    _z_can_iface_t *entry = _z_can_iface_find(iface);
    if (entry != NULL) {
        if ((cfg->_id != 0u) && (cfg->_id != entry->_node)) {
            _Z_ERROR("CAN: this process is already node %u on '%s'", (unsigned)entry->_node, iface);
            _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
        }
        *node = entry->_node;
        return _Z_RES_OK;
    }
    for (size_t i = 0; (entry == NULL) && (i < Z_CAN_MAX_IFACES); i++) {
        if (_z_can_ifaces[i]._node == 0u) {
            entry = &_z_can_ifaces[i];
        }
    }
    if (entry == NULL) {
        _Z_ERROR("CAN: more than Z_CAN_MAX_IFACES (%d) interfaces", Z_CAN_MAX_IFACES);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
    }
    uint8_t id = cfg->_id;
    if (id == 0u) {
        uint8_t uid[_Z_CAN_UID_SIZE];
        if (cfg->_has_uid) {
            memcpy(uid, cfg->_uid, sizeof(uid));
        } else {
            _z_can_dev_default_uid(uid);
        }
        _Z_RETURN_IF_ERR(_z_can_allocate(iface, cfg, uid, &id));
        _Z_INFO("CAN: allocated node ID %u on '%s'", (unsigned)id, iface);
    } else {
        _Z_RETURN_IF_ERR(_z_can_check_static(iface, cfg, id));
    }
    (void)strncpy(entry->_iface, iface, sizeof(entry->_iface) - 1u);
    entry->_node = id;
    *node = id;
    return _Z_RES_OK;
}

/*------------------ Bus services: allocator and beacon ------------------*/
// A process runs at most one of each per interface, whichever of its links
// asks for them: the allocator for a link with allocator=true, the beacon for
// a link listening as the bus router (node 127). They share a thread and a
// socket that hears the whole bus.
#define _Z_CAN_ROLE_ALLOCATOR 0x01u
#define _Z_CAN_ROLE_BEACON 0x02u

#if Z_FEATURE_MULTI_THREAD == 1
struct _z_can_service_t {
    _z_sys_net_socket_t _sock;
    _z_task_t _task;
    volatile bool _stop;
    volatile uint8_t _roles;
    uint8_t _own;
    z_clock_t _origin;
    _z_can_allocator_t _allocator;
};

static void _z_can_service_frame(_z_can_service_t *svc, uint32_t id, const uint8_t *frame, size_t flen, uint32_t now) {
    _z_can_id_fields_t f;
    if (!_z_can_id_parse(id, &f)) {
        return;
    }
    if ((f._type != _Z_CAN_FRAME_ALLOC) || f._dir) {
        _z_can_allocator_heard(&svc->_allocator, f._src, now);
        return;
    }
    if (((svc->_roles & _Z_CAN_ROLE_ALLOCATOR) == 0u) || (now < (uint32_t)Z_CAN_ALLOCATOR_WARMUP_MS)) {
        return;
    }
    // A node ID request: always a single-frame datagram.
    _z_can_rx_t rx;
    _z_can_rx_init(&rx, NULL, 0, 0);
    const uint8_t *dgram = NULL;
    size_t dlen = 0;
    uint8_t msg = 0;
    uint8_t uid[_Z_CAN_UID_SIZE];
    uint16_t preferred = 0;
    if ((_z_can_rx_frame(&rx, id, frame, flen, &dgram, &dlen) != _Z_CAN_RX_DONE) ||
        !_z_can_alloc_decode(dgram, dlen, &msg, uid, &preferred) || (msg != _Z_CAN_MSG_ALLOC_REQUEST) ||
        (_z_can_id_alloc_request(uid) != id)) {
        return;
    }
    uint8_t node = 0;
    if (!_z_can_allocator_request(&svc->_allocator, uid, preferred, now, &node)) {
        _Z_WARN("CAN: no free node ID to allocate");
        return;
    }
    uint8_t payload[_Z_CAN_ALLOC_SIZE];
    size_t plen = _z_can_alloc_encode(payload, _Z_CAN_MSG_ALLOC_RESPONSE, uid, node);
    if (_z_can_send_datagram(&svc->_sock, _z_can_id_alloc_response(svc->_own), payload, plen) == _Z_RES_OK) {
        _Z_DEBUG("CAN: allocated node ID %u", (unsigned)node);
    }
}

static void *_z_can_service_main(void *arg) {
    _z_can_service_t *svc = (_z_can_service_t *)arg;
    uint32_t next_beacon = 0;
    while (!svc->_stop) {
        uint32_t now = (uint32_t)z_clock_elapsed_ms(&svc->_origin);
        uint32_t wait = 100;
        if ((svc->_roles & _Z_CAN_ROLE_BEACON) != 0u) {
            if ((int32_t)(now - next_beacon) >= 0) {
                uint8_t flags = ((svc->_roles & _Z_CAN_ROLE_ALLOCATOR) != 0u) ? _Z_CAN_BEACON_FLAG_ALLOCATOR : 0u;
                uint8_t payload[_Z_CAN_BEACON_SIZE];
                size_t plen = _z_can_beacon_encode(payload, flags);
                (void)_z_can_send_datagram(&svc->_sock, _z_can_id_beacon(), payload, plen);
                next_beacon = now + Z_CAN_BEACON_INTERVAL_MS;
            }
            uint32_t to_beacon = next_beacon - now;
            if (to_beacon < wait) {
                wait = to_beacon;
            }
        }
        uint32_t id = 0;
        uint8_t frame[_Z_CAN_FRAME_MAX];
        size_t flen = sizeof(frame);
        z_result_t ret = _z_can_dev_recv(&svc->_sock, &id, frame, &flen, (int32_t)wait);
        if (ret == _Z_RES_OK) {
            _z_can_service_frame(svc, id, frame, flen, (uint32_t)z_clock_elapsed_ms(&svc->_origin));
        } else if (ret != _Z_NO_DATA_PROCESSED) {
            z_sleep_ms(wait);
        }
    }
    return NULL;
}

static z_result_t _z_can_service_acquire(const char *iface, const _z_can_cfg_t *cfg, uint8_t own, uint8_t roles) {
    _z_can_iface_t *entry = _z_can_iface_find(iface);
    if (entry == NULL) {
        _Z_ERROR_RETURN(_Z_ERR_INVALID);
    }
    if (entry->_service == NULL) {
        _z_can_service_t *svc = (_z_can_service_t *)z_malloc(sizeof(_z_can_service_t));
        if (svc == NULL) {
            _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
        }
        memset(svc, 0, sizeof(*svc));
        svc->_own = own;
        svc->_roles = roles;
        svc->_origin = z_clock_now();
        _z_can_allocator_init(&svc->_allocator, own);
        z_result_t ret = _z_can_raw_open(&svc->_sock, iface, cfg, 0, 0);
        if (ret == _Z_RES_OK) {
            ret = _z_task_init(&svc->_task, NULL, _z_can_service_main, svc);
            if (ret != _Z_RES_OK) {
                _z_can_close(&svc->_sock);
            }
        }
        if (ret != _Z_RES_OK) {
            z_free(svc);
            _Z_ERROR("CAN: cannot start the bus services on '%s'", iface);
            return ret;
        }
        entry->_service = svc;
    }
    if ((roles & _Z_CAN_ROLE_ALLOCATOR) != 0u) {
        entry->_allocator_refs++;
    }
    if ((roles & _Z_CAN_ROLE_BEACON) != 0u) {
        entry->_beacon_refs++;
    }
    entry->_service->_roles = (uint8_t)(((entry->_allocator_refs > 0u) ? _Z_CAN_ROLE_ALLOCATOR : 0u) |
                                        ((entry->_beacon_refs > 0u) ? _Z_CAN_ROLE_BEACON : 0u));
    _Z_INFO("CAN: node %u on '%s' runs the%s%s", (unsigned)own, iface,
            ((roles & _Z_CAN_ROLE_ALLOCATOR) != 0u) ? " allocator" : "",
            ((roles & _Z_CAN_ROLE_BEACON) != 0u) ? " bus router beacon" : "");
    return _Z_RES_OK;
}

static void _z_can_service_release(const char *iface, uint8_t roles) {
    _z_can_iface_t *entry = _z_can_iface_find(iface);
    if ((entry == NULL) || (entry->_service == NULL)) {
        return;
    }
    if (((roles & _Z_CAN_ROLE_ALLOCATOR) != 0u) && (entry->_allocator_refs > 0u)) {
        entry->_allocator_refs--;
    }
    if (((roles & _Z_CAN_ROLE_BEACON) != 0u) && (entry->_beacon_refs > 0u)) {
        entry->_beacon_refs--;
    }
    _z_can_service_t *svc = entry->_service;
    svc->_roles = (uint8_t)(((entry->_allocator_refs > 0u) ? _Z_CAN_ROLE_ALLOCATOR : 0u) |
                            ((entry->_beacon_refs > 0u) ? _Z_CAN_ROLE_BEACON : 0u));
    if (svc->_roles == 0u) {
        svc->_stop = true;
        (void)_z_task_join(&svc->_task);
        _z_can_close(&svc->_sock);
        z_free(svc);
        entry->_service = NULL;
    }
}
#else
static z_result_t _z_can_service_acquire(const char *iface, const _z_can_cfg_t *cfg, uint8_t own, uint8_t roles) {
    _ZP_UNUSED(iface);
    _ZP_UNUSED(cfg);
    _ZP_UNUSED(own);
    _ZP_UNUSED(roles);
    _Z_ERROR("CAN: the allocator and the bus router beacon need Z_FEATURE_MULTI_THREAD");
    _Z_ERROR_RETURN(_Z_ERR_CONFIG_INVALID_VALUE);
}

static void _z_can_service_release(const char *iface, uint8_t roles) {
    _ZP_UNUSED(iface);
    _ZP_UNUSED(roles);
}
#endif

z_result_t _z_can_open(_z_sys_net_socket_t *sock, const _z_endpoint_t *ep, _z_can_mode_t mode, uint8_t peer) {
    char iface[_Z_CAN_IFACE_MAX];
    uint8_t kind = 0;
    uint8_t node = 0;
    _Z_RETURN_IF_ERR(_z_can_parse_address(&ep->_locator._address, iface, &kind, &node));
    _z_can_cfg_t cfg;
    _Z_RETURN_IF_ERR(_z_can_parse_config(&ep->_config, &cfg));
    uint8_t own = 0;
    _Z_RETURN_IF_ERR(_z_can_node_id(iface, &cfg, &own));

    uint8_t nslots = (mode == _Z_CAN_MODE_UNICAST) ? Z_CAN_RX_SLOTS_UNICAST : Z_CAN_RX_SLOTS;
    _z_can_ctx_t *ctx = _z_can_ctx_new(iface, mode, own, nslots);
    if (ctx == NULL) {
        _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
    }
    switch (mode) {
        case _Z_CAN_MODE_UNICAST:
            if (peer == own) {
                _Z_ERROR("CAN: node %u cannot open a session to itself", (unsigned)own);
                _z_can_ctx_free(ctx);
                _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
            }
            _z_can_setup_unicast(ctx, peer, false);
            break;
        case _Z_CAN_MODE_LISTEN:
            ctx->_sessions = (volatile uint8_t *)z_malloc(_Z_CAN_NODE_MAX + 1u);
            if (ctx->_sessions == NULL) {
                _z_can_ctx_free(ctx);
                _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
            }
            memset((void *)ctx->_sessions, 0, _Z_CAN_NODE_MAX + 1u);
            _z_can_setup_listen(ctx);
            break;
        case _Z_CAN_MODE_MULTICAST:
        default:
            _z_can_setup_multicast(ctx);
            break;
    }
    _Z_RETURN_IF_ERR(_z_can_ctx_open(sock, ctx, &cfg));

    uint8_t roles =
        (uint8_t)((cfg._allocator ? _Z_CAN_ROLE_ALLOCATOR : 0u) |
                  (((mode == _Z_CAN_MODE_LISTEN) && (own == _Z_CAN_NODE_ROUTER)) ? _Z_CAN_ROLE_BEACON : 0u));
    if (roles != 0u) {
        z_result_t ret = _z_can_service_acquire(iface, &cfg, own, roles);
        if (ret != _Z_RES_OK) {
            _z_can_close(sock);
            return ret;
        }
        ctx->_service_roles = roles;
    }
    return _Z_RES_OK;
}

#endif /* Z_FEATURE_LINK_CAN == 1 */
