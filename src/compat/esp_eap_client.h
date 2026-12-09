// Local shim for esp_eap_client.h, which is missing from this PlatformIO
// Arduino-ESP32 framework package (packaging gap in the wpa_suppliant component).
// Declares only the WPA-Enterprise EAP helpers used by the firmware.
#ifndef ESP_EAP_CLIENT_H
#define ESP_EAP_CLIENT_H

#include "esp_err.h"
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief  Set the EAP identity for WPA-Enterprise (PEAP) connections.
 * @param  identity: pointer to identity string
 * @param  len:      length of identity in bytes
 * @return ESP_OK on success
 */
esp_err_t esp_eap_client_set_identity(const uint8_t *identity, size_t len);

/**
 * @brief  Set the EAP username for WPA-Enterprise (PEAP) connections.
 * @param  username: pointer to username string
 * @param  len:      length of username in bytes
 * @return ESP_OK on success
 */
esp_err_t esp_eap_client_set_username(const uint8_t *username, size_t len);

/**
 * @brief  Set the EAP password for WPA-Enterprise (PEAP) connections.
 * @param  password: pointer to password string
 * @param  len:      length of password in bytes
 * @return ESP_OK on success
 */
esp_err_t esp_eap_client_set_password(const uint8_t *password, size_t len);

#ifdef __cplusplus
}
#endif

#endif // ESP_EAP_CLIENT_H
