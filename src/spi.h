#ifndef SPI_H
#define SPI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int      fd;
    uint32_t speed_hz;

    /* statistics (lesson 14): every SPI_IOC_MESSAGE is one system call */
    uint64_t n_ioctl, n_bytes, ns_ioctl;      /* all transfers            */
    uint64_t n_small, ns_small;               /* transfers of <= 16 bytes */
} spi_t;

int  spi_open(spi_t *spi, const char *dev, uint32_t speed_hz);
void spi_close(spi_t *spi);
int  spi_set_speed(spi_t *spi, uint32_t speed_hz);

/* Full-duplex transfer. tx may be NULL (sends 0xFF), rx may be NULL.
 * keep_cs = true leaves chip-select asserted after the transfer, so the
 * next call continues the same SD transaction. */
int  spi_xfer(spi_t *spi, const uint8_t *tx, uint8_t *rx, size_t len, bool keep_cs);

/* Clock out len bytes of 0xFF with chip-select NOT asserted
 * (needed for the SD power-up sequence). */
int  spi_clock_idle(spi_t *spi, size_t len);
#endif
