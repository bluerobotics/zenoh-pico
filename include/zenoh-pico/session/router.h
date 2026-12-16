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

#ifndef INCLUDE_ZENOH_PICO_SESSION_ROUTER_H
#define INCLUDE_ZENOH_PICO_SESSION_ROUTER_H

#include <stdbool.h>
#include <stdint.h>

#include "zenoh-pico/config.h"
#include "zenoh-pico/protocol/core.h"
#include "zenoh-pico/protocol/definitions/network.h"
#include "zenoh-pico/runtime/runtime.h"
#include "zenoh-pico/session/keyexpr.h"
#include "zenoh-pico/transport/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#if Z_FEATURE_ROUTER == 1

// The gateway router (docs/gateway-router-spec.md).
//
// The session's `_tp` is the upstream: an ordinary client transport to a zenoh router. Each listen
// endpoint opens a downstream transport in `_down`, which accepts devices as clients. Every device,
// the upstream and the session itself are faces; network messages are forwarded between faces by
// the subscribers, queryables and tokens declared on each, and declarations by the interests of each.

// Downstream transports (listen endpoints), for example one per CAN bus.
#ifndef Z_ROUTER_MAX_DOWN
#define Z_ROUTER_MAX_DOWN 4
#endif
// Faces, counting the local and the upstream faces. At most 64: routes are 64-bit face masks.
#ifndef Z_ROUTER_MAX_FACES
#define Z_ROUTER_MAX_FACES 32
#endif
// Subscribers, queryables and tokens of all faces together, those the upstream declared included.
#ifndef Z_ROUTER_MAX_ENTITIES
#define Z_ROUTER_MAX_ENTITIES 96
#endif
// Distinct (kind, key expression) pairs; each one a face other than the upstream declared is declared
// once upstream.
#ifndef Z_ROUTER_MAX_KEYS
#define Z_ROUTER_MAX_KEYS 64
#endif
// Interests of all faces: future ones, and current ones waiting for the upstream's answer.
#ifndef Z_ROUTER_MAX_INTERESTS
#define Z_ROUTER_MAX_INTERESTS 32
#endif
// Forwarded queries waiting for their finals.
#ifndef Z_ROUTER_MAX_PENDING_REQUESTS
#define Z_ROUTER_MAX_PENDING_REQUESTS 16
#endif
// Longest a forwarded query waits for its finals, and how long one with no timeout of its own waits.
#ifndef Z_ROUTER_REQUEST_TIMEOUT_MS
#define Z_ROUTER_REQUEST_TIMEOUT_MS 10000
#endif

// Key expressions the router declares an id for to the devices it forwards them to repeatedly, so that
// publications to them carry a short id instead of the whole key. 0 sends whole keys only.
#ifndef Z_ROUTER_MAX_WIRE_KEYS
#define Z_ROUTER_MAX_WIRE_KEYS 32
#endif
// Routes (faces matching a key) remembered until the tables change. 0 disables the cache.
#ifndef Z_ROUTER_ROUTE_CACHE
#define Z_ROUTER_ROUTE_CACHE 16
#endif

#if Z_ROUTER_MAX_FACES > 64 || Z_ROUTER_MAX_FACES < 3
#error "Z_ROUTER_MAX_FACES must be between 3 and 64"
#endif

#define _Z_ROUTER_FACE_LOCAL 0
#define _Z_ROUTER_FACE_UPSTREAM 1
#define _Z_ROUTER_FACE_FIRST_DOWN 2
// The face of a peer that no face was given to (_z_transport_peer_common_t._face).
#define _Z_ROUTER_FACE_NONE 0

typedef uint64_t _z_router_face_mask_t;

// The kinds of entity the router tables.
#define _Z_ROUTER_KIND_SUBSCRIBER 0
#define _Z_ROUTER_KIND_QUERYABLE 1
#define _Z_ROUTER_KIND_TOKEN 2
#define _Z_ROUTER_KINDS 3

