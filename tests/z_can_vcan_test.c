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

// End-to-end tests of the CAN link between zenoh-pico processes on a Linux
// virtual CAN FD bus. Run through can_vcan.sh, which creates the interfaces:
//
//   z_can_vcan_test <canfd-iface> <classic-iface>
//
// A process keeps its node ID on an interface for its lifetime, so every node
// in these tests is a process of its own.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zenoh-pico.h>

#if Z_FEATURE_LINK_CAN == 1 && defined(ZENOH_LINUX) && Z_FEATURE_PUBLICATION == 1 && Z_FEATURE_SUBSCRIPTION == 1 && \
    Z_FEATURE_QUERY == 1 && Z_FEATURE_QUERYABLE == 1

#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "zenoh-pico/link/transport/can_codec.h"

static const char *iface = "vcan0";
static const char *classic_iface = "vcanc";

#define KEYEXPR "test/can/data"
#define QUERY_KEYEXPR "test/can/query"
// 4000 exceeds the batch size, so Zenoh fragments it (Z_FRAG_MAX_SIZE is 4096 by default).
static const size_t sizes[] = {0, 8, 62, 63, 130, 1500, 2040, 4000};
#define NSIZES (sizeof(sizes) / sizeof(sizes[0]))

static void fill(uint8_t *buf, size_t len) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(i * 13u + len);
    }
}

static int open_session(z_owned_session_t *s, const char *mode, const char *listen, const char *connect) {
    z_owned_config_t config;
    z_config_default(&config);
    zp_config_insert(z_loan_mut(config), Z_CONFIG_MODE_KEY, mode);
    if (listen != NULL) {
        zp_config_insert(z_loan_mut(config), Z_CONFIG_LISTEN_KEY, listen);
    }
    if (connect != NULL) {
        zp_config_insert(z_loan_mut(config), Z_CONFIG_CONNECT_KEY, connect);
    }
    return z_open(s, z_move(config), NULL);
}

/*------------------ Subscriber process ------------------*/
static volatile int received_mask = 0;
static volatile int received_bad = 0;

static void on_sample(z_loaned_sample_t *sample, void *ctx) {
    (void)ctx;
    z_owned_slice_t slice;
    z_bytes_to_slice(z_sample_payload(sample), &slice);
    size_t len = z_slice_len(z_loan(slice));
    const uint8_t *data = z_slice_data(z_loan(slice));
    uint8_t expected[4096];
    bool ok = false;
    for (size_t i = 0; i < NSIZES; i++) {
        if (sizes[i] == len) {
            fill(expected, len);
            ok = (len == 0) || (memcmp(expected, data, len) == 0);
            if (ok) {
                received_mask |= (1 << i);
            }
        }
    }
    if (!ok) {
        received_bad++;
        fprintf(stderr, "[sub] bad sample of %zu bytes\n", len);
    }
    z_drop(z_move(slice));
}

static void on_query(z_loaned_query_t *query, void *ctx) {
    (void)ctx;
    static uint8_t reply[1500];
    fill(reply, sizeof(reply));
    z_owned_bytes_t payload;
    z_bytes_copy_from_buf(&payload, reply, sizeof(reply));
    z_query_reply(query, z_query_keyexpr(query), z_move(payload), NULL);
}

// Runs a subscriber (and queryable) until it has every sample, then exits 0.
static int subscriber_main(const char *mode, const char *listen, const char *connect, int timeout_s) {
    z_owned_session_t s;
    if (open_session(&s, mode, listen, connect) < 0) {
        fprintf(stderr, "[sub] unable to open session (listen %s, connect %s)\n", listen ? listen : "-",
                connect ? connect : "-");
        return 1;
    }
    z_owned_closure_sample_t callback;
    z_closure(&callback, on_sample, NULL, NULL);
    z_owned_subscriber_t sub;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, KEYEXPR);
    if (z_declare_subscriber(z_loan(s), &sub, z_loan(ke), z_move(callback), NULL) < 0) {
        fprintf(stderr, "[sub] unable to declare subscriber\n");
        return 1;
    }
    z_owned_closure_query_t qcallback;
    z_closure(&qcallback, on_query, NULL, NULL);
    z_owned_queryable_t qable;
    z_view_keyexpr_t qke;
    z_view_keyexpr_from_str_unchecked(&qke, QUERY_KEYEXPR);
    if (z_declare_queryable(z_loan(s), &qable, z_loan(qke), z_move(qcallback), NULL) < 0) {
        fprintf(stderr, "[sub] unable to declare queryable\n");
        return 1;
    }
    int all = (1 << NSIZES) - 1;
    for (int i = 0; (i < timeout_s * 10) && (received_mask != all); i++) {
        z_sleep_ms(100);
    }
    // Stay up a little so a querier gets its reply.
    z_sleep_ms(1500);
    int ret = ((received_mask == all) && (received_bad == 0)) ? 0 : 1;
    if (ret != 0) {
        fprintf(stderr, "[sub] received mask 0x%x of 0x%x, %d bad\n", received_mask, all, received_bad);
    }
    z_drop(z_move(qable));
    z_drop(z_move(sub));
    z_drop(z_move(s));
    return ret;
}

