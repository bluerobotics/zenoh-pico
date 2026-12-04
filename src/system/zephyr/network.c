//
// Copyright (c) 2022 ZettaScale Technology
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

#include "zenoh-pico/config.h"

#if defined(ZENOH_ZEPHYR)

#include <stdbool.h>
#include <stddef.h>

#include "zenoh-pico/system/common/platform.h"

#if defined(ZP_PLATFORM_SOCKET_LINKS_ENABLED)
#include <fcntl.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/sys/select.h>
#endif

#include "zenoh-pico/collections/string.h"
#include "zenoh-pico/config.h"
#include "zenoh-pico/link/transport/socket.h"
#if Z_FEATURE_LINK_CAN == 1
#include "zenoh-pico/link/transport/can.h"
#endif
#include "zenoh-pico/system/platform.h"
#include "zenoh-pico/utils/logging.h"
#include "zenoh-pico/utils/pointers.h"

z_result_t _z_socket_set_blocking(const _z_sys_net_socket_t *sock, bool blocking) {
#if Z_FEATURE_LINK_CAN == 1
    if (sock->_can != NULL) {
        _z_can_set_blocking(sock, blocking);
        return _Z_RES_OK;
    }
#endif
#if defined(ZP_PLATFORM_SOCKET_LINKS_ENABLED)
    int flags = fcntl(sock->_fd, F_GETFL, 0);
    if (flags == -1) {
        _Z_ERROR_RETURN(_Z_ERR_GENERIC);
    }
    if (fcntl(sock->_fd, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)) == -1) {
        _Z_ERROR_RETURN(_Z_ERR_GENERIC);
    }
    return _Z_RES_OK;
#else
    _ZP_UNUSED(blocking);
    _Z_ERROR_RETURN(_Z_ERR_GENERIC);
#endif
}

void _z_socket_close(_z_sys_net_socket_t *sock) {
#if Z_FEATURE_LINK_CAN == 1
    if (sock->_can != NULL) {
        _z_can_close(sock);
        return;
    }
#endif
#if defined(ZP_PLATFORM_SOCKET_LINKS_ENABLED)
    if (sock->_fd >= 0) {
        close(sock->_fd);
        sock->_fd = -1;
    }
#endif
}

#if Z_FEATURE_LINK_CAN == 1
// CAN sockets have no file descriptor: poll their receive queues.
static z_result_t _z_socket_wait_readable_can(_z_socket_wait_iter_t *iter, uint32_t timeout_ms) {
    z_clock_t start = z_clock_now();
    for (;;) {
        bool has_data = false;
        _z_socket_wait_iter_reset(iter);
        while (_z_socket_wait_iter_next(iter)) {
            bool ready = _z_can_dev_readable(_z_socket_wait_iter_get_socket(iter));
            _z_socket_wait_iter_set_ready(iter, ready);
            has_data |= ready;
        }
        if (has_data) {
            return _Z_RES_OK;
        }
        if (z_clock_elapsed_ms(&start) >= timeout_ms) {
            return _Z_NO_DATA_PROCESSED;
        }
        z_sleep_ms(1);
    }
}
#endif

z_result_t _z_socket_wait_readable(_z_socket_wait_iter_t *iter, uint32_t timeout_ms) {
#if Z_FEATURE_LINK_CAN == 1
    _z_socket_wait_iter_reset(iter);
    if (_z_socket_wait_iter_next(iter) && (_z_socket_wait_iter_get_socket(iter)->_can != NULL)) {
        // A session's sockets are all of its link's type.
        return _z_socket_wait_readable_can(iter, timeout_ms);
    }
#endif
#if !defined(ZP_PLATFORM_SOCKET_LINKS_ENABLED)
    _ZP_UNUSED(iter);
    _ZP_UNUSED(timeout_ms);
    return _Z_NO_DATA_PROCESSED;
#else
    fd_set read_fds;
    int max_fd = 0;
    bool has_sockets = false;

    FD_ZERO(&read_fds);

    _z_socket_wait_iter_reset(iter);
    while (_z_socket_wait_iter_next(iter)) {
        const _z_sys_net_socket_t *sock = _z_socket_wait_iter_get_socket(iter);
        _z_socket_wait_iter_set_ready(iter, false);
        FD_SET(sock->_fd, &read_fds);
        if (sock->_fd > max_fd) {
            max_fd = sock->_fd;
        }
        has_sockets = true;
    }

    if (!has_sockets) {
        return _Z_RES_OK;
    }

    struct timeval timeout = {
        .tv_sec = (time_t)(timeout_ms / 1000U),
        .tv_usec = (suseconds_t)((timeout_ms % 1000U) * 1000U),
    };
    int result = select(max_fd + 1, &read_fds, NULL, NULL, &timeout);
    if (result < 0) {
        _Z_ERROR_RETURN(_Z_ERR_GENERIC);
    } else if (result == 0) {
        return _Z_NO_DATA_PROCESSED;
    }

    bool has_data = false;
    _z_socket_wait_iter_reset(iter);
    while (_z_socket_wait_iter_next(iter)) {
        const _z_sys_net_socket_t *sock = _z_socket_wait_iter_get_socket(iter);
        bool is_ready = FD_ISSET(sock->_fd, &read_fds);
        _z_socket_wait_iter_set_ready(iter, is_ready);
        has_data |= is_ready;
    }

    return has_data ? _Z_RES_OK : _Z_NO_DATA_PROCESSED;
#endif
}

#if Z_FEATURE_LINK_BLUETOOTH == 1
#error "Bluetooth not supported yet on Zephyr port of Zenoh-Pico"
#endif

#if Z_FEATURE_RAWETH_TRANSPORT == 1
#error "Raw ethernet transport not supported yet on Zephyr port of Zenoh-Pico"
#endif

#endif /* defined(ZENOH_ZEPHYR) */
