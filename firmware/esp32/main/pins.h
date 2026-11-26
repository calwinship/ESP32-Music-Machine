// ESP32-U4WDH pins used by this firmware. Every value is from docs/hardware.md ("ESP32-U4WDH GPIO map", SCH p3/p5).
// Do not add a pin that is not in that table.
#pragma once
#include "driver/gpio.h"

// PCM5100A soft mute (XSMT): low = muted, high = playing. Nothing else drives it and it has no pull resistor, so this
// firmware must hold it high or the S3's audio on the 3.5 mm jack is undefined (docs/hardware.md "XSMT").
#define PIN_DAC_XSMT     GPIO_NUM_32

// UART link to the S3 (logic/chip_link.h). Direction follows the net names.
#define PIN_S3_RX        GPIO_NUM_18   // ESP32S3_TX: S3 GPIO38 -> here
#define PIN_S3_TX        GPIO_NUM_23   // ESP32S3_RX: here -> S3 GPIO48

// Not used, deliberately left alone (reset state: inputs): I2S to the CH445P S1 side (IO25 BCK, IO26 DIN, IO27 WS).
// The S3 selects its own side of the switch, so these never reach the DAC. Encoder #2 (IO19/IO22) is unused too.
