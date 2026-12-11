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

// Unit tests of the CAN link codec against the test vectors of the Zenoh CAN
// link specification ("Appendix: Test Vectors"), byte for byte, and of the
// receiver rules.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zenoh-pico/link/transport/can_codec.h"

#if Z_FEATURE_LINK_CAN == 1

#undef NDEBUG
#include <assert.h>

static int failures = 0;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                              \
        }                                                                            \
    } while (0)

static void seq(uint8_t *buf, size_t n) {
    for (size_t i = 0; i < n; i++) {
        buf[i] = (uint8_t)i;
    }
}

/*------------------ CRCs ------------------*/
static void test_crc(void) {
    uint8_t buf[130];
    CHECK(_z_can_crc16((const uint8_t *)"123456789", 9) == 0x29B1);
    seq(buf, sizeof(buf));
    CHECK(_z_can_crc16(buf, 63) == 0xFC14);
    CHECK(_z_can_crc16(buf, 130) == 0x10EB);
    CHECK(_z_can_crc32(buf, 16) == 0xCECEE288u);
}

/*------------------ Identifiers ------------------*/
static void test_identifiers(void) {
    uint8_t uid[16];
    seq(uid, sizeof(uid));

    CHECK(_z_can_id_multicast(5, 10) == 0x50A);
    CHECK(_z_can_id_compact(5, false, 3) == 0x583);
    CHECK(_z_can_id_compact(5, true, 3) == 0x5C3);
    CHECK(_z_can_id_unicast(0, false, 65, 127) == (_Z_CAN_ID_EXT | 0x000020FFu));
    CHECK(_z_can_id_unicast(5, true, 127, 65) == (_Z_CAN_ID_EXT | 0x14403FC1u));
    CHECK(_z_can_id_beacon() == (_Z_CAN_ID_EXT | 0x1D403F80u));
    CHECK(_z_can_id_alloc_request(uid) == (_Z_CAN_ID_EXT | 0x1C8EE288u));
    CHECK(_z_can_id_alloc_response(64) == (_Z_CAN_ID_EXT | 0x1CC02000u));

    _z_can_id_fields_t f;
    CHECK(_z_can_id_parse(0x50A, &f));
    CHECK(f._type == _Z_CAN_FRAME_MULTICAST && f._priority == 5 && f._src == 10);
    CHECK(_z_can_id_parse(0x583, &f));
    CHECK(f._type == _Z_CAN_FRAME_COMPACT && !f._dir && f._src == 3 && f._dst == 127);
    CHECK(_z_can_id_parse(0x5C3, &f));
    CHECK(f._type == _Z_CAN_FRAME_COMPACT && f._dir && f._src == 127 && f._dst == 3);
    CHECK(_z_can_id_parse(_Z_CAN_ID_EXT | 0x14403FC1u, &f));
    CHECK(f._type == _Z_CAN_FRAME_UNICAST && f._priority == 5 && f._dir && f._src == 127 && f._dst == 65);
    CHECK(_z_can_id_parse(_Z_CAN_ID_EXT | 0x1D403F80u, &f));
    CHECK(f._type == _Z_CAN_FRAME_BEACON && f._src == 127 && f._dst == 0);
    CHECK(_z_can_id_parse(_Z_CAN_ID_EXT | 0x1C8EE288u, &f));
    CHECK(f._type == _Z_CAN_FRAME_ALLOC && !f._dir && f._discriminator == 0x0EE288u && f._src == 0);
    CHECK(_z_can_id_parse(_Z_CAN_ID_EXT | 0x1CC02000u, &f));
    CHECK(f._type == _Z_CAN_FRAME_ALLOC && f._dir && f._src == 64 && f._dst == 0);

    // Unknown Kind and reserved bits are ignored.
    CHECK(!_z_can_id_parse(_Z_CAN_ID_EXT | (3u << 23) | 0x20FFu, &f));
    CHECK(!_z_can_id_parse(_Z_CAN_ID_EXT | (1u << 14) | 0x20FFu, &f));

    CHECK(_z_can_id_with_priority(0x50A, 0) == 0x00A);
    CHECK(_z_can_id_with_priority(_Z_CAN_ID_EXT | 0x000020FFu, 5) == (_Z_CAN_ID_EXT | 0x140020FFu));
}

