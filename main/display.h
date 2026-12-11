#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define SOLAR_CHART_SAMPLE_COUNT 288
#define SOLAR_INVERTER_STRING_COUNT 4

typedef enum {
    SOLAR_DISPLAY_PAGE_OVERVIEW,
    SOLAR_DISPLAY_PAGE_STRINGS,
    SOLAR_DISPLAY_PAGE_NETWORK
} solar_display_page_t;

typedef struct {
    bool has_power;
    bool has_yield_day;
    bool has_yield_total;
    float power_w;
    float yield_day_wh;
    float yield_total_kwh;
} solar_inverter_string_data_t;

typedef struct {
    bool dtu_online;
    bool has_readings;
    bool has_grid_power;
    float yield_total_kwh;
    float yield_day_wh;
    float inverter_power_w;
    float grid_power_w;
    char wifi_ssid[33];
    char ip_address[16];
    bool portal_active;
    int portal_remaining_seconds;
    solar_inverter_string_data_t strings[SOLAR_INVERTER_STRING_COUNT];
} solar_display_data_t;

esp_err_t solar_display_init(void);
bool solar_display_poll_touch(void);
esp_err_t solar_display_render(const solar_display_data_t *data,
                              const int32_t *samples,
                              size_t sample_count,
                              size_t oldest_sample,
                              solar_display_page_t page);
