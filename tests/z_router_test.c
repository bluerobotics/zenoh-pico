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

// The gateway router's tables and routes, without sockets: devices are fake peers given faces, and
// every send to a face is recorded through the router's test hook.

#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "zenoh-pico/collections/string.h"
#include "zenoh-pico/net/primitives.h"
#include "zenoh-pico/net/session.h"
#include "zenoh-pico/protocol/core.h"
#include "zenoh-pico/protocol/definitions/declarations.h"
#include "zenoh-pico/protocol/definitions/interest.h"
#include "zenoh-pico/protocol/definitions/network.h"
#include "zenoh-pico/session/router.h"
#include "zenoh-pico/session/utils.h"
#include "zenoh-pico/transport/common/tx.h"
#include "zenoh-pico/transport/transport.h"
#include "zenoh-pico/utils/result.h"

#if Z_FEATURE_ROUTER == 1

#define MAX_SENT 32

typedef struct {
    uint8_t face;
    int tag;            // network message tag
    int decl;           // declaration tag, for a declare
    uint32_t id;        // entity id, for a declare
    bool has_interest;  // for a declare
    uint32_t interest_id;
    char key[64];  // key of a publication or a declaration
} sent_t;

static sent_t g_sent[MAX_SENT];
static size_t g_n_sent = 0;

static _z_session_t g_session;
static _z_session_rc_t g_session_rc = {0};
static _z_transport_common_t g_down = {0};
static _z_transport_peer_unicast_t g_dev_a;
static _z_transport_peer_unicast_t g_dev_b;
static int g_local_samples = 0;

static void copy_key(char *dst, const _z_wireexpr_t *expr) {
    // Every key the router sends to a face is whole.
    assert(expr->_id == 0);
    size_t len = _z_string_len(&expr->_suffix);
    assert(len < 64);
    memcpy(dst, _z_string_data(&expr->_suffix), len);
    dst[len] = '\0';
}

static z_result_t record_send(uint8_t face, const _z_network_message_t *msg) {
    assert(g_n_sent < MAX_SENT);
    sent_t *s = &g_sent[g_n_sent++];
    memset(s, 0, sizeof(*s));
    s->face = face;
    s->tag = (int)msg->_tag;
    if (msg->_tag == _Z_N_PUSH) {
        copy_key(s->key, &msg->_body._push._key);
    } else if (msg->_tag == _Z_N_DECLARE) {
        const _z_n_msg_declare_t *decl = &msg->_body._declare;
        s->decl = (int)decl->_decl._tag;
        s->has_interest = decl->_interest_id.has_value;
        s->interest_id = decl->_interest_id.value;
        if (decl->_decl._tag == _Z_DECL_SUBSCRIBER) {
            s->id = decl->_decl._body._decl_subscriber._id;
            copy_key(s->key, &decl->_decl._body._decl_subscriber._keyexpr);
        } else if (decl->_decl._tag == _Z_UNDECL_SUBSCRIBER) {
            s->id = decl->_decl._body._undecl_subscriber._id;
        }
    }
    return _Z_RES_OK;
}

static void clear_sent(void) { g_n_sent = 0; }

// How many recorded sends went to `face` with network message tag `tag`.
static size_t count_sent(uint8_t face, int tag) {
    size_t n = 0;
    for (size_t i = 0; i < g_n_sent; i++) {
        if ((g_sent[i].face == face) && (g_sent[i].tag == tag)) {
            n++;
        }
    }
    return n;
}

static const sent_t *find_sent(uint8_t face, int tag) {
    for (size_t i = 0; i < g_n_sent; i++) {
        if ((g_sent[i].face == face) && (g_sent[i].tag == tag)) {
            return &g_sent[i];
        }
    }
    return NULL;
}

static uint8_t face_of(_z_transport_peer_unicast_t *dev) { return dev->common._face; }