/*------------------ Frames ------------------*/
typedef struct {
    const char *name;
    size_t dlen;
    const uint8_t *dgram;
    size_t nframes;
    size_t flen[3];
    const uint8_t *frames[3];
} vector_t;

static const uint8_t v5[] = {0x01, 0x02, 0x03, 0x04, 0x05};
static const uint8_t v9[] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09};
static uint8_t vseq[130];

static const uint8_t f_empty[] = {0xC0, 0x00};
static const uint8_t f_5[] = {0xC0, 0x05, 0x01, 0x02, 0x03, 0x04, 0x05};
static const uint8_t f_9[] = {0xC0, 0x09, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x00};
static const uint8_t f_62[] = {0xC0, 0x3E, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A,
                               0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
                               0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24,
                               0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31,
                               0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D};
static const uint8_t f_63_0[] = {0x80, 0x3F, 0x00, 0x14, 0xFC, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14,
                                 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21,
                                 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E,
                                 0x2F, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A};
static const uint8_t f_63_1[] = {0x41, 0x3B, 0x3C, 0x3D, 0x3E};
static const uint8_t f_130_0[] = {0x80, 0x82, 0x00, 0xEB, 0x10, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                  0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14,
                                  0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21,
                                  0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E,
                                  0x2F, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A};
static const uint8_t f_130_1[] = {0x01, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46,
                                  0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53,
                                  0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F, 0x60,
                                  0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D,
                                  0x6E, 0x6F, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79};
static const uint8_t f_130_2[] = {0x42, 0x7A, 0x7B, 0x7C, 0x7D, 0x7E, 0x7F, 0x80, 0x81, 0x00, 0x00, 0x00};

