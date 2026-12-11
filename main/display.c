#include "display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define LCD_WIDTH 320
#define LCD_HEIGHT 240
#define STRIP_HEIGHT 16
#define LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)

#define LCD_PIN_MOSI 13
#define LCD_PIN_SCLK 14
#define LCD_PIN_CS 15
#define LCD_PIN_DC 2
#define LCD_PIN_BACKLIGHT 21
#define TOUCH_PIN_IRQ 36

#define COLOR_BLACK 0x0000
#define COLOR_PANEL 0x1082
#define COLOR_CARD 0x18E3
#define COLOR_WHITE 0xFFFF
#define COLOR_MUTED 0x9CF3
#define COLOR_GREEN 0x47E8
#define COLOR_CYAN 0x5DFF
#define COLOR_BLUE 0x34BF
#define COLOR_YELLOW 0xFEC0
#define COLOR_RED 0xF986
#define COLOR_GRID 0x2945

static const char *TAG = "solar_display";
static esp_lcd_panel_io_handle_t s_panel_io;
static SemaphoreHandle_t s_color_done;
static uint16_t s_strip[LCD_WIDTH * STRIP_HEIGHT] __attribute__((aligned(4)));
static int s_strip_y;
static uint8_t s_touch_low_samples;
static bool s_touch_latched;

static const uint8_t s_font[36][5] = {
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, {0x7F, 0x49, 0x49, 0x49, 0x36},
    {0x3E, 0x41, 0x41, 0x41, 0x22}, {0x7F, 0x41, 0x41, 0x22, 0x1C},
    {0x7F, 0x49, 0x49, 0x49, 0x41}, {0x7F, 0x09, 0x09, 0x09, 0x01},
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, {0x7F, 0x08, 0x08, 0x08, 0x7F},
    {0x00, 0x41, 0x7F, 0x41, 0x00}, {0x20, 0x40, 0x41, 0x3F, 0x01},
    {0x7F, 0x08, 0x14, 0x22, 0x41}, {0x7F, 0x40, 0x40, 0x40, 0x40},
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, {0x7F, 0x04, 0x08, 0x10, 0x7F},
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, {0x7F, 0x09, 0x09, 0x09, 0x06},
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, {0x7F, 0x09, 0x19, 0x29, 0x46},
    {0x46, 0x49, 0x49, 0x49, 0x31}, {0x01, 0x01, 0x7F, 0x01, 0x01},
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, {0x1F, 0x20, 0x40, 0x20, 0x1F},
    {0x3F, 0x40, 0x38, 0x40, 0x3F}, {0x63, 0x14, 0x08, 0x14, 0x63},
    {0x07, 0x08, 0x70, 0x08, 0x07}, {0x61, 0x51, 0x49, 0x45, 0x43},
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, {0x00, 0x42, 0x7F, 0x40, 0x00},
    {0x42, 0x61, 0x51, 0x49, 0x46}, {0x21, 0x41, 0x45, 0x4B, 0x31},
    {0x18, 0x14, 0x12, 0x7F, 0x10}, {0x27, 0x45, 0x45, 0x45, 0x39},
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, {0x01, 0x71, 0x09, 0x05, 0x03},
    {0x36, 0x49, 0x49, 0x49, 0x36}, {0x06, 0x49, 0x49, 0x29, 0x1E},
};

static bool lcd_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                 esp_lcd_panel_io_event_data_t *event_data,
                                 void *user_ctx)
{
    (void)panel_io;
    (void)event_data;
    (void)user_ctx;
    BaseType_t higher_priority_task_woken = pdFALSE;
    xSemaphoreGiveFromISR(s_color_done, &higher_priority_task_woken);
    return higher_priority_task_woken == pdTRUE;
}

static void lcd_command(uint8_t command, const uint8_t *parameters,
                        size_t parameter_count)
{
    ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(s_panel_io, command,
                                               parameters, parameter_count));
}

static void lcd_set_window(int x1, int y1, int x2, int y2)
{
    uint8_t columns[] = {
        (uint8_t)(x1 >> 8), (uint8_t)x1, (uint8_t)(x2 >> 8), (uint8_t)x2
    };
    uint8_t rows[] = {
        (uint8_t)(y1 >> 8), (uint8_t)y1, (uint8_t)(y2 >> 8), (uint8_t)y2
    };
    lcd_command(0x2A, columns, sizeof(columns));
    lcd_command(0x2B, rows, sizeof(rows));
}

