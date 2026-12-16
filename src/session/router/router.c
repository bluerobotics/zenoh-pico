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

// Router lifecycle, faces, sending, and the read task.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include <string.h>

#include "router_private.h"
#include "zenoh-pico/link/transport/socket.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/transport/common/tx.h"
#include "zenoh-pico/transport/unicast/lease.h"
#include "zenoh-pico/transport/unicast/read.h"
#include "zenoh-pico/utils/logging.h"

#if defined(Z_TEST_HOOKS)
static _z_router_send_override_fn _z_router_send_override = NULL;

void _z_router_set_send_override(_z_router_send_override_fn fn) { _z_router_send_override = fn; }
#endif

z_result_t _z_router_init(_z_router_t *router) {
    memset(router, 0, sizeof(*router));
    for (size_t i = 0; i < Z_ROUTER_MAX_DOWN; i++) {
        router->_down[i]._type = _Z_TRANSPORT_NONE;
    }
    router->_faces[_Z_ROUTER_FACE_LOCAL]._used = true;
    router->_faces[_Z_ROUTER_FACE_UPSTREAM]._used = true;
    router->_local_peer._remote_whatami = Z_WHATAMI_ROUTER;
#if Z_FEATURE_MULTI_THREAD == 1
    _Z_RETURN_IF_ERR(_z_mutex_init(&router->_mutex));
#endif
    return _Z_RES_OK;
}

void _z_router_clear(_z_router_t *router) {
    for (size_t i = 0; i < router->_down_len; i++) {
        _z_transport_clear(&router->_down[i]);
    }
    router->_down_len = 0;
    _z_router_lock(router);
    for (size_t i = 0; i < Z_ROUTER_MAX_KEYS; i++) {
        _z_keyexpr_clear(&router->_keys[i]._key);
        router->_keys[i]._refs = 0;
        router->_keys[i]._count = 0;
    }
    memset(router->_entities, 0, sizeof(router->_entities));
    memset(router->_requests, 0, sizeof(router->_requests));
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_keyexpr_clear(&router->_interests[i]._key);
    }
    memset(router->_interests, 0, sizeof(router->_interests));
#if Z_ROUTER_MAX_WIRE_KEYS > 0
    for (size_t i = 0; i < Z_ROUTER_MAX_WIRE_KEYS; i++) {
        _z_keyexpr_clear(&router->_wire_keys[i]._key);
    }
    memset(router->_wire_keys, 0, sizeof(router->_wire_keys));
#endif
#if Z_ROUTER_ROUTE_CACHE > 0
    for (size_t i = 0; i < Z_ROUTER_ROUTE_CACHE; i++) {
        _z_keyexpr_clear(&router->_routes[i]._key);
    }
    memset(router->_routes, 0, sizeof(router->_routes));
#endif
    for (size_t i = _Z_ROUTER_FACE_FIRST_DOWN; i < Z_ROUTER_MAX_FACES; i++) {
        router->_faces[i]._used = false;
    }
    _z_router_unlock(router);
#if Z_FEATURE_MULTI_THREAD == 1
    _z_mutex_drop(&router->_mutex);
#endif
}

/*------------------ Faces ------------------*/

z_result_t _z_router_face_add(_z_session_t *zn, _z_transport_unicast_t *down, _z_transport_peer_unicast_t *peer) {
    _z_router_t *router = &zn->_router;
    _z_router_lock(router);
    for (uint8_t i = _Z_ROUTER_FACE_FIRST_DOWN; i < Z_ROUTER_MAX_FACES; i++) {
        _z_router_face_t *face = &router->_faces[i];
        if (!face->_used) {
            face->_down = down;
            face->_peer = peer;
            face->_gen = ++router->_next_gen;
            face->_used = true;
            peer->common._face = i;
            _z_router_unlock(router);
            _Z_DEBUG("Router face %u added", i);
            return _Z_RES_OK;
        }
    }
    _z_router_unlock(router);
    _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
}