static const uint8_t f_beacon[] = {0xC0, 0x03, 0x03, 0x01, 0x01};
static const uint8_t f_alloc_req[] = {0xC0, 0x13, 0x01, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                      0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t f_alloc_resp[] = {0xC0, 0x13, 0x02, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                       0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x05, 0x00, 0x00, 0x00, 0x00};

static _z_can_rx_slot_t slots[4];

// Encodes `dgram`, compares every frame, then decodes the frames back.
static void check_vector(const vector_t *v) {
    uint16_t crc = _z_can_crc16(v->dgram, v->dlen);
    CHECK(_z_can_frame_count(v->dlen) == v->nframes);
    for (size_t i = 0; i < v->nframes; i++) {
        uint8_t out[64];
        size_t n = _z_can_encode_frame(v->dgram, v->dlen, crc, i, out);
        if ((n != v->flen[i]) || (memcmp(out, v->frames[i], n) != 0)) {
            fprintf(stderr, "vector '%s' frame %zu mismatch (len %zu, expected %zu)\n", v->name, i, n, v->flen[i]);
            failures++;
        }
    }
    CHECK(_z_can_encode_frame(v->dgram, v->dlen, crc, v->nframes, (uint8_t[64]){0}) == 0);

    _z_can_rx_t rx;
    _z_can_rx_init(&rx, slots, 4, 1);
    const uint8_t *out = NULL;
    size_t out_len = 0;
    for (size_t i = 0; i < v->nframes; i++) {
        _z_can_rx_result_t r = _z_can_rx_frame(&rx, 0x50A, v->frames[i], v->flen[i], &out, &out_len);
        CHECK(r == ((i + 1 == v->nframes) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
    }
    CHECK(out_len == v->dlen);
    CHECK((v->dlen == 0) || (memcmp(out, v->dgram, v->dlen) == 0));
}

static void test_frames(void) {
    seq(vseq, sizeof(vseq));
    const vector_t vectors[] = {
        {"empty", 0, v5, 1, {sizeof(f_empty)}, {f_empty}},
        {"5-byte", 5, v5, 1, {sizeof(f_5)}, {f_5}},
        {"9-byte", 9, v9, 1, {sizeof(f_9)}, {f_9}},
        {"62-byte", 62, vseq, 1, {sizeof(f_62)}, {f_62}},
        {"63-byte", 63, vseq, 2, {sizeof(f_63_0), sizeof(f_63_1)}, {f_63_0, f_63_1}},
        {"130-byte", 130, vseq, 3, {sizeof(f_130_0), sizeof(f_130_1), sizeof(f_130_2)}, {f_130_0, f_130_1, f_130_2}},
    };
    CHECK(sizeof(f_empty) == 2 && sizeof(f_5) == 7 && sizeof(f_9) == 12 && sizeof(f_62) == 64);
    CHECK(sizeof(f_63_0) == 64 && sizeof(f_63_1) == 5);
    CHECK(sizeof(f_130_0) == 64 && sizeof(f_130_1) == 64 && sizeof(f_130_2) == 12);
    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        check_vector(&vectors[i]);
    }

    // Frame counts at the boundaries.
    CHECK(_z_can_frame_count(2048) == 33);
    CHECK(_z_can_frame_count(2049) == 0);
    CHECK(_z_can_frame_count(59 + 63) == 2);
    CHECK(_z_can_frame_count(59 + 63 + 1) == 3);
}

static void test_messages(void) {
    uint8_t uid[16];
    seq(uid, sizeof(uid));
    uint8_t payload[_Z_CAN_ALLOC_SIZE];
    uint8_t frame[64];

    size_t n = _z_can_beacon_encode(payload, _Z_CAN_BEACON_FLAG_ALLOCATOR);
    size_t fl = _z_can_encode_frame(payload, n, 0, 0, frame);
    CHECK(fl == sizeof(f_beacon) && memcmp(frame, f_beacon, fl) == 0);
    uint8_t version = 0, flags = 0;
    CHECK(_z_can_beacon_decode(payload, n, &version, &flags) && version == 1 && flags == 1);

    n = _z_can_alloc_encode(payload, _Z_CAN_MSG_ALLOC_REQUEST, uid, 0);
    fl = _z_can_encode_frame(payload, n, 0, 0, frame);
    CHECK(fl == sizeof(f_alloc_req) && memcmp(frame, f_alloc_req, fl) == 0);

    n = _z_can_alloc_encode(payload, _Z_CAN_MSG_ALLOC_RESPONSE, uid, 5);
    fl = _z_can_encode_frame(payload, n, 0, 0, frame);
    CHECK(fl == sizeof(f_alloc_resp) && memcmp(frame, f_alloc_resp, fl) == 0);

    uint8_t msg = 0, uid2[16];
    uint16_t node = 0;
    CHECK(_z_can_alloc_decode(&f_alloc_resp[2], f_alloc_resp[1], &msg, uid2, &node));
    CHECK(msg == _Z_CAN_MSG_ALLOC_RESPONSE && node == 5 && memcmp(uid, uid2, 16) == 0);
    CHECK(!_z_can_alloc_decode(&f_beacon[2], f_beacon[1], &msg, uid2, &node));
}

/*------------------ Receiver rules ------------------*/
#define BIG 200

static size_t encode_all(const uint8_t *d, size_t len, uint8_t frames[][64], size_t *lens) {
    uint16_t crc = _z_can_crc16(d, len);
    size_t n = _z_can_frame_count(len);
    for (size_t i = 0; i < n; i++) {
        lens[i] = _z_can_encode_frame(d, len, crc, i, frames[i]);
    }
    return n;
}

static void test_receiver_rules(void) {
    uint8_t d[BIG];
    for (size_t i = 0; i < BIG; i++) {
        d[i] = (uint8_t)(i * 7u + 3u);
    }
    uint8_t frames[8][64];
    size_t lens[8];
    size_t n = encode_all(d, BIG, frames, lens);
    CHECK(n == 4);

    _z_can_rx_t rx;
    const uint8_t *out;
    size_t out_len;
    const uint32_t id = _z_can_id_unicast(5, true, 127, 65);

    // A lost middle frame discards the datagram, and the next frames too.
    _z_can_rx_init(&rx, slots, 1, 65);
    CHECK(_z_can_rx_frame(&rx, id, frames[0], lens[0], &out, &out_len) == _Z_CAN_RX_PENDING);
    CHECK(_z_can_rx_frame(&rx, id, frames[2], lens[2], &out, &out_len) == _Z_CAN_RX_DROPPED);
    CHECK(_z_can_rx_frame(&rx, id, frames[3], lens[3], &out, &out_len) == _Z_CAN_RX_DROPPED);
    // The next datagram is received.
    for (size_t i = 0; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, id, frames[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
    }
    CHECK(out_len == BIG && memcmp(out, d, BIG) == 0);

    // A lost last frame leaves a datagram that the next SOT discards.
    _z_can_rx_init(&rx, slots, 1, 65);
    for (size_t i = 0; i + 1 < n; i++) {
        CHECK(_z_can_rx_frame(&rx, id, frames[i], lens[i], &out, &out_len) == _Z_CAN_RX_PENDING);
    }
    // New SOT: the incomplete datagram is discarded and a new one starts.
    for (size_t i = 0; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, id, frames[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
    }
    CHECK(out_len == BIG && memcmp(out, d, BIG) == 0);
    // A single-frame SOT also discards an incomplete datagram.
    CHECK(_z_can_rx_frame(&rx, id, frames[0], lens[0], &out, &out_len) == _Z_CAN_RX_PENDING);
    CHECK(_z_can_rx_frame(&rx, id, f_5, sizeof(f_5), &out, &out_len) == _Z_CAN_RX_DONE);
    CHECK(out_len == 5 && memcmp(out, v5, 5) == 0);
    CHECK(_z_can_rx_frame(&rx, id, frames[1], lens[1], &out, &out_len) == _Z_CAN_RX_DROPPED);

    // A frame without SOT and nothing in progress is dropped.
    _z_can_rx_init(&rx, slots, 1, 65);
    CHECK(_z_can_rx_frame(&rx, id, frames[1], lens[1], &out, &out_len) == _Z_CAN_RX_DROPPED);

    // A bad CRC discards the datagram.
    uint8_t bad[8][64];
    memcpy(bad, frames, sizeof(bad));
    bad[1][10] ^= 0x01u;
    _z_can_rx_init(&rx, slots, 1, 65);
    for (size_t i = 0; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, id, bad[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DROPPED : _Z_CAN_RX_PENDING));
    }
    // A wrong declared length is discarded (last frame shorter than declared).
    memcpy(bad, frames, sizeof(bad));
    bad[0][1] = (uint8_t)((BIG + 40) & 0xFF);
    _z_can_rx_init(&rx, slots, 1, 65);
    for (size_t i = 0; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, id, bad[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DROPPED : _Z_CAN_RX_PENDING));
    }
    // A single-frame length larger than the frame is discarded.
    const uint8_t bad_sf[] = {0xC0, 0x09, 0x01, 0x02};
    CHECK(_z_can_rx_frame(&rx, id, bad_sf, sizeof(bad_sf), &out, &out_len) == _Z_CAN_RX_DROPPED);

    // Frames from the receiver's own node ID are dropped, whatever their format.
    _z_can_rx_init(&rx, slots, 1, 10);
    CHECK(_z_can_rx_frame(&rx, _z_can_id_multicast(5, 10), f_5, sizeof(f_5), &out, &out_len) == _Z_CAN_RX_DROPPED);
    CHECK(_z_can_rx_frame(&rx, _z_can_id_multicast(5, 11), f_5, sizeof(f_5), &out, &out_len) == _Z_CAN_RX_DONE);
    CHECK(_z_can_rx_frame(&rx, _z_can_id_compact(5, false, 10), f_5, sizeof(f_5), &out, &out_len) == _Z_CAN_RX_DROPPED);
    CHECK(_z_can_rx_frame(&rx, _z_can_id_unicast(5, false, 10, 20), f_5, sizeof(f_5), &out, &out_len) ==
          _Z_CAN_RX_DROPPED);
    _z_can_rx_init(&rx, slots, 1, 127);
    CHECK(_z_can_rx_frame(&rx, _z_can_id_compact(5, true, 3), f_5, sizeof(f_5), &out, &out_len) == _Z_CAN_RX_DROPPED);
    CHECK(_z_can_rx_frame(&rx, _z_can_id_compact(5, false, 3), f_5, sizeof(f_5), &out, &out_len) == _Z_CAN_RX_DONE);
    // Unknown kinds are dropped.
    CHECK(_z_can_rx_frame(&rx, _Z_CAN_ID_EXT | (5u << 23) | 0x20FFu, f_5, sizeof(f_5), &out, &out_len) ==
          _Z_CAN_RX_DROPPED);

    // Interleaved datagrams on different identifiers are reassembled apart.
    const uint32_t ida = _z_can_id_multicast(5, 20);
    const uint32_t idb = _z_can_id_multicast(5, 21);
    const uint32_t idc = _z_can_id_multicast(5, 22);
    _z_can_rx_init(&rx, slots, 2, 1);
    for (size_t i = 0; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, ida, frames[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
        CHECK(_z_can_rx_frame(&rx, idb, frames[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
        CHECK(out_len == ((i + 1 == n) ? BIG : out_len));
    }
    CHECK(memcmp(out, d, BIG) == 0);

    // Eviction: with two slots, a third sender evicts the datagram idle the longest.
    _z_can_rx_init(&rx, slots, 2, 1);
    CHECK(_z_can_rx_frame(&rx, ida, frames[0], lens[0], &out, &out_len) == _Z_CAN_RX_PENDING);
    CHECK(_z_can_rx_frame(&rx, idb, frames[0], lens[0], &out, &out_len) == _Z_CAN_RX_PENDING);
    CHECK(_z_can_rx_frame(&rx, ida, frames[1], lens[1], &out, &out_len) == _Z_CAN_RX_PENDING);
    // b is now idle the longest, so c evicts it.
    CHECK(_z_can_rx_frame(&rx, idc, frames[0], lens[0], &out, &out_len) == _Z_CAN_RX_PENDING);
    CHECK(_z_can_rx_frame(&rx, idb, frames[1], lens[1], &out, &out_len) == _Z_CAN_RX_DROPPED);
    for (size_t i = 2; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, ida, frames[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
    }
    CHECK(out_len == BIG && memcmp(out, d, BIG) == 0);
    for (size_t i = 1; i < n; i++) {
        CHECK(_z_can_rx_frame(&rx, idc, frames[i], lens[i], &out, &out_len) ==
              ((i + 1 == n) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
    }
    CHECK(out_len == BIG && memcmp(out, d, BIG) == 0);

    // A single-frame datagram needs no slot at all.
    _z_can_rx_init(&rx, slots, 0, 1);
    CHECK(_z_can_rx_frame(&rx, ida, f_9, sizeof(f_9), &out, &out_len) == _Z_CAN_RX_DONE);
    CHECK(out_len == 9 && memcmp(out, v9, 9) == 0);

    // The largest datagram round-trips.
    static uint8_t big[2048];
    static uint8_t bigframes[33][64];
    size_t biglens[33];
    for (size_t i = 0; i < sizeof(big); i++) {
        big[i] = (uint8_t)(rand() & 0xFF);
    }
    size_t bn = encode_all(big, sizeof(big), bigframes, biglens);
    CHECK(bn == 33);
    _z_can_rx_init(&rx, slots, 1, 1);
    for (size_t i = 0; i < bn; i++) {
        CHECK(_z_can_rx_frame(&rx, ida, bigframes[i], biglens[i], &out, &out_len) ==
              ((i + 1 == bn) ? _Z_CAN_RX_DONE : _Z_CAN_RX_PENDING));
    }
    CHECK(out_len == sizeof(big) && memcmp(out, big, sizeof(big)) == 0);
}

/*------------------ Allocator ------------------*/
static void test_allocator(void) {
    static _z_can_allocator_t a;
    uint8_t uid_a[16], uid_b[16], uid_c[16];
    memset(uid_a, 0xA0, 16);
    memset(uid_b, 0xB0, 16);
    memset(uid_c, 0xC0, 16);
    uint8_t node = 0;
    const uint32_t t0 = 0xFFFFF000u;  // Close to wrapping, which must not matter

    _z_can_allocator_init(&a, 64);
    CHECK(_z_can_allocator_in_use(&a, 64, t0));

    // The lowest free node ID, then the same one for a repeated request.
    CHECK(_z_can_allocator_request(&a, uid_a, 0, t0, &node) && node == 1);
    CHECK(_z_can_allocator_request(&a, uid_a, 0, t0 + 700, &node) && node == 1);
    CHECK(_z_can_allocator_request(&a, uid_b, 0, t0 + 800, &node) && node == 2);

    // A free preferred node ID is honoured; a static or used one is not.
    CHECK(_z_can_allocator_request(&a, uid_c, 10, t0 + 900, &node) && node == 10);
    memset(uid_c, 0xC1, 16);
    CHECK(_z_can_allocator_request(&a, uid_c, 1, t0 + 900, &node) && node == 3);
    memset(uid_c, 0xC2, 16);
    CHECK(_z_can_allocator_request(&a, uid_c, 100, t0 + 900, &node) && node == 4);

    // Node 1 is heard: a request from uid_a now is a restarted device, which
    // gets another ID while 1 stays in use.
    _z_can_allocator_heard(&a, 1, t0 + 1000);
    CHECK(_z_can_allocator_request(&a, uid_a, 0, t0 + 2000, &node) && node == 5);
    CHECK(_z_can_allocator_in_use(&a, 1, t0 + 2000));
    // ...and again: 5 has not been heard, so this is a repeat.
    CHECK(_z_can_allocator_request(&a, uid_a, 0, t0 + 2500, &node) && node == 5);

    // Node 1 is free again 30 s after it was last heard, not before.
    CHECK(_z_can_allocator_in_use(&a, 1, t0 + 1000 + 29999));
    CHECK(!_z_can_allocator_in_use(&a, 1, t0 + 1000 + 30000));
    memset(uid_c, 0xC3, 16);
    CHECK(_z_can_allocator_request(&a, uid_c, 0, t0 + 1000 + 30000, &node) && node == 1);

    // An assignment never heard from expires after the hold time too.
    CHECK(!_z_can_allocator_in_use(&a, 2, t0 + 800 + 30000));

    // Static IDs heard on the bus are in use, and never handed out anyway.
    _z_can_allocator_heard(&a, 100, t0);
    CHECK(_z_can_allocator_in_use(&a, 100, t0 + 10));

    // A full pool: no answer.
    _z_can_allocator_init(&a, 127);
    for (uint8_t n = 1; n <= 63; n++) {
        _z_can_allocator_heard(&a, n, 5000);
    }
    CHECK(!_z_can_allocator_request(&a, uid_a, 0, 6000, &node));
    // Until one goes quiet.
    _z_can_allocator_init(&a, 127);
    for (uint8_t n = 1; n <= 63; n++) {
        _z_can_allocator_heard(&a, n, (n == 42) ? 1000u : 20000u);
    }
    CHECK(_z_can_allocator_request(&a, uid_a, 0, 31000, &node) && node == 42);
}

int main(void) {
    test_crc();
    test_allocator();
    test_identifiers();
    test_frames();
    test_messages();
    test_receiver_rules();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return EXIT_FAILURE;
    }
    printf("All CAN codec tests passed\n");
    return EXIT_SUCCESS;
}

#else
int main(void) {
    printf("Z_FEATURE_LINK_CAN is disabled\n");
    return 0;
}
#endif
