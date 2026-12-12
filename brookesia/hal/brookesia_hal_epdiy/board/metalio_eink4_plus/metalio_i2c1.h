#pragma once

/* brookesia_hal_epdiy: the shared I2C1 bus and the TCA9555 are owned by the board layer (Board Manager device
 * `io_expander`, component brookesia_hal_metalio). These wrappers forward to it. */

#include <driver/i2c_master.h>
#include <esp_err.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Set (or clear with NULL) the `io_expander` device handle; call before epd_init(). */
void metalio_io_set_expander(void* io_expander_handle);
/** @return The `io_expander` handle, or NULL. */
void* metalio_io_expander(void);

/* Shared bus lock (recursive). All *_locked calls require it. */
bool metalio_i2c1_lock(int timeout_ms);
void metalio_i2c1_unlock(void);
/** @return ESP_OK when the expander handle is set and the bus is attached. */
esp_err_t metalio_i2c1_init(void);
esp_err_t metalio_i2c1_device_locked(i2c_port_t port, uint8_t addr,
                                     i2c_master_dev_handle_t* device);
esp_err_t metalio_i2c1_probe_locked(i2c_port_t port, uint8_t addr, int timeout_ms);
esp_err_t metalio_i2c1_transmit_locked(i2c_port_t port, uint8_t addr,
                                       const uint8_t* data, size_t len, int timeout_ms);
esp_err_t metalio_i2c1_receive_locked(i2c_port_t port, uint8_t addr,
                                      uint8_t* data, size_t len, int timeout_ms);
esp_err_t metalio_i2c1_transmit_receive_locked(i2c_port_t port, uint8_t addr,
    const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len, int timeout_ms);
esp_err_t metalio_i2c1_write_reg_locked(i2c_port_t port, uint8_t addr, uint8_t reg,
    const uint8_t* data, size_t len, int timeout_ms);
/* STOP between pointer write and receive, as required by existing TPS/TCA calls. */
esp_err_t metalio_i2c1_read_reg_stop_locked(i2c_port_t port, uint8_t addr, uint8_t reg,
    uint8_t* data, size_t len, int timeout_ms);

#ifdef __cplusplus
}
#endif
