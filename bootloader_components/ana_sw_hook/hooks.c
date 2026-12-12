// 2nd-stage bootloader hook: put the USB-C port back on USB-Serial/JTAG (ANA_SW = GPIO36 high)
// as early as possible on every boot.
//
// Why: on ESP32-S31, esp_restart(), panic and task-WDT resets only reset the CPUs, not the GPIO
// block (esp_system/port/soc/esp32s31/system_internal.c). If the app was in USB MSC mode
// (GPIO36 = 0, port on OTG), the pin would stay low through ROM and bootloader, so boot logs
// and the USJ port would be lost until the app re-drives it. Power-on / chip reset leaves
// GPIO36 undriven, which already means USJ, so driving it high here is a no-op in that case.
//
// Board: Metalio E-Ink 4 Plus HW 1.4 only (on HW 1.2 GPIO36 was EPD MODE).

#include "esp_rom_gpio.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include "soc/usb_serial_jtag_struct.h"

#define ANA_SW_GPIO 36

void bootloader_hooks_include(void)
{
}

void bootloader_before_init(void)
{
    gpio_ll_set_level(&GPIO, ANA_SW_GPIO, 1);
    esp_rom_gpio_pad_select_gpio(ANA_SW_GPIO);
    gpio_ll_output_enable(&GPIO, ANA_SW_GPIO);
    gpio_ll_set_level(&GPIO, ANA_SW_GPIO, 1);
    // The app turns the USJ pad off for ~250 ms while re-attaching USJ; a panic in that window
    // would otherwise leave it off (CPU-only reset does not restore it).
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 1;
}
