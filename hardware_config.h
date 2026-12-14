#pragma once

// SPI Pins
// (Shared SPI bus: TFT + SD card. The TFT pins below MUST match the
//  TFT_SCLK / TFT_MOSI / TFT_MISO / TFT_CS values in TFT_eSPI's User_Setup.h
//  — see "TFT_eSPI setup" in README.md. TFT_DC / TFT_RST are defined only
//  in User_Setup.h, not here.)
#define SPI_SCK  12
#define SPI_MOSI 11
// MISO is only needed by the SD card. Most 1.8" ST7735 TFT modules have no
// MISO/SDO pin at all, so the TFT side of this line is optional.
#define SPI_MISO 42

// Consistency check against TFT_eSPI's User_Setup.h. These are warnings, not
// errors: -1 (= "not connected") is a legitimate value in User_Setup.h, but
// if you see one of these the TFT and the SD card are probably wired to
// different pins than the sketch assumes.
#if defined(TFT_SCLK) && (TFT_SCLK != SPI_SCK)
#warning "TFT_SCLK in TFT_eSPI User_Setup.h differs from SPI_SCK in hardware_config.h - the TFT and the SD card share one SPI bus, keep them equal"
#endif
#if defined(TFT_MOSI) && (TFT_MOSI != SPI_MOSI)
#warning "TFT_MOSI in TFT_eSPI User_Setup.h differs from SPI_MOSI in hardware_config.h - the TFT and the SD card share one SPI bus, keep them equal"
#endif
#if defined(TFT_MISO) && (TFT_MISO != SPI_MISO)
#warning "TFT_MISO in TFT_eSPI User_Setup.h differs from SPI_MISO in hardware_config.h - the SD card needs MISO, keep them equal (or set TFT_MISO to -1 only if the SD card is not used)"
#endif

// Chip Select Pins
// TFT_CS normally comes from TFT_eSPI's User_Setup.h (TFT_eSPI.h is included
// before this file). Only define it here as a fallback so it is never
// redefined with a conflicting value. Keep it equal to User_Setup.h!
#ifndef TFT_CS
#define TFT_CS   15
#endif
#define SD_CS    10

#if (TFT_CS == SD_CS)
#error "TFT_CS and SD_CS cannot be the same pin"
#endif
#if (TFT_CS < 0)
#warning "TFT_CS is < 0 — shared SPI with SD card requires a valid TFT_CS pin"
#endif

// Joystick Pins
#define JOY_X    1
#define JOY_Y    2
#define JOY_SW   18

// Buttons (to GND, internal pull-ups)
// NOTE: GPIO3 (BTN_A) is an ESP32-S3 strapping pin (JTAG source select).
// It works as a button, but do not hold it while powering up / resetting.
#define BTN_A    3
#define BTN_B    21
#define BTN_C    4
#define BTN_D    6

// I2C Pins (OLED)
#define I2C_SDA  8
#define I2C_SCL  9
#define OLED_I2C_ADDR 0x3C

// Other Hardware
#define BUZZER   5
