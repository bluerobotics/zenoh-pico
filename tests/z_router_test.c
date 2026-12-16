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
    bool complete;  // for a queryable declaration
    uint8_t flags;  // for an interest
    uint32_t rid;   // request id of a request, response or final
    char key[64];   // key of a publication, request, response or declaration
} sent_t;

static sent_t g_sent[MAX_SENT];
static size_t g_n_sent = 0;

static _z_session_t g_session;
static _z_session_rc_t g_session_rc = {0};
static _z_transport_common_t g_down = {0};
static _z_transport_peer_unicast_t g_dev_a;
static _z_transport_peer_unicast_t g_dev_b;
static int g_local_samples = 0;

// The key expression ids the router declared to each face; recorded apart from other sends.
#define MAX_KEXPRS 64
typedef struct {
    uint8_t face;
    uint16_t id;
    bool used;
    char key[64];
} kexpr_t;
static kexpr_t g_kexprs[MAX_KEXPRS];
static size_t g_n_kexpr_decls = 0;
static size_t g_n_kexpr_undecls = 0;
static size_t g_n_keyed = 0;  // sends that used an id

static void copy_suffix(char *dst, const _z_string_t *suffix) {
    size_t len = _z_string_len(suffix);
    assert(len < 64);
    memcpy(dst, _z_string_data(suffix), len);
    dst[len] = '\0';
}

static void copy_key(uint8_t face, char *dst, const _z_wireexpr_t *expr) {
    if (expr->_id == 0) {
        copy_suffix(dst, &expr->_suffix);
        return;
    }
    // An id the router declared to this face, with no suffix.
    assert(_z_string_len(&expr->_suffix) == 0);
    for (size_t i = 0; i < MAX_KEXPRS; i++) {
        if (g_kexprs[i].used && (g_kexprs[i].face == face) && (g_kexprs[i].id == expr->_id)) {
            strcpy(dst, g_kexprs[i].key);
            g_n_keyed++;
            return;
        }
    }
    assert(false && "key expression id not declared to the face");
}

// Records a key expression declaration; returns whether the message was one.
static bool record_kexpr(uint8_t face, const _z_network_message_t *msg) {
    if (msg->_tag != _Z_N_DECLARE) {
        return false;
    }
    const _z_declaration_t *decl = &msg->_body._declare._decl;
    if ((decl->_tag != _Z_DECL_KEXPR) || (face == _Z_ROUTER_FACE_UPSTREAM)) {
        if ((decl->_tag == _Z_UNDECL_KEXPR) && (face != _Z_ROUTER_FACE_UPSTREAM)) {
            for (size_t i = 0; i < MAX_KEXPRS; i++) {
                if (g_kexprs[i].used && (g_kexprs[i].face == face) &&
                    (g_kexprs[i].id == decl->_body._undecl_kexpr._id)) {
                    g_kexprs[i].used = false;
                }
            }
            g_n_kexpr_undecls++;
            return true;
        }
        return false;
    }
    for (size_t i = 0; i < MAX_KEXPRS; i++) {
        if (!g_kexprs[i].used) {
            g_kexprs[i].used = true;
            g_kexprs[i].face = face;
            g_kexprs[i].id = decl->_body._decl_kexpr._id;
            assert(decl->_body._decl_kexpr._keyexpr._id == 0);
            copy_suffix(g_kexprs[i].key, &decl->_body._decl_kexpr._keyexpr._suffix);
            g_n_kexpr_decls++;
            return true;
        }
    }
    assert(false && "too many key expression ids");
    return true;
}

