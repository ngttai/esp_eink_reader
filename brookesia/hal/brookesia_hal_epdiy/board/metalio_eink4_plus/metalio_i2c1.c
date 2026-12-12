#include "metalio_i2c1.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"

/* brookesia_hal_epdiy: the stock driver created I2C1 here and owned its mutex. The bus now belongs to the
 * board layer; the lock (recursive) and the device cache come from brookesia_hal_metalio. */

static void* s_io_expander;

void metalio_io_set_expander(void* io_expander_handle) {
    __atomic_store_n(&s_io_expander, io_expander_handle, __ATOMIC_RELEASE);
}

void* metalio_io_expander(void) {
    return __atomic_load_n(&s_io_expander, __ATOMIC_ACQUIRE);
}

bool metalio_i2c1_lock(int timeout_ms) {
    return esp_metalio_i2c_bus_lock(timeout_ms);
}

void metalio_i2c1_unlock(void) {
    esp_metalio_i2c_bus_unlock();
}

esp_err_t metalio_i2c1_init(void) {
    i2c_master_bus_handle_t bus = NULL;
    if (metalio_io_expander() == NULL) return ESP_ERR_INVALID_STATE;
    return esp_metalio_i2c_bus_get_handle(&bus);
}

esp_err_t metalio_i2c1_device_locked(i2c_port_t port, uint8_t addr,
                                     i2c_master_dev_handle_t* device) {
    if (device == NULL || addr > 0x7f || port != I2C_NUM_1) return ESP_ERR_INVALID_ARG;
    *device = NULL;
    return esp_metalio_i2c_bus_get_device(addr, 0, device);
}

esp_err_t metalio_i2c1_probe_locked(i2c_port_t port, uint8_t addr, int timeout_ms) {
    if (port != I2C_NUM_1 || addr > 0x7f) return ESP_ERR_INVALID_ARG;
    return esp_metalio_i2c_bus_probe(addr, timeout_ms);
}

esp_err_t metalio_i2c1_transmit_locked(i2c_port_t port, uint8_t addr,
                                       const uint8_t* data, size_t len, int timeout_ms) {
    i2c_master_dev_handle_t device;
    esp_err_t err = metalio_i2c1_device_locked(port, addr, &device);
    return err == ESP_OK ? i2c_master_transmit(device, data, len, timeout_ms) : err;
}

esp_err_t metalio_i2c1_receive_locked(i2c_port_t port, uint8_t addr,
                                      uint8_t* data, size_t len, int timeout_ms) {
    i2c_master_dev_handle_t device;
    esp_err_t err = metalio_i2c1_device_locked(port, addr, &device);
    return err == ESP_OK ? i2c_master_receive(device, data, len, timeout_ms) : err;
}

esp_err_t metalio_i2c1_transmit_receive_locked(i2c_port_t port, uint8_t addr,
    const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len, int timeout_ms) {
    i2c_master_dev_handle_t device;
    esp_err_t err = metalio_i2c1_device_locked(port, addr, &device);
    return err == ESP_OK ? i2c_master_transmit_receive(device, tx, tx_len, rx, rx_len, timeout_ms) : err;
}

esp_err_t metalio_i2c1_write_reg_locked(i2c_port_t port, uint8_t addr, uint8_t reg,
    const uint8_t* data, size_t len, int timeout_ms) {
    if (len != 0 && data == NULL) return ESP_ERR_INVALID_ARG;
    i2c_master_dev_handle_t device;
    esp_err_t err = metalio_i2c1_device_locked(port, addr, &device);
    if (err != ESP_OK) return err;
    i2c_master_transmit_multi_buffer_info_t buffers[] = {
        {.write_buffer = &reg, .buffer_size = 1},
        {.write_buffer = data, .buffer_size = len},
    };
    return i2c_master_multi_buffer_transmit(device, buffers, len ? 2 : 1, timeout_ms);
}

esp_err_t metalio_i2c1_read_reg_stop_locked(i2c_port_t port, uint8_t addr, uint8_t reg,
    uint8_t* data, size_t len, int timeout_ms) {
    if (data == NULL || len == 0) return ESP_ERR_INVALID_ARG;
    esp_err_t err = metalio_i2c1_transmit_locked(port, addr, &reg, 1, timeout_ms);
    if (err == ESP_OK) err = metalio_i2c1_receive_locked(port, addr, data, len, timeout_ms);
    return err;
}
