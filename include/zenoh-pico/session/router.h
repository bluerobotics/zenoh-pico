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
// the subscribers declared on each.

// Downstream transports (listen endpoints), for example one per CAN bus.
#ifndef Z_ROUTER_MAX_DOWN
#define Z_ROUTER_MAX_DOWN 4
#endif
// Faces, counting the local and the upstream faces. At most 64: routes are 64-bit face masks.
#ifndef Z_ROUTER_MAX_FACES
#define Z_ROUTER_MAX_FACES 32
#endif
// Subscribers declared by all faces together.
#ifndef Z_ROUTER_MAX_SUBSCRIBERS
#define Z_ROUTER_MAX_SUBSCRIBERS 64
#endif
// Distinct subscribed key expressions, each declared once upstream.
#ifndef Z_ROUTER_MAX_KEYS
#define Z_ROUTER_MAX_KEYS 32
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
    // Subscribers on this key, over all faces; 0 marks a free slot.
    uint16_t _count;
    // The entity id of the subscriber declared upstream for this key.
    uint32_t _up_id;
} _z_router_key_t;

typedef struct {
    uint32_t _id;  // the entity id the face gave it
    uint8_t _face;
    uint8_t _key;  // index in _keys
    bool _used;
} _z_router_sub_t;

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
    _z_router_sub_t _subs[Z_ROUTER_MAX_SUBSCRIBERS];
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
// Frees a removed peer's face, undeclaring its subscribers.
void _z_router_peer_removed(struct _z_session_t *zn, _z_transport_peer_common_t *peer);
// Redeclares the subscribers upstream after the upstream transport was reopened.
void _z_router_upstream_reopened(struct _z_session_t *zn);

// Routes a network message received on `transport` from `peer`. Takes the message.
z_result_t _z_router_receive(struct _z_session_t *zn, _z_transport_common_t *transport, _z_network_message_t *msg,
                             _z_transport_peer_common_t *peer);
// Routes a network message the session sends.
z_result_t _z_router_send_from_local(struct _z_session_t *zn, const _z_network_message_t *msg,
                                     z_reliability_t reliability, z_congestion_control_t cong_ctrl);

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