typedef struct {
    // The device's transport and peer. Both are NULL in unit tests that send through the test hook.
    _z_transport_unicast_t *_down;
    _z_transport_peer_unicast_t *_peer;
    // Changes each time the slot is reused, so a send that looked the face up before it was freed
    // can tell.
    uint16_t _gen;
    bool _used;
} _z_router_face_t;

typedef struct {
    _z_keyexpr_t _key;
    uint8_t _kind;
    // Entities of this kind on this key, over all faces; 0 marks a free slot.
    uint16_t _refs;
    // Those of faces other than the upstream: the key is declared upstream while there are any.
    uint16_t _count;
    // How many of those are complete queryables. The upstream one is complete while any is.
    uint16_t _complete;
    // The entity id of the entity declared upstream for this key.
    uint32_t _up_id;
} _z_router_key_t;

typedef struct {
    uint32_t _id;   // the entity id the face gave it
    uint32_t _eid;  // the one the router gives it on other faces
    uint8_t _face;
    uint8_t _kind;
    uint8_t _key;  // index in _keys
    bool _complete;
    bool _used;
} _z_router_entity_t;

// A key expression the router may declare an id for to devices.
typedef struct {
    _z_keyexpr_t _key;
    _z_router_face_mask_t _declared;  // the device faces the id was declared to
    uint32_t _last;                   // when it was last used, in router ticks
    uint16_t _id;                     // 0 marks a free slot
    uint8_t _uses;                    // forwards to devices, saturating: an id is declared from the second
} _z_router_wire_key_t;

// The faces with an entity of one kind matching a key, as computed at table version `_version`.
typedef struct {
    _z_keyexpr_t _key;
    _z_router_face_mask_t _all;
    _z_router_face_mask_t _complete;
    uint32_t _version;
    uint32_t _last;
    uint8_t _kind;
    bool _knows;  // whether the upstream's entities on the key are known
    bool _used;
} _z_router_route_t;

// Counters, since the session opened. They wrap.
typedef struct {
    uint32_t _pushes_forwarded;      // publications sent to a face
    uint32_t _pushes_kept_upstream;  // publications not sent upstream, as nothing beyond it matched
    uint32_t _requests_forwarded;    // queries sent to a face
    uint32_t _requests_answered;     // queries answered at once: nothing to route to, or no room
    uint32_t _send_failures;         // sends to a face that failed, dropped by congestion control included
    uint32_t _entities_dropped;      // declarations the entity table had no room for
    uint32_t _interests_dropped;     // interests the interest table had no room for
    uint32_t _keyexprs_declared;     // key expression ids declared to devices
} _z_router_stats_t;

// An interest of a face: kept while it is future, or while its current answer waits for the upstream's.
typedef struct {
    _z_keyexpr_t _key;  // null when unrestricted
    uint32_t _id;       // the face's interest id
    uint32_t _up_id;    // the id it was forwarded upstream with; 0 when it was not
    // For an aggregate future interest, the entities of other faces matching it, by kind.
    uint16_t _counts[_Z_ROUTER_KINDS];
    z_clock_t _start;
    uint16_t _gen;
    uint8_t _face;
    uint8_t _flags;
    bool _waiting_final;  // its DeclareFinal waits for the upstream's
    bool _up_final;       // the upstream answered it: the upstream entities it covers are known
    bool _used;
} _z_router_interest_t;

// A query forwarded to other faces, under a request id of the router's.
typedef struct {
    _z_zint_t _src_rid;              // the source's request id
    uint32_t _rid;                   // the router's, sent to every destination
    _z_router_face_mask_t _waiting;  // destinations whose final has not come
    z_clock_t _start;
    uint32_t _timeout_ms;
    uint16_t _src_gen;
    uint8_t _src;
    bool _used;
} _z_router_request_t;