void _z_router_peer_removed(_z_session_t *zn, _z_transport_peer_common_t *peer) {
    if ((zn->_mode != Z_WHATAMI_ROUTER) || (peer->_face < _Z_ROUTER_FACE_FIRST_DOWN) ||
        (peer->_face >= Z_ROUTER_MAX_FACES)) {
        return;
    }
    _z_router_t *router = &zn->_router;
    _z_router_ops_t ops = _z_router_ops_null();
    bool removed = false;
    uint8_t i = peer->_face;
    _z_router_lock(router);
    _z_router_face_t *face = &router->_faces[i];
    if (face->_used && (face->_peer != NULL) && (&face->_peer->common == peer)) {
        _z_router_entity_remove_face(router, i, &ops);
#if Z_ROUTER_MAX_WIRE_KEYS > 0
        // A new device on the face knows none of the ids.
        for (size_t k = 0; k < Z_ROUTER_MAX_WIRE_KEYS; k++) {
            router->_wire_keys[k]._declared &= ~_Z_ROUTER_BIT(i);
        }
#endif
        face->_used = false;
        face->_down = NULL;
        face->_peer = NULL;
        peer->_face = _Z_ROUTER_FACE_NONE;
        removed = true;
        _Z_DEBUG("Router face %u removed", i);
    }
    _z_router_unlock(router);
    _z_router_ops_send(zn, &ops);
    if (removed) {
        _z_router_interests_face_removed(zn, i);
        _z_router_requests_face_removed(zn, i);
    }
}

void _z_router_upstream_reopened(_z_session_t *zn) {
    _z_router_t *router = &zn->_router;
    _z_router_ops_t ops = _z_router_ops_null();
    _z_router_lock(router);
    _z_router_target_t up = _z_router_target(router, _Z_ROUTER_FACE_UPSTREAM);
    for (size_t i = 0; i < Z_ROUTER_MAX_KEYS; i++) {
        _z_router_key_t *key = &router->_keys[i];
        if (key->_count > 0) {
            _z_router_ops_push(&ops, up, _z_router_decl_tag(key->_kind), key->_up_id, key->_complete > 0,
                               _z_optional_id_make_none(), &key->_key);
        }
    }
    _z_router_unlock(router);
    _z_router_ops_send(zn, &ops);
    _z_router_interests_upstream_reopened(zn);
    // The queries the old connection carried get no more responses.
    _z_router_requests_face_removed(zn, _Z_ROUTER_FACE_UPSTREAM);
}

_z_router_target_t _z_router_target(const _z_router_t *router, uint8_t face) {
    return (_z_router_target_t){._face = face, ._gen = router->_faces[face]._gen};
}

/*------------------ Sending ------------------*/

bool _z_router_upstream_is_open(_z_session_t *zn) {
#if defined(Z_TEST_HOOKS)
    if (_z_router_send_override != NULL) {
        return zn->_tp._type == _Z_TRANSPORT_UNICAST_TYPE;
    }
#endif
    return (zn->_tp._type == _Z_TRANSPORT_UNICAST_TYPE) &&
           (zn->_tp._transport._unicast._common._state == _Z_TRANSPORT_STATE_OPEN);
}

z_result_t _z_router_send_upstream(_z_session_t *zn, const _z_network_message_t *msg, z_reliability_t reliability,
                                   z_congestion_control_t cong_ctrl) {
#if defined(Z_TEST_HOOKS)
    if (_z_router_send_override != NULL) {
        return _z_router_send_override(_Z_ROUTER_FACE_UPSTREAM, msg);
    }
#endif
    // While the upstream reconnects, its messages are dropped: subscribers are redeclared once it is back.
    if ((zn->_tp._type != _Z_TRANSPORT_UNICAST_TYPE) ||
        (zn->_tp._transport._unicast._common._state != _Z_TRANSPORT_STATE_OPEN)) {
        return _Z_RES_OK;
    }
    return _z_transport_unicast_send_n_msg(&zn->_tp._transport._unicast, msg, reliability, cong_ctrl, NULL);
}

static bool _z_router_face_is(_z_router_t *router, _z_router_target_t target) {
    _z_router_lock(router);
    bool ok = router->_faces[target._face]._used && (router->_faces[target._face]._gen == target._gen);
    _z_router_unlock(router);
    return ok;
}

static z_result_t _z_router_send_raw(uint8_t face, _z_transport_unicast_t *ztu, _z_transport_peer_unicast_t *peer,
                                     const _z_network_message_t *msg, z_reliability_t reliability,
                                     z_congestion_control_t cong_ctrl) {
#if defined(Z_TEST_HOOKS)
    if (_z_router_send_override != NULL) {
        return _z_router_send_override(face, msg);
    }
#else
    _ZP_UNUSED(face);
#endif
    if ((ztu == NULL) || (peer == NULL)) {
        return _Z_RES_OK;
    }
    return _z_transport_unicast_send_n_msg(ztu, msg, reliability, cong_ctrl, peer);
}