/*------------------ Publisher process ------------------*/
static int publish_all(const z_loaned_session_t *s) {
    static uint8_t buf[4096];
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, KEYEXPR);
    for (int round = 0; round < 3; round++) {
        for (size_t i = 0; i < NSIZES; i++) {
            fill(buf, sizes[i]);
            z_owned_bytes_t payload;
            z_bytes_copy_from_buf(&payload, buf, sizes[i]);
            if (z_put(s, z_loan(ke), z_move(payload), NULL) < 0) {
                fprintf(stderr, "[pub] put of %zu bytes failed\n", sizes[i]);
                return 1;
            }
            z_sleep_ms(20);
        }
        z_sleep_ms(200);
    }
    return 0;
}

static int query_once(const z_loaned_session_t *s) {
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, QUERY_KEYEXPR);
    for (int attempt = 0; attempt < 3; attempt++) {
        z_owned_fifo_handler_reply_t handler;
        z_owned_closure_reply_t closure;
        z_fifo_channel_reply_new(&closure, &handler, 4);
        z_get_options_t opts;
        z_get_options_default(&opts);
        opts.timeout_ms = 2000;
        if (z_get(s, z_loan(ke), "", z_move(closure), &opts) < 0) {
            z_drop(z_move(handler));
            continue;
        }
        z_owned_reply_t reply;
        int ok = 0;
        for (z_result_t r = z_recv(z_loan(handler), &reply); r == Z_OK; r = z_recv(z_loan(handler), &reply)) {
            if (z_reply_is_ok(z_loan(reply))) {
                const z_loaned_sample_t *sample = z_reply_ok(z_loan(reply));
                z_owned_slice_t slice;
                z_bytes_to_slice(z_sample_payload(sample), &slice);
                uint8_t expected[1500];
                fill(expected, sizeof(expected));
                ok = (z_slice_len(z_loan(slice)) == sizeof(expected)) &&
                     (memcmp(z_slice_data(z_loan(slice)), expected, sizeof(expected)) == 0);
                z_drop(z_move(slice));
            }
            z_drop(z_move(reply));
        }
        z_drop(z_move(handler));
        if (ok) {
            return 0;
        }
    }
    fprintf(stderr, "[pub] no valid reply to the query\n");
    return 1;
}

static int publisher_main(const char *mode, const char *listen, const char *connect, bool query) {
    z_owned_session_t s;
    if (open_session(&s, mode, listen, connect) < 0) {
        fprintf(stderr, "[pub] unable to open session (listen %s, connect %s)\n", listen ? listen : "-",
                connect ? connect : "-");
        return 1;
    }
    z_sleep_ms(1000);  // Let declarations propagate
    int ret = publish_all(z_loan(s));
    if ((ret == 0) && query) {
        ret = query_once(z_loan(s));
    }
    z_drop(z_move(s));
    return ret;
}

/*------------------ Fake allocator and bus monitor ------------------*/
static volatile bool monitor_stop = false;
static volatile int allocations = 0;
static volatile bool saw_compact_c2r = false;
static volatile bool saw_compact_r2c = false;
static uint8_t assigned_node = 5;
static volatile bool monitor_allocates = true;
static volatile int beacons = 0;
static volatile int beacons_allocator = 0;
static volatile uint8_t responses_by_127[8];
static volatile int nresponses_by_127 = 0;