static z_result_t record_send(uint8_t face, const _z_network_message_t *msg) {
    if (record_kexpr(face, msg)) {
        return _Z_RES_OK;
    }
    assert(g_n_sent < MAX_SENT);
    sent_t *s = &g_sent[g_n_sent++];
    memset(s, 0, sizeof(*s));
    s->face = face;
    s->tag = (int)msg->_tag;
    if (msg->_tag == _Z_N_PUSH) {
        copy_key(face, s->key, &msg->_body._push._key);
    } else if (msg->_tag == _Z_N_DECLARE) {
        const _z_n_msg_declare_t *decl = &msg->_body._declare;
        s->decl = (int)decl->_decl._tag;
        s->has_interest = decl->_interest_id.has_value;
        s->interest_id = decl->_interest_id.value;
        if (decl->_decl._tag == _Z_DECL_SUBSCRIBER) {
            s->id = decl->_decl._body._decl_subscriber._id;
            copy_key(face, s->key, &decl->_decl._body._decl_subscriber._keyexpr);
        } else if (decl->_decl._tag == _Z_UNDECL_SUBSCRIBER) {
            s->id = decl->_decl._body._undecl_subscriber._id;
        } else if (decl->_decl._tag == _Z_DECL_QUERYABLE) {
            s->id = decl->_decl._body._decl_queryable._id;
            s->complete = decl->_decl._body._decl_queryable._ext_queryable_info._complete;
            copy_key(face, s->key, &decl->_decl._body._decl_queryable._keyexpr);
        } else if (decl->_decl._tag == _Z_UNDECL_QUERYABLE) {
            s->id = decl->_decl._body._undecl_queryable._id;
        } else if (decl->_decl._tag == _Z_DECL_TOKEN) {
            s->id = decl->_decl._body._decl_token._id;
            copy_key(face, s->key, &decl->_decl._body._decl_token._keyexpr);
        } else if (decl->_decl._tag == _Z_UNDECL_TOKEN) {
            s->id = decl->_decl._body._undecl_token._id;
        }
    } else if (msg->_tag == _Z_N_INTEREST) {
        s->id = msg->_body._interest._interest._id;
        s->flags = msg->_body._interest._interest.flags;
        copy_key(face, s->key, &msg->_body._interest._interest._keyexpr);
    } else if (msg->_tag == _Z_N_REQUEST) {
        s->rid = (uint32_t)msg->_body._request._rid;
        copy_key(face, s->key, &msg->_body._request._key);
    } else if (msg->_tag == _Z_N_RESPONSE) {
        s->rid = (uint32_t)msg->_body._response._request_id;
        copy_key(face, s->key, &msg->_body._response._key);
    } else if (msg->_tag == _Z_N_RESPONSE_FINAL) {
        s->rid = (uint32_t)msg->_body._response_final._request_id;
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
    memset(g_kexprs, 0, sizeof(g_kexprs));
    g_n_kexpr_decls = 0;
    g_n_kexpr_undecls = 0;
    g_n_keyed = 0;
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

static void declare_qbl(_z_transport_peer_unicast_t *dev, uint32_t id, const char *key, bool complete) {
    _z_wireexpr_t expr = wireexpr(key);
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, _z_make_decl_queryable(&expr, id, complete, 0), _z_optional_id_make_none());
    receive(&msg, dev);
}

static void undeclare_qbl(_z_transport_peer_unicast_t *dev, uint32_t id) {
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, _z_make_undecl_queryable(id, NULL), _z_optional_id_make_none());
    receive(&msg, dev);
}

static void query(_z_transport_peer_unicast_t *dev, uint32_t rid, const char *key, z_query_target_t target,
                  uint64_t timeout_ms) {
    _z_wireexpr_t expr = wireexpr(key);
    _z_slice_t params = _z_slice_null();
    _z_bytes_t payload = _z_bytes_null();
    _z_encoding_t encoding = _z_encoding_null();
    _z_source_info_t source_info = _z_source_info_null();
    _z_network_message_t msg;
    _z_n_msg_make_query(&msg, &expr, &params, rid, Z_RELIABILITY_RELIABLE, Z_CONSOLIDATION_MODE_DEFAULT, &payload,
                        &encoding, timeout_ms, NULL, _Z_N_QOS_DEFAULT, &source_info, false);
    msg._body._request._ext_target = target;
    receive(&msg, dev);
}

static void respond(_z_transport_peer_unicast_t *dev, uint32_t rid, const char *key) {
    _z_wireexpr_t expr = wireexpr(key);
    _z_bytes_t payload = _z_bytes_null();
    _z_encoding_t encoding = _z_encoding_null();
    _z_timestamp_t timestamp = _z_timestamp_null();
    _z_source_info_t source_info = _z_source_info_null();
    _z_network_message_t msg;
    _z_n_msg_make_reply_ok_put(&msg, &g_session._local_zid, rid, &expr, Z_RELIABILITY_RELIABLE,
                               Z_CONSOLIDATION_MODE_DEFAULT, _Z_N_QOS_DEFAULT, &timestamp, &source_info, &payload,
                               &encoding, NULL);
    receive(&msg, dev);
}

