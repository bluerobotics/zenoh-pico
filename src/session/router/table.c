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

// The entity table: every face's subscribers, queryables and tokens, the upstream's included.
//
// Each distinct (kind, key) that a face other than the upstream declared is declared upstream once,
// under an entity id of the router's; a queryable declared upstream is complete while any of the
// queryables it stands for is. The upstream's own entities come from the interests the router
// forwarded to it, and are kept only while one of them covers them.
//
// Each change is also declared to the faces with a matching future interest: for an aggregate
// interest, one entity on the interest's key while any matches, under the interest's id; otherwise,
// each entity under an id of the router's.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include "router_private.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/session/queryable.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/system/common/platform.h"
#include "zenoh-pico/utils/logging.h"

/*------------------ Operations ------------------*/

uint8_t _z_router_decl_tag(uint8_t kind) {
    switch (kind) {
        case _Z_ROUTER_KIND_QUERYABLE:
            return _Z_DECL_QUERYABLE;
        case _Z_ROUTER_KIND_TOKEN:
            return _Z_DECL_TOKEN;
        default:
            return _Z_DECL_SUBSCRIBER;
    }
}

uint8_t _z_router_undecl_tag(uint8_t kind) {
    switch (kind) {
        case _Z_ROUTER_KIND_QUERYABLE:
            return _Z_UNDECL_QUERYABLE;
        case _Z_ROUTER_KIND_TOKEN:
            return _Z_UNDECL_TOKEN;
        default:
            return _Z_UNDECL_SUBSCRIBER;
    }
}

uint8_t _z_router_kind_flag(uint8_t kind) {
    switch (kind) {
        case _Z_ROUTER_KIND_QUERYABLE:
            return _Z_INTEREST_FLAG_QUERYABLES;
        case _Z_ROUTER_KIND_TOKEN:
            return _Z_INTEREST_FLAG_TOKENS;
        default:
            return _Z_INTEREST_FLAG_SUBSCRIBERS;
    }
}

void _z_router_ops_push(_z_router_ops_t *ops, _z_router_target_t target, uint8_t tag, uint32_t id, bool complete,
                        _z_optional_id_t interest_id, const _z_keyexpr_t *key) {
    if (ops->_len == ops->_cap) {
        size_t cap = (ops->_cap == 0) ? 4 : ops->_cap * 2;
        _z_router_op_t *grown = (_z_router_op_t *)z_realloc(ops->_ops, cap * sizeof(_z_router_op_t));
        if (grown == NULL) {
            _Z_WARN("Router out of memory, dropping a declaration to face %u", target._face);
            return;
        }
        ops->_ops = grown;
        ops->_cap = cap;
    }
    _z_router_op_t *op = &ops->_ops[ops->_len];
    *op = (_z_router_op_t){._target = target,
                           ._tag = tag,
                           ._complete = complete,
                           ._id = id,
                           ._interest_id = interest_id,
                           ._key = _z_keyexpr_null()};
    if ((key != NULL) && (_z_keyexpr_copy(&op->_key, key) != _Z_RES_OK)) {
        _Z_WARN("Router out of memory, dropping a declaration to face %u", target._face);
        return;
    }
    ops->_len++;
}

