// tdeck_lgfx.h — LovyanGFX device for the T-Deck panel: ST7789, 240x320
// native portrait, 4-wire SPI on the board's shared FSPI bus (SPI2) with the
// SX1262 radio and the microSD card. Header-only so the display backend and
// the updater build can share one definition.
//
// Bus and panel values: the TFT_eSPI setup this panel ran on until now
// (lib/TFT_eSPI/User_Setups/Setup210_LilyGo_T_Deck.h: pins, 80 MHz write,
// 20 MHz read, RGB order) and utilities.h. The bus runs without DMA: the CPU
// fills the SPI peripheral's buffer, as TFT_eSPI did, and the radio and SD
// transfers between panel writes run on the same peripheral through
// Arduino's SPI, which does not use DMA either. LovyanGFX in Arduino mode
// shares Arduino's SPI object and takes Arduino's bus lock for each
// transaction (platforms/esp32/common.cpp).

#pragma once

#if defined(BOARD_TDECK)

#include <LovyanGFX.hpp>

#include "../utilities.h"   // BOARD_SPI_*, BOARD_TFT_CS, BOARD_TFT_DC

// The panel's start-up commands and MADCTL values are TFT_eSPI 2.5.43's for
// this setup, so the panel shows what it always has:
//  - getInitCommands: TFT_Drivers/ST7789_Init.h, INIT_SEQUENCE_2 (the
//    sequence Setup210 selects) without the commands LovyanGFX sends itself
//    after this list (LGFX_Device::init_impl): INVON (cfg.invert), COLMOD
//    0x55 (16-bit colour) and MADCTL (rotation); CASET/RASET are written with
//    every drawing window.
//  - getMadCtl: TFT_Drivers/ST7789_Rotation.h. LovyanGFX's own table also
//    sets the refresh-order bits (MH, ML) in rotations 1-3, which TFT_eSPI
//    never set on this panel.
class TDeckPanel : public lgfx::Panel_ST7789 {
 protected:
  const uint8_t* getInitCommands(uint8_t listno) const override {
    static constexpr uint8_t list0[] = {
        0x11, CMD_INIT_DELAY, 120,                    // SLPOUT, 120 ms
        0x13, 0,                                      // NORON
        0xB2, 5, 0x0C, 0x0C, 0x00, 0x33, 0x33,        // PORCTRL
        0xB7, 1, 0x75,                                // GCTRL: VGH / VGL
        0xBB, 1, 0x1A,                                // VCOMS
        0xC0, 1, 0x2C,                                // LCMCTRL
        0xC2, 1, 0x01,                                // VDVVRHEN
        0xC3, 1, 0x13,                                // VRHS
        0xC4, 1, 0x20,                                // VDVSET
        0xC6, 1, 0x0F,                                // FRCTR2
        0xD0, 2, 0xA4, 0xA1,                          // PWCTRL1
        0xE0, 14, 0xD0, 0x0D, 0x14, 0x0D, 0x0D, 0x09, 0x38,
                  0x44, 0x4E, 0x3A, 0x17, 0x18, 0x2F, 0x30,   // PVGAMCTRL
        0xE1, 14, 0xD0, 0x09, 0x0F, 0x08, 0x07, 0x14, 0x37,
                  0x44, 0x4D, 0x38, 0x15, 0x16, 0x2C, 0x3E,   // NVGAMCTRL
        0x29, CMD_INIT_DELAY, 120,                    // DISPON, 120 ms
        0xFF, 0xFF,                                   // end
    };
    return listno == 0 ? list0 : nullptr;
  }

  uint8_t getMadCtl(uint8_t r) const override {
    static constexpr uint8_t madctl_table[] = {
        0,                // rotation 0: portrait
        MAD_MX | MAD_MV,  // rotation 1: landscape (the panel's native one here)
        MAD_MX | MAD_MY,  // rotation 2: portrait, turned
        MAD_MV | MAD_MY,  // rotation 3: landscape, turned
    };
    return madctl_table[r & 3];
  }
};

class TDeckLgfx : public lgfx::LGFX_Device {
  TDeckPanel    _panel;
  lgfx::Bus_SPI _bus;

 public:
  TDeckLgfx() {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = SPI2_HOST;        // FSPI: Arduino's global SPI object
      cfg.spi_mode    = 0;
      cfg.freq_write  = 80000000;
      cfg.freq_read   = 20000000;
      cfg.spi_3wire   = false;
      cfg.use_lock    = true;
      cfg.dma_channel = 0;
      cfg.pin_sclk    = BOARD_SPI_SCK;
      cfg.pin_mosi    = BOARD_SPI_MOSI;
      cfg.pin_miso    = BOARD_SPI_MISO;
      cfg.pin_dc      = BOARD_TFT_DC;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs          = BOARD_TFT_CS;
      cfg.pin_rst         = -1;           // no reset line (Setup210 TFT_RST -1)
      cfg.pin_busy        = -1;
      cfg.panel_width     = 240;
      cfg.panel_height    = 320;
      cfg.memory_width    = 240;
      cfg.memory_height   = 320;
      cfg.offset_x        = 0;
      cfg.offset_y        = 0;
      cfg.offset_rotation = 0;
      cfg.readable        = true;         // the flush reads the scanline (0x45)
      cfg.invert          = true;         // INVON, as INIT_SEQUENCE_2
      cfg.rgb_order       = true;         // MADCTL RGB (Setup210 TFT_RGB)
      cfg.dlen_16bit      = false;
      cfg.bus_shared      = true;         // the SD card is on this bus
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

#endif // BOARD_TDECK