static void final(_z_transport_peer_unicast_t *dev, uint32_t rid) {
    _z_network_message_t msg;
    _z_n_msg_make_response_final(&msg, rid);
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

static void interest(_z_transport_peer_unicast_t *dev, uint32_t id, const char *key, uint8_t flags) {
    _z_network_message_t msg;
    if (key != NULL) {
        _z_wireexpr_t expr = wireexpr(key);
        _z_n_msg_make_interest(&msg, _z_make_interest(&expr, id, flags | _Z_INTEREST_FLAG_RESTRICTED));
    } else {
        _z_n_msg_make_interest(&msg, _z_make_interest(NULL, id, flags));
    }
    receive(&msg, dev);
}

static void interest_final(_z_transport_peer_unicast_t *dev, uint32_t id) {
    _z_network_message_t msg;
    _z_n_msg_make_interest(&msg, _z_make_interest_final(id));
    receive(&msg, dev);
}

// A declaration from the upstream, tagged with `interest_id` unless it is 0.
static void upstream_decl(_z_declaration_t decl, uint32_t interest_id) {
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, decl,
                          (interest_id == 0) ? _z_optional_id_make_none() : _z_optional_id_make_some(interest_id));
    receive(&msg, NULL);
}

static void upstream_sub(uint32_t id, const char *key, uint32_t interest_id) {
    _z_wireexpr_t expr = wireexpr(key);
    upstream_decl(_z_make_decl_subscriber(&expr, id), interest_id);
}

static void upstream_token(uint32_t id, const char *key, uint32_t interest_id) {
    _z_wireexpr_t expr = wireexpr(key);
    upstream_decl(_z_make_decl_token(&expr, id), interest_id);
}

static void declare_token(_z_transport_peer_unicast_t *dev, uint32_t id, const char *key) {
    _z_wireexpr_t expr = wireexpr(key);
    _z_network_message_t msg;
    _z_n_msg_make_declare(&msg, _z_make_decl_token(&expr, id), _z_optional_id_make_none());
    receive(&msg, dev);
}

#define PUB_INTEREST                                                                                                 \
    (_Z_INTEREST_FLAG_SUBSCRIBERS | _Z_INTEREST_FLAG_CURRENT | _Z_INTEREST_FLAG_FUTURE | _Z_INTEREST_FLAG_KEYEXPRS | \
     _Z_INTEREST_FLAG_AGGREGATE)

static void test_interest_forwarded(void) {
    printf("test_interest_forwarded\n");
    setup();
    declare_sub(&g_dev_b, 1, "demo/a");
    clear_sent();
    uint8_t face_a = face_of(&g_dev_a);

    // A device's publisher asks for subscribers on its key: the router answers from its table, with one
    // subscriber on exactly the interest's key for an aggregate interest, and asks the upstream.
    interest(&g_dev_a, 7, "demo/a", PUB_INTEREST);
    assert(g_n_sent == 2);
    assert(g_sent[0].face == face_a && g_sent[0].decl == _Z_DECL_SUBSCRIBER && g_sent[0].id == 7);
    assert(strcmp(g_sent[0].key, "demo/a") == 0 && g_sent[0].has_interest && g_sent[0].interest_id == 7);
    const sent_t *up = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST);
    assert(up != NULL && strcmp(up->key, "demo/a") == 0);
    assert((up->flags & PUB_INTEREST) == PUB_INTEREST);
    uint32_t up_id = up->id;
    clear_sent();

    // Its final waits for the upstream's.
    upstream_decl(_z_make_decl_final(), up_id);
    assert(g_n_sent == 1 && g_sent[0].face == face_a && g_sent[0].decl == _Z_DECL_FINAL);
    assert(g_sent[0].has_interest && g_sent[0].interest_id == 7);
    clear_sent();

    // The upstream knows of no subscriber on the key: publications stay off it.
    publish(&g_dev_a, "demo/a");
    assert(g_n_sent == 1 && count_sent(face_of(&g_dev_b), _Z_N_PUSH) == 1);
    clear_sent();
    // Losing the device's subscriber undeclares the interest's.
    undeclare_sub(&g_dev_b, 1);
    assert(count_sent(face_a, _Z_N_DECLARE) == 1);
    assert(find_sent(face_a, _Z_N_DECLARE)->decl == _Z_UNDECL_SUBSCRIBER && find_sent(face_a, _Z_N_DECLARE)->id == 7);
    clear_sent();
    publish(&g_dev_a, "demo/a");
    assert(g_n_sent == 0);

    // A subscriber beyond the upstream: declared to the device, and publications go upstream again.
    upstream_sub(100, "demo/a", 0);
    assert(g_n_sent == 1 && g_sent[0].face == face_a && g_sent[0].decl == _Z_DECL_SUBSCRIBER && g_sent[0].id == 7);
    assert(!g_sent[0].has_interest);
    clear_sent();
    publish(&g_dev_a, "demo/a");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    clear_sent();
    // On other keys, still to the upstream.
    publish(&g_dev_a, "demo/other");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);
    clear_sent();

    // Closing the interest closes it upstream, and forgets the upstream's subscriber.
    interest_final(&g_dev_a, 7);
    assert(g_n_sent == 1 && g_sent[0].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[0].tag == _Z_N_INTEREST);
    assert(g_sent[0].id == up_id && g_sent[0].flags == 0);
    clear_sent();
    publish(&g_dev_a, "demo/a");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);

    cleanup();
}

