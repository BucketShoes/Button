// Pin map and parts, per board (the board is chosen in menuconfig, "Board": see src/Kconfig.projbuild).
// A pin a board doesn't have is GPIO_NUM_NC, and each part has a BOARD_HAS_ flag; code that drives a part
// is compiled only where the board has it.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "sdkconfig.h"

#if CONFIG_BOARD_B43
// Board b43 (see design/hardware.md).
#define BOARD_NAME          "b43"
#define BOARD_ENV           "b43"  // boards/<this>.defaults: what a firmware update is for (src/update_desc.h)
#define BOARD_LID_WAKES_DEEP 1 // the three face switches are LP pads: a press wakes deep sleep
#define BOARD_HAS_PEDALS    1
#define BOARD_HAS_PWR_EN    1  // switched VSYS + 3V3_SW
#define BOARD_HAS_VSYS_SENSE 1 // battery (VSYS) on the ADC
#define BOARD_HAS_VBUS_SENSE 1 // USB power on the ADC and as a digital level
#define BOARD_HAS_DISPLAY   1  // two GN1650 displays
#define BOARD_HAS_AUDIO     1  // PDM out and the amplifier
#define BOARD_HAS_STAT_LED  1
#define BOARD_STAT_LED_ON   1  // the level that lights it

#define PIN_BOOT        ((gpio_num_t)CONFIG_BOARD_BOOT_GPIO)  // BOOT1 (IO9), to GND
#define PIN_PEDAL1      GPIO_NUM_0   // JPED1, contact to GND, no ext pull-up
#define PIN_PEDAL2      GPIO_NUM_1   // JPED2, contact to GND, no ext pull-up
#define PIN_FACE1       GPIO_NUM_2   // BTN1 west, to GND
#define PIN_VSYS_SENSE  GPIO_NUM_3   // ADC1_CH3, VSYS/2 (schematic net "VBAT_SENSE": the divider is on VSYS, after QBAT1)
#define PIN_VBUS_SENSE  GPIO_NUM_4   // ADC1_CH4, 0.6*VBUS
#define PIN_PWR_EN      GPIO_NUM_5   // high = VSYS + 3V3_SW on
#define PIN_FACE2       GPIO_NUM_6   // BTN2 south-east, to GND
#define PIN_FACE3       GPIO_NUM_7   // BTN3 north-east, to GND
#define PIN_LED_DIN     GPIO_NUM_10  // WS2812 chain
#define PIN_AMP_EN      GPIO_NUM_11  // NS4150C CTRL, high = on
#define PIN_PDM         GPIO_NUM_18  // PDM audio out
#define PIN_DISP_DIO1   GPIO_NUM_19
#define PIN_DISP_DIO2   GPIO_NUM_20
#define PIN_DISP_CLK1   GPIO_NUM_21
#define PIN_DISP_CLK2   GPIO_NUM_22
#define PIN_STAT_LED    GPIO_NUM_23  // red, high = on
#define LED_COUNT_PHYS  (LED_COUNT_BOARD + LED_COUNT_EXT)  // WS2812s driven

#elif CONFIG_BOARD_XIAO_C6
// Seeed Studio XIAO ESP32C6 (Seeed's getting-started wiki). Its charger and buck have no signal to the chip,
// and there's no battery divider on the board (Seeed's suggestion: 2 x 200k to A0 = GPIO0, not fitted).
#define BOARD_NAME          "xiao_c6"
#define BOARD_ENV           "xiao_c6"
#define BOARD_HAS_STAT_LED  1
#define BOARD_STAT_LED_ON   0  // active low
#define PIN_BOOT        ((gpio_num_t)CONFIG_BOARD_BOOT_GPIO)  // the BOOT button
#define PIN_STAT_LED    GPIO_NUM_15  // the user LED
#define PIN_RF_SW_PWR   GPIO_NUM_3   // low = RF switch powered (needed for any radio)
#define PIN_RF_ANT_SEL  GPIO_NUM_14  // low = ceramic antenna, high = U.FL (the unit's hardware record says which)
#define BOARD_HAS_ANT_SWITCH 1
#define LED_COUNT_PHYS  0

#elif CONFIG_BOARD_DEVKIT_C6
// Espressif ESP32-C6-DevKitC-1 (WROOM-1, 8 MB) and DevKitM-1 (MINI-1, 4 MB): the same pins for what's used
// here; the flash size is the env's (boards/). The RGB LED is a WS2812 on GPIO8 (a strapping pin: output only).
// The BOOT button is the lid (b43's three face switches, which are one switch to the game), so a DevKit can be
// captured and has the lid's holds; there's no BOOT input (so none of BOOT's holds: off at 3 s, Defaults at 8 s).
// It can't wake deep sleep (IO9 isn't an LP pad).
#define BOARD_NAME          "devkit_c6"
#if CONFIG_ESPTOOLPY_FLASHSIZE_8MB
#define BOARD_ENV           "devkitc_c6"
#else
#define BOARD_ENV           "devkitm_c6"
#endif
#define PIN_FACE1       ((gpio_num_t)CONFIG_BOARD_BOOT_GPIO)
#define PIN_FACE2       GPIO_NUM_NC
#define PIN_FACE3       GPIO_NUM_NC
#define PIN_LED_DIN     GPIO_NUM_8
#define LED_COUNT_PHYS  1
#define LED_PHYS_FIRST  3  // its one WS2812 shows frame index 3 (LED4), the top of b43's ring (north): the owner

