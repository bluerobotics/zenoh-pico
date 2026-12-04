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

// CAN link platform layer for Linux SocketCAN.

#include "zenoh-pico/link/transport/can.h"

#include "zenoh-pico/config.h"

#if Z_FEATURE_LINK_CAN == 1 && defined(ZENOH_LINUX)

#include <errno.h>
#include <fcntl.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <net/if.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "zenoh-pico/system/common/platform.h"
#include "zenoh-pico/utils/logging.h"

// A virtual bus has no bit rate, so the kernel can deliver frames faster than
// a reader takes them, and drop the excess silently. A large receive buffer
// absorbs bursts (the kernel caps it at net.core.rmem_max).
#ifndef Z_CAN_SOCKETCAN_RCVBUF
#define Z_CAN_SOCKETCAN_RCVBUF (1 << 20)
#endif

z_result_t _z_can_dev_open(_z_sys_net_socket_t *sock, const char *iface, uint32_t bitrate, uint32_t dbitrate) {
    // Linux configures bit rates out of band (`ip link set can0 type can ...`).
    _ZP_UNUSED(bitrate);
    _ZP_UNUSED(dbitrate);
    const _z_can_ctx_t *ctx = (const _z_can_ctx_t *)sock->_can;
    sock->_fd = -1;

    int fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
    if (fd < 0) {
        _Z_ERROR("CAN: socket(PF_CAN) failed: %s", strerror(errno));
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    (void)strncpy(ifr.ifr_name, iface, sizeof(ifr.ifr_name) - 1u);
    if (ioctl(fd, SIOCGIFINDEX, &ifr) < 0) {
        _Z_ERROR("CAN: no interface '%s': %s", iface, strerror(errno));
        close(fd);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }
    int ifindex = ifr.ifr_ifindex;

    // Enabling CAN FD frames succeeds on a classic interface too, so the
    // interface MTU is the reliable check.
    if ((ioctl(fd, SIOCGIFMTU, &ifr) < 0) || (ifr.ifr_mtu != (int)CANFD_MTU)) {
        _Z_ERROR("CAN: '%s' is not a CAN FD interface (MTU %d, expected %d)", iface, ifr.ifr_mtu, (int)CANFD_MTU);
        close(fd);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }
    int enable = 1;
    if (setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &enable, sizeof(enable)) < 0) {
        _Z_ERROR("CAN: CAN_RAW_FD_FRAMES failed: %s", strerror(errno));
        close(fd);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }

    struct can_filter filters[2];
    size_t nfilters = 0;
    for (uint8_t i = 0; (i < ctx->_nfilters) && (i < 2u); i++) {
        // Our identifiers already use SocketCAN's CAN_EFF_FLAG for the format.
        // Masking CAN_RTR_FLAG excludes remote frames.
        filters[nfilters].can_id = ctx->_filters[i]._id;
        filters[nfilters].can_mask = ctx->_filters[i]._mask | CAN_RTR_FLAG;
        nfilters++;
    }
    if (setsockopt(fd, SOL_CAN_RAW, CAN_RAW_FILTER, filters, (socklen_t)(nfilters * sizeof(filters[0]))) < 0) {
        _Z_ERROR("CAN: CAN_RAW_FILTER failed: %s", strerror(errno));
        close(fd);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }

    int rcvbuf = Z_CAN_SOCKETCAN_RCVBUF;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct sockaddr_can addr;
    memset(&addr, 0, sizeof(addr));
    addr.can_family = AF_CAN;
    addr.can_ifindex = ifindex;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        _Z_ERROR("CAN: bind to '%s' failed: %s", iface, strerror(errno));
        close(fd);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }
    sock->_fd = fd;
    return _Z_RES_OK;
}

void _z_can_dev_close(_z_sys_net_socket_t *sock) {
    if (sock->_fd >= 0) {
        close(sock->_fd);
        sock->_fd = -1;
    }
}