void _z_router_ops_send(_z_session_t *zn, _z_router_ops_t *ops) {
    for (size_t i = 0; i < ops->_len; i++) {
        _z_router_op_t *op = &ops->_ops[i];
        // A declaration with no key is on every key: the answer to an unrestricted aggregate interest.
        _z_wireexpr_t wireexpr = _z_wireexpr_null();
        wireexpr._suffix =
            (_z_string_len(&op->_key._keyexpr) == 0) ? _z_string_alias_str("**") : _z_string_alias(op->_key._keyexpr);
        _z_declaration_t decl;
        switch (op->_tag) {
            case _Z_DECL_SUBSCRIBER:
                decl = _z_make_decl_subscriber(&wireexpr, op->_id);
                break;
            case _Z_DECL_QUERYABLE:
                decl = _z_make_decl_queryable(&wireexpr, op->_id, op->_complete, _Z_QUERYABLE_DISTANCE_DEFAULT);
                break;
            case _Z_DECL_TOKEN:
                decl = _z_make_decl_token(&wireexpr, op->_id);
                break;
            case _Z_UNDECL_SUBSCRIBER:
                decl = _z_make_undecl_subscriber(op->_id, NULL);
                break;
            case _Z_UNDECL_QUERYABLE:
                decl = _z_make_undecl_queryable(op->_id, NULL);
                break;
            case _Z_UNDECL_TOKEN:
                decl = _z_make_undecl_token(op->_id, NULL);
                break;
            default:
                decl = _z_make_decl_final();
                break;
        }
        _z_network_message_t n_msg;
        _z_n_msg_make_declare(&n_msg, decl, op->_interest_id);
        if (op->_target._face == _Z_ROUTER_FACE_LOCAL) {
            // An undeclaration the session never had a declaration for is not an error here.
            (void)_z_handle_declare(zn, &n_msg._body._declare, &zn->_router._local_peer);
        } else {
            z_result_t ret =
                _z_router_send_face(zn, op->_target, &n_msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
            if (ret != _Z_RES_OK) {
                _Z_DEBUG("Router failed to send declaration %u to face %u: %d", op->_tag, op->_target._face, ret);
            }
            _z_n_msg_clear(&n_msg);
        }
        _z_keyexpr_clear(&op->_key);
    }
    z_free(ops->_ops);
    *ops = _z_router_ops_null();
}

/*------------------ Interests ------------------*/

bool _z_router_interest_matches(const _z_router_interest_t *intr, const _z_keyexpr_t *key) {
    return ((intr->_flags & _Z_INTEREST_FLAG_RESTRICTED) == 0) || _z_keyexpr_intersects(&intr->_key, key);
}

void _z_router_entity_notify(_z_router_t *router, const _z_router_entity_t *ent, bool declared, _z_router_ops_t *ops) {
    _z_router_changed(router);
    const _z_keyexpr_t *key = &router->_keys[ent->_key]._key;
    uint8_t flag = _z_router_kind_flag(ent->_kind);
    _z_router_face_mask_t told = 0;
    for (size_t i = 0; i < Z_ROUTER_MAX_INTERESTS; i++) {
        _z_router_interest_t *intr = &router->_interests[i];
        if (!intr->_used || (intr->_face == ent->_face) || ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) == 0) ||
            ((intr->_flags & flag) == 0) || !_z_router_interest_matches(intr, key)) {
            continue;
        }
        _z_router_target_t target = {._face = intr->_face, ._gen = intr->_gen};
        if ((intr->_flags & _Z_INTEREST_FLAG_AGGREGATE) != 0) {
            uint16_t *count = &intr->_counts[ent->_kind];
            if (declared) {
                if ((*count)++ == 0) {
                    _z_router_ops_push(ops, target, _z_router_decl_tag(ent->_kind), intr->_id, true,
                                       _z_optional_id_make_none(), &intr->_key);
                }
            } else if ((*count > 0) && (--(*count) == 0)) {
                _z_router_ops_push(ops, target, _z_router_undecl_tag(ent->_kind), intr->_id, false,
                                   _z_optional_id_make_none(), NULL);
            }
        } else if ((told & _Z_ROUTER_BIT(intr->_face)) == 0) {
            // A face hears of an entity once, however many of its interests match it.
            told |= _Z_ROUTER_BIT(intr->_face);
            _z_router_ops_push(ops, target,
                               declared ? _z_router_decl_tag(ent->_kind) : _z_router_undecl_tag(ent->_kind), ent->_eid,
                               ent->_complete, _z_optional_id_make_none(), declared ? key : NULL);
        }
    }
}

/*------------------ Entities ------------------*/

static void _z_router_up_push(_z_router_t *router, _z_router_ops_t *ops, bool declare, const _z_router_key_t *key) {
    _z_router_target_t up = _z_router_target(router, _Z_ROUTER_FACE_UPSTREAM);
    if (declare) {
        _z_router_ops_push(ops, up, _z_router_decl_tag(key->_kind), key->_up_id, key->_complete > 0,
                           _z_optional_id_make_none(), &key->_key);
    } else {
        _z_router_ops_push(ops, up, _z_router_undecl_tag(key->_kind), key->_up_id, false, _z_optional_id_make_none(),
                           NULL);
    }
}