/*------------------ Key expression ids on devices ------------------*/

// A key expression id to undeclare once the peer mutex is released.
typedef struct {
    uint16_t _id;
    _z_router_face_mask_t _faces;
} _z_router_evicted_t;

#if Z_ROUTER_MAX_WIRE_KEYS > 0
// The id to send `key` to device face `face` with; 0 to send the whole key. Sets `declare` when the id
// must be declared to the face first, which the caller does before anyone else can send to it: it holds
// the face's transport peer mutex. The router mutex must be held.
static uint16_t _z_router_wire_key_get(_z_router_t *router, uint8_t face, const _z_keyexpr_t *key, bool *declare,
                                       _z_router_evicted_t *evicted) {
    *declare = false;
    _z_router_wire_key_t *entry = NULL;
    _z_router_wire_key_t *free_slot = NULL;
    _z_router_wire_key_t *oldest = NULL;
    for (size_t i = 0; i < Z_ROUTER_MAX_WIRE_KEYS; i++) {
        _z_router_wire_key_t *wk = &router->_wire_keys[i];
        if (wk->_id == 0) {
            if (free_slot == NULL) {
                free_slot = wk;
            }
        } else if (_z_keyexpr_equals(&wk->_key, key)) {
            entry = wk;
            break;
        } else if ((oldest == NULL) || (wk->_last < oldest->_last)) {
            oldest = wk;
        }
    }
    _z_router_wire_key_t *victim = (free_slot != NULL) ? free_slot : oldest;
    router->_tick++;
    if (entry == NULL) {
        // First forward of this key: remembered, the least recently used one making room.
        if (victim == NULL) {
            return 0;
        }
        if (victim->_id != 0) {
            *evicted = (_z_router_evicted_t){._id = victim->_id, ._faces = victim->_declared};
            _z_keyexpr_clear(&victim->_key);
            victim->_id = 0;
        }
        if (_z_keyexpr_copy(&victim->_key, key) != _Z_RES_OK) {
            return 0;
        }
        // Ids are not reused while one is in use, so that a late message never resolves to another key.
        uint16_t id;
        bool taken;
        do {
            id = ++router->_next_wire_id;
            taken = (id == 0);
            for (size_t i = 0; (i < Z_ROUTER_MAX_WIRE_KEYS) && !taken; i++) {
                taken = (router->_wire_keys[i]._id == id);
            }
        } while (taken);
        *victim =
            (_z_router_wire_key_t){._key = victim->_key, ._declared = 0, ._last = router->_tick, ._id = id, ._uses = 1};
        return 0;
    }
    entry->_last = router->_tick;
    if (entry->_uses < UINT8_MAX) {
        entry->_uses++;
    }
    if (entry->_uses < 2) {
        return 0;
    }
    if ((entry->_declared & _Z_ROUTER_BIT(face)) == 0) {
        entry->_declared |= _Z_ROUTER_BIT(face);
        *declare = true;
    }
    return entry->_id;
}

static void _z_router_wire_key_undeclared(_z_router_t *router, uint8_t face, uint16_t id) {
    _z_router_lock(router);
    for (size_t i = 0; i < Z_ROUTER_MAX_WIRE_KEYS; i++) {
        if (router->_wire_keys[i]._id == id) {
            router->_wire_keys[i]._declared &= ~_Z_ROUTER_BIT(face);
        }
    }
    _z_router_unlock(router);
}
#endif

