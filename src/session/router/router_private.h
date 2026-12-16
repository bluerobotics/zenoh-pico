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

#ifndef ZENOH_PICO_SESSION_ROUTER_PRIVATE_H
#define ZENOH_PICO_SESSION_ROUTER_PRIVATE_H

#include "zenoh-pico/net/session.h"
#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

// Not a face: a message from a peer that has none is dropped.
#define _Z_ROUTER_FACE_UNKNOWN 0xFF

// Lock order: a transport's peer mutex, then the router mutex. Nothing is sent while the router
// mutex is held.
static inline void _z_router_lock(_z_router_t *router) {
#if Z_FEATURE_MULTI_THREAD == 1
    (void)_z_mutex_lock(&router->_mutex);
#else
    _ZP_UNUSED(router);
#endif
}

static inline void _z_router_unlock(_z_router_t *router) {
#if Z_FEATURE_MULTI_THREAD == 1
    (void)_z_mutex_unlock(&router->_mutex);
#else
    _ZP_UNUSED(router);
#endif
}

// A face to send to, looked up under the router mutex and sent to after it is released.
typedef struct {
    uint8_t _face;
    uint16_t _gen;
} _z_router_target_t;

// An entity to declare (again) or undeclare upstream, decided under the router mutex.
typedef struct {
    bool _declare;
    bool _complete;
    uint8_t _kind;
    uint32_t _id;
    _z_keyexpr_t _key;  // owned; only for a declaration
} _z_router_up_op_t;

// Room for the operations one declaration or undeclaration requires.
#define _Z_ROUTER_OPS_PER_DECL 3

// Sends to one face; to a face freed since it was looked up, sends nothing.
z_result_t _z_router_send_face(_z_session_t *zn, _z_router_target_t target, const _z_network_message_t *msg,
                               z_reliability_t reliability, z_congestion_control_t cong_ctrl);
z_result_t _z_router_send_upstream(_z_session_t *zn, const _z_network_message_t *msg, z_reliability_t reliability,
                                   z_congestion_control_t cong_ctrl);

// Entity table (table.c). The router mutex must be held; each returns the upstream operations it
// requires in `ops`, counting them in `n_ops`.
z_result_t _z_router_entity_declare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id,
                                    const _z_keyexpr_t *key, bool complete, _z_router_up_op_t *ops, size_t *n_ops);
void _z_router_entity_undeclare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id, _z_router_up_op_t *ops,
                                size_t *n_ops);
// Room for Z_ROUTER_MAX_ENTITIES operations.
void _z_router_entity_remove_face(_z_router_t *router, uint8_t face, _z_router_up_op_t *ops, size_t *n_ops);
// The faces with an entity of `kind` whose key intersects `key`; in `complete` (when not NULL), those
// with a complete queryable that includes it.
void _z_router_entity_match(const _z_router_t *router, uint8_t kind, const _z_keyexpr_t *key,
                            _z_router_face_mask_t *all, _z_router_face_mask_t *complete);
// Sends the operations upstream and frees them.
void _z_router_up_ops_send(_z_session_t *zn, _z_router_up_op_t *ops, size_t n_ops);

// Pending requests (query.c).
// Sends a ResponseFinal for request `rid` to face `target`.
void _z_router_send_final(_z_session_t *zn, _z_router_target_t target, _z_zint_t rid);
// Settles the queries a removed face was part of. The router mutex must not be held.
void _z_router_requests_face_removed(_z_session_t *zn, uint8_t face);
// Routes a query, a response and a final. `msg` is taken when `owned`; `transport` and `peer` are the
// source's (NULL for the local face).
z_result_t _z_router_route_request(_z_session_t *zn, uint8_t src, _z_transport_common_t *transport,
                                   _z_network_message_t *msg, bool owned, _z_transport_peer_common_t *peer);
z_result_t _z_router_route_response(_z_session_t *zn, uint8_t src, _z_transport_common_t *transport,
                                    _z_network_message_t *msg, bool owned, _z_transport_peer_common_t *peer);
z_result_t _z_router_route_response_final(_z_session_t *zn, uint8_t src, const _z_network_message_t *msg);

#endif  // Z_FEATURE_ROUTER == 1

#endif  // ZENOH_PICO_SESSION_ROUTER_PRIVATE_H