static void init_ili9341(void)
{
    static const uint8_t power1[] = {0x23};
    static const uint8_t power2[] = {0x10};
    static const uint8_t vcom1[] = {0x3E, 0x28};
    static const uint8_t vcom2[] = {0x86};
    static const uint8_t memory_access[] = {0x28};
    static const uint8_t pixel_format[] = {0x55};
    static const uint8_t frame_rate[] = {0x00, 0x18};
    static const uint8_t display_function[] = {0x08, 0x82, 0x27};
    static const uint8_t gamma[] = {0x01};
    static const uint8_t positive_gamma[] = {
        0x0F, 0x31, 0x2B, 0x0C, 0x0E, 0x08, 0x4E, 0xF1,
        0x37, 0x07, 0x10, 0x03, 0x0E, 0x09, 0x00
    };
    static const uint8_t negative_gamma[] = {
        0x00, 0x0E, 0x14, 0x03, 0x11, 0x07, 0x31, 0xC1,
        0x48, 0x08, 0x0F, 0x0C, 0x31, 0x36, 0x0F
    };
    static const uint8_t power_sequence[] = {0x00, 0xAA, 0xE0};
    static const uint8_t pump_ratio[] = {0x20};
    static const uint8_t timing1[] = {0x85, 0x01, 0x79};
    static const uint8_t timing2[] = {0x39, 0x2C, 0x00, 0x34, 0x02};
    static const uint8_t timing3[] = {0x00, 0x00};
    static const uint8_t entry_mode[] = {0x07};
    static const uint8_t interface_control[] = {0x01, 0x00, 0x00};

    lcd_command(0x01, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd_command(0xCF, power_sequence, sizeof(power_sequence));
    lcd_command(0xED, (const uint8_t[]){0x67, 0x03, 0x12, 0x81}, 4);
    lcd_command(0xE8, timing1, sizeof(timing1));
    lcd_command(0xCB, timing2, sizeof(timing2));
    lcd_command(0xF7, pump_ratio, sizeof(pump_ratio));
    lcd_command(0xEA, timing3, sizeof(timing3));
    lcd_command(0xC0, power1, sizeof(power1));
    lcd_command(0xC1, power2, sizeof(power2));
    lcd_command(0xC5, vcom1, sizeof(vcom1));
    lcd_command(0xC7, vcom2, sizeof(vcom2));
    lcd_command(0x36, memory_access, sizeof(memory_access));
    lcd_command(0x3A, pixel_format, sizeof(pixel_format));
    lcd_command(0xB1, frame_rate, sizeof(frame_rate));
    lcd_command(0xB6, display_function, sizeof(display_function));
    lcd_command(0xF2, gamma, sizeof(gamma));
    lcd_command(0x26, (const uint8_t[]){0x01}, 1);
    lcd_command(0xE0, positive_gamma, sizeof(positive_gamma));
    lcd_command(0xE1, negative_gamma, sizeof(negative_gamma));
    lcd_command(0xB7, entry_mode, sizeof(entry_mode));
    lcd_command(0xF6, interface_control, sizeof(interface_control));
    lcd_command(0x11, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd_command(0x29, NULL, 0);
}

esp_err_t solar_display_init(void)
{
    const gpio_config_t touch_config = {
        .pin_bit_mask = 1ULL << TOUCH_PIN_IRQ,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&touch_config), TAG,
                        "Could not configure touchscreen interrupt");

    const spi_bus_config_t bus_config = {
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = LCD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_WIDTH * STRIP_HEIGHT * sizeof(uint16_t),
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_CH_AUTO),
                        TAG, "Could not initialize LCD SPI bus");

    s_color_done = xSemaphoreCreateBinary();
    if (s_color_done == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 1,
        .on_color_trans_done = lcd_color_trans_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(
                            (esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_config,
                            &s_panel_io),
                        TAG, "Could not create LCD panel IO");

    ESP_RETURN_ON_ERROR(gpio_set_direction(LCD_PIN_BACKLIGHT, GPIO_MODE_OUTPUT),
                        TAG, "Could not configure LCD backlight");
    ESP_RETURN_ON_ERROR(gpio_set_level(LCD_PIN_BACKLIGHT, 1),
                        TAG, "Could not enable LCD backlight");

    init_ili9341();
    ESP_LOGI(TAG, "ILI9341 display initialized");
    return ESP_OK;
}

bool solar_display_poll_touch(void)
{
    if (gpio_get_level(TOUCH_PIN_IRQ) == 0) {
        if (s_touch_low_samples < 2) {
            ++s_touch_low_samples;
        }
        if (s_touch_low_samples >= 2 && !s_touch_latched) {
            s_touch_latched = true;
            return true;
        }
    } else {
        s_touch_low_samples = 0;
        s_touch_latched = false;
    }
    return false;
}

static inline void set_pixel(int x, int y, uint16_t color)
{
    if (x < 0 || x >= LCD_WIDTH || y < s_strip_y ||
        y >= s_strip_y + STRIP_HEIGHT || y >= LCD_HEIGHT) {
        return;
    }
    uint16_t swapped = (uint16_t)((color << 8) | (color >> 8));
    s_strip[(y - s_strip_y) * LCD_WIDTH + x] = swapped;
}

static void fill_rect(int x, int y, int width, int height, uint16_t color)
{
    int right = x + width;
    int bottom = y + height;
    for (int py = y; py < bottom; ++py) {
        for (int px = x; px < right; ++px) {
            set_pixel(px, py, color);
        }
    }
}

static void draw_line(int x0, int y0, int x1, int y1, uint16_t color)
{
    int dx = abs(x1 - x0);
    int sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0);
    int sy = y0 < y1 ? 1 : -1;
    int error = dx + dy;

    while (true) {
        set_pixel(x0, y0, color);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int twice_error = 2 * error;
        if (twice_error >= dy) {
            error += dy;
            x0 += sx;
        }
        if (twice_error <= dx) {
            error += dx;
            y0 += sy;
        }
    }
}

