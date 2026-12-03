#ifndef HAL_H
#define HAL_H
/*
 * Everything sd.c and fat16.c need from the platform (lesson 16).
 *   Linux:  src/hal_linux.c  (spidev, clock_gettime, localtime)
 *   Pico:   pico/hal_pico.c  (lesson 17)
 *   Tests:  tests/fake_sd.c  (a RAM disk instead of sd.c)
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Each platform defines its own struct spi; the core only passes pointers. */
typedef struct spi spi_t;

/* Full-duplex transfer. tx may be NULL (sends 0xFF), rx may be NULL.
 * keep_cs = true leaves chip-select asserted after the transfer. */
int  spi_xfer(spi_t *spi, const uint8_t *tx, uint8_t *rx, size_t len, bool keep_cs);
int  spi_set_speed(spi_t *spi, uint32_t speed_hz);
/* Clock out len bytes of 0xFF with chip-select NOT asserted (SD power-up). */
int  spi_clock_idle(spi_t *spi, size_t len);

/* Monotonic milliseconds. Wraps after 49 days: compare differences only. */
uint32_t hal_millis(void);
/* "Now" in FAT format, for new directory entries (lesson 8, 8.7). */
void     hal_dos_time(uint16_t *date, uint16_t *time);
#endif
