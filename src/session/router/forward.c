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

// Routing network messages between faces.
//
// Publications are routed by subscribers, and queries by queryables (query.c). What is not routed yet:
//  - From the local face, tokens and their interests go upstream, as a client's would; from the upstream
//    they go to the local face.
//  - From a device, tokens and their interests are dropped.
//  - Interests in subscribers and queryables are answered with one entity on the interest's whole key (on
//    `**` when unrestricted), as for an aggregate interest: a device publishes and queries everything
//    through the router, which forwards it upstream and to the entities it matches.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include "router_private.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/protocol/definitions/interest.h"
#include "zenoh-pico/session/interest.h"
#include "zenoh-pico/session/queryable.h"
#include "zenoh-pico/session/resource.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/utils/logging.h"

static uint8_t _z_router_source_face(_z_session_t *zn, _z_transport_common_t *transport,
                                     _z_transport_peer_common_t *peer) {
    if ((zn->_tp._type == _Z_TRANSPORT_UNICAST_TYPE) && (transport == &zn->_tp._transport._unicast._common)) {
        return _Z_ROUTER_FACE_UPSTREAM;
    }
    if ((peer != NULL) && (peer->_face >= _Z_ROUTER_FACE_FIRST_DOWN) && (peer->_face < Z_ROUTER_MAX_FACES)) {
        return peer->_face;
    }
    return _Z_ROUTER_FACE_UNKNOWN;
}

/*------------------ Publications ------------------*/

// Forwards a publication from face `src` to every other face with a matching subscriber, and to the
// upstream. Returns whether the local face is one of them; the caller delivers it there.
static bool _z_router_route_push(_z_session_t *zn, uint8_t src, const _z_network_message_t *msg,
                                 _z_transport_peer_common_t *peer) {
    const _z_n_msg_push_t *push = &msg->_body._push;
    _z_keyexpr_t key;
    if (_z_get_keyexpr_from_wireexpr(zn, &key, &push->_key, (src == _Z_ROUTER_FACE_LOCAL) ? NULL : peer, true) !=
        _Z_RES_OK) {
        _Z_DEBUG("Router dropping a publication on an unknown key expression from face %u", src);
        return false;
    }

    _z_router_t *router = &zn->_router;
    _z_router_target_t targets[Z_ROUTER_MAX_FACES];
    size_t n_targets = 0;
    _z_router_lock(router);
    _z_router_face_mask_t mask;
    _z_router_entity_match(router, _Z_ROUTER_KIND_SUBSCRIBER, &key, &mask, NULL);
    if (src != _Z_ROUTER_FACE_UPSTREAM) {
        // The upstream sends to the subscribers beyond it; phase 1 does not know them.
        mask |= ((_z_router_face_mask_t)1) << _Z_ROUTER_FACE_UPSTREAM;
    }
    mask &= ~(((_z_router_face_mask_t)1) << src);
    for (uint8_t i = _Z_ROUTER_FACE_UPSTREAM; i < Z_ROUTER_MAX_FACES; i++) {
        if ((mask & (((_z_router_face_mask_t)1) << i)) != 0) {
            targets[n_targets++] = (_z_router_target_t){._face = i, ._gen = router->_faces[i]._gen};
        }
    }
    _z_router_unlock(router);

    // Other faces do not know the source's key expression ids: send the whole key.
    _z_network_message_t out = *msg;
    out._body._push._key = _z_keyexpr_alias_to_wire(&key);
    z_reliability_t reliability = msg->_reliability;
    z_congestion_control_t cong_ctrl = _z_n_qos_get_congestion_control(push->_qos);
    for (size_t i = 0; i < n_targets; i++) {
        // The upstream knows the key expressions the local face declared.
        bool as_is = (targets[i]._face == _Z_ROUTER_FACE_UPSTREAM) && (src == _Z_ROUTER_FACE_LOCAL);
        z_result_t ret = _z_router_send_face(zn, targets[i], as_is ? msg : &out, reliability, cong_ctrl);
        if (ret != _Z_RES_OK) {
            _Z_DEBUG("Router failed to forward a publication to face %u: %d", targets[i]._face, ret);
        }
    }
    _z_keyexpr_clear(&key);
    return (mask & ((_z_router_face_mask_t)1 << _Z_ROUTER_FACE_LOCAL)) != 0;
}