// Drops an entity, and its key once it has none left; or, when the key's completeness changes,
// redeclares it upstream.
static void _z_router_entity_drop(_z_router_t *router, _z_router_entity_t *ent, _z_router_ops_t *ops) {
    _z_router_entity_notify(router, ent, false, ops);
    _z_router_key_t *key = &router->_keys[ent->_key];
    ent->_used = false;
    if (ent->_face != _Z_ROUTER_FACE_UPSTREAM) {
        bool was_complete = key->_complete > 0;
        if (key->_count > 0) {
            key->_count--;
        }
        if (ent->_complete && (key->_complete > 0)) {
            key->_complete--;
        }
        if (key->_count == 0) {
            _z_router_up_push(router, ops, false, key);
        } else if (was_complete && (key->_complete == 0)) {
            _z_router_up_push(router, ops, true, key);
        }
    }
    if (key->_refs > 0) {
        key->_refs--;
    }
    if (key->_refs == 0) {
        _z_keyexpr_clear(&key->_key);
        key->_count = 0;
        key->_complete = 0;
    }
}

z_result_t _z_router_entity_declare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id,
                                    const _z_keyexpr_t *key, bool complete, _z_router_ops_t *ops) {
    _z_router_entity_t *ent = NULL;
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        _z_router_entity_t *e = &router->_entities[i];
        if (e->_used && (e->_kind == kind) && (e->_face == face) && (e->_id == id)) {
            ent = e;
            break;
        }
    }
    if (ent != NULL) {
        if (_z_keyexpr_equals(&router->_keys[ent->_key]._key, key) && (ent->_complete == complete)) {
            return _Z_RES_OK;  // declared again, as a reconnecting session does
        }
        _z_router_entity_drop(router, ent, ops);
    }

    size_t key_idx = Z_ROUTER_MAX_KEYS;
    size_t free_key = Z_ROUTER_MAX_KEYS;
    for (size_t i = 0; i < Z_ROUTER_MAX_KEYS; i++) {
        if (router->_keys[i]._refs == 0) {
            if (free_key == Z_ROUTER_MAX_KEYS) {
                free_key = i;
            }
        } else if ((router->_keys[i]._kind == kind) && _z_keyexpr_equals(&router->_keys[i]._key, key)) {
            key_idx = i;
            break;
        }
    }
    ent = NULL;
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        if (!router->_entities[i]._used) {
            ent = &router->_entities[i];
            break;
        }
    }
    if ((ent == NULL) || ((key_idx == Z_ROUTER_MAX_KEYS) && (free_key == Z_ROUTER_MAX_KEYS))) {
        _Z_WARN("Router entity table full, dropping an entity of face %u", face);
        router->_stats._entities_dropped++;
        _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
    }

    if (key_idx == Z_ROUTER_MAX_KEYS) {
        key_idx = free_key;
        _z_router_key_t *entry = &router->_keys[key_idx];
        _Z_RETURN_IF_ERR(_z_keyexpr_copy(&entry->_key, key));
        entry->_kind = kind;
        entry->_count = 0;
        entry->_complete = 0;
        entry->_up_id = ++router->_next_up_id;
    }
    _z_router_key_t *entry = &router->_keys[key_idx];
    entry->_refs++;
    *ent = (_z_router_entity_t){._id = id,
                                ._eid = _Z_ROUTER_EID_BASE + (++router->_next_eid),
                                ._face = face,
                                ._kind = kind,
                                ._key = (uint8_t)key_idx,
                                ._complete = complete,
                                ._used = true};
    if (face != _Z_ROUTER_FACE_UPSTREAM) {
        bool was_complete = entry->_complete > 0;
        entry->_count++;
        if (complete) {
            entry->_complete++;
        }
        if ((entry->_count == 1) || (!was_complete && complete)) {
            _z_router_up_push(router, ops, true, entry);
        }
    }
    _z_router_entity_notify(router, ent, true, ops);
    return _Z_RES_OK;
}

void _z_router_entity_undeclare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id, _z_router_ops_t *ops) {
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        _z_router_entity_t *ent = &router->_entities[i];
        if (ent->_used && (ent->_kind == kind) && (ent->_face == face) && (ent->_id == id)) {
            _z_router_entity_drop(router, ent, ops);
        }
    }
}

void _z_router_entity_remove_face(_z_router_t *router, uint8_t face, _z_router_ops_t *ops) {
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        _z_router_entity_t *ent = &router->_entities[i];
        if (ent->_used && (ent->_face == face)) {
            _z_router_entity_drop(router, ent, ops);
        }
    }
}

