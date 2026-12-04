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

// CAN link platform layer for Zephyr's CAN driver API.
//
// The interface name is a device name for device_get_binding(), or "canbus"
// for the devicetree's chosen zephyr,canbus controller.
//
// Each socket has a message queue of its own and installs its filters in the
// controller, so several sockets (a session per accepted peer, the multicast
// transport) share one controller. The controller is started by the first
// socket and stopped with the last.
//
// Transmit order: Zephyr's M_CAN based drivers (including STM32 FDCAN) run the
// transmit buffers in queue mode (TXBC.TFQM), which sends by identifier and
// can reorder the frames of a datagram, which all share one. So by default
// each frame is sent synchronously (can_send() without a callback returns once
// it is on the bus), one frame in flight per socket. Define
// Z_CAN_ZEPHYR_TX_FIFO=1 for a controller that transmits in FIFO order, to
// queue frames without waiting.

#include "zenoh-pico/config.h"
#include "zenoh-pico/link/transport/can.h"

#if Z_FEATURE_LINK_CAN == 1 && defined(ZENOH_ZEPHYR)

#include <stddef.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/can.h>
#include <zephyr/kernel.h>
#if defined(CONFIG_HWINFO)
#include <zephyr/drivers/hwinfo.h>
#endif

#include "zenoh-pico/system/common/platform.h"
#include "zenoh-pico/utils/logging.h"

#if !defined(CONFIG_CAN_FD_MODE)
#error "The zenoh-pico CAN link needs CONFIG_CAN_FD_MODE"
#endif

// Frames a socket can hold before the reader takes them. A 2048-byte datagram
// takes 33 frames.
#ifndef Z_CAN_ZEPHYR_RX_QUEUE
#define Z_CAN_ZEPHYR_RX_QUEUE 40
#endif

#ifndef Z_CAN_ZEPHYR_TX_FIFO
#define Z_CAN_ZEPHYR_TX_FIFO 0
#endif

// Up to two filters per socket filter: one per format when it matches both.
#define _Z_CAN_ZEPHYR_MAX_FILTERS 4

typedef struct {
    const struct device *_dev;
    struct k_msgq _msgq;
    int _filter_ids[_Z_CAN_ZEPHYR_MAX_FILTERS];
    uint8_t _nfilter_ids;
    char _buf[Z_CAN_ZEPHYR_RX_QUEUE * sizeof(struct can_frame)] __aligned(4);
} _z_can_zephyr_t;

/*------------------ Controllers ------------------*/
#ifndef Z_CAN_ZEPHYR_MAX_DEVICES
#define Z_CAN_ZEPHYR_MAX_DEVICES 2
#endif

static const struct device *_z_can_devs[Z_CAN_ZEPHYR_MAX_DEVICES];
static uint8_t _z_can_dev_refs[Z_CAN_ZEPHYR_MAX_DEVICES];
static K_MUTEX_DEFINE(_z_can_devs_mutex);

static const struct device *_z_can_lookup(const char *iface) {
#if DT_HAS_CHOSEN(zephyr_canbus)
    if (strcmp(iface, "canbus") == 0) {
        return DEVICE_DT_GET(DT_CHOSEN(zephyr_canbus));
    }
#endif
    return device_get_binding(iface);
}

// Starts the controller in CAN FD mode on first use.
static z_result_t _z_can_acquire(const struct device *dev, uint32_t bitrate, uint32_t dbitrate) {
    z_result_t ret = _Z_RES_OK;
    k_mutex_lock(&_z_can_devs_mutex, K_FOREVER);
    int slot = -1;
    for (int i = 0; i < Z_CAN_ZEPHYR_MAX_DEVICES; i++) {
        if (_z_can_devs[i] == dev) {
            _z_can_dev_refs[i]++;
            k_mutex_unlock(&_z_can_devs_mutex);
            return _Z_RES_OK;
        }
        if ((slot < 0) && (_z_can_devs[i] == NULL)) {
            slot = i;
        }
    }
    if (slot < 0) {
        _Z_ERROR("CAN: more than Z_CAN_ZEPHYR_MAX_DEVICES controllers");
        ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
    } else {
        can_mode_t caps = 0;
        (void)can_stop(dev);
        if ((can_get_capabilities(dev, &caps) != 0) || ((caps & CAN_MODE_FD) == 0u) ||
            (can_set_mode(dev, CAN_MODE_FD) != 0)) {
            _Z_ERROR("CAN: %s does not support CAN FD", dev->name);
            ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
        }
        if ((ret == _Z_RES_OK) && (bitrate != 0u) && (can_set_bitrate(dev, bitrate) != 0)) {
            _Z_ERROR("CAN: cannot set bitrate %u on %s", (unsigned)bitrate, dev->name);
            ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
        }
        if ((ret == _Z_RES_OK) && (dbitrate != 0u) && (can_set_bitrate_data(dev, dbitrate) != 0)) {
            _Z_ERROR("CAN: cannot set dbitrate %u on %s", (unsigned)dbitrate, dev->name);
            ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
        }
        if ((ret == _Z_RES_OK) && (can_start(dev) != 0)) {
            _Z_ERROR("CAN: cannot start %s", dev->name);
            ret = _Z_ERR_TRANSPORT_OPEN_FAILED;
        }
        if (ret == _Z_RES_OK) {
            _z_can_devs[slot] = dev;
            _z_can_dev_refs[slot] = 1;
        }
    }
    k_mutex_unlock(&_z_can_devs_mutex);
    return ret;
}

