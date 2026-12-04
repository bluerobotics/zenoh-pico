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

// The CAN link, unicast and multicast. Which one a link is depends on its
// locator and on whether it connects or listens:
//   connect can/<iface>:<node>    a unicast session to <node>
//   listen  can/<iface>           accepts unicast sessions (peer mode)
//   listen  can/<iface>:multicast the bus's multicast transport

#include "zenoh-pico/link/config/can.h"

#include <string.h>

#include "zenoh-pico/config.h"
#include "zenoh-pico/link/link.h"
#include "zenoh-pico/link/manager.h"
#include "zenoh-pico/link/transport/can.h"
#include "zenoh-pico/utils/logging.h"

#if Z_FEATURE_LINK_CAN == 1

z_result_t _z_endpoint_can_valid(_z_endpoint_t *ep) {
    _z_string_t can_str = _z_string_alias_str(CAN_SCHEMA);
    if (!_z_string_equals(&ep->_locator._protocol, &can_str)) {
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
    }
    char iface[_Z_CAN_IFACE_MAX];
    uint8_t kind = 0;
    uint8_t node = 0;
    return _z_can_parse_address(&ep->_locator._address, iface, &kind, &node);
}

static z_result_t _z_f_link_open_can(_z_link_t *self) {
    char iface[_Z_CAN_IFACE_MAX];
    uint8_t kind = 0;
    uint8_t node = 0;
    _Z_RETURN_IF_ERR(_z_can_parse_address(&self->_endpoint._locator._address, iface, &kind, &node));
    return _z_can_open(&self->_socket._can._sock, &self->_endpoint, _Z_CAN_MODE_UNICAST, node);
}

static z_result_t _z_f_link_listen_can(_z_link_t *self) {
    _z_can_mode_t mode =
        (self->_cap._transport == Z_LINK_CAP_TRANSPORT_MULTICAST) ? _Z_CAN_MODE_MULTICAST : _Z_CAN_MODE_LISTEN;
    return _z_can_open(&self->_socket._can._sock, &self->_endpoint, mode, 0);
}

static void _z_f_link_close_can(_z_link_t *self) { _z_can_close(&self->_socket._can._sock); }

static void _z_f_link_free_can(_z_link_t *self) { _ZP_UNUSED(self); }

static size_t _z_f_link_write_can(const _z_link_t *self, const uint8_t *ptr, size_t len, _z_sys_net_socket_t *socket) {
    const _z_sys_net_socket_t *sock = (socket != NULL) ? socket : &self->_socket._can._sock;
    return _z_can_write(sock, self->_socket._can._tx_priority, ptr, len);
}

static size_t _z_f_link_write_all_can(const _z_link_t *self, const uint8_t *ptr, size_t len) {
    return _z_can_write(&self->_socket._can._sock, self->_socket._can._tx_priority, ptr, len);
}

static size_t _z_f_link_read_can(const _z_link_t *self, uint8_t *ptr, size_t len, _z_slice_t *addr) {
    return _z_can_read(&self->_socket._can._sock, ptr, len, addr);
}

static size_t _z_f_link_read_exact_can(const _z_link_t *self, uint8_t *ptr, size_t len, _z_slice_t *addr,
                                       _z_sys_net_socket_t *socket) {
    // A datagram link: a read returns one whole datagram.
    const _z_sys_net_socket_t *sock = (socket != NULL) ? socket : &self->_socket._can._sock;
    return _z_can_read(sock, ptr, len, addr);
}

static size_t _z_f_link_read_socket_can(const _z_sys_net_socket_t socket, uint8_t *ptr, size_t len) {
    return _z_can_read(&socket, ptr, len, NULL);
}

z_result_t _z_new_link_can(_z_link_t *zl, _z_endpoint_t endpoint, bool listen) {
    char iface[_Z_CAN_IFACE_MAX];
    uint8_t kind = 0;
    uint8_t node = 0;
    _Z_RETURN_IF_ERR(_z_can_parse_address(&endpoint._locator._address, iface, &kind, &node));
    if (listen && (kind == _Z_CAN_ADDR_NODE)) {
        _Z_ERROR("CAN: listen on can/%s or can/%s:multicast, not on a remote node", iface, iface);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
    }
    if (!listen && (kind != _Z_CAN_ADDR_NODE)) {
        _Z_ERROR("CAN: connect to can/%s:<node>; listen on can/%s or can/%s:multicast", iface, iface, iface);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
    }

    zl->_type = _Z_LINK_TYPE_CAN;
    zl->_cap._transport =
        (kind == _Z_CAN_ADDR_MULTICAST) ? Z_LINK_CAP_TRANSPORT_MULTICAST : Z_LINK_CAP_TRANSPORT_UNICAST;
    zl->_cap._flow = Z_LINK_CAP_FLOW_DATAGRAM;
    zl->_cap._is_reliable = false;
    zl->_mtu = _Z_CAN_MTU;
    zl->_endpoint = endpoint;
    memset(&zl->_socket._can, 0, sizeof(zl->_socket._can));
    zl->_socket._can._tx_priority = _Z_CAN_PRIO_DATA;

    zl->_open_f = _z_f_link_open_can;
    zl->_listen_f = _z_f_link_listen_can;
    zl->_close_f = _z_f_link_close_can;
    zl->_free_f = _z_f_link_free_can;
    zl->_write_f = _z_f_link_write_can;
    zl->_write_all_f = _z_f_link_write_all_can;
    zl->_read_f = _z_f_link_read_can;
    zl->_read_exact_f = _z_f_link_read_exact_can;
    zl->_read_socket_f = _z_f_link_read_socket_can;
    return _Z_RES_OK;
}

z_result_t _z_new_peer_can(_z_endpoint_t *endpoint, _z_sys_net_socket_t *socket) {
    char iface[_Z_CAN_IFACE_MAX];
    uint8_t kind = 0;
    uint8_t node = 0;
    _Z_RETURN_IF_ERR(_z_can_parse_address(&endpoint->_locator._address, iface, &kind, &node));
    if (kind != _Z_CAN_ADDR_NODE) {
        _Z_ERROR("CAN: connect to can/%s:<node>", iface);
        _Z_ERROR_RETURN(_Z_ERR_CONFIG_LOCATOR_INVALID);
    }
    return _z_can_open(socket, endpoint, _Z_CAN_MODE_UNICAST, node);
}

#endif /* Z_FEATURE_LINK_CAN == 1 */
