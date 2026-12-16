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

// End-to-end tests of the gateway router on two Linux virtual CAN FD buses. Run through
// router_vcan.sh, which creates the buses and starts zenohd:
//
//   z_router_vcan_test <bus0> <bus1> <zenohd locator>
//
// The gateway is a router listening on both buses and connected to zenohd. Devices are clients on a
// bus; a client of zenohd stands in for the Linux computer the gateway connects to. A process keeps
// its node ID on a bus for its lifetime, so every node is a process of its own.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zenoh-pico.h>

#if Z_FEATURE_ROUTER == 1 && Z_FEATURE_LINK_CAN == 1 && defined(ZENOH_LINUX)

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *bus0 = "vcan0";
static const char *bus1 = "vcan1";
static const char *upstream = "tcp/127.0.0.1:7447";

#define SAMPLES_WANTED 3
#define SUB_TIMEOUT_S 20

static int open_session(z_owned_session_t *s, const char *mode, const char **listen, size_t n_listen,
                        const char *connect) {
    z_owned_config_t config;
    z_config_default(&config);
    zp_config_insert(z_loan_mut(config), Z_CONFIG_MODE_KEY, mode);
    for (size_t i = 0; i < n_listen; i++) {
        zp_config_insert(z_loan_mut(config), Z_CONFIG_LISTEN_KEY, listen[i]);
    }
    if (connect != NULL) {
        zp_config_insert(z_loan_mut(config), Z_CONFIG_CONNECT_KEY, connect);
    }
    return z_open(s, z_move(config), NULL);
}

// The locator a device on `bus` connects to the gateway with.
static const char *device_locator(const char *bus) {
    static char buf[64];
    snprintf(buf, sizeof(buf), "can/%s:127#id=auto", bus);
    return buf;
}

// Opens a session on a bus, or on zenohd when `bus` is NULL.
static int open_node(z_owned_session_t *s, const char *bus) {
    if (bus == NULL) {
        return open_session(s, "client", NULL, 0, upstream);
    }
    return open_session(s, "client", NULL, 0, device_locator(bus));
}

/*------------------ Roles, each a process of its own ------------------*/

static int gateway_main(void) {
    char l0[64];
    char l1[64];
    snprintf(l0, sizeof(l0), "can/%s#id=127;allocator=true", bus0);
    snprintf(l1, sizeof(l1), "can/%s#id=127;allocator=true", bus1);
    const char *listen[] = {l0, l1};
    z_owned_session_t s;
    if (open_session(&s, "router", listen, 2, upstream) < 0) {
        fprintf(stderr, "[gateway] unable to open session\n");
        return 1;
    }
#if Z_FEATURE_ADMIN_SPACE == 1
    if (zp_start_admin_space(z_loan_mut(s)) < 0) {
        fprintf(stderr, "[gateway] unable to start the admin space\n");
        return 1;
    }
#endif
    fprintf(stderr, "[gateway] up\n");
    for (;;) {
        z_sleep_s(1);
    }
    return 0;
}

static volatile int received = 0;

static void on_sample(z_loaned_sample_t *sample, void *ctx) {
    (void)sample;
    (void)ctx;
    received++;
}

// Exits 0 once it has SAMPLES_WANTED samples on `key`.
static int subscriber_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[sub %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_owned_closure_sample_t callback;
    z_closure(&callback, on_sample, NULL, NULL);
    z_owned_subscriber_t sub;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    if (z_declare_subscriber(z_loan(s), &sub, z_loan(ke), z_move(callback), NULL) < 0) {
        fprintf(stderr, "[sub %s] unable to declare subscriber\n", bus ? bus : "upstream");
        return 1;
    }
    for (int i = 0; (i < SUB_TIMEOUT_S * 10) && (received < SAMPLES_WANTED); i++) {
        z_sleep_ms(100);
    }
    int ret = (received >= SAMPLES_WANTED) ? 0 : 1;
    if (ret != 0) {
        fprintf(stderr, "[sub %s] %d samples on %s\n", bus ? bus : "upstream", received, key);
    }
    z_drop(z_move(sub));
    z_drop(z_move(s));
    return ret;
}