static void setup(void) {
    _z_id_t zid;
    _z_session_generate_zid(&zid, Z_ZID_LENGTH);
    assert(_z_session_init(&g_session, &zid) == _Z_RES_OK);
    // One reference for all the tests, as the session is a static.
    if (_Z_RC_IS_NULL(&g_session_rc)) {
        g_session_rc = _z_session_rc_new(&g_session);
        assert(!_Z_RC_IS_NULL(&g_session_rc));
    }
    _z_atomic_bool_store(&g_session._is_closed, false, _z_memory_order_release);
    g_session._mode = Z_WHATAMI_ROUTER;

    // The upstream is the session's _tp; sends to it go through the hook.
    g_session._tp._type = _Z_TRANSPORT_UNICAST_TYPE;
    g_session._tp._transport._unicast._common._session = _z_session_rc_clone_as_weak(&g_session_rc);

    g_down = (_z_transport_common_t){0};
    g_down._session = _z_session_rc_clone_as_weak(&g_session_rc);
    memset(&g_dev_a, 0, sizeof(g_dev_a));
    memset(&g_dev_b, 0, sizeof(g_dev_b));
    assert(_z_router_face_add(&g_session, NULL, &g_dev_a) == _Z_RES_OK);
    assert(_z_router_face_add(&g_session, NULL, &g_dev_b) == _Z_RES_OK);
    assert(face_of(&g_dev_a) >= _Z_ROUTER_FACE_FIRST_DOWN);
    assert(face_of(&g_dev_b) != face_of(&g_dev_a));

    _z_router_set_send_override(record_send);
    clear_sent();
    g_local_samples = 0;
}

static void cleanup(void) {
    _z_router_set_send_override(NULL);
    _z_session_weak_drop(&g_down._session);
    _z_session_weak_drop(&g_session._tp._transport._unicast._common._session);
    g_session._tp._type = _Z_TRANSPORT_NONE;
    _z_session_clear(&g_session);
}

static _z_wireexpr_t wireexpr(const char *key) {
    _z_wireexpr_t expr = _z_wireexpr_null();
    expr._suffix = _z_string_copy_from_str(key);
    return expr;
}

// A network message from a device, or from the upstream when `dev` is NULL.
static void receive(_z_network_message_t *msg, _z_transport_peer_unicast_t *dev) {
    _z_transport_common_t *transport = (dev == NULL) ? &g_session._tp._transport._unicast._common : &g_down;
    assert(_z_handle_network_message(transport, msg, (dev == NULL) ? NULL : &dev->common) == _Z_RES_OK);
}

static void declare_sub(_z_transport_peer_unicast_t *dev, uint32_t id, const char *key) {
    _z_wireexpr_t expr = wireexpr(key);
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, _z_make_decl_subscriber(&expr, id), _z_optional_id_make_none());
    receive(&msg, dev);
}

static void undeclare_sub(_z_transport_peer_unicast_t *dev, uint32_t id) {
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, _z_make_undecl_subscriber(id, NULL), _z_optional_id_make_none());
    receive(&msg, dev);
}

static void publish(_z_transport_peer_unicast_t *dev, const char *key) {
    _z_wireexpr_t expr = wireexpr(key);
    _z_bytes_t payload = _z_bytes_null();
    _z_encoding_t encoding = _z_encoding_null();
    _z_timestamp_t timestamp = _z_timestamp_null();
    _z_source_info_t source_info = _z_source_info_null();
    _z_network_message_t msg;
    _z_n_msg_make_push_put(&msg, &expr, &payload, &encoding, _Z_N_QOS_DEFAULT, &timestamp, NULL, false, &source_info);
    receive(&msg, dev);
}

static void test_subscribers_aggregate_upstream(void) {
    printf("test_subscribers_aggregate_upstream\n");
    setup();

    // The first subscriber on a key is declared upstream...
    declare_sub(&g_dev_a, 1, "demo/a");
    assert(g_n_sent == 1);
    const sent_t *decl = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_DECLARE);
    assert(decl != NULL && decl->decl == _Z_DECL_SUBSCRIBER && strcmp(decl->key, "demo/a") == 0);
    uint32_t up_id = decl->id;

    // ...and later ones on it are not, even with the same entity id from another device.
    declare_sub(&g_dev_b, 1, "demo/a");
    declare_sub(&g_dev_a, 1, "demo/a");  // declared again
    assert(g_n_sent == 1);

    // The upstream subscriber stays while any is left.
    undeclare_sub(&g_dev_a, 1);
    assert(g_n_sent == 1);
    undeclare_sub(&g_dev_b, 1);
    assert(g_n_sent == 2);
    assert(g_sent[1].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[1].decl == _Z_UNDECL_SUBSCRIBER);
    assert(g_sent[1].id == up_id);

    cleanup();
}

