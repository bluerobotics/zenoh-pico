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

z_result_t _z_router_send_face(_z_session_t *zn, _z_router_target_t target, const _z_network_message_t *msg,
                               z_reliability_t reliability, z_congestion_control_t cong_ctrl) {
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
#if defined(Z_TEST_HOOKS)
    if (_z_router_send_override != NULL) {
        return _z_router_send_override(target._face, msg);
    }
#endif
    if ((face._down == NULL) || (face._peer == NULL)) {
        return _Z_RES_OK;
    }
    // A peer is removed from its transport's list, under its peer mutex, before it is freed. Holding
    // that mutex, the peer is still there if the face still is and the list still holds it.
    _z_transport_unicast_t *ztu = face._down;
    z_result_t ret = _Z_RES_OK;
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
        ret = _z_transport_unicast_send_n_msg(ztu, msg, reliability, cong_ctrl, face._peer);
    }
    _z_transport_peer_mutex_unlock(&ztu->_common);
    return ret;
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
