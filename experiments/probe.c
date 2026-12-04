/*
 * probe.c - is anybody there? (lesson 1)
 *
 * Wakes the card up with 80 clocks at CS high, sends CMD0 (GO_IDLE_STATE)
 * and prints the next 8 bytes the card clocks back. A healthy card answers
 * with 0x01 ("idle, now in SPI mode") somewhere in those bytes, usually:
 *
 *     FF 01 FF FF FF FF FF FF
 *
 * All 0xFF means nobody answered (wiring, power, CS). All 0x00 means MISO
 * is stuck low (see lesson 0).
 *
 * Build:  make probe        Run:  ./build/probe [/dev/spidevX.Y]
 */
#include "../src/hal_linux.h"
#include <stdio.h>

int main(int argc, char **argv)
{
    const char *dev = argc > 1 ? argv[1] : "/dev/spidev1.0";

    spi_t spi;
    if (spi_open(&spi, dev, 400000) < 0) return 1;  /* init must be <= 400 kHz */

    spi_clock_idle(&spi, 10);                    /* wake up: 80 clocks, CS high */
    uint8_t cmd0[6] = {0x40, 0, 0, 0, 0, 0x95};  /* CMD0 (lesson 2 explains the bytes) */
    uint8_t rx[8];
    if (spi_xfer(&spi, cmd0, NULL, 6, true) < 0 ||   /* send, keep CS low       */
        spi_xfer(&spi, NULL, rx, 8, false) < 0) {    /* listen, then release CS */
        spi_close(&spi);
        return 1;
    }

    for (int i = 0; i < 8; i++) printf("%02X ", rx[i]);
    printf("\n");

    spi_close(&spi);
    return 0;
}
