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

// Entity ids are only unique per declaring node: two peers may both declare, say, subscriber 1. The session must
// track remote declarations per peer, so that one peer's undeclaration does not remove the other's entity.

#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "zenoh-pico/collections/string.h"
#include "zenoh-pico/net/session.h"
#include "zenoh-pico/protocol/core.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/protocol/definitions/network.h"
#include "zenoh-pico/session/interest.h"
#include "zenoh-pico/session/session.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/transport/transport.h"
#include "zenoh-pico/utils/result.h"

#if Z_FEATURE_INTEREST == 1 && Z_FEATURE_LIVELINESS == 1 && Z_FEATURE_SUBSCRIPTION == 1

#define ENTITY_ID 1

static _z_session_t g_session;
static _z_session_rc_t g_session_rc = {0};
static _z_transport_common_t g_transport = {0};
static _z_transport_peer_common_t g_peer_a = {0};
static _z_transport_peer_common_t g_peer_b = {0};

static void setup_session(void) {
    _z_id_t zid;
    _z_session_generate_zid(&zid, Z_ZID_LENGTH);
    assert(_z_session_init(&g_session, &zid) == _Z_RES_OK);
    g_session_rc = _z_session_rc_new(&g_session);
    assert(!_Z_RC_IS_NULL(&g_session_rc));
    g_transport = (_z_transport_common_t){0};
    g_transport._session = _z_session_rc_clone_as_weak(&g_session_rc);
    g_peer_a = (_z_transport_peer_common_t){0};
    g_peer_b = (_z_transport_peer_common_t){0};
}

static void cleanup_session(void) { _z_session_clear(&g_session); }

static _z_wireexpr_t wireexpr(const char *key) {
    _z_wireexpr_t expr = _z_wireexpr_null();
    expr._mapping = _Z_KEYEXPR_MAPPING_LOCAL;
    expr._suffix = _z_string_copy_from_str(key);
    return expr;
}

static z_result_t send_declaration(_z_declaration_t decl, _z_transport_peer_common_t *peer) {
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, decl, _z_optional_id_make_none());
    // The handler takes ownership of the message
    return _z_handle_network_message(&g_transport, &msg, peer);
}

static void declare_all(_z_transport_peer_common_t *peer, const char *key) {
    _z_wireexpr_t sub_key = wireexpr(key);
    _z_wireexpr_t qbl_key = wireexpr(key);
    _z_wireexpr_t tok_key = wireexpr(key);
    assert(send_declaration(_z_make_decl_subscriber(&sub_key, ENTITY_ID), peer) == _Z_RES_OK);
    assert(send_declaration(_z_make_decl_queryable(&qbl_key, ENTITY_ID, false, 0), peer) == _Z_RES_OK);
    assert(send_declaration(_z_make_decl_token(&tok_key, ENTITY_ID), peer) == _Z_RES_OK);
}

static const _z_declare_data_t *find_declare(_z_transport_peer_common_t *peer, uint8_t type) {
    for (_z_declare_data_slist_t *xs = g_session._remote_declares; xs != NULL; xs = _z_declare_data_slist_next(xs)) {
        const _z_declare_data_t *decl = _z_declare_data_slist_value(xs);
        if (decl->_peer == peer && decl->_id == ENTITY_ID && decl->_type == type) {
            return decl;
        }
    }
    return NULL;
}

static const _z_remote_token_t *find_token(_z_transport_peer_common_t *peer) {
    for (_z_remote_token_slist_t *xs = g_session._remote_tokens; xs != NULL; xs = _z_remote_token_slist_next(xs)) {
        const _z_remote_token_t *token = _z_remote_token_slist_value(xs);
        if (token->_peer == peer && token->_id == ENTITY_ID) {
            return token;
        }
    }
    return NULL;
}

static bool key_is(const _z_keyexpr_t *key, const char *expected) {
    _z_string_t s = _z_string_alias_str(expected);
    return _z_string_equals(&key->_keyexpr, &s);
}