z_result_t _z_can_dev_send(const _z_sys_net_socket_t *sock, uint32_t id, const uint8_t *data, size_t len,
                           const z_clock_t *deadline) {
    struct canfd_frame frame;
    memset(&frame, 0, sizeof(frame));
    frame.can_id = id;  // CAN_EFF_FLAG is already set on a 29-bit identifier
    frame.len = (uint8_t)len;
    frame.flags = CANFD_BRS;
    memcpy(frame.data, data, len);

    for (;;) {
        ssize_t wb = send(sock->_fd, &frame, CANFD_MTU, MSG_DONTWAIT);
        if (wb == (ssize_t)CANFD_MTU) {
            return _Z_RES_OK;
        }
        if ((wb >= 0) || ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != ENOBUFS) && (errno != EINTR))) {
            _Z_ERROR("CAN: send failed: %s", (wb < 0) ? strerror(errno) : "short write");
            _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_TX_FAILED);
        }
        // The transmit queue is full: wait for room. ENOBUFS (a full device
        // queue) is not reported by poll(), so poll for at most 1 ms.
        z_clock_t now = z_clock_now();
        unsigned long left = zp_clock_elapsed_ms_since((z_clock_t *)deadline, &now);
        if (left == 0u) {
            _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_TX_FAILED);
        }
        struct pollfd pfd = {.fd = sock->_fd, .events = POLLOUT, .revents = 0};
        (void)poll(&pfd, 1, 1);
    }
}

z_result_t _z_can_dev_recv(const _z_sys_net_socket_t *sock, uint32_t *id, uint8_t *data, size_t *len,
                           int32_t timeout_ms) {
    const _z_can_ctx_t *ctx = (const _z_can_ctx_t *)sock->_can;
    if (sock->_fd < 0) {
        _Z_ERROR_RETURN(_Z_ERR_INVALID);
    }
    if (timeout_ms < 0) {
        timeout_ms = ((ctx != NULL) && ctx->_blocking) ? (int32_t)Z_CONFIG_SOCKET_TIMEOUT : 0;
    }
    z_clock_t start = z_clock_now();
    for (;;) {
        struct canfd_frame frame;
        ssize_t rb = recv(sock->_fd, &frame, sizeof(frame), MSG_DONTWAIT);
        if (rb < 0) {
            if ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR)) {
                _Z_DEBUG("CAN: recv failed: %s", strerror(errno));
                _Z_ERROR_RETURN(_Z_ERR_INVALID);
            }
            unsigned long elapsed = z_clock_elapsed_ms(&start);
            if (elapsed >= (unsigned long)timeout_ms) {
                return _Z_NO_DATA_PROCESSED;
            }
            struct pollfd pfd = {.fd = sock->_fd, .events = POLLIN, .revents = 0};
            int pr = poll(&pfd, 1, (int)((unsigned long)timeout_ms - elapsed));
            if ((pr < 0) && (errno != EINTR)) {
                _Z_ERROR_RETURN(_Z_ERR_INVALID);
            }
            if ((pr > 0) && ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)) {
                _Z_ERROR_RETURN(_Z_ERR_INVALID);
            }
            continue;
        }
        // Classic CAN frames (CAN_MTU) and error frames are not ours.
        if ((rb != (ssize_t)CANFD_MTU) || ((frame.can_id & CAN_ERR_FLAG) != 0u) || (frame.len > *len)) {
            continue;
        }
        *id = frame.can_id & (CAN_EFF_FLAG | (((frame.can_id & CAN_EFF_FLAG) != 0u) ? CAN_EFF_MASK : CAN_SFF_MASK));
        *len = frame.len;
        memcpy(data, frame.data, frame.len);
        return _Z_RES_OK;
    }
}

void _z_can_dev_default_uid(uint8_t uid[_Z_CAN_UID_SIZE]) {
    // A host has no hardware unique ID per process, and several processes may
    // share an interface, so each process draws a random one. A restarted
    // process gets a new node ID anyway, so its unique ID need not be stable.
    z_random_fill(uid, _Z_CAN_UID_SIZE);
}

#endif /* Z_FEATURE_LINK_CAN == 1 && defined(ZENOH_LINUX) */
