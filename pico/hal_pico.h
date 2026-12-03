#ifndef HAL_PICO_H
#define HAL_PICO_H
/* The Pico side of hal.h (lesson 17). */
#include "hal.h"
#include "hardware/spi.h"

struct spi {
    spi_inst_t *inst;           /* spi0 or spi1: the RP2040's SPI blocks          */
    uint        cs;             /* chip select: a plain GPIO that WE drive        */
    uint32_t    speed_hz;       /* the rate the hardware actually runs at         */
};

void spi_pico_init(spi_t *spi, spi_inst_t *inst, uint miso, uint cs, uint sck, uint mosi,
                   uint32_t hz);
#endif