// Sends `msg` to a device, with the router's id for its key `key` (at `wire`, in `msg`) when it has one.
static z_result_t _z_router_send_keyed(_z_session_t *zn, uint8_t face, _z_transport_unicast_t *ztu,
                                       _z_transport_peer_unicast_t *peer, _z_network_message_t *msg,
                                       _z_wireexpr_t *wire, const _z_keyexpr_t *key, z_reliability_t reliability,
                                       z_congestion_control_t cong_ctrl, _z_router_evicted_t *evicted) {
#if Z_ROUTER_MAX_WIRE_KEYS > 0
    if ((wire != NULL) && (key != NULL)) {
        _z_router_t *router = &zn->_router;
        bool declare = false;
        _z_router_lock(router);
        uint16_t id = _z_router_wire_key_get(router, face, key, &declare, evicted);
        _z_router_unlock(router);
        if (declare) {
            _z_wireexpr_t whole = _z_keyexpr_alias_to_wire(key);
            _z_network_message_t decl;
            _z_n_msg_make_declare(&decl, _z_make_decl_keyexpr(id, &whole), _z_optional_id_make_none());
            z_result_t ret =
                _z_router_send_raw(face, ztu, peer, &decl, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
            _z_n_msg_clear(&decl);
            if (ret != _Z_RES_OK) {
                _z_router_wire_key_undeclared(router, face, id);
                id = 0;
            } else {
                _z_router_lock(router);
                router->_stats._keyexprs_declared++;
                _z_router_unlock(router);
            }
        }
        if (id != 0) {
            _z_wireexpr_t saved = *wire;
            *wire = (_z_wireexpr_t){._id = id, ._mapping = _Z_KEYEXPR_MAPPING_LOCAL, ._suffix = _z_string_null()};
            z_result_t ret = _z_router_send_raw(face, ztu, peer, msg, reliability, cong_ctrl);
            *wire = saved;
            return ret;
        }
    }
#else
    _ZP_UNUSED(zn);
    _ZP_UNUSED(wire);
    _ZP_UNUSED(key);
    _ZP_UNUSED(evicted);
#endif
    return _z_router_send_raw(face, ztu, peer, msg, reliability, cong_ctrl);
}

z_result_t _z_router_send_face_key(_z_session_t *zn, _z_router_target_t target, _z_network_message_t *msg,
                                   _z_wireexpr_t *wire, const _z_keyexpr_t *key, z_reliability_t reliability,
                                   z_congestion_control_t cong_ctrl) {
    if (target._face == _Z_ROUTER_FACE_UPSTREAM) {
        return _z_router_send_upstream(zn, msg, reliability, cong_ctrl);
    }
    if ((target._face < _Z_ROUTER_FACE_FIRST_DOWN) || (target._face >= Z_ROUTER_MAX_FACES)) {
        return _Z_RES_OK;
    }
    _z_router_t *router = &zn->_router;
    _z_router_lock(router);
    _z_router_face_t face = router->_faces[target._face];
    _z_router_unlock(router);
    if (!face._used || (face._gen != target._gen)) {
        return _Z_RES_OK;
    }
    _z_router_evicted_t evicted = {0};
    z_result_t ret = _Z_RES_OK;
    _z_transport_unicast_t *ztu = face._down;
    if (ztu == NULL) {
        // Unit tests: no transport, every send goes through the test hook.
        ret = _z_router_send_keyed(zn, target._face, NULL, NULL, msg, wire, key, reliability, cong_ctrl, &evicted);
    } else {
        // A peer is removed from its transport's list, under its peer mutex, before it is freed. Holding
        // that mutex, the peer is still there if the face still is and the list still holds it; and no one
        // else sends to it, so a key expression id is declared to it before it is used.
        _z_transport_peer_mutex_lock(&ztu->_common);
        bool present = _z_router_face_is(router, target);
        if (present) {
            present = false;
            for (_z_transport_peer_unicast_slist_t *it = ztu->_peers; it != NULL;
                 it = _z_transport_peer_unicast_slist_next(it)) {
                if (_z_transport_peer_unicast_slist_value(it) == face._peer) {
                    present = true;
                    break;
                }
            }
        }
        if (present) {
            ret = _z_router_send_keyed(zn, target._face, ztu, face._peer, msg, wire, key, reliability, cong_ctrl,
                                       &evicted);
        }
        _z_transport_peer_mutex_unlock(&ztu->_common);
    }
    if (ret != _Z_RES_OK) {
        _z_router_lock(router);
        router->_stats._send_failures++;
        _z_router_unlock(router);
    }
    if (evicted._id != 0) {
        // Each face it was declared to forgets it; a send with it there was over before this one locks.
        _z_network_message_t undecl;
        _z_n_msg_make_declare(&undecl, _z_make_undecl_keyexpr(evicted._id), _z_optional_id_make_none());
        for (uint8_t i = _Z_ROUTER_FACE_FIRST_DOWN; i < Z_ROUTER_MAX_FACES; i++) {
            if ((evicted._faces & _Z_ROUTER_BIT(i)) != 0) {
                _z_router_lock(router);
                _z_router_target_t t = _z_router_target(router, i);
                _z_router_unlock(router);
                (void)_z_router_send_face(zn, t, &undecl, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
            }
        }
        _z_n_msg_clear(&undecl);
    }
    return ret;
}

z_result_t _z_router_send_face(_z_session_t *zn, _z_router_target_t target, const _z_network_message_t *msg,
                               z_reliability_t reliability, z_congestion_control_t cong_ctrl) {
    // Without a key to replace, the message is not changed.
    return _z_router_send_face_key(zn, target, (_z_network_message_t *)msg, NULL, NULL, reliability, cong_ctrl);
}

/*------------------ Information ------------------*/

void _z_router_info(_z_session_t *zn, _z_router_info_t *info) {
    _z_router_t *router = &zn->_router;
    *info = (_z_router_info_t){0};
    _z_router_lock(router);
    info->_stats = router->_stats;
    for (size_t i = _Z_ROUTER_FACE_FIRST_DOWN; i < Z_ROUTER_MAX_FACES; i++) {
        info->_faces += router->_faces[i]._used ? 1 : 0;
    }
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        info->_entities += router->_entities[i]._used ? 1 : 0;
    }
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        info->_interests += router->_interests[i]._used ? 1 : 0;
    }
    for (size_t i = 0; i < Z_ROUTER_MAX_PENDING_REQUESTS; i++) {
        info->_pending_requests += router->_requests[i]._used ? 1 : 0;
    }
#if Z_ROUTER_MAX_WIRE_KEYS > 0
    for (size_t i = 0; i < Z_ROUTER_MAX_WIRE_KEYS; i++) {
        info->_wire_keys += (router->_wire_keys[i]._id != 0) ? 1 : 0;
    }
#endif
    _z_router_unlock(router);
}

