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

// The subscriber table. Every face's subscribers are kept; each distinct key is declared upstream once,
// while it has at least one subscriber, under an entity id of the router's.

#include "zenoh-pico/session/router.h"

#if Z_FEATURE_ROUTER == 1

#include "router_private.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/utils/logging.h"

static _z_router_sub_t *_z_router_sub_find(_z_router_t *router, uint8_t face, uint32_t id) {
    for (size_t i = 0; i < Z_ROUTER_MAX_SUBSCRIBERS; i++) {
        _z_router_sub_t *sub = &router->_subs[i];
        if (sub->_used && (sub->_face == face) && (sub->_id == id)) {
            return sub;
        }
    }
    return NULL;
}

// Drops a subscriber, and its key once it has none left.
static void _z_router_sub_drop(_z_router_t *router, _z_router_sub_t *sub, _z_router_up_op_t *ops, size_t *n_ops) {
    _z_router_key_t *key = &router->_keys[sub->_key];
    sub->_used = false;
    if (key->_count > 0) {
        key->_count--;
    }
    if (key->_count == 0) {
        ops[*n_ops] = (_z_router_up_op_t){._declare = false, ._id = key->_up_id, ._key = _z_keyexpr_null()};
        (*n_ops)++;
        _z_keyexpr_clear(&key->_key);
    }
}

z_result_t _z_router_sub_declare(_z_router_t *router, uint8_t face, uint32_t id, const _z_keyexpr_t *key,
                                 _z_router_up_op_t *ops, size_t *n_ops) {
    *n_ops = 0;
    _z_router_sub_t *sub = _z_router_sub_find(router, face, id);
    if (sub != NULL) {
        if (_z_keyexpr_equals(&router->_keys[sub->_key]._key, key)) {
            return _Z_RES_OK;  // declared again, as a reconnecting session does
        }
        _z_router_sub_drop(router, sub, ops, n_ops);
    }

    size_t key_idx = Z_ROUTER_MAX_KEYS;
    size_t free_key = Z_ROUTER_MAX_KEYS;
    for (size_t i = 0; i < Z_ROUTER_MAX_KEYS; i++) {
        if (router->_keys[i]._count == 0) {
            if (free_key == Z_ROUTER_MAX_KEYS) {
                free_key = i;
            }
        } else if (_z_keyexpr_equals(&router->_keys[i]._key, key)) {
            key_idx = i;
            break;
        }
    }
    sub = NULL;
    for (size_t i = 0; i < Z_ROUTER_MAX_SUBSCRIBERS; i++) {
        if (!router->_subs[i]._used) {
            sub = &router->_subs[i];
            break;
        }
    }
    if ((sub == NULL) || ((key_idx == Z_ROUTER_MAX_KEYS) && (free_key == Z_ROUTER_MAX_KEYS))) {
        _Z_WARN("Router subscriber table full, dropping a subscriber of face %u", face);
        _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
    }

    if (key_idx == Z_ROUTER_MAX_KEYS) {
        key_idx = free_key;
        _z_router_key_t *entry = &router->_keys[key_idx];
        _Z_RETURN_IF_ERR(_z_keyexpr_copy(&entry->_key, key));
        entry->_up_id = ++router->_next_up_id;
        _z_router_up_op_t *op = &ops[*n_ops];
        if (_z_keyexpr_copy(&op->_key, key) != _Z_RES_OK) {
            _z_keyexpr_clear(&entry->_key);
            _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
        }
        op->_declare = true;
        op->_id = entry->_up_id;
        (*n_ops)++;
    }
    router->_keys[key_idx]._count++;
    *sub = (_z_router_sub_t){._id = id, ._face = face, ._key = (uint8_t)key_idx, ._used = true};
    return _Z_RES_OK;
}

void _z_router_sub_undeclare(_z_router_t *router, uint8_t face, uint32_t id, _z_router_up_op_t *ops, size_t *n_ops) {
    *n_ops = 0;
    _z_router_sub_t *sub = _z_router_sub_find(router, face, id);
    if (sub != NULL) {
        _z_router_sub_drop(router, sub, ops, n_ops);
    }
}

void _z_router_sub_remove_face(_z_router_t *router, uint8_t face, _z_router_up_op_t *ops, size_t *n_ops) {
    *n_ops = 0;
    for (size_t i = 0; i < Z_ROUTER_MAX_SUBSCRIBERS; i++) {
        _z_router_sub_t *sub = &router->_subs[i];
        if (sub->_used && (sub->_face == face)) {
            _z_router_sub_drop(router, sub, ops, n_ops);
        }
    }
}

_z_router_face_mask_t _z_router_sub_match(const _z_router_t *router, const _z_keyexpr_t *key) {
    // Each key is matched once, however many subscribers it has.
    uint8_t matched[Z_ROUTER_MAX_KEYS] = {0};  // 0 unknown, 1 no, 2 yes
    _z_router_face_mask_t mask = 0;
    for (size_t i = 0; i < Z_ROUTER_MAX_SUBSCRIBERS; i++) {
        const _z_router_sub_t *sub = &router->_subs[i];
        if (!sub->_used) {
            continue;
        }
        if (matched[sub->_key] == 0) {
            matched[sub->_key] = _z_keyexpr_intersects(&router->_keys[sub->_key]._key, key) ? 2 : 1;
        }
        if (matched[sub->_key] == 2) {
            mask |= ((_z_router_face_mask_t)1) << sub->_face;
        }
    }
    return mask;
}

void _z_router_up_ops_send(_z_session_t *zn, _z_router_up_op_t *ops, size_t n_ops) {
    for (size_t i = 0; i < n_ops; i++) {
        _z_router_up_op_t *op = &ops[i];
        _z_declaration_t decl;
        if (op->_declare) {
            _z_wireexpr_t wireexpr = _z_keyexpr_alias_to_wire(&op->_key);
            decl = _z_make_decl_subscriber(&wireexpr, op->_id);
        } else {
            decl = _z_make_undecl_subscriber(op->_id, NULL);
        }
        _z_network_message_t n_msg;
        _z_n_msg_make_declare(&n_msg, decl, _z_optional_id_make_none());
        z_result_t ret = _z_router_send_upstream(zn, &n_msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_BLOCK);
        if (ret != _Z_RES_OK) {
            _Z_WARN("Router failed to %s subscriber %u upstream: %d", op->_declare ? "declare" : "undeclare",
                    (unsigned)op->_id, ret);
        }
        _z_n_msg_clear(&n_msg);
        _z_keyexpr_clear(&op->_key);
    }
}

#endif  // Z_FEATURE_ROUTER == 1
