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

// The entity table: every face's subscribers and queryables. Each distinct (kind, key) is declared
// upstream once, while it has at least one entity, under an entity id of the router's. A queryable
// declared upstream is complete while any of the queryables it stands for is.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include "router_private.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/utils/logging.h"

static _z_router_entity_t *_z_router_entity_find(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id) {
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        _z_router_entity_t *ent = &router->_entities[i];
        if (ent->_used && (ent->_kind == kind) && (ent->_face == face) && (ent->_id == id)) {
            return ent;
        }
    }
    return NULL;
}

static void _z_router_op_push(_z_router_up_op_t *ops, size_t *n_ops, bool declare, const _z_router_key_t *key) {
    _z_router_up_op_t *op = &ops[*n_ops];
    *op = (_z_router_up_op_t){._declare = declare,
                              ._kind = key->_kind,
                              ._id = key->_up_id,
                              ._complete = key->_complete > 0,
                              ._key = _z_keyexpr_null()};
    if (declare && (_z_keyexpr_copy(&op->_key, &key->_key) != _Z_RES_OK)) {
        _Z_WARN("Router out of memory declaring upstream");
        return;
    }
    (*n_ops)++;
}

// Drops an entity, and its key once it has none left; or, when the key's completeness changes,
// redeclares it upstream.
static void _z_router_entity_drop(_z_router_t *router, _z_router_entity_t *ent, _z_router_up_op_t *ops, size_t *n_ops) {
    _z_router_key_t *key = &router->_keys[ent->_key];
    ent->_used = false;
    if (key->_count > 0) {
        key->_count--;
    }
    bool was_complete = key->_complete > 0;
    if (ent->_complete && (key->_complete > 0)) {
        key->_complete--;
    }
    if (key->_count == 0) {
        _z_router_op_push(ops, n_ops, false, key);
        _z_keyexpr_clear(&key->_key);
        key->_complete = 0;
    } else if (was_complete && (key->_complete == 0)) {
        _z_router_op_push(ops, n_ops, true, key);
    }
}

z_result_t _z_router_entity_declare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id,
                                    const _z_keyexpr_t *key, bool complete, _z_router_up_op_t *ops, size_t *n_ops) {
    *n_ops = 0;
    _z_router_entity_t *ent = _z_router_entity_find(router, kind, face, id);
    if (ent != NULL) {
        if (_z_keyexpr_equals(&router->_keys[ent->_key]._key, key) && (ent->_complete == complete)) {
            return _Z_RES_OK;  // declared again, as a reconnecting session does
        }
        _z_router_entity_drop(router, ent, ops, n_ops);
    }

    size_t key_idx = Z_ROUTER_MAX_KEYS;
    size_t free_key = Z_ROUTER_MAX_KEYS;
    for (size_t i = 0; i < Z_ROUTER_MAX_KEYS; i++) {
        if (router->_keys[i]._count == 0) {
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
        _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
    }

    bool is_new = (key_idx == Z_ROUTER_MAX_KEYS);
    if (is_new) {
        key_idx = free_key;
        _z_router_key_t *entry = &router->_keys[key_idx];
        _Z_RETURN_IF_ERR(_z_keyexpr_copy(&entry->_key, key));
        entry->_kind = kind;
        entry->_complete = 0;
        entry->_up_id = ++router->_next_up_id;
    }
    _z_router_key_t *entry = &router->_keys[key_idx];
    bool was_complete = entry->_complete > 0;
    entry->_count++;
    if (complete) {
        entry->_complete++;
    }
    *ent = (_z_router_entity_t){
        ._id = id, ._face = face, ._kind = kind, ._key = (uint8_t)key_idx, ._complete = complete, ._used = true};
    if (is_new || (!was_complete && complete)) {
        _z_router_op_push(ops, n_ops, true, entry);
    }
    return _Z_RES_OK;
}

void _z_router_entity_undeclare(_z_router_t *router, uint8_t kind, uint8_t face, uint32_t id, _z_router_up_op_t *ops,
                                size_t *n_ops) {
    *n_ops = 0;
    _z_router_entity_t *ent = _z_router_entity_find(router, kind, face, id);
    if (ent != NULL) {
        _z_router_entity_drop(router, ent, ops, n_ops);
    }
}

void _z_router_entity_remove_face(_z_router_t *router, uint8_t face, _z_router_up_op_t *ops, size_t *n_ops) {
    *n_ops = 0;
    for (size_t i = 0; i < Z_ROUTER_MAX_ENTITIES; i++) {
        _z_router_entity_t *ent = &router->_entities[i];
        if (ent->_used && (ent->_face == face)) {
            _z_router_entity_drop(router, ent, ops, n_ops);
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
        _z_router_face_mask_t bit = ((_z_router_face_mask_t)1) << ent->_face;
        *all |= bit;
        // A complete queryable answers fully for the keys it includes.
        if ((complete != NULL) && ent->_complete && _z_keyexpr_includes(ent_key, key)) {
            *complete |= bit;
        }
    }
}

void _z_router_up_ops_send(_z_session_t *zn, _z_router_up_op_t *ops, size_t n_ops) {
    for (size_t i = 0; i < n_ops; i++) {
        _z_router_up_op_t *op = &ops[i];
        _z_declaration_t decl;
        bool queryable = (op->_kind == _Z_ROUTER_KIND_QUERYABLE);
        if (op->_declare) {
            _z_wireexpr_t wireexpr = _z_keyexpr_alias_to_wire(&op->_key);
            decl = queryable ? _z_make_decl_queryable(&wireexpr, op->_id, op->_complete, _Z_QUERYABLE_DISTANCE_DEFAULT)
                             : _z_make_decl_subscriber(&wireexpr, op->_id);
        } else {
            decl = queryable ? _z_make_undecl_queryable(op->_id, NULL) : _z_make_undecl_subscriber(op->_id, NULL);
        }
        _z_network_message_t n_msg;
        _z_n_msg_make_declare(&n_msg, decl, _z_optional_id_make_none());
        z_result_t ret = _z_router_send_upstream(zn, &n_msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
        if (ret != _Z_RES_OK) {
            _Z_WARN("Router failed to %s entity %u upstream: %d", op->_declare ? "declare" : "undeclare",
                    (unsigned)op->_id, ret);
        }
        _z_n_msg_clear(&n_msg);
        _z_keyexpr_clear(&op->_key);
    }
}

#endif  // Z_FEATURE_ROUTER == 1
