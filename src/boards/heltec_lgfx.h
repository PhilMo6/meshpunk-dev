// heltec_lgfx.h — LovyanGFX device for the Heltec V4-R8 Expansion Kit V2
// panel: ST7789, 240x320 native portrait, 4-wire SPI on HSPI (SPI3), the bus
// the kit's microSD slot shares (SD CS 3). Header-only so the display backend
// and the updater build can share one definition.
//
// Bus and panel values: those of the TFT_eSPI configuration the Arduino 2
// Heltec env used (its USER_SETUP_LOADED flags: MOSI 15, SCLK 16, CS 47,
// DC 48, RST 21, no panel MISO, 40 MHz,
// TFT_INVERSION_ON, TFT_RGB_ORDER=TFT_BGR, USE_HSPI_PORT). MISO 45 is the SD
// card's line on this bus (board_sd_spi() begins HSPI on 16/45/15); the panel
// does not drive it. The bus runs without DMA, as on the T-Deck
// (boards/tdeck_lgfx.h): the SD transfers between panel writes go through
// Arduino's SPI on the same peripheral, which does not use DMA either.

#pragma once

#if defined(BOARD_HELTEC_V4)

#include <LovyanGFX.hpp>

// The panel's chip select and its reset line (the reset is shared with the
// touch controller's): named here for display_heltec.cpp, which keeps their
// levels through a standby.
#define HELTEC_TFT_CS_PIN   47
#define HELTEC_TFT_RST_PIN  21

// The panel's start-up commands and MADCTL values are TFT_eSPI 2.5.43's for
// this configuration, so the panel shows what it always has:
//  - getInitCommands: TFT_Drivers/ST7789_Init.h, the default sequence (no
//    INIT_SEQUENCE_2), without the commands LovyanGFX sends itself after this
//    list (LGFX_Device::init_impl): MADCTL (rotation), COLMOD 0x55 (16-bit
//    colour) and INVON (cfg.invert); CASET/RASET are written with every
//    drawing window.
//  - getMadCtl: TFT_Drivers/ST7789_Rotation.h without the colour-order bit:
//    Panel_LCD adds it from cfg.rgb_order (MAD_BGR here, TFT_eSPI's
//    TFT_MAD_COLOR_ORDER for TFT_RGB_ORDER=TFT_BGR). A 240x320 ST7789 has no
//    CGRAM offset (ST7789_Defines.h sets CGRAM_OFFSET for other sizes only).
class HeltecPanel : public lgfx::Panel_ST7789 {
 protected:
  const uint8_t* getInitCommands(uint8_t listno) const override {
    static constexpr uint8_t list0[] = {
        0x11, CMD_INIT_DELAY, 120,                    // SLPOUT, 120 ms
        0x13, 0,                                      // NORON
        0xB6, 2, 0x0A, 0x82,                          // DFC
        0xB0, 2, 0x00, 0xE0,                          // RAMCTRL
        0xB2, 5, 0x0C, 0x0C, 0x00, 0x33, 0x33,        // PORCTRL
        0xB7, 1, 0x35,                                // GCTRL: VGH / VGL
        0xBB, 1, 0x28,                                // VCOMS
        0xC0, 1, 0x0C,                                // LCMCTRL
        0xC2, 2, 0x01, 0xFF,                          // VDVVRHEN
        0xC3, 1, 0x10,                                // VRHS
        0xC4, 1, 0x20,                                // VDVSET
        0xC6, 1, 0x0F,                                // FRCTR2
        0xD0, 2, 0xA4, 0xA1,                          // PWCTRL1
        0xE0, 14, 0xD0, 0x00, 0x02, 0x07, 0x0A, 0x28, 0x32,
                  0x44, 0x42, 0x06, 0x0E, 0x12, 0x14, 0x17,   // PVGAMCTRL
        0xE1, 14, 0xD0, 0x00, 0x02, 0x07, 0x0A, 0x28, 0x31,
                  0x54, 0x47, 0x0E, 0x1C, 0x17, 0x1B, 0x1E,   // NVGAMCTRL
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

class HeltecLgfx : public lgfx::LGFX_Device {
  HeltecPanel   _panel;
  lgfx::Bus_SPI _bus;

 public:
  HeltecLgfx() {
    {
      auto cfg = _bus.config();
      cfg.spi_host    = SPI3_HOST;        // the bus of board_sd_spi()'s SPIClass(HSPI)
      cfg.spi_mode    = 0;
      cfg.freq_write  = 40000000;         // TFT_eSPI SPI_FREQUENCY
      cfg.freq_read   = 16000000;
      cfg.spi_3wire   = false;
      cfg.use_lock    = true;
      cfg.dma_channel = 0;
      cfg.pin_sclk    = 16;
      cfg.pin_mosi    = 15;
      cfg.pin_miso    = 45;               // the SD card's line on this bus
      cfg.pin_dc      = 48;
      _bus.config(cfg);
      _panel.setBus(&_bus);
    }
    {
      auto cfg = _panel.config();
      cfg.pin_cs          = HELTEC_TFT_CS_PIN;
      cfg.pin_rst         = HELTEC_TFT_RST_PIN;   // shared with the touch controller's reset
      cfg.pin_busy        = -1;
      cfg.panel_width     = 240;
      cfg.panel_height    = 320;
      cfg.memory_width    = 240;
      cfg.memory_height   = 320;
      cfg.offset_x        = 0;
      cfg.offset_y        = 0;
      cfg.offset_rotation = 0;
      cfg.readable        = false;        // the panel's read line is not wired
      cfg.invert          = true;         // INVON (TFT_INVERSION_ON)
      cfg.rgb_order       = false;        // MADCTL BGR (TFT_RGB_ORDER=TFT_BGR)
      cfg.dlen_16bit      = false;
      cfg.bus_shared      = true;         // the SD card is on this bus
      _panel.config(cfg);
    }
    setPanel(&_panel);
  }
};

#endif // BOARD_HELTEC_V4
