#include "board.h"

void board_init(void)
{
#if CONFIG_BOARD_XIAO_C6
    // RF switch: powered (GPIO3 low) and the antenna chosen (GPIO14), before Wi-Fi or BLE start. Kept driven
    // through auto light sleep, which otherwise floats every pin (CONFIG_PM_SLP_DISABLE_GPIO).
    gpio_config_t io = {.pin_bit_mask = (1ULL << PIN_RF_SW_PWR) | (1ULL << PIN_RF_ANT_SEL), .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    gpio_set_level(PIN_RF_SW_PWR, 0);
#ifdef CONFIG_BOARD_XIAO_EXT_ANTENNA
    gpio_set_level(PIN_RF_ANT_SEL, 1);
#else
    gpio_set_level(PIN_RF_ANT_SEL, 0);
#endif
    gpio_sleep_sel_dis(PIN_RF_SW_PWR);
    gpio_sleep_sel_dis(PIN_RF_ANT_SEL);
#endif
}