static void test_liveliness(void) {
    printf("test_liveliness\n");
    setup();
    uint8_t face_b = face_of(&g_dev_b);

    // Tokens are declared upstream once per key.
    declare_token(&g_dev_a, 1, "live/a");
    assert(g_n_sent == 1 && g_sent[0].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[0].decl == _Z_DECL_TOKEN);
    clear_sent();

    // A liveliness subscriber hears of tokens as they come and go, each under an id of the router's.
    uint8_t sub_flags = _Z_INTEREST_FLAG_TOKENS | _Z_INTEREST_FLAG_FUTURE | _Z_INTEREST_FLAG_KEYEXPRS;
    interest(&g_dev_b, 3, "live/**", sub_flags);
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST) == 1);
    clear_sent();
    declare_token(&g_dev_a, 2, "live/b");
    assert(count_sent(face_b, _Z_N_DECLARE) == 1);
    const sent_t *tok = find_sent(face_b, _Z_N_DECLARE);
    assert(tok->decl == _Z_DECL_TOKEN && strcmp(tok->key, "live/b") == 0 && !tok->has_interest);
    clear_sent();

    // A liveliness query gets the tokens the router knows, then the upstream's, then the final.
    uint8_t get_flags = _Z_INTEREST_FLAG_TOKENS | _Z_INTEREST_FLAG_CURRENT | _Z_INTEREST_FLAG_KEYEXPRS;
    interest(&g_dev_b, 9, "live/**", get_flags);
    assert(count_sent(face_b, _Z_N_DECLARE) == 2);
    assert(count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST) == 1);
    uint32_t up_id = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST)->id;
    for (size_t i = 0; i < g_n_sent; i++) {
        if (g_sent[i].face == face_b) {
            assert(g_sent[i].decl == _Z_DECL_TOKEN && g_sent[i].has_interest && g_sent[i].interest_id == 9);
        }
    }
    clear_sent();
    upstream_token(50, "live/z", up_id);
    assert(g_n_sent == 1 && g_sent[0].face == face_b && g_sent[0].decl == _Z_DECL_TOKEN);
    assert(strcmp(g_sent[0].key, "live/z") == 0 && g_sent[0].interest_id == 9);
    clear_sent();
    upstream_decl(_z_make_decl_final(), up_id);
    assert(g_n_sent == 1 && g_sent[0].decl == _Z_DECL_FINAL && g_sent[0].interest_id == 9);
    clear_sent();

    // When the device leaves, the subscriber hears its tokens go, and the upstream loses them.
    _z_router_peer_removed(&g_session, &g_dev_a.common);
    size_t undecl_b = 0;
    size_t undecl_up = 0;
    for (size_t i = 0; i < g_n_sent; i++) {
        if (g_sent[i].decl == _Z_UNDECL_TOKEN) {
            undecl_b += (g_sent[i].face == face_b) ? 1 : 0;
            undecl_up += (g_sent[i].face == _Z_ROUTER_FACE_UPSTREAM) ? 1 : 0;
        }
    }
    assert(undecl_b == 2 && undecl_up == 2);

    cleanup();
}