static const uint8_t *glyph_for(char character, uint8_t punctuation[5])
{
    if (character >= 'a' && character <= 'z') {
        character = (char)(character - 'a' + 'A');
    }
    if (character >= 'A' && character <= 'Z') {
        return s_font[character - 'A'];
    }
    if (character >= '0' && character <= '9') {
        return s_font[26 + character - '0'];
    }
    memset(punctuation, 0, 5);
    switch (character) {
    case '.': punctuation[2] = 0x60; break;
    case ':': punctuation[2] = 0x36; break;
    case '-': punctuation[1] = 0x08; punctuation[2] = 0x08; punctuation[3] = 0x08; break;
    case '/': punctuation[0] = 0x60; punctuation[1] = 0x18; punctuation[2] = 0x06; break;
    case '+': punctuation[1] = 0x08; punctuation[2] = 0x1C; punctuation[3] = 0x08; break;
    case '%': punctuation[0] = 0x63; punctuation[1] = 0x13; punctuation[2] = 0x08; punctuation[3] = 0x64; punctuation[4] = 0x63; break;
    case '?': punctuation[0] = 0x02; punctuation[1] = 0x01; punctuation[2] = 0x51; punctuation[3] = 0x09; punctuation[4] = 0x06; break;
    default: break;
    }
    return punctuation;
}

static void draw_text(int x, int y, const char *text, uint16_t color, int scale)
{
    for (const char *current = text; *current != '\0'; ++current) {
        uint8_t punctuation[5];
        const uint8_t *glyph = glyph_for(*current, punctuation);
        for (int column = 0; column < 5; ++column) {
            for (int row = 0; row < 7; ++row) {
                if ((glyph[column] & (1U << row)) != 0) {
                    fill_rect(x + column * scale, y + row * scale,
                              scale, scale, color);
                }
            }
        }
        x += 6 * scale;
    }
}

static void draw_card(int x, int y, const char *label, const char *value,
                      uint16_t accent)
{
    fill_rect(x, y, 145, 43, COLOR_CARD);
    fill_rect(x, y, 3, 43, accent);
    draw_text(x + 9, y + 5, label, COLOR_MUTED, 1);
    draw_text(x + 9, y + 19, value, COLOR_WHITE, 2);
}