static int raw_socket(const char *name) {
    int fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0) {
        return -1;
    }
    int enable = 1;
    (void)setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &enable, sizeof(enable));
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, name, sizeof(ifr.ifr_name) - 1);
    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        close(fd);
        return -1;
    }
    struct sockaddr_can addr;
    memset(&addr, 0, sizeof(addr));
    addr.can_family = AF_CAN;
    addr.can_ifindex = ifr.ifr_ifindex;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Answers node ID requests as the bus's allocator (static node 64) would, and
// watches which identifier formats the sessions use.
static void *monitor_main(void *arg) {
    int fd = *(int *)arg;
    _z_can_rx_slot_t slot;
    _z_can_rx_t rx;
    _z_can_rx_init(&rx, &slot, 1, 0);
    while (!monitor_stop) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        if (poll(&pfd, 1, 100) <= 0) {
            continue;
        }
        struct canfd_frame frame;
        if (read(fd, &frame, sizeof(frame)) != (ssize_t)CANFD_MTU) {
            continue;
        }
        _z_can_id_fields_t f;
        if (!_z_can_id_parse(frame.can_id, &f)) {
            continue;
        }
        if ((f._type == _Z_CAN_FRAME_BEACON) && (f._src == 127)) {
            uint8_t version = 0, flags = 0;
            if ((frame.len >= 5) && _z_can_beacon_decode(&frame.data[2], frame.data[1], &version, &flags) &&
                (version == _Z_CAN_PROTOCOL_VERSION)) {
                beacons++;
                if ((flags & _Z_CAN_BEACON_FLAG_ALLOCATOR) != 0) {
                    beacons_allocator++;
                }
            }
        } else if ((f._type == _Z_CAN_FRAME_ALLOC) && f._dir && (f._src == 127)) {
            uint8_t msg, uid[16];
            uint16_t node;
            if (_z_can_alloc_decode(&frame.data[2], frame.data[1], &msg, uid, &node) && (nresponses_by_127 < 8)) {
                responses_by_127[nresponses_by_127++] = (uint8_t)node;
            }
        } else if (f._type == _Z_CAN_FRAME_COMPACT) {
            if (f._dir) {
                saw_compact_r2c = true;
            } else {
                saw_compact_c2r = true;
            }
        } else if ((f._type == _Z_CAN_FRAME_ALLOC) && !f._dir && monitor_allocates) {
            const uint8_t *dgram;
            size_t dlen;
            if (_z_can_rx_frame(&rx, frame.can_id, frame.data, frame.len, &dgram, &dlen) != _Z_CAN_RX_DONE) {
                continue;
            }
            uint8_t msg, uid[16];
            uint16_t node;
            if (!_z_can_alloc_decode(dgram, dlen, &msg, uid, &node) || (msg != _Z_CAN_MSG_ALLOC_REQUEST)) {
                continue;
            }
            // Drop the first request to exercise the retry.
            if (allocations++ == 0) {
                continue;
            }
            uint8_t payload[_Z_CAN_ALLOC_SIZE];
            // Answer the second request with a static node ID, which the client
            // must ignore, and the next ones with a dynamic one.
            uint16_t node_id = (allocations == 2) ? 100u : assigned_node;
            size_t plen = _z_can_alloc_encode(payload, _Z_CAN_MSG_ALLOC_RESPONSE, uid, node_id);
            struct canfd_frame out;
            memset(&out, 0, sizeof(out));
            out.can_id = _z_can_id_alloc_response(64);
            out.len = (uint8_t)_z_can_encode_frame(payload, plen, 0, 0, out.data);
            (void)write(fd, &out, CANFD_MTU);
        }
    }
    return NULL;
}

/*------------------ Cases ------------------*/
static pid_t spawn(int (*fn)(void *), void *arg, int timeout_s) {
    pid_t pid = fork();
    if (pid == 0) {
        alarm((unsigned)timeout_s);
        _exit(fn(arg));
    }
    return pid;
}

static int wait_ok(pid_t pid, const char *what) {
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return 1;
    }
    if (WIFEXITED(status) && (WEXITSTATUS(status) == 0)) {
        return 0;
    }
    fprintf(stderr, "%s failed (status 0x%x)\n", what, status);
    return 1;
}

typedef struct {
    const char *mode;
    const char *listen;
    const char *connect;
    bool query;
} role_t;

static char sub_listen[64], pub_listen[64], pub_connect[64];

static int sub_role(void *arg) {
    const role_t *r = (const role_t *)arg;
    return subscriber_main(r->mode, r->listen, r->connect, 20);
}