/*------------------ Subscribers and queryables ------------------*/

static bool _z_router_is_entity_decl(const _z_declaration_t *decl) {
    switch (decl->_tag) {
        case _Z_DECL_SUBSCRIBER:
        case _Z_UNDECL_SUBSCRIBER:
        case _Z_DECL_QUERYABLE:
        case _Z_UNDECL_QUERYABLE:
            return true;
        default:
            return false;
    }
}

static z_result_t _z_router_declare_entity(_z_session_t *zn, uint8_t src, const _z_declaration_t *decl,
                                           _z_transport_peer_common_t *peer) {
    _z_router_t *router = &zn->_router;
    _z_router_up_op_t ops[_Z_ROUTER_OPS_PER_DECL];
    size_t n_ops = 0;
    z_result_t ret = _Z_RES_OK;
    switch (decl->_tag) {
        case _Z_DECL_SUBSCRIBER:
        case _Z_DECL_QUERYABLE: {
            bool qbl = (decl->_tag == _Z_DECL_QUERYABLE);
            const _z_wireexpr_t *wireexpr =
                qbl ? &decl->_body._decl_queryable._keyexpr : &decl->_body._decl_subscriber._keyexpr;
            uint32_t id = qbl ? decl->_body._decl_queryable._id : decl->_body._decl_subscriber._id;
            bool complete = qbl && decl->_body._decl_queryable._ext_queryable_info._complete;
            _z_keyexpr_t key;
            _Z_RETURN_IF_ERR(
                _z_get_keyexpr_from_wireexpr(zn, &key, wireexpr, (src == _Z_ROUTER_FACE_LOCAL) ? NULL : peer, true));
            _z_router_lock(router);
            ret = _z_router_entity_declare(router, qbl ? _Z_ROUTER_KIND_QUERYABLE : _Z_ROUTER_KIND_SUBSCRIBER, src, id,
                                           &key, complete, ops, &n_ops);
            _z_router_unlock(router);
            _z_keyexpr_clear(&key);
        } break;
        case _Z_UNDECL_SUBSCRIBER:
            _z_router_lock(router);
            _z_router_entity_undeclare(router, _Z_ROUTER_KIND_SUBSCRIBER, src, decl->_body._undecl_subscriber._id, ops,
                                       &n_ops);
            _z_router_unlock(router);
            break;
        case _Z_UNDECL_QUERYABLE:
            _z_router_lock(router);
            _z_router_entity_undeclare(router, _Z_ROUTER_KIND_QUERYABLE, src, decl->_body._undecl_queryable._id, ops,
                                       &n_ops);
            _z_router_unlock(router);
            break;
        default:
            break;
    }
    _z_router_up_ops_send(zn, ops, n_ops);
    return ret;
}

/*------------------ Interests ------------------*/