static void draw_chart(const int32_t *samples, size_t sample_count,
                       size_t oldest_sample)
{
    const int left = 35;
    const int right = 309;
    const int top = 151;
    const int bottom = 211;
    int32_t maximum = 0;

    for (size_t i = 0; i < sample_count; ++i) {
        size_t index = (oldest_sample + i) % SOLAR_CHART_SAMPLE_COUNT;
        if (samples[index] > maximum) {
            maximum = samples[index];
        }
    }
    if (maximum < 100) {
        maximum = 100;
    } else {
        maximum = ((maximum + 99) / 100) * 100;
    }

    draw_line(left, top, right, top, COLOR_GRID);
    draw_line(left, (top + bottom) / 2, right, (top + bottom) / 2, COLOR_GRID);
    draw_line(left, bottom, right, bottom, COLOR_GRID);
    draw_line(left, top, left, bottom, COLOR_MUTED);
    draw_line(left, bottom, right, bottom, COLOR_MUTED);

    char maximum_label[16];
    if (maximum >= 1000) {
        snprintf(maximum_label, sizeof(maximum_label), "%.1fK",
                 maximum / 1000.0f);
    } else {
        snprintf(maximum_label, sizeof(maximum_label), "%ld",
                 (long)maximum);
    }
    draw_text(3, top, maximum_label, COLOR_MUTED, 1);
    draw_text(19, bottom - 3, "0", COLOR_MUTED, 1);
    draw_text(left, 221, "24H", COLOR_MUTED, 1);
    draw_text(164, 221, "12H", COLOR_MUTED, 1);
    draw_text(285, 221, "NOW", COLOR_MUTED, 1);

    if (sample_count == 0) {
        draw_text(92, 176, "WAITING FOR DATA", COLOR_MUTED, 1);
        return;
    }

    bool have_previous = false;
    int previous_x = 0;
    int previous_y = 0;
    for (size_t i = 0; i < sample_count; ++i) {
        size_t index = (oldest_sample + i) % SOLAR_CHART_SAMPLE_COUNT;
        int slot = SOLAR_CHART_SAMPLE_COUNT - (int)sample_count + (int)i;
        int x = left + slot * (right - left) / (SOLAR_CHART_SAMPLE_COUNT - 1);
        int32_t power = samples[index] < 0 ? 0 : samples[index];
        int y = bottom - (int)((int64_t)power * (bottom - top) / maximum);
        if (y < top) {
            y = top;
        }
        if (have_previous) {
            draw_line(previous_x, previous_y, x, y, COLOR_GREEN);
        }
        fill_rect(x - 1, y - 1, 3, 3, COLOR_CYAN);
        previous_x = x;
        previous_y = y;
        have_previous = true;
    }
}