// Publishes on `key` until killed.
static int publisher_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[pub %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_owned_publisher_t pub;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    if (z_declare_publisher(z_loan(s), &pub, z_loan(ke), NULL) < 0) {
        fprintf(stderr, "[pub %s] unable to declare publisher\n", bus ? bus : "upstream");
        return 1;
    }
    for (;;) {
        z_owned_bytes_t payload;
        z_bytes_copy_from_str(&payload, "hello");
        z_publisher_put(z_loan(pub), z_move(payload), NULL);
        z_sleep_ms(200);
    }
    return 0;
}

static void on_query(z_loaned_query_t *query, void *ctx) {
    (void)ctx;
    z_owned_bytes_t payload;
    z_bytes_copy_from_str(&payload, "answer");
    z_query_reply(query, z_query_keyexpr(query), z_move(payload), NULL);
}

// Answers queries on `key` until killed.
static int queryable_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[qbl %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_owned_closure_query_t callback;
    z_closure(&callback, on_query, NULL, NULL);
    z_owned_queryable_t qbl;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    if (z_declare_queryable(z_loan(s), &qbl, z_loan(ke), z_move(callback), NULL) < 0) {
        fprintf(stderr, "[qbl %s] unable to declare queryable\n", bus ? bus : "upstream");
        return 1;
    }
    for (;;) {
        z_sleep_s(1);
    }
    return 0;
}

static volatile int replies = 0;
static volatile int query_done = 0;

static void on_reply(z_loaned_reply_t *reply, void *ctx) {
    (void)ctx;
    if (z_reply_is_ok(reply)) {
        replies++;
    }
}

static void on_query_done(void *ctx) {
    (void)ctx;
    query_done = 1;
}

// Exits 0 once a query on `key` gets a reply and its final.
static int querier_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[get %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    int ret = 1;
    for (int attempt = 0; (attempt < SUB_TIMEOUT_S / 4) && (ret != 0); attempt++) {
        replies = 0;
        query_done = 0;
        z_owned_closure_reply_t callback;
        z_closure(&callback, on_reply, on_query_done, NULL);
        z_get_options_t opts;
        z_get_options_default(&opts);
        opts.timeout_ms = 3000;
        if (z_get(z_loan(s), z_loan(ke), "", z_move(callback), &opts) < 0) {
            fprintf(stderr, "[get %s] unable to query\n", bus ? bus : "upstream");
            break;
        }
        for (int i = 0; (i < 40) && !query_done; i++) {
            z_sleep_ms(100);
        }
        if (query_done && (replies > 0)) {
            ret = 0;
        } else {
            z_sleep_ms(500);
        }
    }
    if (ret != 0) {
        fprintf(stderr, "[get %s] %d replies on %s, final %s\n", bus ? bus : "upstream", replies, key,
                query_done ? "received" : "missing");
    }
    z_drop(z_move(s));
    return ret;
}

// Holds a liveliness token on `key`: for a while on a bus, then leaves by closing its session without
// undeclaring it; forever on zenohd, until killed.
static int token_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[token %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_owned_liveliness_token_t token;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    if (z_liveliness_declare_token(z_loan(s), &token, z_loan(ke), NULL) < 0) {
        fprintf(stderr, "[token %s] unable to declare token\n", bus ? bus : "upstream");
        return 1;
    }
    if (bus == NULL) {
        for (;;) {
            z_sleep_s(1);
        }
    }
    z_sleep_s(6);
    z_drop(z_move(s));
    return 0;
}

static volatile int token_puts = 0;
static volatile int token_deletes = 0;

static void on_token(z_loaned_sample_t *sample, void *ctx) {
    (void)ctx;
    if (z_sample_kind(sample) == Z_SAMPLE_KIND_PUT) {
        token_puts++;
    } else if (token_puts > 0) {
        token_deletes++;
    }
}

// Exits 0 once it has seen a token on `key` appear and then go.
static int liveliness_sub_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[livesub %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_owned_closure_sample_t callback;
    z_closure(&callback, on_token, NULL, NULL);
    z_owned_subscriber_t sub;
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    if (z_liveliness_declare_subscriber(z_loan(s), &sub, z_loan(ke), z_move(callback), NULL) < 0) {
        fprintf(stderr, "[livesub %s] unable to declare subscriber\n", bus ? bus : "upstream");
        return 1;
    }
    for (int i = 0; (i < SUB_TIMEOUT_S * 10) && (token_deletes == 0); i++) {
        z_sleep_ms(100);
    }
    int ret = (token_deletes > 0) ? 0 : 1;
    if (ret != 0) {
        fprintf(stderr, "[livesub %s] %d puts, %d deletes on %s\n", bus ? bus : "upstream", token_puts, token_deletes,
                key);
    }
    z_drop(z_move(sub));
    z_drop(z_move(s));
    return ret;
}