/*------------------ Read task ------------------*/

// Walks the sockets of the upstream's peer and of every downstream transport's peers.
typedef struct {
    _z_session_t *_zn;
    _z_transport_unicast_t *_up;  // NULL while the upstream is not open
    int _stage;                   // -1 before the first; 0 the upstream; i + 1 downstream transport i
    _z_transport_peer_unicast_slist_t *_node;
} _z_router_wait_ctx_t;

static void _z_router_wait_iter_reset(_z_socket_wait_iter_t *iter) {
    _z_router_wait_ctx_t *ctx = (_z_router_wait_ctx_t *)iter->_ctx;
    ctx->_stage = -1;
    ctx->_node = NULL;
    iter->_current_entry = NULL;
}

static bool _z_router_wait_iter_next(_z_socket_wait_iter_t *iter) {
    _z_router_wait_ctx_t *ctx = (_z_router_wait_ctx_t *)iter->_ctx;
    if (ctx->_node != NULL) {
        ctx->_node = _z_transport_peer_unicast_slist_next(ctx->_node);
    }
    _z_router_t *router = &ctx->_zn->_router;
    while ((ctx->_node == NULL) && (ctx->_stage < (int)router->_down_len)) {
        ctx->_stage++;
        if (ctx->_stage == 0) {
            ctx->_node = (ctx->_up != NULL) ? ctx->_up->_peers : NULL;
        } else {
            _z_transport_unicast_t *down = &router->_down[ctx->_stage - 1]._transport._unicast;
            ctx->_node = (down->_common._state == _Z_TRANSPORT_STATE_OPEN) ? down->_peers : NULL;
        }
    }
    iter->_current_entry = ctx->_node;
    return ctx->_node != NULL;
}

static const _z_sys_net_socket_t *_z_router_wait_iter_get_socket(const _z_socket_wait_iter_t *iter) {
    _z_transport_peer_unicast_t *peer =
        _z_transport_peer_unicast_slist_value((_z_transport_peer_unicast_slist_t *)iter->_current_entry);
    return &peer->_socket;
}

static void _z_router_wait_iter_set_ready(_z_socket_wait_iter_t *iter, bool ready) {
    _z_transport_peer_unicast_t *peer =
        _z_transport_peer_unicast_slist_value((_z_transport_peer_unicast_slist_t *)iter->_current_entry);
    peer->_pending = ready;
}

