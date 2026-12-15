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