static void test_interest_upstream_reopened(void) {
    printf("test_interest_upstream_reopened\n");
    setup();
    uint8_t face_a = face_of(&g_dev_a);
    interest(&g_dev_a, 7, "demo/a", PUB_INTEREST);
    uint32_t up_id = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST)->id;
    upstream_sub(100, "demo/a", up_id);
    upstream_decl(_z_make_decl_final(), up_id);
    clear_sent();

    // The upstream's subscriber is forgotten, and the interest is sent again, current too.
    _z_router_upstream_reopened(&g_session);
    assert(count_sent(face_a, _Z_N_DECLARE) == 1 && find_sent(face_a, _Z_N_DECLARE)->decl == _Z_UNDECL_SUBSCRIBER);
    const sent_t *up = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST);
    assert(up != NULL && up->id == up_id && (up->flags & _Z_INTEREST_FLAG_CURRENT) != 0);
    clear_sent();
    // Until the upstream answers again, publications go to it.
    publish(&g_dev_a, "demo/a");
    assert(count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);

    // A removed device's interests are closed upstream.
    clear_sent();
    _z_router_peer_removed(&g_session, &g_dev_a.common);
    up = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST);
    assert(up != NULL && up->id == up_id && up->flags == 0);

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

static void test_queryables_aggregate_upstream(void) {
    printf("test_queryables_aggregate_upstream\n");
    setup();

    // The first queryable on a key is declared upstream, complete only while one of them is.
    declare_qbl(&g_dev_a, 1, "demo/q", false);
    assert(g_n_sent == 1 && g_sent[0].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[0].decl == _Z_DECL_QUERYABLE);
    assert(!g_sent[0].complete && strcmp(g_sent[0].key, "demo/q") == 0);
    uint32_t up_id = g_sent[0].id;
    // A subscriber on the same key is another entity upstream.
    declare_sub(&g_dev_a, 1, "demo/q");
    assert(g_n_sent == 2 && g_sent[1].decl == _Z_DECL_SUBSCRIBER && g_sent[1].id != up_id);
    clear_sent();

    declare_qbl(&g_dev_b, 1, "demo/q", true);
    assert(g_n_sent == 1 && g_sent[0].decl == _Z_DECL_QUERYABLE && g_sent[0].complete && g_sent[0].id == up_id);
    declare_qbl(&g_dev_b, 2, "demo/q", false);
    assert(g_n_sent == 1);
    clear_sent();

    undeclare_qbl(&g_dev_b, 1);
    assert(g_n_sent == 1 && g_sent[0].decl == _Z_DECL_QUERYABLE && !g_sent[0].complete && g_sent[0].id == up_id);
    undeclare_qbl(&g_dev_b, 2);
    undeclare_qbl(&g_dev_a, 1);
    assert(g_n_sent == 2 && g_sent[1].decl == _Z_UNDECL_QUERYABLE && g_sent[1].id == up_id);

    cleanup();
}