static void test_publications_follow_subscribers(void) {
    printf("test_publications_follow_subscribers\n");
    setup();
    declare_sub(&g_dev_a, 1, "demo/*");
    clear_sent();

    // A device's publication goes upstream and to the other device's matching subscriber.
    publish(&g_dev_b, "demo/x");
    assert(g_n_sent == 2);
    assert(count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    assert(count_sent(face_of(&g_dev_a), _Z_N_PUSH) == 1);
    assert(strcmp(find_sent(face_of(&g_dev_a), _Z_N_PUSH)->key, "demo/x") == 0);
    clear_sent();

    // Never back to its source.
    publish(&g_dev_a, "demo/x");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    clear_sent();

    // A key nobody subscribed to goes upstream only.
    publish(&g_dev_b, "other");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    clear_sent();

    // From the upstream, to the matching device only.
    publish(NULL, "demo/y");
    assert(g_n_sent == 1 && count_sent(face_of(&g_dev_a), _Z_N_PUSH) == 1);
    clear_sent();
    publish(NULL, "other");
    assert(g_n_sent == 0);

    cleanup();
}

static void test_removed_face_undeclares(void) {
    printf("test_removed_face_undeclares\n");
    setup();
    declare_sub(&g_dev_a, 1, "demo/a");
    declare_sub(&g_dev_a, 2, "demo/b");
    declare_sub(&g_dev_b, 1, "demo/b");
    clear_sent();
    uint8_t face_a = face_of(&g_dev_a);

    // Losing a device undeclares upstream the keys only it subscribed to.
    _z_router_peer_removed(&g_session, &g_dev_a.common);
    assert(face_of(&g_dev_a) == _Z_ROUTER_FACE_NONE);
    assert(g_n_sent == 1);
    assert(g_sent[0].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[0].decl == _Z_UNDECL_SUBSCRIBER);
    clear_sent();

    // Nothing is routed to its face any more, and messages from it are dropped.
    publish(&g_dev_b, "demo/a");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    assert(count_sent(face_a, _Z_N_PUSH) == 0);
    clear_sent();
    publish(&g_dev_a, "demo/b");
    assert(g_n_sent == 0);

    // A new device can take the freed face; it starts with no subscribers.
    _z_transport_peer_unicast_t dev_c;
    memset(&dev_c, 0, sizeof(dev_c));
    assert(_z_router_face_add(&g_session, NULL, &dev_c) == _Z_RES_OK);
    publish(&g_dev_b, "demo/a");
    assert(count_sent(face_of(&dev_c), _Z_N_PUSH) == 0);

    cleanup();
}

static void test_upstream_reopened_redeclares(void) {
    printf("test_upstream_reopened_redeclares\n");
    setup();
    declare_sub(&g_dev_a, 1, "demo/a");
    declare_sub(&g_dev_b, 1, "demo/a");
    declare_sub(&g_dev_b, 2, "demo/b");
    clear_sent();

    _z_router_upstream_reopened(&g_session);
    assert(g_n_sent == 2);
    assert(count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_DECLARE) == 2);

    cleanup();
}

static void test_interest_answered(void) {
    printf("test_interest_answered\n");
    setup();

    // A device's publisher asks for subscribers on its key: the router answers that there is one, so
    // that the device sends it everything. The answer to an aggregate interest is on exactly its key.
    _z_wireexpr_t expr = wireexpr("demo/a");
    uint8_t flags = _Z_INTEREST_FLAG_SUBSCRIBERS | _Z_INTEREST_FLAG_RESTRICTED | _Z_INTEREST_FLAG_CURRENT |
                    _Z_INTEREST_FLAG_FUTURE | _Z_INTEREST_FLAG_KEYEXPRS | _Z_INTEREST_FLAG_AGGREGATE;
    _z_network_message_t msg;
    _z_n_msg_make_interest(&msg, _z_make_interest(&expr, 7, flags));
    receive(&msg, &g_dev_a);

    assert(g_n_sent == 2);
    assert(g_sent[0].face == face_of(&g_dev_a) && g_sent[0].decl == _Z_DECL_SUBSCRIBER);
    assert(strcmp(g_sent[0].key, "demo/a") == 0 && g_sent[0].id == 7);
    assert(g_sent[0].has_interest && g_sent[0].interest_id == 7);
    assert(g_sent[1].face == face_of(&g_dev_a) && g_sent[1].decl == _Z_DECL_FINAL);
    assert(g_sent[1].has_interest && g_sent[1].interest_id == 7);
    clear_sent();

    // Unrestricted, on every key; future only, with no interest id and no final.
    _z_n_msg_make_interest(&msg, _z_make_interest(NULL, 8, _Z_INTEREST_FLAG_SUBSCRIBERS | _Z_INTEREST_FLAG_FUTURE));
    receive(&msg, &g_dev_a);
    assert(g_n_sent == 1);
    assert(g_sent[0].decl == _Z_DECL_SUBSCRIBER && strcmp(g_sent[0].key, "**") == 0 && !g_sent[0].has_interest);

    cleanup();
}

