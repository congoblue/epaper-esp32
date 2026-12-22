/**
 * ----------------------------------------------------------------------------
 * U8g2 on the e-paper frame buffer
 *
 * U8g2 has no driver for this panel, so it is given a virtual display that only
 * describes its size. U8g2 draws into its own full-screen buffer (vertical bytes,
 * 8 rows per page) and ToFrameBuffer() copies each pixel across with DrawPixel().
 * ----------------------------------------------------------------------------
 */

#include <Arduino.h>
#include "u8g2_epd.h"
#include "epdpaint.h"

static uint8_t buf[WIDTH*HEIGHT/8];

static const u8x8_display_info_t info=
{
    /* chip_enable_level */         0,
    /* chip_disable_level */        1,
    /* post_chip_enable_wait_ns */  0,
    /* pre_chip_disable_wait_ns */  0,
    /* reset_pulse_width_ms */      0,
    /* post_reset_wait_ms */        0,
    /* sda_setup_time_ns */         0,
    /* sck_pulse_width_ns */        0,
    /* sck_clock_hz */              0,
    /* spi_mode */                  0,
    /* i2c_bus_clock_100kHz */      4,
    /* data_setup_time_ns */        0,
    /* write_pulse_width_ns */      0,
    /* tile_width */                WIDTH/8,
    /* tile_height */               HEIGHT/8,
    /* default_x_offset */          0,
    /* flipmode_x_offset */         0,
    /* pixel_width */               WIDTH,
    /* pixel_height */              HEIGHT
};

//only the memory layout is needed, every other display message is a no-op
static uint8_t DisplayCb(u8x8_t *u8x8, uint8_t msg, uint8_t arg_int, void *arg_ptr)
{
    if (msg==U8X8_MSG_DISPLAY_SETUP_MEMORY) u8x8_d_helper_display_setup_memory(u8x8, &info);
    return 1;
}

U8G2_EPD::U8G2_EPD(void) : U8G2()
{
    u8x8_Setup(u8g2_GetU8x8(&u8g2), DisplayCb, u8x8_cad_empty, u8x8_byte_empty, u8x8_dummy_cb);
    u8g2_SetupBuffer(&u8g2, buf, HEIGHT/8, u8g2_ll_hvline_vertical_top_lsb, U8G2_R0);
}

void U8G2_EPD::ToFrameBuffer(void)
{
    int x, y;
    const uint8_t *row;

    for (y=0; y<HEIGHT; y++)
    {
        row=&buf[(y>>3)*WIDTH];
        for (x=0; x<WIDTH; x++)
        {
            DrawPixel(x, y, (row[x]>>(y&7))&1 ? COLORED : UNCOLORED);
        }
    }
}
