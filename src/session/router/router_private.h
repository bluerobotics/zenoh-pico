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
#include "zenoh-pico/protocol/definitions/interest.h"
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

#define _Z_ROUTER_BIT(face) (((_z_router_face_mask_t)1) << (face))

// Entity ids the router gives on other faces start here, apart from the interest ids it answers
// aggregate interests with.
#define _Z_ROUTER_EID_BASE 0x10000000u

// A declaration to send to a face, decided under the router mutex and sent after it is released.
typedef struct {
    _z_router_target_t _target;
    uint8_t _tag;  // a declaration tag: _Z_DECL_SUBSCRIBER ... _Z_DECL_FINAL
    bool _complete;
    uint32_t _id;
    _z_optional_id_t _interest_id;
    _z_keyexpr_t _key;  // owned; for a declaration of an entity
} _z_router_op_t;

typedef struct {
    _z_router_op_t *_ops;
    size_t _len;
    size_t _cap;
} _z_router_ops_t;

static inline _z_router_ops_t _z_router_ops_null(void) { return (_z_router_ops_t){0}; }
// Appends an operation; `key` (may be NULL) is copied. Logs and drops it when out of memory.
void _z_router_ops_push(_z_router_ops_t *ops, _z_router_target_t target, uint8_t tag, uint32_t id, bool complete,
                        _z_optional_id_t interest_id, const _z_keyexpr_t *key);
// Sends the operations, the local face's to the session, and frees them. The router mutex must not
// be held.
void _z_router_ops_send(_z_session_t *zn, _z_router_ops_t *ops);

// The declaration and undeclaration tags of a kind of entity.
uint8_t _z_router_decl_tag(uint8_t kind);
uint8_t _z_router_undecl_tag(uint8_t kind);
// The interest flag of a kind of entity.
uint8_t _z_router_kind_flag(uint8_t kind);

// Sends to one face; to a face freed since it was looked up, sends nothing.
z_result_t _z_router_send_face(_z_session_t *zn, _z_router_target_t target, const _z_network_message_t *msg,
                               z_reliability_t reliability, z_congestion_control_t cong_ctrl);
z_result_t _z_router_send_upstream(_z_session_t *zn, const _z_network_message_t *msg, z_reliability_t reliability,
                                   z_congestion_control_t cong_ctrl);
// Like _z_router_send_face. For a device, `wire` may point at the message's key, and `key` give it whole:
// a key forwarded repeatedly is then sent with an id the router declares to the device first. The
// message is changed while it is sent, and restored.
z_result_t _z_router_send_face_key(_z_session_t *zn, _z_router_target_t target, _z_network_message_t *msg,
                                   _z_wireexpr_t *wire, const _z_keyexpr_t *key, z_reliability_t reliability,
                                   z_congestion_control_t cong_ctrl);
bool _z_router_upstream_is_open(_z_session_t *zn);

// The tables changed: cached routes are stale. The router mutex must be held.
static inline void _z_router_changed(_z_router_t *router) { router->_version++; }
// The faces with an entity of `kind` matching `key`, those with a complete one including it (see
// _z_router_entity_match), and whether the upstream's are known, from the route cache when it can.
// The router mutex must be held.
void _z_router_route_lookup(_z_router_t *router, uint8_t kind, const _z_keyexpr_t *key, _z_router_face_mask_t *all,
                            _z_router_face_mask_t *complete, bool *knows);
_z_router_target_t _z_router_target(const _z_router_t *router, uint8_t face);

// Entity table (table.c). The router mutex must be held; each adds what it requires sending, upstream
// and to the faces whose interests match, to `ops`.
z_result_t _z_router_entity_declare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id,
                                    const _z_keyexpr_t *key, bool complete, _z_router_ops_t *ops);
// Every entity of `kind` with `id` on `face`; for the upstream, which may have declared it under
// several interests, all of them.
void _z_router_entity_undeclare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id, _z_router_ops_t *ops);
void _z_router_entity_remove_face(_z_router_t *router, uint8_t face, _z_router_ops_t *ops);
// Removes the upstream's entities that no future interest forwarded upstream covers any more.
void _z_router_entity_purge_upstream(_z_router_t *router, _z_router_ops_t *ops);
// The faces with an entity of `kind` whose key intersects `key`; in `complete` (when not NULL), those
// with a complete queryable that includes it.
void _z_router_entity_match(const _z_router_t *router, uint8_t kind, const _z_keyexpr_t *key,
                            _z_router_face_mask_t *all, _z_router_face_mask_t *complete);
// Whether an entity on `key` matches interest `intr`.
bool _z_router_interest_matches(const _z_router_interest_t *intr, const _z_keyexpr_t *key);
// Adds an entity's declaration (or undeclaration) to the future interests of other faces it matches.
void _z_router_entity_notify(_z_router_t *router, const _z_router_entity_t *ent, bool declared, _z_router_ops_t *ops);

// Interests (interest.c).
// Whether the upstream's entities of `kind` on `key` are known, from a future interest it answered.
bool _z_router_upstream_knows(const _z_router_t *router, uint8_t kind, const _z_keyexpr_t *key);
// An interest, or interest final, from face `src`.
void _z_router_interest_receive(_z_session_t *zn, uint8_t src, const _z_interest_t *interest,
                                _z_transport_peer_common_t *peer);
// A declaration from the upstream. Takes the message.
void _z_router_upstream_declare(_z_session_t *zn, _z_network_message_t *msg, _z_transport_peer_common_t *peer);
// Closes a removed face's interests. The router mutex must not be held.
void _z_router_interests_face_removed(_z_session_t *zn, uint8_t face);
// After the upstream reconnected: answers the interests waiting for it and forwards the future ones again.
void _z_router_interests_upstream_reopened(_z_session_t *zn);
void _z_router_interests_expire(_z_session_t *zn);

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
