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

// Interests. A face's interest is answered from the entity table, and forwarded upstream under an
// interest id of the router's; for a current interest, the face gets its DeclareFinal once the
// upstream's has come, or after Z_ROUTER_REQUEST_TIMEOUT_MS. What the upstream declares in answer to
// a future interest is kept in the table, as the upstream face's entities, while a future interest
// forwarded upstream covers it; it is declared to the faces whose interests match like any face's
// entities, and tells the router which of the upstream's subscribers and queryables a publication or
// query on a key the interest covers can reach.
//
// Interests the upstream sends are the session's, as they were for a client.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include "router_private.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/session/resource.h"
#include "zenoh-pico/utils/logging.h"

#define _Z_ROUTER_KIND_FLAGS (_Z_INTEREST_FLAG_SUBSCRIBERS | _Z_INTEREST_FLAG_QUERYABLES | _Z_INTEREST_FLAG_TOKENS)

// An interest to send upstream, decided under the router mutex.
typedef struct {
    uint32_t _id;
    uint8_t _flags;  // 0 for an interest final
    _z_keyexpr_t _key;
} _z_router_up_interest_t;

static void _z_router_up_interest_send(_z_session_t *zn, _z_router_up_interest_t *up) {
    _z_interest_t interest;
    if (up->_flags == 0) {
        interest = _z_make_interest_final(up->_id);
    } else if ((up->_flags & _Z_INTEREST_FLAG_RESTRICTED) != 0) {
        _z_wireexpr_t wireexpr = _z_keyexpr_alias_to_wire(&up->_key);
        interest = _z_make_interest(&wireexpr, up->_id, up->_flags);
    } else {
        interest = _z_make_interest(NULL, up->_id, up->_flags);
    }
    _z_network_message_t n_msg;
    _z_n_msg_make_interest(&n_msg, interest);
    z_result_t ret = _z_router_send_upstream(zn, &n_msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
    if (ret != _Z_RES_OK) {
        _Z_DEBUG("Router failed to send interest %u upstream: %d", (unsigned)up->_id, ret);
    }
    _z_n_msg_clear(&n_msg);
    _z_keyexpr_clear(&up->_key);
}

static void _z_router_interest_free(_z_router_interest_t *intr) {
    _z_keyexpr_clear(&intr->_key);
    *intr = (_z_router_interest_t){0};
}

static _z_router_interest_t *_z_router_interest_find(_z_router_t *router, uint8_t face, uint32_t id) {
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_router_interest_t *intr = &router->_interests[i];
        if (intr->_used && (intr->_face == face) && (intr->_id == id)) {
            return intr;
        }
    }
    return NULL;
}

static _z_router_interest_t *_z_router_interest_find_up(_z_router_t *router, uint32_t up_id) {
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_router_interest_t *intr = &router->_interests[i];
        if (intr->_used && (intr->_up_id != 0) && (intr->_up_id == up_id)) {
            return intr;
        }
    }
    return NULL;
}

// Frees an interest; when it was forwarded upstream and is still open there, `up` gets its final.
static bool _z_router_interest_close(_z_router_interest_t *intr, _z_router_up_interest_t *up) {
    bool open_upstream = (intr->_up_id != 0) && ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) != 0);
    if (open_upstream) {
        *up = (_z_router_up_interest_t){._id = intr->_up_id, ._flags = 0, ._key = _z_keyexpr_null()};
    }
    _z_router_interest_free(intr);
    return open_upstream;
}

bool _z_router_upstream_knows(const _z_router_t *router, uint8_t kind, const _z_keyexpr_t *key) {
    uint8_t flag = _z_router_kind_flag(kind);
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        const _z_router_interest_t *intr = &router->_interests[i];
        if (intr->_used && intr->_up_final && ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) != 0) &&
            ((intr->_flags & flag) != 0) &&
            (((intr->_flags & _Z_INTEREST_FLAG_RESTRICTED) == 0) || _z_keyexpr_includes(&intr->_key, key))) {
            return true;
        }
    }
    return false;
}