static void test_query_routed(void) {
    printf("test_query_routed\n");
    setup();
    declare_qbl(&g_dev_a, 1, "demo/**", false);
    clear_sent();
    uint8_t face_a = face_of(&g_dev_a);
    uint8_t face_b = face_of(&g_dev_b);

    // A device's query goes to the matching queryable and upstream, under one request id of the router's.
    query(&g_dev_b, 5, "demo/x", Z_QUERY_TARGET_ALL, 0);
    assert(g_n_sent == 2);
    const sent_t *to_a = find_sent(face_a, _Z_N_REQUEST);
    const sent_t *to_up = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_REQUEST);
    assert(to_a != NULL && to_up != NULL && to_a->rid == to_up->rid);
    assert(strcmp(to_a->key, "demo/x") == 0);
    uint32_t rid = to_a->rid;
    clear_sent();

    // Responses go back under the querier's request id.
    respond(&g_dev_a, rid, "demo/x");
    respond(NULL, rid, "demo/x");
    assert(g_n_sent == 2 && count_sent(face_b, _Z_N_RESPONSE) == 2);
    assert(g_sent[0].rid == 5 && g_sent[1].rid == 5 && strcmp(g_sent[0].key, "demo/x") == 0);
    clear_sent();

    // One final, once every destination sent its own.
    final(&g_dev_a, rid);
    assert(g_n_sent == 0);
    final(NULL, rid);
    assert(g_n_sent == 1 && g_sent[0].face == face_b && g_sent[0].tag == _Z_N_RESPONSE_FINAL && g_sent[0].rid == 5);
    clear_sent();

    // After it, responses and finals are dropped.
    respond(&g_dev_a, rid, "demo/x");
    final(&g_dev_a, rid);
    assert(g_n_sent == 0);

    // A query from the upstream that nothing matches is answered at once.
    query(NULL, 9, "other", Z_QUERY_TARGET_ALL, 0);
    assert(g_n_sent == 1 && g_sent[0].face == _Z_ROUTER_FACE_UPSTREAM && g_sent[0].tag == _Z_N_RESPONSE_FINAL);
    assert(g_sent[0].rid == 9);

    cleanup();
}

static void test_query_target(void) {
    printf("test_query_target\n");
    setup();
    declare_qbl(&g_dev_a, 1, "demo/**", true);
    declare_qbl(&g_dev_b, 1, "demo/x", false);
    clear_sent();
    uint8_t face_a = face_of(&g_dev_a);

    // Best matching: the complete queryable only, and not the upstream.
    query(NULL, 1, "demo/x", Z_QUERY_TARGET_BEST_MATCHING, 0);
    assert(g_n_sent == 1 && count_sent(face_a, _Z_N_REQUEST) == 1);
    clear_sent();
    // All: every matching queryable.
    query(NULL, 2, "demo/x", Z_QUERY_TARGET_ALL, 0);
    assert(g_n_sent == 2);
    clear_sent();
    // A complete queryable answers only for keys it includes.
    query(NULL, 3, "demo/x/**", Z_QUERY_TARGET_ALL_COMPLETE, 0);
    assert(g_n_sent == 1 && count_sent(face_a, _Z_N_REQUEST) == 1);
    clear_sent();
    query(NULL, 4, "**", Z_QUERY_TARGET_ALL_COMPLETE, 0);
    assert(g_n_sent == 1 && g_sent[0].tag == _Z_N_RESPONSE_FINAL);

    cleanup();
}

static void test_query_faces_removed(void) {
    printf("test_query_faces_removed\n");
    setup();
    declare_qbl(&g_dev_a, 1, "demo/**", false);
    clear_sent();
    uint8_t face_b = face_of(&g_dev_b);

    // A destination that goes away no longer holds the final back.
    query(&g_dev_b, 5, "demo/x", Z_QUERY_TARGET_ALL, 0);
    uint32_t rid = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_REQUEST)->rid;
    final(NULL, rid);
    clear_sent();
    _z_router_peer_removed(&g_session, &g_dev_a.common);
    assert(g_n_sent >= 1 && count_sent(face_b, _Z_N_RESPONSE_FINAL) == 1);
    clear_sent();

    // A source that goes away gets nothing more.
    query(&g_dev_b, 6, "demo/x", Z_QUERY_TARGET_ALL, 0);
    rid = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_REQUEST)->rid;
    _z_router_peer_removed(&g_session, &g_dev_b.common);
    clear_sent();
    respond(NULL, rid, "demo/x");
    final(NULL, rid);
    assert(g_n_sent == 0);

    cleanup();
}

static void test_query_timeout(void) {
    printf("test_query_timeout\n");
    setup();
    query(&g_dev_b, 5, "demo/x", Z_QUERY_TARGET_ALL, 20);
    assert(g_n_sent == 1);
    clear_sent();
    _z_router_requests_expire(&g_session);
    assert(g_n_sent == 0);
    z_sleep_ms(40);
    _z_router_requests_expire(&g_session);
    assert(g_n_sent == 1 && g_sent[0].face == face_of(&g_dev_b) && g_sent[0].tag == _Z_N_RESPONSE_FINAL);
    assert(g_sent[0].rid == 5);
    cleanup();
}

