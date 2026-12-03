#ifndef HAL_LINUX_H
#define HAL_LINUX_H
/* The Linux side of hal.h: spidev (lessons 1, 14). Only main.c and
 * hal_linux.c see this struct; sd.c and fat16.c just pass spi_t pointers. */
#include "hal.h"

struct spi {
    int      fd;
    uint32_t speed_hz;

    /* statistics (lesson 14): every SPI_IOC_MESSAGE is one system call */
    uint64_t n_ioctl, n_bytes, ns_ioctl;      /* all transfers            */
    uint64_t n_small, ns_small;               /* transfers of <= 16 bytes */
};

int  spi_open(spi_t *spi, const char *dev, uint32_t speed_hz);
void spi_close(spi_t *spi);
#endif