// Exits 0 once a liveliness query on `key` finds a token and ends.
static int liveliness_get_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[liveget %s] unable to open session\n", bus ? bus : "upstream");
        return 1;
    }
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    int ret = 1;
    for (int attempt = 0; (attempt < SUB_TIMEOUT_S / 4) && (ret != 0); attempt++) {
        replies = 0;
        query_done = 0;
        z_owned_closure_reply_t callback;
        z_closure(&callback, on_reply, on_query_done, NULL);
        z_liveliness_get_options_t opts;
        z_liveliness_get_options_default(&opts);
        opts.timeout_ms = 3000;
        if (z_liveliness_get(z_loan(s), z_loan(ke), z_move(callback), &opts) < 0) {
            fprintf(stderr, "[liveget %s] unable to query\n", bus ? bus : "upstream");
            break;
        }
        for (int i = 0; (i < 40) && !query_done; i++) {
            z_sleep_ms(100);
        }
        if (query_done && (replies > 0)) {
            ret = 0;
        } else {
            z_sleep_ms(500);
        }
    }
    if (ret != 0) {
        fprintf(stderr, "[liveget %s] %d tokens on %s, end %s\n", bus ? bus : "upstream", replies, key,
                query_done ? "received" : "missing");
    }
    z_drop(z_move(s));
    return ret;
}

#if Z_FEATURE_ADMIN_SPACE == 1
static volatile int router_info_ok = 0;

static void on_admin_reply(z_loaned_reply_t *reply, void *ctx) {
    (void)ctx;
    if (!z_reply_is_ok(reply)) {
        return;
    }
    z_owned_string_t text;
    z_bytes_to_string(z_sample_payload(z_reply_ok(reply)), &text);
    const char *data = z_string_data(z_loan(text));
    size_t len = z_string_len(z_loan(text));
    // The counters, with publications forwarded by the earlier cases.
    char buf[1024];
    len = (len < sizeof(buf) - 1) ? len : sizeof(buf) - 1;
    memcpy(buf, data, len);
    buf[len] = '\0';
    if ((strstr(buf, "\"publications_forwarded\"") != NULL) && (strstr(buf, "\"publications_forwarded\":0") == NULL)) {
        router_info_ok = 1;
    } else {
        fprintf(stderr, "[admin] unexpected router info: %s\n", buf);
    }
    z_drop(z_move(text));
}

// Exits 0 once the gateway's admin space shows its router counters.
static int admin_main(const char *bus, const char *key) {
    z_owned_session_t s;
    if (open_node(&s, bus) < 0) {
        fprintf(stderr, "[admin] unable to open session\n");
        return 1;
    }
    z_view_keyexpr_t ke;
    z_view_keyexpr_from_str_unchecked(&ke, key);
    for (int attempt = 0; (attempt < 5) && !router_info_ok; attempt++) {
        query_done = 0;
        z_owned_closure_reply_t callback;
        z_closure(&callback, on_admin_reply, on_query_done, NULL);
        z_get_options_t opts;
        z_get_options_default(&opts);
        opts.timeout_ms = 3000;
        if (z_get(z_loan(s), z_loan(ke), "", z_move(callback), &opts) < 0) {
            break;
        }
        for (int i = 0; (i < 40) && !query_done; i++) {
            z_sleep_ms(100);
        }
    }
    z_drop(z_move(s));
    return router_info_ok ? 0 : 1;
}
#endif

/*------------------ Orchestration ------------------*/

typedef int (*role_fn)(const char *bus, const char *key);

static pid_t spawn(role_fn fn, const char *bus, const char *key, unsigned timeout_s) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        alarm(timeout_s);
        _exit(fn(bus, key));
    }
    return pid;
}