// One task reads every transport, so that waiting for data on one does not hold up the others.
static _z_fut_fn_result_t _z_router_read_task_fn(void *arg, _z_executor_t *executor) {
    _z_session_t *zn = (_z_session_t *)arg;
    _z_router_t *router = &zn->_router;

    _z_router_wait_ctx_t ctx = {._zn = zn, ._up = NULL, ._stage = -1, ._node = NULL};
    if ((zn->_tp._type == _Z_TRANSPORT_UNICAST_TYPE) &&
        (zn->_tp._transport._unicast._common._state == _Z_TRANSPORT_STATE_OPEN)) {
        ctx._up = &zn->_tp._transport._unicast;
    }
    _z_socket_wait_iter_t iter = {
        ._ctx = &ctx,
        ._current_entry = NULL,
        ._reset = _z_router_wait_iter_reset,
        ._next = _z_router_wait_iter_next,
        ._get_socket = _z_router_wait_iter_get_socket,
        ._set_ready = _z_router_wait_iter_set_ready,
    };
    _z_router_requests_expire(zn);
    _z_socket_wait_iter_reset(&iter);
    if (!_z_socket_wait_iter_next(&iter)) {
        // No socket to wait on: no upstream, and no device connected.
        return _z_fut_fn_result_wake_up_after(Z_CONFIG_SOCKET_TIMEOUT);
    }

    z_result_t ret = _z_socket_wait_readable(&iter, Z_CONFIG_SOCKET_TIMEOUT);
    if (ret == _Z_NO_DATA_PROCESSED) {
#if Z_RUNTIME_IDLE_READ_TASK_SLEEP > 0
        return _z_fut_fn_result_wake_up_after(Z_RUNTIME_IDLE_READ_TASK_SLEEP);
#else
        return _z_fut_fn_result_continue();
#endif
    } else if (ret != _Z_RES_OK) {
        _Z_ERROR("Router failed to wait on its sockets: %d", ret);
        return _z_fut_fn_result_wake_up_after(Z_CONFIG_SOCKET_TIMEOUT);
    }

    if (ctx._up != NULL) {
        _z_transport_peer_unicast_t *up_peer = _z_transport_peer_unicast_slist_value(ctx._up->_peers);
        if ((up_peer != NULL) && up_peer->_pending) {
            up_peer->_pending = false;
            ret = _zp_unicast_read_client_ready(ctx._up);
            if ((ret != _Z_RES_OK) && (ret != _Z_NO_DATA_PROCESSED)) {
                _Z_INFO("Upstream read failed, reconnecting");
                // Closes the upstream and starts reconnecting it; this task keeps serving the devices.
                (void)_zp_unicast_failed_result(ctx._up, executor);
            }
        }
    }
    for (size_t i = 0; i < router->_down_len; i++) {
        _z_transport_unicast_t *down = &router->_down[i]._transport._unicast;
        if (down->_common._state == _Z_TRANSPORT_STATE_OPEN) {
            ret = _zp_unicast_read_peers_ready(down);
            if (ret != _Z_RES_OK) {
                _Z_ERROR("Router failed to read a downstream transport: %d", ret);
            }
        }
    }
    return _z_fut_fn_result_continue();
}

static z_result_t _z_router_spawn(_z_session_t *zn, _z_fut_fn_t fn, void *arg) {
    _z_fut_t f = _z_fut_null();
    f._fut_arg = arg;
    f._fut_fn = fn;
    _z_fut_handle_t h = _z_runtime_spawn(&zn->_runtime, &f);
    if (_z_fut_handle_is_null(h)) {
        _Z_ERROR_RETURN(_Z_ERR_FAILED_TO_SPAWN_TASK);
    }
    return _Z_RES_OK;
}

z_result_t _z_router_start_tasks(_z_session_t *zn) {
    _z_router_t *router = &zn->_router;
    for (size_t i = 0; i < router->_down_len; i++) {
        _z_transport_unicast_t *down = &router->_down[i]._transport._unicast;
        _Z_RETURN_IF_ERR(_z_router_spawn(zn, _zp_unicast_keep_alive_task_fn, down));
        _Z_RETURN_IF_ERR(_z_router_spawn(zn, _zp_unicast_lease_task_fn, down));
    }
    return _z_router_spawn(zn, _z_router_read_task_fn, zn);
}

#endif  // Z_FEATURE_ROUTER == 1