static void local_sample(_z_sample_t *sample, void *arg) {
    _ZP_UNUSED(sample);
    _ZP_UNUSED(arg);
    g_local_samples++;
}

static void test_local_face(void) {
    printf("test_local_face\n");
    setup();

    // The session's own subscriber is a subscriber of the local face: declared upstream through the router.
    _z_declared_keyexpr_t key = _z_declared_keyexpr_alias_from_str("demo/local");
    _z_subscriber_t sub;
    assert(_z_declare_subscriber(&sub, &g_session_rc, &key, local_sample, NULL, NULL, Z_LOCALITY_ANY) == _Z_RES_OK);
    // The session declares its key expression upstream, as a client does; the router then declares the
    // subscriber there with the whole key.
    assert(g_n_sent == 2);
    assert(g_sent[0].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[0].decl == _Z_DECL_KEXPR);
    assert(g_sent[1].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[1].decl == _Z_DECL_SUBSCRIBER);
    assert(strcmp(g_sent[1].key, "demo/local") == 0);
    clear_sent();

    // A device's publication reaches it, and goes upstream.
    publish(&g_dev_a, "demo/local");
    assert(g_local_samples == 1);
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    clear_sent();

    // So does one from the upstream.
    publish(NULL, "demo/local");
    assert(g_local_samples == 2);
    assert(g_n_sent == 0);

    // The session's own publications go to the devices' subscribers and upstream.
    declare_sub(&g_dev_b, 1, "demo/**");
    clear_sent();
    _z_wireexpr_t expr = wireexpr("demo/x");
    _z_bytes_t payload = _z_bytes_null();
    _z_encoding_t encoding = _z_encoding_null();
    _z_timestamp_t timestamp = _z_timestamp_null();
    _z_source_info_t source_info = _z_source_info_null();
    _z_network_message_t msg;
    _z_n_msg_make_push_put(&msg, &expr, &payload, &encoding, _Z_N_QOS_DEFAULT, &timestamp, NULL, false, &source_info);
    assert(_z_send_n_msg(&g_session, &msg, Z_RELIABILITY_RELIABLE, Z_CONGESTION_CONTROL_DROP, NULL) == _Z_RES_OK);
    _z_n_msg_clear(&msg);
    assert(g_n_sent == 2);
    assert(count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    assert(count_sent(face_of(&g_dev_b), _Z_N_PUSH) == 1);
    clear_sent();

    // Undeclaring it undeclares the upstream subscriber, and the session's key expression.
    assert(_z_undeclare_subscriber(&sub) == _Z_RES_OK);
    size_t n_undecl = 0;
    for (size_t i = 0; i < g_n_sent; i++) {
        assert(g_sent[i].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[i].tag == _Z_N_DECLARE);
        n_undecl += (g_sent[i].decl == _Z_UNDECL_SUBSCRIBER) ? 1 : 0;
    }
    assert(n_undecl == 1);
    _z_subscriber_clear(&sub);

    cleanup();
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_subscribers_aggregate_upstream();
    test_publications_follow_subscribers();
    test_removed_face_undeclares();
    test_upstream_reopened_redeclares();
    test_interest_answered();
    test_local_face();
    printf("All router tests passed\n");
    return 0;
}

#else
int main(void) {
    printf("Router support not enabled, skipping router tests\n");
    return 0;
}
#endif