#else
#error "No board chosen (menuconfig: Board)"
#endif

#ifndef BOARD_HAS_ANT_SWITCH
#define BOARD_HAS_ANT_SWITCH 0
#endif
#ifndef BOARD_LID_WAKES_DEEP
#define BOARD_LID_WAKES_DEEP 0
#endif
#ifndef PIN_BOOT
#define PIN_BOOT GPIO_NUM_NC
#endif
#ifndef LED_PHYS_FIRST
#define LED_PHYS_FIRST 0
#endif
#ifndef BOARD_HAS_PEDALS
#define BOARD_HAS_PEDALS 0
#endif
#ifndef BOARD_HAS_PWR_EN
#define BOARD_HAS_PWR_EN 0
#endif
#ifndef BOARD_HAS_VSYS_SENSE
#define BOARD_HAS_VSYS_SENSE 0
#endif
#ifndef BOARD_HAS_VBUS_SENSE
#define BOARD_HAS_VBUS_SENSE 0
#endif
#ifndef BOARD_HAS_DISPLAY
#define BOARD_HAS_DISPLAY 0
#endif
#ifndef BOARD_HAS_AUDIO
#define BOARD_HAS_AUDIO 0
#endif
#ifndef BOARD_HAS_STAT_LED
#define BOARD_HAS_STAT_LED 0
#define BOARD_STAT_LED_ON 1
#endif
#ifndef PIN_PEDAL1
#define PIN_PEDAL1 GPIO_NUM_NC
#define PIN_PEDAL2 GPIO_NUM_NC
#endif
#ifndef PIN_FACE1
#define PIN_FACE1 GPIO_NUM_NC
#define PIN_FACE2 GPIO_NUM_NC
#define PIN_FACE3 GPIO_NUM_NC
#endif
#ifndef PIN_VBUS_SENSE
#define PIN_VBUS_SENSE GPIO_NUM_NC
#endif
#ifndef PIN_STAT_LED
#define PIN_STAT_LED GPIO_NUM_NC
#endif
#ifndef PIN_LED_DIN
#define PIN_LED_DIN GPIO_NUM_NC
#endif

// Something that can wake the chip from deep sleep, other than a timer: a lid press or USB appearing.
#define BOARD_CAN_WAKE_DEEP (BOARD_LID_WAKES_DEEP || BOARD_HAS_VBUS_SENSE)

// Identify flashes the status LED where it's the board's only light (no displays, no WS2812s).
#define BOARD_IDENT_ON_STAT_LED (BOARD_HAS_STAT_LED && !BOARD_HAS_DISPLAY && LED_COUNT_PHYS == 0)

// The level that lights the status LED (on) or turns it off.
#define STAT_LED_LEVEL(on) ((on) ? BOARD_STAT_LED_ON : !BOARD_STAT_LED_ON)

// A pin's bit for a GPIO mask: 0 for a pin the board doesn't have.
static inline uint64_t pin_bit(gpio_num_t p) { return p >= 0 ? 1ULL << p : 0; }
// A switch to GND that reads closed: never for a pin the board doesn't have.
static inline bool pin_low(gpio_num_t p) { return p >= 0 && gpio_get_level(p) == 0; }

// Board-only pins that must be set before anything else (the XIAO's RF switch), at every start.
void board_init(void);

// The unit's hardware record (board.c): what's fitted to this one board. Set only over its own USB serial.
enum { HW_ANT_BOARD = 0, HW_ANT_EXT = 1 };
#define HW_NONE 0xFF
typedef struct {
    uint8_t version;  // 1
    uint8_t antenna;  // HW_ANT_*
    uint8_t gps_rx;   // GPIO with a GPS's NMEA output on it, HW_NONE: no GPS
    uint8_t reserved;
} board_hw_t;
void board_hw_load(void);  // after NVS is up, before the radio starts: applies the antenna
const board_hw_t *board_hw(void);
// A serial line starting "hw": show or set the record (saved at once). False: not an "hw" line.
bool board_hw_cmd(const char *line);

// The game's LED frame is the same on every board: b43's layout, below. A board drives the first
// LED_COUNT_PHYS of it from LED_PHYS_FIRST (the DevKit's one WS2812: index 3, LED4).
// WS2812 chain: 0 = LED1 centre (team 1), 1 = LED2 centre (team 2),
// 2..7 = ring LED3..LED8 (NE, N, NW, SW, S, SE: anticlockwise from above),
// 8.. = external strip on JLEDX1.
#define LED_COUNT_BOARD 8
#define LED_COUNT_EXT   16
#define LED_COUNT       (LED_COUNT_BOARD + LED_COUNT_EXT)
#define LED_IDX_TEAM1   0
#define LED_IDX_TEAM2   1
#define LED_IDX_EXT     8