static int g_local_queries = 0;

static void local_query(_z_query_rc_t *query, void *arg) {
    _ZP_UNUSED(arg);
    g_local_queries++;
    _z_declared_keyexpr_t key = _z_declared_keyexpr_alias_from_str("demo/local");
    _z_bytes_t payload = _z_bytes_null();
    _z_encoding_t encoding = _z_encoding_null();
    _z_source_info_t source_info = _z_source_info_null();
    assert(_z_send_reply(_Z_RC_IN_VAL(query), &g_session_rc, &key, &payload, &encoding, Z_SAMPLE_KIND_PUT, false, NULL,
                         NULL, &source_info) == _Z_RES_OK);
}

static int g_local_replies = 0;
static int g_local_query_dropped = 0;

static void local_reply(_z_reply_t *reply, void *arg) {
    _ZP_UNUSED(reply);
    _ZP_UNUSED(arg);
    g_local_replies++;
}

static void local_reply_dropped(void *arg) {
    _ZP_UNUSED(arg);
    g_local_query_dropped++;
}

static void test_local_queries(void) {
    printf("test_local_queries\n");
    setup();
    uint8_t face_b = face_of(&g_dev_b);

    // The session's queryable is declared upstream through the router.
    _z_declared_keyexpr_t key = _z_declared_keyexpr_alias_from_str("demo/local");
    _z_queryable_t qbl;
    assert(_z_declare_queryable(&qbl, &g_session_rc, &key, false, local_query, NULL, NULL, Z_LOCALITY_ANY) ==
           _Z_RES_OK);
    assert(count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_DECLARE) >= 1);
    clear_sent();

    // A device's query reaches it; its reply and final go back to the device, after the upstream's final.
    query(&g_dev_b, 5, "demo/local", Z_QUERY_TARGET_ALL, 0);
    assert(g_local_queries == 1);
    const sent_t *to_up = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_REQUEST);
    assert(to_up != NULL);
    uint32_t rid = to_up->rid;
    assert(count_sent(face_b, _Z_N_RESPONSE) == 1 && find_sent(face_b, _Z_N_RESPONSE)->rid == 5);
    assert(count_sent(face_b, _Z_N_RESPONSE_FINAL) == 0);
    final(NULL, rid);
    assert(count_sent(face_b, _Z_N_RESPONSE_FINAL) == 1);
    clear_sent();
    assert(_z_undeclare_queryable(&qbl) == _Z_RES_OK);
    _z_queryable_clear(&qbl);
    clear_sent();

    // The session's own query goes to the devices' queryables and upstream; their responses reach it, and
    // so does one final.
    declare_qbl(&g_dev_a, 1, "demo/**", false);
    clear_sent();
    _z_declared_keyexpr_t qkey = _z_declared_keyexpr_alias_from_str("demo/x");
    assert(_z_query(&g_session_rc, _z_optional_id_make_none(), &qkey, NULL, 0, Z_QUERY_TARGET_ALL,
                    Z_CONSOLIDATION_MODE_NONE, NULL, NULL, local_reply, local_reply_dropped, NULL, 10000, NULL,
                    _Z_N_QOS_DEFAULT, NULL, Z_REPLY_KEYEXPR_ANY, Z_LOCALITY_ANY, NULL) == _Z_RES_OK);
    const sent_t *to_a = find_sent(face_of(&g_dev_a), _Z_N_REQUEST);
    assert(to_a != NULL && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_REQUEST) == 1);
    rid = to_a->rid;
    respond(&g_dev_a, rid, "demo/x");
    assert(g_local_replies == 1);
    final(&g_dev_a, rid);
    assert(g_local_query_dropped == 0);
    final(NULL, rid);
    assert(g_local_query_dropped == 1);

    cleanup();
}

