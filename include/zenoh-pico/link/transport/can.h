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

#ifndef ZENOH_PICO_LINK_TRANSPORT_CAN_H
#define ZENOH_PICO_LINK_TRANSPORT_CAN_H

#include <stdbool.h>
#include <stdint.h>

#include "zenoh-pico/collections/slice.h"
#include "zenoh-pico/config.h"
#include "zenoh-pico/link/endpoint.h"
#include "zenoh-pico/link/transport/can_codec.h"
#include "zenoh-pico/system/platform.h"
#include "zenoh-pico/utils/result.h"

#ifdef __cplusplus
extern "C" {
#endif

#if Z_FEATURE_LINK_CAN == 1

/*------------------ Tunables ------------------*/
// How long a node with id=auto waits for the allocator before link open fails.
// The specification has a node wait indefinitely; failing lets the session's
// connect retry/backoff take over instead of blocking z_open() forever.
#ifndef Z_CAN_ALLOC_TIMEOUT_MS
#define Z_CAN_ALLOC_TIMEOUT_MS 10000
#endif
// How long a node with a static ID listens for another node using it.
#ifndef Z_CAN_STATIC_LISTEN_MS
#define Z_CAN_STATIC_LISTEN_MS 1000
#endif
// How long a sender waits for room in the transmit queue for one datagram
// before giving it up.
#ifndef Z_CAN_TX_TIMEOUT_MS
#define Z_CAN_TX_TIMEOUT_MS 1000
#endif
// How often a listener looks for new sessions.
#ifndef Z_CAN_ACCEPT_POLL_MS
#define Z_CAN_ACCEPT_POLL_MS 10
#endif
// Interfaces a process can use at once. Each remembers the node ID of the
// process on it, shared by all its links there.
#ifndef Z_CAN_MAX_IFACES
#define Z_CAN_MAX_IFACES 2
#endif

// A bus router or allocator hears the bus this long before it answers node ID
// requests, so that it knows the node IDs in use (Zenoh sessions send at least
// a KeepAlive every lease/4, 2.5 s by default) when it starts or restarts.
#ifndef Z_CAN_ALLOCATOR_WARMUP_MS
#define Z_CAN_ALLOCATOR_WARMUP_MS 3000
#endif
// Interval between bus router beacons.
#ifndef Z_CAN_BEACON_INTERVAL_MS
#define Z_CAN_BEACON_INTERVAL_MS 1000
#endif

#define _Z_CAN_IFACE_MAX 16  // Interface name, including the terminating NUL

/*------------------ Socket context ------------------*/
// An identifier filter: a frame matches when (id & _mask) == (_id & _mask).
// _Z_CAN_ID_EXT in _mask selects the format; without it both formats match.
typedef struct {
    uint32_t _id;
    uint32_t _mask;
} _z_can_filter_t;

typedef enum {
    _Z_CAN_MODE_MULTICAST = 0,  // The bus's multicast transport
    _Z_CAN_MODE_UNICAST = 1,    // A session with one node, opened or accepted
    _Z_CAN_MODE_LISTEN = 2,     // Accepts sessions addressed to this node
    _Z_CAN_MODE_RAW = 3,        // Link-level traffic: node ID allocation and conflicts
} _z_can_mode_t;

// The state of one CAN socket: what it sends, what it hears, and its
// reassembly state. It lives behind _z_sys_net_socket_t._can, so that a
// session's socket can be read on its own, as the unicast transport does with
// the peers it accepts.
typedef struct _z_can_ctx_t {
    _z_can_rx_t _rx;
    _z_can_filter_t _filters[2];
    uint8_t _nfilters;
    uint8_t _mode;  // _z_can_mode_t
    uint8_t _own;   // This node
    uint8_t _peer;  // Unicast: the remote node
    bool _blocking;
    uint32_t _tx_id;  // Identifier of the datagrams this socket sends, with priority 0
    // Accepted session: the listener that accepted it, told when it closes.
    struct _z_can_ctx_t *_listener;
    // Listener: the nodes that have a session with this node.
    volatile uint8_t *_sessions;
    // A datagram received before this socket existed (an accepted session's first).
    uint8_t *_pending;
    size_t _pending_len;
    void *_plat;  // Platform state
    // The bus services (allocator, beacon) this socket keeps running.
    uint8_t _service_roles;
    char _iface[_Z_CAN_IFACE_MAX];
} _z_can_ctx_t;

// The CAN member of _z_link_t's socket union.
typedef struct {
    _z_sys_net_socket_t _sock;
    uint8_t _tx_priority;  // Zenoh priority of the batch being sent, set by the transport
} _z_can_socket_t;

/*------------------ Platform ------------------*/
// Implemented by each platform (Linux SocketCAN, Zephyr).

// Opens the interface for `sock`, whose context (sock->_can) is set, and
// installs its filters. Fails on an interface that is not CAN FD.
z_result_t _z_can_dev_open(_z_sys_net_socket_t *sock, const char *iface, uint32_t bitrate, uint32_t dbitrate);
void _z_can_dev_close(_z_sys_net_socket_t *sock);
// Sends one frame, waiting until `deadline` for room in the transmit queue.
z_result_t _z_can_dev_send(const _z_sys_net_socket_t *sock, uint32_t id, const uint8_t *data, size_t len,
                           const z_clock_t *deadline);
// Receives one frame. `timeout_ms` < 0 waits as the socket's mode says
// (Z_CONFIG_SOCKET_TIMEOUT when blocking, not at all otherwise). Returns
// _Z_NO_DATA_PROCESSED when there is none.
z_result_t _z_can_dev_recv(const _z_sys_net_socket_t *sock, uint32_t *id, uint8_t *data, size_t *len,
                           int32_t timeout_ms);
// The default unique ID of this device.
void _z_can_dev_default_uid(uint8_t uid[_Z_CAN_UID_SIZE]);
#if defined(ZENOH_ZEPHYR)
// Whether a datagram or frame is waiting, for platforms whose CAN sockets have
// no file descriptor to wait on.
bool _z_can_dev_readable(const _z_sys_net_socket_t *sock);
#endif

/*------------------ Link ------------------*/
typedef enum {
    _Z_CAN_ADDR_LISTEN = 0,     // can/<iface>
    _Z_CAN_ADDR_NODE = 1,       // can/<iface>:<node>
    _Z_CAN_ADDR_MULTICAST = 2,  // can/<iface>:multicast
} _z_can_addr_kind_t;

// Parses a locator's address. `iface` receives the interface name.
z_result_t _z_can_parse_address(const _z_string_t *address, char iface[_Z_CAN_IFACE_MAX], uint8_t *kind, uint8_t *node);

// Opens a socket on the endpoint's interface, getting this node's ID first
// (allocation or static ID check) if no link of the process has it yet.
// For _Z_CAN_MODE_UNICAST, `peer` is the remote node.
z_result_t _z_can_open(_z_sys_net_socket_t *sock, const _z_endpoint_t *ep, _z_can_mode_t mode, uint8_t peer);
void _z_can_close(_z_sys_net_socket_t *sock);
void _z_can_set_blocking(const _z_sys_net_socket_t *sock, bool blocking);

// Sends one datagram whole. `priority` is the batch's Zenoh priority; transport
// messages that keep a session alive go out as Control whatever it is.
size_t _z_can_write(const _z_sys_net_socket_t *sock, uint8_t priority, const uint8_t *ptr, size_t len);
// Reads one datagram. On a multicast socket, `addr` (if not NULL) receives the
// sender's node ID (1 byte). Returns SIZE_MAX if none is complete yet.
size_t _z_can_read(const _z_sys_net_socket_t *sock, uint8_t *ptr, size_t len, _z_slice_t *addr);

// Listener: returns _Z_RES_OK and a socket for a new session, when a node with
// none sent its first datagram; _Z_NO_DATA_PROCESSED when none did; an error
// when the listener is closed.
z_result_t _z_can_accept(const _z_sys_net_socket_t *listener, _z_sys_net_socket_t *out);

#endif /* Z_FEATURE_LINK_CAN == 1 */

#ifdef __cplusplus
}
#endif

#endif /* ZENOH_PICO_LINK_TRANSPORT_CAN_H */