// Answers interest `intr` from the table: counts the entities an aggregate interest matches, and, when
// it is current, declares them to its face, tagged with its id.
static void _z_router_interest_answer(_z_router_t *router, _z_router_interest_t *intr, _z_router_ops_t *ops) {
    _z_router_target_t target = {._face = intr->_face, ._gen = intr->_gen};
    bool current = (intr->_flags & _Z_INTEREST_FLAG_CURRENT) != 0;
    bool aggregate = (intr->_flags & _Z_INTEREST_FLAG_AGGREGATE) != 0;
    _z_optional_id_t tag = _z_optional_id_make_some(intr->_id);
    for (uint8_t kind = 0; kind < _Z_ROUTER_KINDS; kind++) {
        if ((intr->_flags & _z_router_kind_flag(kind)) == 0) {
            continue;
        }
        for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
            const _z_router_entity_t *ent = &router->_entities[i];
            if (!ent->_used || (ent->_kind != kind) || (ent->_face == intr->_face)) {
                continue;
            }
            const _z_keyexpr_t *key = &router->_keys[ent->_key]._key;
            if (!_z_router_interest_matches(intr, key)) {
                continue;
            }
            if (aggregate) {
                intr->_counts[kind]++;
            } else if (current) {
                _z_router_ops_push(ops, target, _z_router_decl_tag(kind), ent->_eid, ent->_complete, tag, key);
            }
        }
        if (aggregate && current && (intr->_counts[kind] > 0)) {
            _z_router_ops_push(ops, target, _z_router_decl_tag(kind), intr->_id, true, tag, &intr->_key);
        }
    }
}

// The face's interest `id` is closed: frees it, and its final goes upstream.
static void _z_router_interest_final(_z_session_t *zn, uint8_t src, uint32_t id) {
    _z_router_t *router = &zn->_router;
    _z_router_ops_t ops = _z_router_ops_null();
    _z_router_up_interest_t up;
    bool send_up = false;
    _z_router_lock(router);
    _z_router_interest_t *intr = _z_router_interest_find(router, src, id);
    if (intr != NULL) {
        send_up = _z_router_interest_close(intr, &up);
        _z_router_entity_purge_upstream(router, &ops);
    }
    _z_router_changed(router);
    _z_router_unlock(router);
    _z_router_ops_send(zn, &ops);
    if (send_up) {
        _z_router_up_interest_send(zn, &up);
    }
}

void _z_router_interest_receive(_z_session_t *zn, uint8_t src, const _z_interest_t *interest,
                                _z_transport_peer_common_t *peer) {
    _z_router_t *router = &zn->_router;
    if ((interest->flags & _Z_INTEREST_NOT_FINAL_MASK) == 0) {
        _z_router_interest_final(zn, src, interest->_id);
        return;
    }
    // An interest id sent again replaces the interest, as a reconnecting session does.
    _z_router_interest_final(zn, src, interest->_id);

    bool current = (interest->flags & _Z_INTEREST_FLAG_CURRENT) != 0;
    bool future = (interest->flags & _Z_INTEREST_FLAG_FUTURE) != 0;
    _z_router_target_t target;
    _z_router_lock(router);
    target = _z_router_target(router, src);
    _z_router_changed(router);
    _z_router_unlock(router);

    _z_keyexpr_t key = _z_keyexpr_null();
    if (((interest->flags & _Z_INTEREST_FLAG_RESTRICTED) != 0) &&
        (_z_get_keyexpr_from_wireexpr(zn, &key, &interest->_keyexpr, (src == _Z_ROUTER_FACE_LOCAL) ? NULL : peer,
                                      true) != _Z_RES_OK)) {
        _Z_DEBUG("Router answering an interest on an unknown key expression from face %u", src);
        if (current) {
            _z_router_ops_t ops = _z_router_ops_null();
            _z_router_ops_push(&ops, target, _Z_DECL_FINAL, 0, false, _z_optional_id_make_some(interest->_id), NULL);
            _z_router_ops_send(zn, &ops);
        }
        return;
    }

    _z_router_ops_t ops = _z_router_ops_null();
    _z_router_up_interest_t up = {0};
    bool forward = _z_router_upstream_is_open(zn);
    _z_router_lock(router);
    _z_router_interest_t *intr = NULL;
    if (current || future) {
        for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
            if (!router->_interests[i]._used) {
                intr = &router->_interests[i];
                break;
            }
        }
    }
    _z_router_interest_t unrecorded;
    if (intr == NULL) {
        // Answered from the table only, as it cannot be recorded.
        router->_stats._interests_dropped++;
        _Z_WARN("Router interest table full, answering interest %u of face %u from the table only",
                (unsigned)interest->_id, src);
        intr = &unrecorded;
        forward = false;
    }
    *intr = (_z_router_interest_t){._key = _z_keyexpr_null(),
                                   ._id = interest->_id,
                                   ._start = z_clock_now(),
                                   ._gen = target._gen,
                                   ._face = src,
                                   ._flags = interest->flags,
                                   ._used = true};
    // The key resolved from the message may alias it: the interest keeps a copy.
    if (_z_keyexpr_copy(&intr->_key, &key) != _Z_RES_OK) {
        _Z_WARN("Router out of memory, answering interest %u of face %u from the table only", (unsigned)interest->_id,
                src);
        forward = false;
    }
    _z_keyexpr_clear(&key);
    _z_router_interest_answer(router, intr, &ops);
    if (forward) {
        intr->_up_id = ++router->_next_interest_id;
        if (intr->_up_id == 0) {
            intr->_up_id = ++router->_next_interest_id;
        }
        up = (_z_router_up_interest_t){._id = intr->_up_id, ._flags = intr->_flags, ._key = _z_keyexpr_null()};
        if (_z_keyexpr_copy(&up._key, &intr->_key) != _Z_RES_OK) {
            forward = false;
            intr->_up_id = 0;
        }
    }
    intr->_waiting_final = current && forward;
    if (current && !intr->_waiting_final) {
        _z_router_ops_push(&ops, target, _Z_DECL_FINAL, 0, false, _z_optional_id_make_some(intr->_id), NULL);
    }
    if ((intr == &unrecorded) || (!future && !intr->_waiting_final)) {
        _z_router_interest_free(intr);
    }
    _z_router_changed(router);
    _z_router_unlock(router);

    _z_router_ops_send(zn, &ops);
    if (forward) {
        _z_router_up_interest_send(zn, &up);
    }
}

