#include "hal_linux.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

int spi_open(spi_t *spi, const char *dev, uint32_t speed_hz)
{
    memset(spi, 0, sizeof *spi);
    spi->fd = open(dev, O_RDWR);
    if (spi->fd < 0) { perror(dev); return -1; }

    uint32_t mode = SPI_MODE_0;          /* SD cards use CPOL=0, CPHA=0 */
    uint8_t  bits = 8;
    if (ioctl(spi->fd, SPI_IOC_WR_MODE32, &mode) < 0 ||
        ioctl(spi->fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0) {
        perror("spi config");
        close(spi->fd);
        return -1;
    }
    return spi_set_speed(spi, speed_hz);
}

void spi_close(spi_t *spi)
{
    if (spi->fd >= 0) close(spi->fd);
    spi->fd = -1;
}

int spi_set_speed(spi_t *spi, uint32_t speed_hz)
{
    if (ioctl(spi->fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed_hz) < 0) {
        perror("SPI_IOC_WR_MAX_SPEED_HZ");
        return -1;
    }
    spi->speed_hz = speed_hz;
    return 0;
}

int spi_xfer(spi_t *spi, const uint8_t *tx, uint8_t *rx, size_t len, bool keep_cs)
{
    uint8_t ff[512];
    while (len > 0) {
        size_t n = len > sizeof ff ? sizeof ff : len;
        if (!tx) memset(ff, 0xFF, n);
        struct spi_ioc_transfer t = {
            .tx_buf        = (uintptr_t)(tx ? tx : ff),
            .rx_buf        = (uintptr_t)rx,
            .len           = (uint32_t)n,
            .speed_hz      = spi->speed_hz,
            .bits_per_word = 8,
            /* On the last transfer of a message, cs_change=1 means
             * "leave CS asserted afterwards". */
            .cs_change     = (keep_cs || len > n) ? 1 : 0,
        };
        uint64_t t0 = now_ns();
        int r = ioctl(spi->fd, SPI_IOC_MESSAGE(1), &t);
        uint64_t dt = now_ns() - t0;
        spi->n_ioctl++;
        spi->n_bytes += n;
        spi->ns_ioctl += dt;
        if (n <= 16) { spi->n_small++; spi->ns_small += dt; }
        if (r < 0) {
            perror("SPI_IOC_MESSAGE");
            return -1;
        }
        len -= n;
        if (tx) tx += n;
        if (rx) rx += n;
    }
    return 0;
}

int spi_clock_idle(spi_t *spi, size_t len)
{
    uint32_t mode;
    if (ioctl(spi->fd, SPI_IOC_RD_MODE32, &mode) < 0) return -1;

    uint32_t nocs = mode | SPI_NO_CS;
    if (ioctl(spi->fd, SPI_IOC_WR_MODE32, &nocs) < 0) {
        /* Driver can't do it: fall back to clocking with CS low.
         * Most cards tolerate that. */
        fprintf(stderr, "note: SPI_NO_CS unsupported (%s), using CS low\n",
                strerror(errno));
        return spi_xfer(spi, NULL, NULL, len, false);
    }
    int rc = spi_xfer(spi, NULL, NULL, len, false);
    ioctl(spi->fd, SPI_IOC_WR_MODE32, &mode);
    return rc;
}

/* ---- time (lesson 16: moved here from sd.c and fat16.c) ---------------- */

uint32_t hal_millis(void)
{
    return (uint32_t)(now_ns() / 1000000u);
}

void hal_dos_time(uint16_t *date, uint16_t *time_)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if (tm.tm_year < 80) tm.tm_year = 80;                  /* FAT starts in 1980 */
    *date  = (uint16_t)((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    *time_ = (uint16_t)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
}
