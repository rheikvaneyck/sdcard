/*
 * hal.h on the Raspberry Pi Pico (lesson 17): the RP2040's own SPI block
 * instead of spidev, chip select as a GPIO we drive ourselves, and time
 * from the RP2040's microsecond timer.
 */
#include "hal_pico.h"
#include "hardware/gpio.h"
#include "pico/stdlib.h"

void spi_pico_init(spi_t *spi, spi_inst_t *inst, uint miso, uint cs, uint sck, uint mosi,
                   uint32_t hz)
{
    spi->inst = inst;
    spi->cs = cs;
    spi->speed_hz = spi_init(inst, hz);                    /* returns the REAL rate */
    spi_set_format(inst, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);   /* mode 0, lesson 1 */
    gpio_set_function(miso, GPIO_FUNC_SPI);
    gpio_set_function(sck, GPIO_FUNC_SPI);
    gpio_set_function(mosi, GPIO_FUNC_SPI);
    gpio_pull_up(miso);                                    /* the card's DO idles high */
    gpio_init(cs);
    gpio_set_dir(cs, GPIO_OUT);
    gpio_put(cs, 1);                                       /* not selected */
}

int spi_set_speed(spi_t *spi, uint32_t speed_hz)
{
    /* The divider can't hit every rate: it picks the next one BELOW. */
    spi->speed_hz = spi_set_baudrate(spi->inst, speed_hz);
    return 0;
}

/* Clock bytes in and throw them away (both tx and rx NULL). */
static void clock_out(spi_t *spi, size_t len)
{
    uint8_t dump[16];
    while (len > 0) {
        size_t n = len < sizeof dump ? len : sizeof dump;
        spi_read_blocking(spi->inst, 0xFF, dump, n);
        len -= n;
    }
}

int spi_xfer(spi_t *spi, const uint8_t *tx, uint8_t *rx, size_t len, bool keep_cs)
{
    gpio_put(spi->cs, 0);                                  /* select */
    if (tx && rx)  spi_write_read_blocking(spi->inst, tx, rx, len);
    else if (tx)   spi_write_blocking(spi->inst, tx, len);
    else if (rx)   spi_read_blocking(spi->inst, 0xFF, rx, len);    /* send 0xFF, listen */
    else           clock_out(spi, len);
    if (!keep_cs) gpio_put(spi->cs, 1);                    /* deselect */
    return 0;
}

int spi_clock_idle(spi_t *spi, size_t len)
{
    /* On Linux this needed the SPI_NO_CS trick (lesson 1). Here we own the
     * CS pin, so "clocks with CS high" is simply: CS high, then clock. */
    gpio_put(spi->cs, 1);
    clock_out(spi, len);
    return 0;
}

uint32_t hal_millis(void)
{
    return to_ms_since_boot(get_absolute_time());
}

void hal_dos_time(uint16_t *date, uint16_t *time)
{
    /* The Pico has no battery-backed clock: it doesn't know the date. Like
     * the Arduino that wrote DATALOG.TXT (lesson 8), use 2000-01-01 01:00. */
    *date = (uint16_t)((2000 - 1980) << 9 | 1 << 5 | 1);
    *time = (uint16_t)(1 << 11);
}