static void render_scene(const solar_display_data_t *data,
                         const int32_t *samples, size_t sample_count,
                         size_t oldest_sample, solar_display_page_t page)
{
    char value[24];

    if (page == SOLAR_DISPLAY_PAGE_NETWORK) {
        draw_text(12, 7, "NETWORK", COLOR_WHITE, 2);
        draw_text(249, 11, "DEVICE", COLOR_CYAN, 1);

        fill_rect(12, 35, 296, 67, COLOR_CARD);
        draw_text(24, 46, "WI-FI SSID", COLOR_MUTED, 1);
        draw_text(24, 65,
                  data->wifi_ssid[0] ? data->wifi_ssid : "NOT CONNECTED",
                  COLOR_WHITE, 2);

        fill_rect(12, 112, 296, 67, COLOR_CARD);
        draw_text(24, 123, "IP ADDRESS", COLOR_MUTED, 1);
        draw_text(24, 142,
                  data->ip_address[0] ? data->ip_address : "NOT AVAILABLE",
                  COLOR_CYAN, 2);

        fill_rect(40, 190, 240, 40,
                  data->portal_active ? COLOR_GREEN : COLOR_BLUE);
        if (data->portal_active) {
            snprintf(value, sizeof(value), "PORTAL %u:%02u",
                     (unsigned)(data->portal_remaining_seconds / 60),
                     (unsigned)(data->portal_remaining_seconds % 60));
        } else {
            snprintf(value, sizeof(value), "ENABLE WEB PAGE");
        }
        draw_text(72, 204, value, COLOR_WHITE, 2);
        draw_text(112, 231, "TAP TO SWITCH", COLOR_MUTED, 1);
        return;
    }

    if (page == SOLAR_DISPLAY_PAGE_STRINGS) {
        draw_text(12, 7, "INVERTER STRINGS", COLOR_WHITE, 2);
        draw_text(249, 11, data->dtu_online ? "ONLINE" : "OFFLINE",
                  data->dtu_online ? COLOR_GREEN : COLOR_YELLOW, 1);
        draw_text(80, 31, "POWER W", COLOR_MUTED, 1);
        draw_text(151, 31, "DAY WH", COLOR_MUTED, 1);
        draw_text(228, 31, "TOTAL KWH", COLOR_MUTED, 1);

        static const uint16_t accents[SOLAR_INVERTER_STRING_COUNT] = {
            COLOR_GREEN, COLOR_CYAN, COLOR_YELLOW, COLOR_BLUE
        };
        for (size_t i = 0; i < SOLAR_INVERTER_STRING_COUNT; ++i) {
            const solar_inverter_string_data_t *string = &data->strings[i];
            int y = 47 + (int)i * 38;
            fill_rect(10, y, 300, 35, COLOR_CARD);
            fill_rect(10, y, 3, 35, accents[i]);

            snprintf(value, sizeof(value), "STRING %u", (unsigned)(i + 1));
            draw_text(18, y + 13, value, COLOR_MUTED, 1);

            if (string->has_power) {
                snprintf(value, sizeof(value), "%.0f", string->power_w);
            } else {
                snprintf(value, sizeof(value), "--");
            }
            draw_text(84, y + 11, value, COLOR_WHITE, 2);

            if (string->has_yield_day) {
                if (string->yield_day_wh >= 1000.0f) {
                    snprintf(value, sizeof(value), "%.1fK",
                             string->yield_day_wh / 1000.0f);
                } else {
                    snprintf(value, sizeof(value), "%.0f",
                             string->yield_day_wh);
                }
            } else {
                snprintf(value, sizeof(value), "--");
            }
            draw_text(157, y + 11, value, COLOR_WHITE, 2);

            if (string->has_yield_total) {
                if (string->yield_total_kwh >= 10000.0f) {
                    snprintf(value, sizeof(value), "%.1fK",
                             string->yield_total_kwh / 1000.0f);
                } else {
                    snprintf(value, sizeof(value), "%.1f",
                             string->yield_total_kwh);
                }
            } else {
                snprintf(value, sizeof(value), "--");
            }
            draw_text(239, y + 11, value, COLOR_WHITE, 2);
        }
        draw_text(112, 221, "TAP TO SWITCH", COLOR_MUTED, 1);
        return;
    }

    draw_text(12, 7, "SOLAR OVERVIEW", COLOR_WHITE, 2);
    draw_text(249, 11, data->dtu_online ? "ONLINE" : "OFFLINE",
              data->dtu_online ? COLOR_GREEN : COLOR_YELLOW, 1);

    if (data->has_readings) {
        snprintf(value, sizeof(value), "%.1f KWH", data->yield_total_kwh);
    } else {
        snprintf(value, sizeof(value), "-- KWH");
    }
    draw_card(12, 28, "YIELD TOTAL", value, COLOR_GREEN);

    if (data->has_readings) {
        if (data->yield_day_wh >= 1000.0f) {
            snprintf(value, sizeof(value), "%.1f KWH",
                     data->yield_day_wh / 1000.0f);
        } else {
            snprintf(value, sizeof(value), "%.0f WH", data->yield_day_wh);
        }
    } else {
        snprintf(value, sizeof(value), "-- WH");
    }
    draw_card(165, 28, "YIELD TODAY", value, COLOR_YELLOW);

    if (data->has_grid_power) {
        snprintf(value, sizeof(value), "%+.0f W", data->grid_power_w);
    } else {
        snprintf(value, sizeof(value), "N/A");
    }
    draw_card(12, 77, "GRID POWER", value, COLOR_BLUE);

    if (data->has_readings) {
        snprintf(value, sizeof(value), "%.0f W", data->inverter_power_w);
    } else {
        snprintf(value, sizeof(value), "-- W");
    }
    draw_card(165, 77, "INVERTER POWER", value, COLOR_CYAN);

    draw_text(12, 129, "INVERTER OUTPUT 24H", COLOR_WHITE, 1);
    draw_chart(samples, sample_count, oldest_sample);
    draw_text(112, 231, "TAP FOR STRINGS", COLOR_MUTED, 1);
}

static esp_err_t flush_strip(int y)
{
    lcd_set_window(0, y, LCD_WIDTH - 1, y + STRIP_HEIGHT - 1);
    esp_err_t err = esp_lcd_panel_io_tx_color(
        s_panel_io, 0x2C, s_strip, sizeof(s_strip));
    if (err != ESP_OK) {
        return err;
    }
    if (xSemaphoreTake(s_color_done, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t solar_display_render(const solar_display_data_t *data,
                              const int32_t *samples,
                              size_t sample_count,
                              size_t oldest_sample,
                              solar_display_page_t page)
{
    if (data == NULL || (sample_count > 0 && samples == NULL) ||
        sample_count > SOLAR_CHART_SAMPLE_COUNT ||
        (page != SOLAR_DISPLAY_PAGE_OVERVIEW &&
         page != SOLAR_DISPLAY_PAGE_STRINGS &&
         page != SOLAR_DISPLAY_PAGE_NETWORK)) {
        return ESP_ERR_INVALID_ARG;
    }

    for (int y = 0; y < LCD_HEIGHT; y += STRIP_HEIGHT) {
        s_strip_y = y;
        for (size_t i = 0; i < LCD_WIDTH * STRIP_HEIGHT; ++i) {
            s_strip[i] = (uint16_t)((COLOR_BLACK << 8) | (COLOR_BLACK >> 8));
        }
        render_scene(data, samples, sample_count, oldest_sample, page);
        esp_err_t err = flush_strip(y);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