static void _z_can_release(const struct device *dev) {
    k_mutex_lock(&_z_can_devs_mutex, K_FOREVER);
    for (int i = 0; i < Z_CAN_ZEPHYR_MAX_DEVICES; i++) {
        if (_z_can_devs[i] == dev) {
            if (--_z_can_dev_refs[i] == 0u) {
                (void)can_stop(dev);
                _z_can_devs[i] = NULL;
            }
            break;
        }
    }
    k_mutex_unlock(&_z_can_devs_mutex);
}

/*------------------ Sockets ------------------*/
static z_result_t _z_can_add_hw_filter(_z_can_zephyr_t *p, uint32_t id, uint32_t mask, bool ext) {
    if (p->_nfilter_ids >= _Z_CAN_ZEPHYR_MAX_FILTERS) {
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }
    uint32_t idmask = ext ? CAN_EXT_ID_MASK : CAN_STD_ID_MASK;
    struct can_filter filter = {
        .id = id & idmask,
        .mask = mask & idmask,
        .flags = ext ? CAN_FILTER_IDE : 0u,
    };
    int fid = can_add_rx_filter_msgq(p->_dev, &p->_msgq, &filter);
    if (fid < 0) {
        _Z_ERROR("CAN: cannot add a filter on %s (%d)", p->_dev->name, fid);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }
    p->_filter_ids[p->_nfilter_ids++] = fid;
    return _Z_RES_OK;
}

static void _z_can_remove_hw_filters(_z_can_zephyr_t *p) {
    for (uint8_t i = 0; i < p->_nfilter_ids; i++) {
        can_remove_rx_filter(p->_dev, p->_filter_ids[i]);
    }
    p->_nfilter_ids = 0;
}

z_result_t _z_can_dev_open(_z_sys_net_socket_t *sock, const char *iface, uint32_t bitrate, uint32_t dbitrate) {
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock->_can;
    const struct device *dev = _z_can_lookup(iface);
    if ((dev == NULL) || !device_is_ready(dev)) {
        _Z_ERROR("CAN: no ready device '%s'", iface);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_OPEN_FAILED);
    }
    _z_can_zephyr_t *p = (_z_can_zephyr_t *)z_malloc(sizeof(_z_can_zephyr_t));
    if (p == NULL) {
        _Z_ERROR_RETURN(_Z_ERR_SYSTEM_OUT_OF_MEMORY);
    }
    memset(p, 0, offsetof(_z_can_zephyr_t, _buf));
    p->_dev = dev;
    k_msgq_init(&p->_msgq, p->_buf, sizeof(struct can_frame), Z_CAN_ZEPHYR_RX_QUEUE);

    z_result_t ret = _z_can_acquire(dev, bitrate, dbitrate);
    if (ret != _Z_RES_OK) {
        z_free(p);
        return ret;
    }
    for (uint8_t i = 0; (ret == _Z_RES_OK) && (i < ctx->_nfilters); i++) {
        uint32_t id = ctx->_filters[i]._id;
        uint32_t mask = ctx->_filters[i]._mask;
        if ((mask & _Z_CAN_ID_EXT) != 0u) {
            ret = _z_can_add_hw_filter(p, id, mask, (id & _Z_CAN_ID_EXT) != 0u);
        } else {
            ret = _z_can_add_hw_filter(p, id, mask, false);
            if (ret == _Z_RES_OK) {
                ret = _z_can_add_hw_filter(p, id, mask, true);
            }
        }
    }
    if (ret != _Z_RES_OK) {
        _z_can_remove_hw_filters(p);
        _z_can_release(dev);
        z_free(p);
        return ret;
    }
    ctx->_plat = p;
    return _Z_RES_OK;
}

void _z_can_dev_close(_z_sys_net_socket_t *sock) {
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock->_can;
    if ((ctx == NULL) || (ctx->_plat == NULL)) {
        return;
    }
    _z_can_zephyr_t *p = (_z_can_zephyr_t *)ctx->_plat;
    _z_can_remove_hw_filters(p);
    _z_can_release(p->_dev);
    k_msgq_purge(&p->_msgq);
    z_free(p);
    ctx->_plat = NULL;
}