// Hands a declaration the router makes to face `target`.
static void _z_router_send_decl(_z_session_t *zn, _z_router_target_t target, _z_network_message_t *n_msg) {
    if (target._face == _Z_ROUTER_FACE_LOCAL) {
        _z_n_msg_declare_t *decl = &n_msg->_body._declare;
        _z_transport_peer_common_t *local = &zn->_router._local_peer;
        if (decl->_decl._tag == _Z_DECL_FINAL) {
            (void)_z_interest_process_declare_final(zn, decl->_interest_id.value, local);
        } else {
            (void)_z_interest_process_declares(zn, decl, local);
        }
    } else {
        (void)_z_router_send_face(zn, target, n_msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
    }
    _z_n_msg_clear(n_msg);
}

static void _z_router_answer_interest(_z_session_t *zn, uint8_t src, const _z_interest_t *interest,
                                      _z_transport_peer_common_t *peer) {
    _z_router_t *router = &zn->_router;
    _z_router_lock(router);
    _z_router_target_t target = {._face = src, ._gen = router->_faces[src]._gen};
    _z_router_unlock(router);

    bool current = (interest->flags & _Z_INTEREST_FLAG_CURRENT) != 0;
    _z_optional_id_t interest_id = current ? _z_optional_id_make_some(interest->_id) : _z_optional_id_make_none();
    _z_network_message_t n_msg;
    if ((interest->flags & (_Z_INTEREST_FLAG_SUBSCRIBERS | _Z_INTEREST_FLAG_QUERYABLES)) != 0) {
        // An aggregate interest takes a declaration on exactly its key; one per interest, under the
        // interest's id, so that each of a face's interests has its own.
        _z_keyexpr_t key = _z_keyexpr_null();
        bool restricted = (interest->flags & _Z_INTEREST_FLAG_RESTRICTED) != 0;
        if (restricted && (_z_get_keyexpr_from_wireexpr(zn, &key, &interest->_keyexpr, peer, true) != _Z_RES_OK)) {
            _Z_DEBUG("Router ignoring an interest on an unknown key expression from face %u", src);
            return;
        }
        _z_wireexpr_t wireexpr = _z_wireexpr_null();
        wireexpr._suffix = restricted ? _z_string_alias(key._keyexpr) : _z_string_alias_str("**");
        if ((interest->flags & _Z_INTEREST_FLAG_SUBSCRIBERS) != 0) {
            _z_n_msg_make_declare(&n_msg, _z_make_decl_subscriber(&wireexpr, interest->_id), interest_id);
            _z_router_send_decl(zn, target, &n_msg);
        }
        if ((interest->flags & _Z_INTEREST_FLAG_QUERYABLES) != 0) {
            // Complete, so that queriers targeting complete queryables send too.
            _z_n_msg_make_declare(&n_msg,
                                  _z_make_decl_queryable(&wireexpr, interest->_id, true, _Z_QUERYABLE_DISTANCE_DEFAULT),
                                  interest_id);
            _z_router_send_decl(zn, target, &n_msg);
        }
        _z_keyexpr_clear(&key);
    }
    if (current) {
        _z_n_msg_make_declare(&n_msg, _z_make_decl_final(), interest_id);
        _z_router_send_decl(zn, target, &n_msg);
    }
}

/*------------------ From the transports ------------------*/

static z_result_t _z_router_from_upstream(_z_session_t *zn, _z_transport_common_t *transport, _z_network_message_t *msg,
                                          _z_transport_peer_common_t *peer) {
    switch (msg->_tag) {
        case _Z_N_PUSH:
            if (!_z_router_route_push(zn, _Z_ROUTER_FACE_UPSTREAM, msg, peer)) {
                _z_n_msg_clear(msg);
                return _Z_RES_OK;
            }
            break;
        case _Z_N_REQUEST:
            return _z_router_route_request(zn, _Z_ROUTER_FACE_UPSTREAM, transport, msg, true, peer);
        case _Z_N_RESPONSE:
            return _z_router_route_response(zn, _Z_ROUTER_FACE_UPSTREAM, transport, msg, true, peer);
        case _Z_N_RESPONSE_FINAL:
            (void)_z_router_route_response_final(zn, _Z_ROUTER_FACE_UPSTREAM, msg);
            _z_n_msg_clear(msg);
            return _Z_RES_OK;
        default:
            break;
    }
    // Everything else the upstream sends is for the local face, as it was for a client.
    return _z_handle_network_message_local(transport, msg, peer);
}

static z_result_t _z_router_from_device(_z_session_t *zn, uint8_t src, _z_transport_common_t *transport,
                                        _z_network_message_t *msg, _z_transport_peer_common_t *peer) {
    z_result_t ret = _Z_RES_OK;
    switch (msg->_tag) {
        case _Z_N_PUSH:
            if (_z_router_route_push(zn, src, msg, peer)) {
                return _z_handle_network_message_local(transport, msg, peer);
            }
            break;

        case _Z_N_DECLARE: {
            const _z_declaration_t *decl = &msg->_body._declare._decl;
            switch (decl->_tag) {
                case _Z_DECL_KEXPR:
                case _Z_UNDECL_KEXPR:
                    // Kept in the peer's own key expression table.
                    return _z_handle_network_message_local(transport, msg, peer);
                default:
                    if (_z_router_is_entity_decl(decl)) {
                        ret = _z_router_declare_entity(zn, src, decl, peer);
                    } else {
                        _Z_DEBUG("Router dropping declaration %d from face %u", decl->_tag, src);
                    }
                    break;
            }
        } break;

        case _Z_N_REQUEST:
            return _z_router_route_request(zn, src, transport, msg, true, peer);
        case _Z_N_RESPONSE:
            return _z_router_route_response(zn, src, transport, msg, true, peer);
        case _Z_N_RESPONSE_FINAL:
            (void)_z_router_route_response_final(zn, src, msg);
            break;

        case _Z_N_INTEREST: {
            const _z_interest_t *interest = &msg->_body._interest._interest;
            if ((interest->flags & _Z_INTEREST_NOT_FINAL_MASK) != 0) {
                _z_router_answer_interest(zn, src, interest, peer);
            }
        } break;

        default:
            _Z_DEBUG("Router dropping network message %d from face %u", msg->_tag, src);
            break;
    }
    _z_n_msg_clear(msg);
    return ret;
}

z_result_t _z_router_receive(_z_session_t *zn, _z_transport_common_t *transport, _z_network_message_t *msg,
                             _z_transport_peer_common_t *peer) {
    uint8_t src = _z_router_source_face(zn, transport, peer);
    if (src == _Z_ROUTER_FACE_UPSTREAM) {
        return _z_router_from_upstream(zn, transport, msg, peer);
    }
    if (src == _Z_ROUTER_FACE_UNKNOWN) {
        _Z_DEBUG("Router dropping a network message from a peer with no face");
        _z_n_msg_clear(msg);
        return _Z_RES_OK;
    }
    return _z_router_from_device(zn, src, transport, msg, peer);
}

/*------------------ From the session ------------------*/

z_result_t _z_router_send_from_local(_z_session_t *zn, const _z_network_message_t *msg, z_reliability_t reliability,
                                     z_congestion_control_t cong_ctrl) {
    switch (msg->_tag) {
        case _Z_N_PUSH:
            // The session delivers its own publications to its own subscribers.
            (void)_z_router_route_push(zn, _Z_ROUTER_FACE_LOCAL, msg, NULL);
            return _Z_RES_OK;

        case _Z_N_DECLARE: {
            const _z_declaration_t *decl = &msg->_body._declare._decl;
            if (_z_router_is_entity_decl(decl)) {
                return _z_router_declare_entity(zn, _Z_ROUTER_FACE_LOCAL, decl, NULL);
            }
        } break;

        case _Z_N_REQUEST:
            return _z_router_route_request(zn, _Z_ROUTER_FACE_LOCAL, NULL, (_z_network_message_t *)msg, false, NULL);
        case _Z_N_RESPONSE:
            return _z_router_route_response(zn, _Z_ROUTER_FACE_LOCAL, NULL, (_z_network_message_t *)msg, false, NULL);
        case _Z_N_RESPONSE_FINAL:
            return _z_router_route_response_final(zn, _Z_ROUTER_FACE_LOCAL, msg);

        case _Z_N_INTEREST: {
            // Publishers and queriers ask for subscribers and queryables, which the router answers itself.
            const _z_interest_t *interest = &msg->_body._interest._interest;
            if (((interest->flags & _Z_INTEREST_NOT_FINAL_MASK) != 0) &&
                ((interest->flags & (_Z_INTEREST_FLAG_SUBSCRIBERS | _Z_INTEREST_FLAG_QUERYABLES)) != 0)) {
                _z_router_answer_interest(zn, _Z_ROUTER_FACE_LOCAL, interest, NULL);
                return _Z_RES_OK;
            }
        } break;

        default:
            break;
    }
    return _z_router_send_upstream(zn, msg, reliability, cong_ctrl);
}

#endif  // Z_FEATURE_ROUTER == 1