static void test_keyexpr_ids(void) {
    printf("test_keyexpr_ids\n");
    setup();
    declare_sub(&g_dev_a, 1, "demo/k");
    clear_sent();
    uint8_t face_a = face_of(&g_dev_a);

    // The first publication on a key goes to the device whole; from the second, under an id the router
    // declares to it once. The upstream always gets whole keys.
    publish(&g_dev_b, "demo/k");
    assert(g_n_kexpr_decls == 0 && g_n_keyed == 0);
    publish(&g_dev_b, "demo/k");
    publish(&g_dev_b, "demo/k");
    assert(g_n_kexpr_decls == 1 && g_n_keyed == 2);
    assert(count_sent(face_a, _Z_N_PUSH) == 3 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 3);
    for (size_t i = 0; i < g_n_sent; i++) {
        assert(strcmp(g_sent[i].key, "demo/k") == 0);
    }
    clear_sent();

    // A device that takes the face later is declared the id again before it is used.
    _z_router_peer_removed(&g_session, &g_dev_a.common);
    for (size_t i = 0; i < MAX_KEXPRS; i++) {
        g_kexprs[i].used = false;  // the device's table went with it
    }
    _z_transport_peer_unicast_t dev_c;
    memset(&dev_c, 0, sizeof(dev_c));
    assert(_z_router_face_add(&g_session, NULL, &dev_c) == _Z_RES_OK);
    declare_sub(&dev_c, 1, "demo/k");
    publish(&g_dev_b, "demo/k");
    assert(g_n_kexpr_decls == 2 && g_n_keyed == 3);
    assert(count_sent(face_of(&dev_c), _Z_N_PUSH) == 1);
    clear_sent();

    // Keys beyond the table's room take the least recently used one's place, which devices forget.
    declare_sub(&dev_c, 2, "many/**");
    char key[32];
    for (int round = 0; round < 2; round++) {
        for (int i = 0; i <= Z_ROUTER_MAX_WIRE_KEYS; i++) {
            snprintf(key, sizeof(key), "many/%d", i);
            publish(&g_dev_b, key);
            publish(&g_dev_b, key);
            clear_sent();
        }
    }
    assert(g_n_kexpr_undecls > 0);
    // Every key a device was sent under an id resolved to the right key (copy_key checks the ids).
    size_t live = 0;
    for (size_t i = 0; i < MAX_KEXPRS; i++) {
        live += (g_kexprs[i].used && (g_kexprs[i].face == face_of(&dev_c))) ? 1 : 0;
    }
    assert(live <= Z_ROUTER_MAX_WIRE_KEYS);

    cleanup();
}

static void test_route_cache_and_info(void) {
    printf("test_route_cache_and_info\n");
    setup();

    // A cached route does not outlive a change in the tables.
    publish(&g_dev_b, "demo/c");
    assert(g_n_sent == 1);
    declare_sub(&g_dev_a, 1, "demo/c");
    clear_sent();
    publish(&g_dev_b, "demo/c");
    assert(g_n_sent == 2 && count_sent(face_of(&g_dev_a), _Z_N_PUSH) == 1);
    undeclare_sub(&g_dev_a, 1);
    clear_sent();
    publish(&g_dev_b, "demo/c");
    assert(g_n_sent == 1 && count_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_PUSH) == 1);

    // So does knowing the upstream's subscribers.
    interest(&g_dev_b, 7, "demo/c", PUB_INTEREST);
    uint32_t up_id = find_sent(_Z_ROUTER_FACE_UPSTREAM, _Z_N_INTEREST)->id;
    upstream_decl(_z_make_decl_final(), up_id);
    clear_sent();
    publish(&g_dev_b, "demo/c");
    assert(g_n_sent == 0);

    _z_router_info_t info;
    _z_router_info(&g_session, &info);
    assert(info._faces == 2 && info._interests == 1 && info._entities == 0);
    assert(info._stats._pushes_forwarded == 4 && info._stats._pushes_kept_upstream == 1);

    cleanup();
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    test_subscribers_aggregate_upstream();
    test_publications_follow_subscribers();
    test_removed_face_undeclares();
    test_upstream_reopened_redeclares();
    test_interest_forwarded();
    test_liveliness();
    test_interest_upstream_reopened();
    test_local_face();
    test_queryables_aggregate_upstream();
    test_query_routed();
    test_query_target();
    test_query_faces_removed();
    test_query_timeout();
    test_local_queries();
    test_keyexpr_ids();
    test_route_cache_and_info();
    printf("All router tests passed\n");
    return 0;
}

#else
int main(void) {
    printf("Router support not enabled, skipping router tests\n");
    return 0;
}
#endif