typedef struct {
#if Z_FEATURE_MULTI_THREAD == 1
    _z_mutex_t _mutex;
#endif
    _z_transport_t _down[Z_ROUTER_MAX_DOWN];
    size_t _down_len;
    _z_router_face_t _faces[Z_ROUTER_MAX_FACES];
    uint16_t _next_gen;
    _z_router_key_t _keys[Z_ROUTER_MAX_KEYS];
    uint32_t _next_up_id;
    _z_router_entity_t _entities[Z_ROUTER_MAX_ENTITIES];
    uint32_t _next_eid;
    _z_router_request_t _requests[Z_ROUTER_MAX_PENDING_REQUESTS];
    uint32_t _next_rid;
    _z_router_interest_t _interests[Z_ROUTER_MAX_INTERESTS];
    uint32_t _next_interest_id;
#if Z_ROUTER_MAX_WIRE_KEYS > 0
    _z_router_wire_key_t _wire_keys[Z_ROUTER_MAX_WIRE_KEYS];
    uint16_t _next_wire_id;
#endif
#if Z_ROUTER_ROUTE_CACHE > 0
    _z_router_route_t _routes[Z_ROUTER_ROUTE_CACHE];
#endif
    uint32_t _version;  // changes with every change to the entity and interest tables
    uint32_t _tick;
    _z_router_stats_t _stats;
    // Stands for the local face where the session's handlers expect a peer.
    _z_transport_peer_common_t _local_peer;
} _z_router_t;

struct _z_session_t;

z_result_t _z_router_init(_z_router_t *router);
// Closes the downstream transports and frees the tables.
void _z_router_clear(_z_router_t *router);

// Spawns the downstream transports' keep-alive and lease tasks, and the read task that serves the
// upstream and every downstream transport.
z_result_t _z_router_start_tasks(struct _z_session_t *zn);

// Gives an accepted device a face. Fails when all faces are taken.
z_result_t _z_router_face_add(struct _z_session_t *zn, _z_transport_unicast_t *down, _z_transport_peer_unicast_t *peer);
// Frees a removed peer's face, undeclaring its entities and interests and settling the queries it was
// part of.
void _z_router_peer_removed(struct _z_session_t *zn, _z_transport_peer_common_t *peer);
// After the upstream transport was reopened: forgets what the upstream declared, and redeclares the
// entities and future interests upstream.
void _z_router_upstream_reopened(struct _z_session_t *zn);

// Sends a final for each forwarded query, and each interest answer waiting for the upstream, whose
// time is up. The read task calls it.
void _z_router_requests_expire(struct _z_session_t *zn);

// Routes a network message received on `transport` from `peer`. Takes the message.
z_result_t _z_router_receive(struct _z_session_t *zn, _z_transport_common_t *transport, _z_network_message_t *msg,
                             _z_transport_peer_common_t *peer);
// Routes a network message the session sends.
z_result_t _z_router_send_from_local(struct _z_session_t *zn, const _z_network_message_t *msg,
                                     z_reliability_t reliability, z_congestion_control_t cong_ctrl);

// A copy of the counters, and the number of faces, entities and interests in use.
typedef struct {
    _z_router_stats_t _stats;
    size_t _faces;
    size_t _entities;
    size_t _interests;
    size_t _pending_requests;
    size_t _wire_keys;
} _z_router_info_t;
void _z_router_info(struct _z_session_t *zn, _z_router_info_t *info);

#if defined(Z_TEST_HOOKS)
// Replaces every send to a face, upstream included. For unit tests.
typedef z_result_t (*_z_router_send_override_fn)(uint8_t face, const _z_network_message_t *msg);
void _z_router_set_send_override(_z_router_send_override_fn fn);
#endif

#endif  // Z_FEATURE_ROUTER == 1

#ifdef __cplusplus
}
#endif

#endif /* INCLUDE_ZENOH_PICO_SESSION_ROUTER_H */
