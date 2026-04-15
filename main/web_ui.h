#pragma once

#include "esp_err.h"

typedef enum {
    UI_MODE_PROVISION,  /* AP mode: provision WiFi credentials */
    UI_MODE_CONTROL,    /* STA mode: control the light         */
} ui_mode_t;

/**
 * @brief Initialise LEDC peripheral for PWM light control.
 *        Must be called once before web_ui_start().
 */
void web_ui_light_init(void);

/**
 * @brief Start the HTTP server in the given mode.
 *        PROVISION registers /api/provision endpoint.
 *        CONTROL   registers /api/light/toggle and /api/light/brightness.
 */
esp_err_t web_ui_start(ui_mode_t mode);

/**
 * @brief Stop the HTTP server.
 */
esp_err_t web_ui_stop(void);