void _z_router_upstream_declare(_z_session_t *zn, _z_network_message_t *msg, _z_transport_peer_common_t *peer) {
    _z_router_t *router = &zn->_router;
    const _z_n_msg_declare_t *decl = &msg->_body._declare;
    bool tagged = decl->_interest_id.has_value && (decl->_interest_id.value != 0);
    _z_router_ops_t ops = _z_router_ops_null();

    uint8_t kind = _Z_ROUTER_KIND_SUBSCRIBER;
    const _z_wireexpr_t *wireexpr = NULL;
    uint32_t id = 0;
    bool complete = false;
    bool declare = true;
    switch (decl->_decl._tag) {
        case _Z_DECL_FINAL: {
            _z_router_lock(router);
            _z_router_interest_t *intr = tagged ? _z_router_interest_find_up(router, decl->_interest_id.value) : NULL;
            if (intr != NULL) {
                intr->_up_final = true;
                if (intr->_waiting_final) {
                    intr->_waiting_final = false;
                    _z_router_ops_push(&ops, (_z_router_target_t){._face = intr->_face, ._gen = intr->_gen},
                                       _Z_DECL_FINAL, 0, false, _z_optional_id_make_some(intr->_id), NULL);
                }
                if ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) == 0) {
                    _z_router_interest_free(intr);
                }
            }
            _z_router_changed(router);
            _z_router_unlock(router);
            _z_router_ops_send(zn, &ops);
            _z_n_msg_clear(msg);
            return;
        }
        case _Z_DECL_SUBSCRIBER:
            wireexpr = &decl->_decl._body._decl_subscriber._keyexpr;
            id = decl->_decl._body._decl_subscriber._id;
            break;
        case _Z_DECL_QUERYABLE:
            kind = _Z_ROUTER_KIND_QUERYABLE;
            wireexpr = &decl->_decl._body._decl_queryable._keyexpr;
            id = decl->_decl._body._decl_queryable._id;
            complete = decl->_decl._body._decl_queryable._ext_queryable_info._complete;
            break;
        case _Z_DECL_TOKEN:
            kind = _Z_ROUTER_KIND_TOKEN;
            wireexpr = &decl->_decl._body._decl_token._keyexpr;
            id = decl->_decl._body._decl_token._id;
            break;
        case _Z_UNDECL_SUBSCRIBER:
            declare = false;
            id = decl->_decl._body._undecl_subscriber._id;
            break;
        case _Z_UNDECL_QUERYABLE:
            declare = false;
            kind = _Z_ROUTER_KIND_QUERYABLE;
            id = decl->_decl._body._undecl_queryable._id;
            break;
        case _Z_UNDECL_TOKEN:
            declare = false;
            kind = _Z_ROUTER_KIND_TOKEN;
            id = decl->_decl._body._undecl_token._id;
            break;
        default:
            _z_n_msg_clear(msg);
            return;
    }

    if (!declare) {
        _z_router_lock(router);
        _z_router_entity_undeclare(router, kind, _Z_ROUTER_FACE_UPSTREAM, id, &ops);
        _z_router_changed(router);
        _z_router_unlock(router);
        _z_router_ops_send(zn, &ops);
        _z_n_msg_clear(msg);
        return;
    }

    _z_keyexpr_t key;
    if (_z_get_keyexpr_from_wireexpr(zn, &key, wireexpr, peer, true) != _Z_RES_OK) {
        _Z_DEBUG("Router dropping an upstream declaration on an unknown key expression");
        _z_n_msg_clear(msg);
        return;
    }
    _z_router_lock(router);
    _z_router_interest_t *intr = tagged ? _z_router_interest_find_up(router, decl->_interest_id.value) : NULL;
    if (tagged && (intr == NULL)) {
        // An answer to an interest that has been closed since.
    } else if ((intr != NULL) && ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) == 0)) {
        // An answer to a current interest only: passed on to its face, and not kept.
        _z_router_target_t target = {._face = intr->_face, ._gen = intr->_gen};
        _z_optional_id_t tag = _z_optional_id_make_some(intr->_id);
        if ((intr->_flags & _Z_INTEREST_FLAG_AGGREGATE) != 0) {
            _z_router_ops_push(&ops, target, _z_router_decl_tag(kind), intr->_id, true, tag, &intr->_key);
        } else {
            _z_router_ops_push(&ops, target, _z_router_decl_tag(kind), _Z_ROUTER_EID_BASE + (++router->_next_eid),
                               complete, tag, &key);
        }
    } else {
        // Kept, and declared to the faces whose future interests match, that one's included.
        (void)_z_router_entity_declare(router, kind, _Z_ROUTER_FACE_UPSTREAM, id, &key, complete, &ops);
    }
    _z_router_changed(router);
    _z_router_unlock(router);
    _z_keyexpr_clear(&key);
    _z_router_ops_send(zn, &ops);
    _z_n_msg_clear(msg);
}