static int wait_for(pid_t pid) {
    int status;
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void stop(pid_t pid) {
    kill(pid, SIGKILL);
    (void)wait_for(pid);
}

// A publisher on `pub_bus` reaches a subscriber on `sub_bus` (NULL for zenohd).
static int route_case(const char *name, const char *pub_bus, const char *sub_bus, const char *key) {
    printf("%s: ", name);
    fflush(stdout);
    pid_t sub = spawn(subscriber_main, sub_bus, key, SUB_TIMEOUT_S + 15);
    z_sleep_ms(1500);  // Let the subscriber be declared
    pid_t pub = spawn(publisher_main, pub_bus, key, SUB_TIMEOUT_S + 15);
    int ret = wait_for(sub);
    stop(pub);
    printf("%s\n", (ret == 0) ? "ok" : "FAILED");
    return (ret == 0) ? 0 : 1;
}

// A query from `get_bus` is answered by a queryable on `qbl_bus` (NULL for zenohd).
static int query_case(const char *name, const char *qbl_bus, const char *get_bus, const char *key) {
    printf("%s: ", name);
    fflush(stdout);
    pid_t qbl = spawn(queryable_main, qbl_bus, key, SUB_TIMEOUT_S + 15);
    z_sleep_ms(1500);  // Let the queryable be declared
    pid_t get = spawn(querier_main, get_bus, key, SUB_TIMEOUT_S + 15);
    int ret = wait_for(get);
    stop(qbl);
    printf("%s\n", (ret == 0) ? "ok" : "FAILED");
    return (ret == 0) ? 0 : 1;
}

// A liveliness subscriber on `sub_bus` sees a token from `token_bus` come, and go when its node leaves.
static int liveliness_case(const char *name, const char *token_bus, const char *sub_bus, const char *key) {
    printf("%s: ", name);
    fflush(stdout);
    pid_t sub = spawn(liveliness_sub_main, sub_bus, key, SUB_TIMEOUT_S + 15);
    z_sleep_ms(1500);  // Let the subscriber be declared
    pid_t token = spawn(token_main, token_bus, key, SUB_TIMEOUT_S + 15);
    int ret = wait_for(sub);
    stop(token);
    printf("%s\n", (ret == 0) ? "ok" : "FAILED");
    return (ret == 0) ? 0 : 1;
}

// A liveliness query from `get_bus` finds a token on `token_bus`.
static int liveliness_get_case(const char *name, const char *token_bus, const char *get_bus, const char *key) {
    printf("%s: ", name);
    fflush(stdout);
    pid_t token = spawn(token_main, token_bus, key, SUB_TIMEOUT_S + 15);
    z_sleep_ms(1500);  // Let the token be declared
    pid_t get = spawn(liveliness_get_main, get_bus, key, SUB_TIMEOUT_S + 15);
    int ret = wait_for(get);
    stop(token);
    printf("%s\n", (ret == 0) ? "ok" : "FAILED");
    return (ret == 0) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc > 1) bus0 = argv[1];
    if (argc > 2) bus1 = argv[2];
    if (argc > 3) upstream = argv[3];
    setvbuf(stdout, NULL, _IONBF, 0);

    pid_t gateway = fork();
    if (gateway == 0) {
        _exit(gateway_main());
    }
    // The gateway's allocators listen for a while before they answer.
    z_sleep_ms(4000);

    int failures = 0;
    failures += route_case("device to upstream", bus0, NULL, "test/router/up");
    failures += route_case("upstream to device", NULL, bus0, "test/router/down");
    failures += route_case("device to device on one bus", bus0, bus0, "test/router/same");
    failures += route_case("device to device across buses", bus0, bus1, "test/router/across");
    failures += query_case("device queries upstream", NULL, bus0, "test/router/q/up");
    failures += query_case("upstream queries device", bus0, NULL, "test/router/q/down");
    failures += query_case("device queries device across buses", bus1, bus0, "test/router/q/across");
    failures += liveliness_case("device token seen upstream, until the device leaves", bus0, NULL, "test/router/l/up");
    failures +=
        liveliness_case("device token seen across buses, until the device leaves", bus0, bus1, "test/router/l/across");
    failures += liveliness_get_case("device liveliness query finds an upstream token", NULL, bus1, "test/router/l/get");

#if Z_FEATURE_ADMIN_SPACE == 1
    printf("gateway admin space shows the router counters: ");
    int admin = wait_for(spawn(admin_main, NULL, "@/*/pico/router", SUB_TIMEOUT_S + 15));
    printf("%s\n", (admin == 0) ? "ok" : "FAILED");
    failures += (admin == 0) ? 0 : 1;
#endif

    stop(gateway);
    printf("%d failure(s)\n", failures);
    return (failures == 0) ? 0 : 1;
}

#else
int main(void) {
    printf("Router or CAN support not enabled, skipping\n");
    return 0;
}
#endif
