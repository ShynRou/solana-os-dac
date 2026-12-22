#pragma once

// The bytes of a single-block SD write in SPI mode (bsp_sd.c, sd_write_block): the command frame and the data
// packet. Pure functions, free of ESP-IDF, so the host test (tests/sd_pkt_test.c) checks them.

#include <stdint.h>
#include <string.h>

#define SDPKT_CMD_LEN       16      // 7 bytes out, the rest clocked in to catch the R1
#define SDPKT_CMD_R1_FROM   7       // the first byte the card can answer in
#define SDPKT_BLOCK         512
#define SDPKT_DATA_LEN      (1 + 1 + SDPKT_BLOCK + 2 + 1)   // idle, token, data, CRC16, a clock for the data response
#define SDPKT_TOKEN_SINGLE  0xFE

static inline uint8_t sdpkt_crc7(const uint8_t *d, int n)
{
    uint8_t crc = 0;
    for (int i = 0; i < n; i++) {
        uint8_t b = d[i];
        for (int j = 0; j < 8; j++) {
            crc <<= 1;
            if ((b ^ crc) & 0x80) {
                crc ^= 0x09;
            }
            b <<= 1;
        }
    }
    return (uint8_t)((crc << 1) | 1);
}

// CRC-16/XMODEM (poly 0x1021, start 0): the data CRC of an SD block.
static inline uint16_t sdpkt_crc16(const uint8_t *d, int n)
{
    uint16_t crc = 0;
    for (int i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int j = 0; j < 8; j++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

// CMD<cmd> with `arg`, R1 expected: out[SDPKT_CMD_LEN].
static inline void sdpkt_cmd(uint8_t *out, uint8_t cmd, uint32_t arg)
{
    memset(out, 0xFF, SDPKT_CMD_LEN);
    out[1] = (uint8_t)(0x40 | cmd);
    out[2] = (uint8_t)(arg >> 24);
    out[3] = (uint8_t)(arg >> 16);
    out[4] = (uint8_t)(arg >> 8);
    out[5] = (uint8_t)arg;
    out[6] = sdpkt_crc7(out + 1, 5);
}

// The R1 in the clocked-in bytes of sdpkt_cmd, or -1: the first byte from SDPKT_CMD_R1_FROM with its top bit clear.
static inline int sdpkt_r1(const uint8_t *rx)
{
    for (int i = SDPKT_CMD_R1_FROM; i < SDPKT_CMD_LEN; i++) {
        if (!(rx[i] & 0x80)) {
            return rx[i];
        }
    }
    return -1;
}

// The data packet of one block: out[SDPKT_DATA_LEN]. The card's data response comes back in the last byte.
static inline void sdpkt_data(uint8_t *out, const uint8_t *block)
{
    out[0] = 0xFF;
    out[1] = SDPKT_TOKEN_SINGLE;
    memcpy(out + 2, block, SDPKT_BLOCK);
    uint16_t crc = sdpkt_crc16(block, SDPKT_BLOCK);
    out[2 + SDPKT_BLOCK] = (uint8_t)(crc >> 8);
    out[3 + SDPKT_BLOCK] = (uint8_t)crc;
    out[4 + SDPKT_BLOCK] = 0xFF;
}

// The data response byte: 0 accepted, 1 CRC error, 2 write error, 3 anything else.
static inline int sdpkt_data_response(uint8_t rsp)
{
    switch (rsp & 0x1F) {
    case 0x05: return 0;
    case 0x0B: return 1;
    case 0x0D: return 2;
    default: return 3;
    }
}