void _z_router_entity_purge_upstream(_z_router_t *router, _z_router_ops_t *ops) {
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        _z_router_entity_t *ent = &router->_entities[i];
        if (!ent->_used || (ent->_face != _Z_ROUTER_FACE_UPSTREAM)) {
            continue;
        }
        const _z_keyexpr_t *key = &router->_keys[ent->_key]._key;
        uint8_t flag = _z_router_kind_flag(ent->_kind);
        bool covered = false;
        for (size_t j = 0; (j < Z_ROUTER_MAX_INTERESTS) && !covered; j++) {
            const _z_router_interest_t *intr = &router->_interests[j];
            covered = intr->_used && (intr->_up_id != 0) && ((intr->_flags & _Z_INTEREST_FLAG_FUTURE) != 0) &&
                      ((intr->_flags & flag) != 0) && _z_router_interest_matches(intr, key);
        }
        if (!covered) {
            _z_router_entity_drop(router, ent, ops);
        }
    }
}

void _z_router_entity_match(const _z_router_t *router, uint8_t kind, const _z_keyexpr_t *key,
                            _z_router_face_mask_t *all, _z_router_face_mask_t *complete) {
    // Each key is matched once, however many entities it has.
    uint8_t matched[Z_ROUTER_MAX_KEYS] = {0};  // 0 unknown, 1 no, 2 yes
    *all = 0;
    if (complete != NULL) {
        *complete = 0;
    }
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        const _z_router_entity_t *ent = &router->_entities[i];
        if (!ent->_used || (ent->_kind != kind)) {
            continue;
        }
        const _z_keyexpr_t *ent_key = &router->_keys[ent->_key]._key;
        if (matched[ent->_key] == 0) {
            matched[ent->_key] = _z_keyexpr_intersects(ent_key, key) ? 2 : 1;
        }
        if (matched[ent->_key] != 2) {
            continue;
        }
        _z_router_face_mask_t bit = _Z_ROUTER_BIT(ent->_face);
        *all |= bit;
        // A complete queryable answers fully for the keys it includes.
        if ((complete != NULL) && ent->_complete && _z_keyexpr_includes(ent_key, key)) {
            *complete |= bit;
        }
    }
}

/*------------------ Route cache ------------------*/

void _z_router_route_lookup(_z_router_t *router, uint8_t kind, const _z_keyexpr_t *key, _z_router_face_mask_t *all,
                            _z_router_face_mask_t *complete, bool *knows) {
#if Z_ROUTER_ROUTE_CACHE > 0
    router->_tick++;
    // The slot a new route takes: a free or stale one, else the least recently used.
    _z_router_route_t *slot = NULL;
    bool slot_fresh = false;
    for (size_t i = 0; i < Z_ROUTER_ROUTE_CACHE; i++) {
        _z_router_route_t *route = &router->_routes[i];
        bool fresh = route->_used && (route->_version == router->_version);
        if (fresh && (route->_kind == kind) && _z_keyexpr_equals(&route->_key, key)) {
            route->_last = router->_tick;
            *all = route->_all;
            if (complete != NULL) {
                *complete = route->_complete;
            }
            *knows = route->_knows;
            return;
        }
        if (!fresh) {
            if ((slot == NULL) || slot_fresh) {
                slot = route;
                slot_fresh = false;
            }
        } else if ((slot == NULL) || (slot_fresh && (route->_last < slot->_last))) {
            slot = route;
            slot_fresh = true;
        }
    }
#endif
    _z_router_face_mask_t complete_mask;
    _z_router_entity_match(router, kind, key, all, &complete_mask);
    if (complete != NULL) {
        *complete = complete_mask;
    }
    *knows = _z_router_upstream_knows(router, kind, key);
#if Z_ROUTER_ROUTE_CACHE > 0
    if (slot != NULL) {
        _z_keyexpr_clear(&slot->_key);
        slot->_used = false;
        if (_z_keyexpr_copy(&slot->_key, key) == _Z_RES_OK) {
            slot->_all = *all;
            slot->_complete = complete_mask;
            slot->_version = router->_version;
            slot->_last = router->_tick;
            slot->_kind = kind;
            slot->_knows = *knows;
            slot->_used = true;
        }
    }
#endif
}

#endif  // Z_FEATURE_ROUTER == 1