static int pub_role(void *arg) {
    const role_t *r = (const role_t *)arg;
    return publisher_main(r->mode, r->listen, r->connect, r->query);
}

static int pair(const role_t *sub, const role_t *pub, int delay_ms) {
    pid_t s = spawn(sub_role, (void *)sub, 40);
    z_sleep_ms((size_t)delay_ms);
    pid_t p = spawn(pub_role, (void *)pub, 40);
    int ret = wait_ok(p, "publisher");
    ret |= wait_ok(s, "subscriber");
    return ret;
}

static int case_multicast(void) {
    snprintf(sub_listen, sizeof(sub_listen), "can/%s:multicast#id=64", iface);
    snprintf(pub_listen, sizeof(pub_listen), "can/%s:multicast#id=65", iface);
    role_t sub = {"peer", sub_listen, NULL, false};
    role_t pub = {"peer", pub_listen, NULL, false};
    return pair(&sub, &pub, 1500);
}

static int case_unicast_peer(void) {
    snprintf(sub_listen, sizeof(sub_listen), "can/%s#id=70", iface);
    snprintf(pub_connect, sizeof(pub_connect), "can/%s:70#id=71", iface);
    role_t sub = {"peer", sub_listen, NULL, false};
    role_t pub = {"peer", NULL, pub_connect, true};
    return pair(&sub, &pub, 1500);
}

// A client with an allocated (dynamic) node ID connects to a peer listening as
// the bus router (127): both ends use compact 11-bit unicast.
static int case_compact_client(void) {
    int fd = raw_socket(iface);
    if (fd < 0) {
        fprintf(stderr, "cannot open a raw socket on %s\n", iface);
        return 1;
    }
    pthread_t monitor;
    monitor_stop = false;
    allocations = 0;
    pthread_create(&monitor, NULL, monitor_main, &fd);

    snprintf(sub_listen, sizeof(sub_listen), "can/%s#id=127", iface);
    snprintf(pub_connect, sizeof(pub_connect), "can/%s:127#id=auto;uid=000102030405060708090a0b0c0d0e0f", iface);
    role_t sub = {"peer", sub_listen, NULL, false};
    role_t pub = {"client", NULL, pub_connect, true};
    int ret = pair(&sub, &pub, 1500);

    monitor_stop = true;
    pthread_join(monitor, NULL);
    close(fd);
    if (allocations < 3) {
        fprintf(stderr, "the client did not keep requesting a node ID (%d requests)\n", allocations);
        ret = 1;
    }
    if (!saw_compact_c2r || !saw_compact_r2c) {
        fprintf(stderr, "no compact unicast frames seen (c2r %d, r2c %d)\n", saw_compact_c2r, saw_compact_r2c);
        ret = 1;
    }
    return ret;
}

static int hold_client_role(void *arg) {
    z_owned_session_t s;
    if (open_session(&s, "client", NULL, (const char *)arg) < 0) {
        fprintf(stderr, "[client] unable to open a session through the pico allocator\n");
        return 1;
    }
    z_sleep_ms(3000);
    z_drop(z_move(s));
    return 0;
}