static void test_same_id_from_two_peers(void) {
    printf("test_same_id_from_two_peers\n");
    setup_session();

    declare_all(&g_peer_a, "test/a");
    declare_all(&g_peer_b, "test/b");

    // Each peer's declarations are kept apart, with their own key
    assert(_z_declare_data_slist_len(g_session._remote_declares) == 6);
    assert(_z_remote_token_slist_len(g_session._remote_tokens) == 2);
    assert(key_is(&find_declare(&g_peer_a, _Z_DECLARE_TYPE_SUBSCRIBER)->_key, "test/a"));
    assert(key_is(&find_declare(&g_peer_b, _Z_DECLARE_TYPE_SUBSCRIBER)->_key, "test/b"));
    assert(key_is(&find_token(&g_peer_a)->_key, "test/a"));
    assert(key_is(&find_token(&g_peer_b)->_key, "test/b"));

    // A redeclaration updates the peer's own entry and nothing else
    _z_wireexpr_t redecl_key = wireexpr("test/a");
    assert(send_declaration(_z_make_decl_queryable(&redecl_key, ENTITY_ID, true, 0), &g_peer_a) == _Z_RES_OK);
    assert(_z_declare_data_slist_len(g_session._remote_declares) == 6);
    assert(find_declare(&g_peer_a, _Z_DECLARE_TYPE_QUERYABLE)->_complete);
    assert(!find_declare(&g_peer_b, _Z_DECLARE_TYPE_QUERYABLE)->_complete);

    // Undeclaring peer A's entities leaves peer B's in place
    assert(send_declaration(_z_make_undecl_subscriber(ENTITY_ID, NULL), &g_peer_a) == _Z_RES_OK);
    assert(send_declaration(_z_make_undecl_token(ENTITY_ID, NULL), &g_peer_a) == _Z_RES_OK);
    assert(find_declare(&g_peer_a, _Z_DECLARE_TYPE_SUBSCRIBER) == NULL);
    assert(find_declare(&g_peer_a, _Z_DECLARE_TYPE_TOKEN) == NULL);
    assert(find_token(&g_peer_a) == NULL);
    assert(find_declare(&g_peer_a, _Z_DECLARE_TYPE_QUERYABLE) != NULL);
    assert(find_declare(&g_peer_b, _Z_DECLARE_TYPE_SUBSCRIBER) != NULL);
    assert(find_declare(&g_peer_b, _Z_DECLARE_TYPE_TOKEN) != NULL);
    assert(find_token(&g_peer_b) != NULL);
    assert(_z_declare_data_slist_len(g_session._remote_declares) == 4);
    assert(_z_remote_token_slist_len(g_session._remote_tokens) == 1);

    // Peer A can no longer undeclare what it already undeclared, even though peer B uses the same id
    assert(send_declaration(_z_make_undecl_subscriber(ENTITY_ID, NULL), &g_peer_a) != _Z_RES_OK);
    assert(find_declare(&g_peer_b, _Z_DECLARE_TYPE_SUBSCRIBER) != NULL);

    // Losing peer B forgets its declarations only
    _z_interest_peer_disconnected(&g_session, &g_peer_b);
    assert(find_declare(&g_peer_b, _Z_DECLARE_TYPE_SUBSCRIBER) == NULL);
    assert(find_declare(&g_peer_b, _Z_DECLARE_TYPE_QUERYABLE) == NULL);
    assert(find_declare(&g_peer_b, _Z_DECLARE_TYPE_TOKEN) == NULL);
    assert(find_declare(&g_peer_a, _Z_DECLARE_TYPE_QUERYABLE) != NULL);
    assert(_z_declare_data_slist_len(g_session._remote_declares) == 1);

    cleanup_session();
}

int main(void) {
    test_same_id_from_two_peers();
    return 0;
}

#else
int main(void) {
    printf("This test requires: Z_FEATURE_INTEREST, Z_FEATURE_LIVELINESS and Z_FEATURE_SUBSCRIPTION.\n");
    return 0;
}
#endif
