// SPDX-License-Identifier: MIT
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_IDF_TARGET_ESP32C2 1
enum { UART_NUM_1 = 1, GPIO_NUM_2 = 2, GPIO_NUM_3 = 3 };

typedef int esp_err_t;
enum {
    ESP_OK, ESP_ERR_INVALID_STATE, ESP_ERR_NO_MEM,
    UART_DATA_8_BITS, UART_PARITY_EVEN, UART_STOP_BITS_1,
    UART_HW_FLOWCTRL_DISABLE, UART_SCLK_DEFAULT, UART_PIN_NO_CHANGE,
    UART_DATA, UART_BREAK, UART_PARITY_ERR, UART_FRAME_ERR, UART_FIFO_OVF,
    UART_BUFFER_FULL,
};
typedef struct {
    int baud_rate, data_bits, parity, stop_bits, flow_ctrl, source_clk;
} uart_config_t;
typedef struct { int type; size_t size; } uart_event_t;

typedef unsigned TickType_t;
typedef void *QueueHandle_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) ((ms) / 10u)

enum { UART_STATUS, UART_INT_RAW, UART_INT_ENA };
#define UART_STATUS_REG(port) ((void)(port), UART_STATUS)
#define UART_INT_RAW_REG(port) ((void)(port), UART_INT_RAW)
#define UART_INT_ENA_REG(port) ((void)(port), UART_INT_ENA)
#define UART_RXFIFO_CNT 0xffu
#define UART_FRM_ERR_INT_ENA_M (1u << 3)
#define REG_GET_FIELD(reg, field) (REG_READ(reg) & (field))
unsigned REG_READ(unsigned reg);

int64_t esp_timer_get_time(void);
TickType_t xTaskGetTickCount(void);
void vTaskDelay(TickType_t ticks);
unsigned uxTaskGetStackHighWaterMark(void *task);
int xTaskCreate(void (*task)(void *), const char *name, unsigned stack,
                void *arg, unsigned priority, void *handle);
int xQueueReceive(QueueHandle_t queue, uart_event_t *event, TickType_t ticks);

bool uart_is_driver_installed(int port);
esp_err_t uart_param_config(int port, const uart_config_t *cfg);
esp_err_t gpio_set_level(int pin, int level);
esp_err_t gpio_pullup_en(int pin);
esp_err_t uart_set_pin(int port, int tx, int rx, int rts, int cts);
esp_err_t uart_driver_install(int port, int rx, int tx, int queue_size,
                             QueueHandle_t *events, int flags);
esp_err_t uart_enable_intr_mask(int port, unsigned mask);
esp_err_t uart_driver_delete(int port);
esp_err_t uart_get_buffered_data_len(int port, size_t *buffered);
int uart_write_bytes(int port, const void *bytes, size_t count);
int uart_read_bytes(int port, void *bytes, size_t count, TickType_t ticks);
