#ifndef PCA9555_H
#define PCA9555_H

#include <driver/i2c_master.h>
#include <esp_err.h>

#define PCA_PIN_P00 0x0001
#define PCA_PIN_P01 0x0002
#define PCA_PIN_P02 0x0004
#define PCA_PIN_P03 0x0008
#define PCA_PIN_P04 0x0010
#define PCA_PIN_P05 0x0020
#define PCA_PIN_P06 0x0040
#define PCA_PIN_P07 0x0080
#define PCA_PIN_PC10 0x0100
#define PCA_PIN_PC11 0x0200
#define PCA_PIN_PC12 0x0400
#define PCA_PIN_PC13 0x0800
#define PCA_PIN_PC14 0x1000
#define PCA_PIN_PC15 0x2000
#define PCA_PIN_PC16 0x4000
#define PCA_PIN_PC17 0x8000
#define PCA_PIN_P_ALL 0x00FF
#define PCA_PIN_PC_ALL 0xFF00     
#define PCA_PIN_ALL 0xFFFF
#define PCA_PIN_NULL 0x0000

/* brookesia_hal_epdiy: the TCA9555 is driven by the board layer (Board Manager `io_expander`, see
 * brookesia/hal_metalio/board/io_expander.h); these calls forward to it with the handle set by
 * metalio_io_set_expander(). The board driver shares the register shadow and the bus lock with other users.
 * `port` is kept for source compatibility and must be I2C_NUM_1. Only masked writes exist: this driver writes
 * only the pins it owns. */

/** @brief Seven-bit TCA9555 address (0 when no expander is attached). */
uint8_t pca9555_get_addr(void);

uint8_t pca9555_read_input(i2c_port_t port, int high_port);
esp_err_t pca9555_read_input_ex(i2c_port_t port, int high_port, uint8_t* out);
/** @brief Read the output latch shadow of one port (no bus access). */
esp_err_t pca9555_get_output_latch(i2c_port_t port, int high_port, uint8_t* out);
/** @brief Write only the `mask` bits of one port's output latch. */
esp_err_t pca9555_set_value_masked(i2c_port_t port, uint8_t mask, uint8_t value, int high_port);
/** @brief Write only the `mask` bits of one port's direction register (1 = input). */
esp_err_t pca9555_set_config_masked(i2c_port_t port, uint8_t mask, uint8_t input_bits, int high_port);

#endif  // PCA9555_H