void _z_router_interests_face_removed(_z_session_t *zn, uint8_t face) {
    _z_router_t *router = &zn->_router;
    _z_router_ops_t ops = _z_router_ops_null();
    _z_router_up_interest_t up[Z_ROUTER_MAX_INTERESTS];
    size_t n_up = 0;
    _z_router_lock(router);
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_router_interest_t *intr = &router->_interests[i];
        if (intr->_used && (intr->_face == face) && _z_router_interest_close(intr, &up[n_up])) {
            n_up++;
        }
    }
    _z_router_entity_purge_upstream(router, &ops);
    _z_router_changed(router);
    _z_router_unlock(router);
    _z_router_ops_send(zn, &ops);
    for (size_t i = 0; i < n_up; i++) {
        _z_router_up_interest_send(zn, &up[i]);
    }
}

void _z_router_interests_upstream_reopened(_z_session_t *zn) {
    _z_router_t *router = &zn->_router;
    _z_router_ops_t ops = _z_router_ops_null();
    _z_router_up_interest_t up[Z_ROUTER_MAX_INTERESTS];
    size_t n_up = 0;
    _z_router_lock(router);
    // What the old connection declared is gone; the interests forwarded again bring it back.
    _z_router_entity_remove_face(router, _Z_ROUTER_FACE_UPSTREAM, &ops);
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_router_interest_t *intr = &router->_interests[i];
        if (!intr->_used) {
            continue;
        }
        intr->_up_final = false;
        if (intr->_waiting_final) {
            intr->_waiting_final = false;
            _z_router_ops_push(&ops, (_z_router_target_t){._face = intr->_face, ._gen = intr->_gen}, _Z_DECL_FINAL, 0,
                               false, _z_optional_id_make_some(intr->_id), NULL);
        }
        if ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) == 0) {
            _z_router_interest_free(intr);
            continue;
        }
        if (intr->_up_id == 0) {
            intr->_up_id = ++router->_next_interest_id;
        }
        // Current too, so that the router learns what the upstream has now.
        up[n_up] = (_z_router_up_interest_t){
            ._id = intr->_up_id, ._flags = intr->_flags | _Z_INTEREST_FLAG_CURRENT, ._key = _z_keyexpr_null()};
        if (_z_keyexpr_copy(&up[n_up]._key, &intr->_key) == _Z_RES_OK) {
            n_up++;
        }
    }
    _z_router_changed(router);
    _z_router_unlock(router);
    _z_router_ops_send(zn, &ops);
    for (size_t i = 0; i < n_up; i++) {
        _z_router_up_interest_send(zn, &up[i]);
    }
}

void _z_router_interests_expire(_z_session_t *zn) {
    _z_router_t *router = &zn->_router;
    _z_router_ops_t ops = _z_router_ops_null();
    _z_router_lock(router);
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_router_interest_t *intr = &router->_interests[i];
        if (intr->_used && intr->_waiting_final && (z_clock_elapsed_ms(&intr->_start) >= Z_ROUTER_REQUEST_TIMEOUT_MS)) {
            _Z_DEBUG("Router interest %u of face %u timed out upstream", (unsigned)intr->_id, intr->_face);
            intr->_waiting_final = false;
            _z_router_ops_push(&ops, (_z_router_target_t){._face = intr->_face, ._gen = intr->_gen}, _Z_DECL_FINAL, 0,
                               false, _z_optional_id_make_some(intr->_id), NULL);
            if ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) == 0) {
                _z_router_interest_free(intr);
            }
        }
    }
    _z_router_changed(router);
    _z_router_unlock(router);
    _z_router_ops_send(zn, &ops);
}

#endif  // Z_FEATURE_ROUTER == 1
