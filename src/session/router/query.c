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

// Routing queries. A query is sent to the faces with a matching queryable, and to the upstream,
// under a request id of the router's; responses go back to the source under its own request id, and
// the source gets one ResponseFinal once every destination has sent its own, or the query times out.
// The router does not consolidate: the querier does.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include "router_private.h"
#include "zenoh-pico/session/reply.h"
#include "zenoh-pico/session/resource.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/utils/logging.h"

// A final to send once the router mutex is released.
typedef struct {
    _z_router_target_t _target;
    _z_zint_t _rid;
} _z_router_final_t;

void _z_router_send_final(_z_session_t *zn, _z_router_target_t target, _z_zint_t rid) {
    if (target._face == _Z_ROUTER_FACE_LOCAL) {
        _z_n_msg_response_final_t final = {._request_id = rid};
        (void)_z_trigger_reply_final(zn, &final);
        return;
    }
    _z_network_message_t msg;
    _z_n_msg_make_response_final(&msg, rid);
    z_result_t ret = _z_router_send_face(zn, target, &msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
    if (ret != _Z_RES_OK) {
        _Z_DEBUG("Router failed to send a final to face %u: %d", target._face, ret);
    }
    _z_n_msg_clear(&msg);
}

static _z_router_request_t *_z_router_request_find(_z_router_t *router, _z_zint_t rid, uint8_t face) {
    for (size_t i = 0; i < Z_ROUTER_MAX_PENDING_REQUESTS; i++) {
        _z_router_request_t *req = &router->_requests[i];
        if (req->_used && (req->_rid == rid) && ((req->_waiting & _Z_ROUTER_BIT(face)) != 0)) {
            return req;
        }
    }
    return NULL;
}

// Destination `face` is done with request `rid`: it sent its final, failed, or went away.
static void _z_router_request_done(_z_session_t *zn, uint8_t face, _z_zint_t rid) {
    _z_router_t *router = &zn->_router;
    _z_router_lock(router);
    _z_router_request_t *req = _z_router_request_find(router, rid, face);
    if (req == NULL) {
        _z_router_unlock(router);
        return;
    }
    req->_waiting &= ~_Z_ROUTER_BIT(face);
    if (req->_waiting != 0) {
        _z_router_unlock(router);
        return;
    }
    _z_router_target_t target = {._face = req->_src, ._gen = req->_src_gen};
    _z_zint_t src_rid = req->_src_rid;
    req->_used = false;
    _z_router_unlock(router);
    _z_router_send_final(zn, target, src_rid);
}

void _z_router_requests_face_removed(_z_session_t *zn, uint8_t face) {
    _z_router_t *router = &zn->_router;
    _z_router_final_t finals[Z_ROUTER_MAX_PENDING_REQUESTS];
    size_t n_finals = 0;
    _z_router_lock(router);
    for (size_t i = 0; i < Z_ROUTER_MAX_PENDING_REQUESTS; i++) {
        _z_router_request_t *req = &router->_requests[i];
        if (!req->_used) {
            continue;
        }
        if (req->_src == face) {
            req->_used = false;  // nobody left to answer
        } else if ((req->_waiting & _Z_ROUTER_BIT(face)) != 0) {
            req->_waiting &= ~_Z_ROUTER_BIT(face);
            if (req->_waiting == 0) {
                finals[n_finals++] =
                    (_z_router_final_t){._target = {._face = req->_src, ._gen = req->_src_gen}, ._rid = req->_src_rid};
                req->_used = false;
            }
        }
    }
    _z_router_unlock(router);
    for (size_t i = 0; i < n_finals; i++) {
        _z_router_send_final(zn, finals[i]._target, finals[i]._rid);
    }
}

void _z_router_requests_expire(_z_session_t *zn) {
    _z_router_t *router = &zn->_router;
    _z_router_final_t finals[Z_ROUTER_MAX_PENDING_REQUESTS];
    size_t n_finals = 0;
    _z_router_lock(router);
    for (size_t i = 0; i < Z_ROUTER_MAX_PENDING_REQUESTS; i++) {
        _z_router_request_t *req = &router->_requests[i];
        if (req->_used && (z_clock_elapsed_ms(&req->_start) >= req->_timeout_ms)) {
            _Z_DEBUG("Router query %u from face %u timed out", (unsigned)req->_rid, req->_src);
            finals[n_finals++] =
                (_z_router_final_t){._target = {._face = req->_src, ._gen = req->_src_gen}, ._rid = req->_src_rid};
            req->_used = false;
        }
    }
    _z_router_unlock(router);
    for (size_t i = 0; i < n_finals; i++) {
        _z_router_send_final(zn, finals[i]._target, finals[i]._rid);
    }
    _z_router_interests_expire(zn);
}

// The faces a query goes to: those with a matching queryable, by the query's target, and the upstream,
// whose queryables the router does not know.
static _z_router_face_mask_t _z_router_request_route(_z_router_t *router, uint8_t src, const _z_keyexpr_t *key,
                                                     z_query_target_t target) {
    _z_router_face_mask_t all;
    _z_router_face_mask_t complete;
    bool knows;
    _z_router_route_lookup(router, _Z_ROUTER_KIND_QUERYABLE, key, &all, &complete, &knows);
    // Never back to the source; the session answers its own queries from its own queryables.
    _z_router_face_mask_t excluded = _Z_ROUTER_BIT(src);
    all &= ~excluded;
    complete &= ~excluded;
    // The upstream too, unless the router knows its queryables there.
    _z_router_face_mask_t up =
        ((src != _Z_ROUTER_FACE_UPSTREAM) && !knows) ? _Z_ROUTER_BIT(_Z_ROUTER_FACE_UPSTREAM) : 0;
    switch (target) {
        case Z_QUERY_TARGET_ALL:
            return all | up;
        case Z_QUERY_TARGET_ALL_COMPLETE:
            return complete | up;
        default:  // Z_QUERY_TARGET_BEST_MATCHING
            return (complete != 0) ? complete : (all | up);
    }
}

z_result_t _z_router_route_request(_z_session_t *zn, uint8_t src, _z_transport_common_t *transport,
                                   _z_network_message_t *msg, bool owned, _z_transport_peer_common_t *peer) {
    _z_router_t *router = &zn->_router;
    _z_n_msg_request_t *req = &msg->_body._request;
    _z_zint_t src_rid = req->_rid;

    _z_router_lock(router);
    _z_router_target_t src_target = {._face = src, ._gen = router->_faces[src]._gen};
    _z_router_unlock(router);

    _z_keyexpr_t key;
    if (_z_get_keyexpr_from_wireexpr(zn, &key, &req->_key, (src == _Z_ROUTER_FACE_LOCAL) ? NULL : peer, true) !=
        _Z_RES_OK) {
        _Z_DEBUG("Router answering a query on an unknown key expression from face %u", src);
        if (owned) {
            _z_n_msg_clear(msg);
        }
        _z_router_send_final(zn, src_target, src_rid);
        return _Z_RES_OK;
    }

    _z_router_target_t targets[Z_ROUTER_MAX_FACES];
    size_t n_targets = 0;
    bool to_local = false;
    uint32_t rid = 0;
    _z_router_lock(router);
    _z_router_face_mask_t route = _z_router_request_route(router, src, &key, req->_ext_target);
    _z_router_request_t *pending = NULL;
    if (route != 0) {
        for (size_t i = 0; i < Z_ROUTER_MAX_PENDING_REQUESTS; i++) {
            if (!router->_requests[i]._used) {
                pending = &router->_requests[i];
                break;
            }
        }
    }
    if (pending != NULL) {
        rid = ++router->_next_rid;
        uint64_t timeout = req->_ext_timeout_ms;
        if ((timeout == 0) || (timeout > Z_ROUTER_REQUEST_TIMEOUT_MS)) {
            timeout = Z_ROUTER_REQUEST_TIMEOUT_MS;
        }
        *pending = (_z_router_request_t){._src_rid = src_rid,
                                         ._rid = rid,
                                         ._waiting = route,
                                         ._start = z_clock_now(),
                                         ._timeout_ms = (uint32_t)timeout,
                                         ._src_gen = src_target._gen,
                                         ._src = src,
                                         ._used = true};
        to_local = (route & _Z_ROUTER_BIT(_Z_ROUTER_FACE_LOCAL)) != 0;
        for (uint8_t i = _Z_ROUTER_FACE_UPSTREAM; i < Z_ROUTER_MAX_FACES; i++) {
            if ((route & _Z_ROUTER_BIT(i)) != 0) {
                targets[n_targets++] = (_z_router_target_t){._face = i, ._gen = router->_faces[i]._gen};
            }
        }
        router->_stats._requests_forwarded += (uint32_t)n_targets + (to_local ? 1u : 0u);
    } else {
        router->_stats._requests_answered++;
    }
    _z_router_unlock(router);

    if (pending == NULL) {
        if (route != 0) {
            _Z_WARN("Router has too many queries pending, answering one from face %u at once", src);
        }
        _z_keyexpr_clear(&key);
        if (owned) {
            _z_n_msg_clear(msg);
        }
        _z_router_send_final(zn, src_target, src_rid);
        return _Z_RES_OK;
    }

    // Other faces do not know the source's key expression ids: send the whole key, or the router's id for
    // it on a device. The upstream knows the local face's.
    _z_network_message_t out = *msg;
    out._body._request._rid = rid;
    _z_network_message_t out_key = out;
    out_key._body._request._key = _z_keyexpr_alias_to_wire(&key);
    z_congestion_control_t cong_ctrl = _z_n_qos_get_congestion_control(req->_ext_qos);
    for (size_t i = 0; i < n_targets; i++) {
        bool as_is = (targets[i]._face == _Z_ROUTER_FACE_UPSTREAM) && (src == _Z_ROUTER_FACE_LOCAL);
        z_result_t ret = as_is ? _z_router_send_face(zn, targets[i], &out, msg->_reliability, cong_ctrl)
                               : _z_router_send_face_key(zn, targets[i], &out_key, &out_key._body._request._key, &key,
                                                         msg->_reliability, cong_ctrl);
        if (ret != _Z_RES_OK) {
            _Z_DEBUG("Router failed to forward a query to face %u: %d", targets[i]._face, ret);
            _z_router_request_done(zn, targets[i]._face, rid);
        }
    }
    _z_keyexpr_clear(&key);

    if (to_local && owned) {
        // Last, as the session takes the message. Its responses and final come back through
        // _z_router_send_from_local under the router's request id.
        req->_rid = rid;
        return _z_handle_network_message_local(transport, msg, peer);
    }
    if (to_local) {
        _z_router_request_done(zn, _Z_ROUTER_FACE_LOCAL, rid);
    }
    if (owned) {
        _z_n_msg_clear(msg);
    }
    return _Z_RES_OK;
}

z_result_t _z_router_route_response(_z_session_t *zn, uint8_t src, _z_transport_common_t *transport,
                                    _z_network_message_t *msg, bool owned, _z_transport_peer_common_t *peer) {
    _z_router_t *router = &zn->_router;
    _z_n_msg_response_t *resp = &msg->_body._response;
    _z_router_lock(router);
    _z_router_request_t *pending = _z_router_request_find(router, resp->_request_id, src);
    _z_router_target_t target = {0};
    _z_zint_t src_rid = 0;
    if (pending != NULL) {
        target = (_z_router_target_t){._face = pending->_src, ._gen = pending->_src_gen};
        src_rid = pending->_src_rid;
    }
    _z_router_unlock(router);
    if (pending == NULL) {
        _Z_DEBUG("Router dropping a response to no pending query from face %u", src);
        if (owned) {
            _z_n_msg_clear(msg);
        }
        return _Z_RES_OK;
    }

    if (target._face == _Z_ROUTER_FACE_LOCAL) {
        // The session is the querier; a response never comes from the local face to it.
        resp->_request_id = src_rid;
        if (owned) {
            return _z_handle_network_message_local(transport, msg, peer);
        }
        return _Z_RES_OK;
    }

    _z_network_message_t out = *msg;
    out._body._response._request_id = src_rid;
    _z_keyexpr_t key = _z_keyexpr_null();
    bool as_is = (target._face == _Z_ROUTER_FACE_UPSTREAM) && (src == _Z_ROUTER_FACE_LOCAL);
    z_result_t ret = _Z_RES_OK;
    if (!as_is && (resp->_tag == _Z_RESPONSE_BODY_REPLY)) {
        ret = _z_get_keyexpr_from_wireexpr(zn, &key, &resp->_key, (src == _Z_ROUTER_FACE_LOCAL) ? NULL : peer, true);
        out._body._response._key = _z_keyexpr_alias_to_wire(&key);
    }
    if (ret == _Z_RES_OK) {
        bool keyed = !as_is && (resp->_tag == _Z_RESPONSE_BODY_REPLY);
        ret = _z_router_send_face_key(zn, target, &out, keyed ? &out._body._response._key : NULL, keyed ? &key : NULL,
                                      msg->_reliability, _z_n_qos_get_congestion_control(resp->_ext_qos));
        if (ret != _Z_RES_OK) {
            _Z_DEBUG("Router failed to forward a response to face %u: %d", target._face, ret);
        }
    } else {
        _Z_DEBUG("Router dropping a response on an unknown key expression from face %u", src);
    }
    _z_keyexpr_clear(&key);
    if (owned) {
        _z_n_msg_clear(msg);
    }
    return _Z_RES_OK;
}

z_result_t _z_router_route_response_final(_z_session_t *zn, uint8_t src, const _z_network_message_t *msg) {
    _z_router_request_done(zn, src, msg->_body._response_final._request_id);
    return _Z_RES_OK;
}

#endif  // Z_FEATURE_ROUTER == 1