// zenoh-pico as the bus router and allocator: a gateway listening as node 127
// with allocator=true beacons, hands out node IDs to two clients, and serves
// them over compact unicast.
static int case_pico_allocator(void) {
    int fd = raw_socket(iface);
    if (fd < 0) {
        fprintf(stderr, "cannot open a raw socket on %s\n", iface);
        return 1;
    }
    pthread_t monitor;
    monitor_stop = false;
    monitor_allocates = false;
    pthread_create(&monitor, NULL, monitor_main, &fd);

    snprintf(sub_listen, sizeof(sub_listen), "can/%s#id=127;allocator=true", iface);
    snprintf(pub_connect, sizeof(pub_connect), "can/%s:127#id=auto;uid=101112131415161718191a1b1c1d1e1f", iface);
    static char other_connect[96];
    snprintf(other_connect, sizeof(other_connect), "can/%s:127#id=auto;uid=202122232425262728292a2b2c2d2e2f", iface);
    role_t sub = {"peer", sub_listen, NULL, false};
    role_t pub = {"client", NULL, pub_connect, true};

    pid_t s = spawn(sub_role, (void *)&sub, 40);
    z_sleep_ms(1500);
    pid_t other = spawn(hold_client_role, other_connect, 30);
    pid_t p = spawn(pub_role, (void *)&pub, 40);
    int ret = wait_ok(p, "client publisher");
    ret |= wait_ok(other, "second client");
    ret |= wait_ok(s, "pico gateway");

    monitor_stop = true;
    pthread_join(monitor, NULL);
    close(fd);
    if ((beacons < 3) || (beacons_allocator != beacons)) {
        fprintf(stderr, "beacons from 127: %d, with the allocator flag: %d\n", beacons, beacons_allocator);
        ret = 1;
    }
    bool distinct = false;
    for (int i = 0; i < nresponses_by_127; i++) {
        if ((responses_by_127[i] < 1) || (responses_by_127[i] > 63)) {
            fprintf(stderr, "the pico allocator handed out node ID %u\n", responses_by_127[i]);
            ret = 1;
        }
        if (responses_by_127[i] != responses_by_127[0]) {
            distinct = true;
        }
    }
    if ((nresponses_by_127 < 2) || !distinct) {
        fprintf(stderr, "expected two distinct allocations by node 127, saw %d\n", nresponses_by_127);
        ret = 1;
    }
    if (!saw_compact_c2r || !saw_compact_r2c) {
        fprintf(stderr, "no compact unicast frames seen (c2r %d, r2c %d)\n", saw_compact_c2r, saw_compact_r2c);
        ret = 1;
    }
    return ret;
}

static int case_classic_rejected(void) {
    char locator[64];
    snprintf(locator, sizeof(locator), "can/%s:multicast#id=66", classic_iface);
    z_owned_session_t s;
    if (open_session(&s, "peer", locator, NULL) == Z_OK) {
        fprintf(stderr, "a session opened on classic CAN interface %s\n", classic_iface);
        z_drop(z_move(s));
        return 1;
    }
    return 0;
}

static int hold_id_role(void *arg) {
    (void)arg;
    z_owned_session_t s;
    if (open_session(&s, "peer", sub_listen, NULL) < 0) {
        return 1;
    }
    // Transmit, so that a node listening for its ID hears it.
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, KEYEXPR);
    for (int i = 0; i < 40; i++) {
        z_owned_bytes_t payload;
        z_bytes_copy_from_str(&payload, "busy");
        z_put(z_loan(s), z_loan(ke), z_move(payload), NULL);
        z_sleep_ms(100);
    }
    z_drop(z_move(s));
    return 0;
}

// A node must not take a static node ID that another node is using.
static int case_static_conflict(void) {
    snprintf(sub_listen, sizeof(sub_listen), "can/%s:multicast#id=80", iface);
    pid_t holder = spawn(hold_id_role, NULL, 20);
    z_sleep_ms(1500);
    int ret = 0;
    z_owned_session_t s;
    if (open_session(&s, "peer", sub_listen, NULL) == Z_OK) {
        fprintf(stderr, "a second node opened with static node ID 80\n");
        z_drop(z_move(s));
        ret = 1;
    }
    ret |= wait_ok(holder, "node holding ID 80");
    return ret;
}

typedef struct {
    const char *name;
    int (*fn)(void);
} test_case_t;

static int run_case(const test_case_t *c) {
    // Each case runs in a process of its own, as a node keeps its ID for life.
    printf("== %s\n", c->name);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(60);
        _exit(c->fn());
    }
    int ret = wait_ok(pid, c->name);
    printf("== %s: %s\n", c->name, ret == 0 ? "ok" : "FAILED");
    fflush(stdout);
    return ret;
}

int main(int argc, char **argv) {
    if (argc > 1) {
        iface = argv[1];
    }
    if (argc > 2) {
        classic_iface = argv[2];
    }
    signal(SIGPIPE, SIG_IGN);
    const test_case_t cases[] = {
        {"multicast pub/sub", case_multicast},
        {"unicast peer to peer, pub/sub and query", case_unicast_peer},
        {"compact unicast client with node ID allocation", case_compact_client},
        {"zenoh-pico as bus router and allocator", case_pico_allocator},
        {"classic CAN interface rejected", case_classic_rejected},
        {"static node ID conflict", case_static_conflict},
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        failures += run_case(&cases[i]);
    }
    if (failures != 0) {
        printf("%d case(s) failed\n", failures);
        return 1;
    }
    printf("All CAN vcan tests passed\n");
    return 0;
}

#else
int main(void) {
    printf("Missing features for the CAN vcan test\n");
    return 0;
}
#endif