#if Z_CAN_ZEPHYR_TX_FIFO == 1
static void _z_can_tx_done(const struct device *dev, int error, void *user_data) {
    _ZP_UNUSED(dev);
    _ZP_UNUSED(error);
    _ZP_UNUSED(user_data);
}
#endif

z_result_t _z_can_dev_send(const _z_sys_net_socket_t *sock, uint32_t id, const uint8_t *data, size_t len,
                           const z_clock_t *deadline) {
    const _z_can_ctx_t *ctx = (const _z_can_ctx_t *)sock->_can;
    if ((ctx == NULL) || (ctx->_plat == NULL)) {
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_TX_FAILED);
    }
    const _z_can_zephyr_t *p = (const _z_can_zephyr_t *)ctx->_plat;
    struct can_frame frame;
    memset(&frame, 0, sizeof(frame));
    bool ext = (id & _Z_CAN_ID_EXT) != 0u;
    frame.id = id & (ext ? CAN_EXT_ID_MASK : CAN_STD_ID_MASK);
    frame.flags = CAN_FRAME_FDF | CAN_FRAME_BRS | (ext ? CAN_FRAME_IDE : 0u);
    frame.dlc = can_bytes_to_dlc((uint8_t)len);
    memcpy(frame.data, data, len);

    z_clock_t now = z_clock_now();
    unsigned long left = zp_clock_elapsed_ms_since((z_clock_t *)deadline, &now);
#if Z_CAN_ZEPHYR_TX_FIFO == 1
    int err = can_send(p->_dev, &frame, K_MSEC(left), _z_can_tx_done, NULL);
#else
    // Without a callback, can_send() returns once the frame is sent.
    int err = can_send(p->_dev, &frame, K_MSEC(left), NULL, NULL);
#endif
    if (err != 0) {
        _Z_DEBUG("CAN: send failed (%d)", err);
        _Z_ERROR_RETURN(_Z_ERR_TRANSPORT_TX_FAILED);
    }
    return _Z_RES_OK;
}

z_result_t _z_can_dev_recv(const _z_sys_net_socket_t *sock, uint32_t *id, uint8_t *data, size_t *len,
                           int32_t timeout_ms) {
    _z_can_ctx_t *ctx = (_z_can_ctx_t *)sock->_can;
    if ((ctx == NULL) || (ctx->_plat == NULL)) {
        _Z_ERROR_RETURN(_Z_ERR_INVALID);
    }
    _z_can_zephyr_t *p = (_z_can_zephyr_t *)ctx->_plat;
    if (timeout_ms < 0) {
        timeout_ms = ctx->_blocking ? (int32_t)Z_CONFIG_SOCKET_TIMEOUT : 0;
    }
    z_clock_t start = z_clock_now();
    for (;;) {
        unsigned long elapsed = z_clock_elapsed_ms(&start);
        k_timeout_t wait =
            (elapsed >= (unsigned long)timeout_ms) ? K_NO_WAIT : K_MSEC((unsigned long)timeout_ms - elapsed);
        struct can_frame frame;
        if (k_msgq_get(&p->_msgq, &frame, wait) != 0) {
            return _Z_NO_DATA_PROCESSED;
        }
        size_t n = can_dlc_to_bytes(frame.dlc);
        if (((frame.flags & CAN_FRAME_FDF) == 0u) || ((frame.flags & CAN_FRAME_RTR) != 0u) || (n > *len)) {
            continue;  // Classic CAN or remote frame: not ours
        }
        *id = frame.id | (((frame.flags & CAN_FRAME_IDE) != 0u) ? _Z_CAN_ID_EXT : 0u);
        *len = n;
        memcpy(data, frame.data, n);
        return _Z_RES_OK;
    }
}

bool _z_can_dev_readable(const _z_sys_net_socket_t *sock) {
    const _z_can_ctx_t *ctx = (const _z_can_ctx_t *)sock->_can;
    if ((ctx == NULL) || (ctx->_plat == NULL)) {
        return false;
    }
    if (ctx->_pending != NULL) {
        return true;
    }
    return k_msgq_num_used_get(&((_z_can_zephyr_t *)ctx->_plat)->_msgq) > 0u;
}

void _z_can_dev_default_uid(uint8_t uid[_Z_CAN_UID_SIZE]) {
    memset(uid, 0, _Z_CAN_UID_SIZE);
#if defined(CONFIG_HWINFO)
    ssize_t n = hwinfo_get_device_id(uid, _Z_CAN_UID_SIZE);
    if (n > 0) {
        return;
    }
#endif
    // No hardware unique ID: a random one. A restarted device gets a new node
    // ID anyway, so it need not be stable.
    z_random_fill(uid, _Z_CAN_UID_SIZE);
}

#endif /* Z_FEATURE_LINK_CAN == 1 && defined(ZENOH_ZEPHYR) */
