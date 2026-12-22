// Host test of sd_pkt.h: cc -std=gnu11 -Wall -o /tmp/sd_pkt_test tests/sd_pkt_test.c && /tmp/sd_pkt_test
#include <stdio.h>
#include "../sd_pkt.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
    CHECK(sdpkt_crc16((const uint8_t *)"123456789", 9) == 0x31C3, "CRC-16/XMODEM check value");
    uint8_t zero[512] = { 0 };
    CHECK(sdpkt_crc16(zero, 512) == 0, "crc of zeros");
    // The SD spec's example: a block of 0xFF has CRC16 0x7FA1.
    uint8_t ff[512];
    memset(ff, 0xFF, sizeof ff);
    CHECK(sdpkt_crc16(ff, 512) == 0x7FA1, "crc of 0xFF block is %04x", sdpkt_crc16(ff, 512));
    uint8_t c[SDPKT_CMD_LEN];
    sdpkt_cmd(c, 17, 0);                        // CMD17 arg 0: crc7 byte 0x55 (spec)
    CHECK(c[1] == 0x51 && c[6] == 0x55, "CMD17 frame %02x ... %02x", c[1], c[6]);
    sdpkt_cmd(c, 24, 0x12345678);
    CHECK(c[1] == 0x58 && c[2] == 0x12 && c[5] == 0x78 && (c[6] & 1) && c[0] == 0xFF && c[15] == 0xFF, "CMD24 frame");
    sdpkt_cmd(c, 0, 0);                         // CMD0: crc byte 0x95 (spec)
    CHECK(c[6] == 0x95, "CMD0 crc %02x", c[6]);
    uint8_t rx[SDPKT_CMD_LEN];
    memset(rx, 0xFF, sizeof rx);
    CHECK(sdpkt_r1(rx) == -1, "no answer");
    rx[10] = 0x00;
    CHECK(sdpkt_r1(rx) == 0, "R1 ok at byte 10");
    rx[9] = 0x04;
    CHECK(sdpkt_r1(rx) == 0x04, "first R1 wins");
    uint8_t blk[512], p[SDPKT_DATA_LEN];
    for (int i = 0; i < 512; i++) {
        blk[i] = (uint8_t)(i * 7);
    }
    sdpkt_data(p, blk);
    uint16_t crc = sdpkt_crc16(blk, 512);
    CHECK(p[1] == 0xFE && !memcmp(p + 2, blk, 512) && p[514] == (crc >> 8) && p[515] == (crc & 0xFF) && p[516] == 0xFF && SDPKT_DATA_LEN == 517,
          "data packet");
    CHECK(sdpkt_data_response(0xE5) == 0 && sdpkt_data_response(0xEB) == 1 && sdpkt_data_response(0xED) == 2 && sdpkt_data_response(0xFF) == 3, "data responses");
    printf(fails ? "sd_pkt: %d failed\n" : "sd_pkt: all checks passed\n", fails);
    return fails != 0;
}
