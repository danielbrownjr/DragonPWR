// SPDX-License-Identifier: MIT
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dp_board.h"
#include "dp_meter.h"
#include "dp_meter_json.h"
#include "meter_task_sdk.h"

enum fault {
    CLEAN, LATE, PARTIAL, DROP, CHECKSUM, MISMATCH, FIFO, RING_ERROR, BUDGET, LIVENESS
};

typedef struct {
    uint8_t reg, width;
    uint32_t value;
} reading_t;

/* Physical order, independent of the production logical validity mask.
 * No write, reset or destructive-read register is permitted on the wire. */
static const reading_t acquisition[] = {
    {0x00, 2, 0x0a04}, {0x01, 2, 1}, {0x13, 2, 0x25}, {0x02, 2, 0x1234},
    {0x72, 2, 12000}, {0x70, 2, 30000}, {0x73, 2, 20000},
    {0x26, 3, 2000000}, {0x24, 3, 1000000}, {0x2c, 4, 0x01234567},
    {0x23, 2, 7457}, {0x00, 2, 0x0a04}, {0x01, 2, 1}, {0x02, 2, 0x1234},
    {0x13, 2, 0x25},
};

static enum fault fault;
static unsigned fault_position, pass, requests, drain_reads, total_requests;
static unsigned delay_calls, discarded, arrived, transaction_bytes, liveness_fresh;
static bool eligible, ring_query_error;
static TickType_t tick, last_eligible;
static uint8_t ring[256], fifo[16];
static size_t ring_head, ring_count, fifo_count;
static unsigned irq_enabled;
static struct {
    TickType_t at;
    uint8_t bytes[5];
    size_t count;
} incoming;
static dp_meter_diag_t failed;
static unsigned expected_discard;
static void (*task_entry)(void *);
static jmp_buf end_task;

static void deliver(const uint8_t *bytes, size_t count)
{
    assert(count <= sizeof(ring) - ring_count);
    for (size_t i = 0; i < count; ++i) {
        ring[(ring_head + ring_count) % sizeof(ring)] = bytes[i];
        ++ring_count;
    }
    arrived += (unsigned)count;
}

static void advance(TickType_t to)
{
    if (incoming.count && incoming.at <= to) {
        deliver(incoming.bytes, incoming.count);
        incoming.count = 0;
    }
    tick = to;
}

static uint32_t current_value(void)
{
    /* Change every sweep so replaying an old sample cannot satisfy FRESH. */
    return acquisition[8].value + 1234u * pass;
}

int uart_write_bytes(int port, const void *bytes, size_t count)
{
    const uint8_t *request = bytes;
    assert(port == DP_METER_UART);
    assert(eligible && requests < sizeof(acquisition) / sizeof(acquisition[0]));
    assert(count == 2 && request[0] == 0xa5);
    const reading_t reading = acquisition[requests];
    assert(request[1] == reading.reg);
    if (!requests && fault != LIVENESS) {
        assert(ring_count == 0 && fifo_count == 0 && !ring_query_error &&
               "RX must be verified empty before sending");
    }
    ++requests;
    ++total_requests;

    uint8_t frame[5];
    uint32_t value = reading.reg == 0x24 ? current_value() : reading.value;
    if (fault == MISMATCH && pass == 2 && requests == 15) value ^= 1;
    uint8_t sum = (uint8_t)(request[0] + request[1]);
    for (size_t i = 0; i < reading.width; ++i) {
        frame[i] = (uint8_t)(value >> (8 * (reading.width - 1 - i)));
        sum = (uint8_t)(sum + frame[i]);
    }
    frame[reading.width] = (uint8_t)~sum;
    const size_t length = reading.width + 1u;

    // Sending takes time on the wire, even if the prior read returned from backlog.
    advance(tick + 1);
    assert(incoming.count == 0);
    if (pass == 2 && requests == fault_position && fault != CLEAN && fault != MISMATCH) {
        switch (fault) {
        case DROP: case FIFO: case RING_ERROR: case BUDGET:
            return (int)count;
        case CHECKSUM:
            frame[length - 1] ^= 1;
            break;
        case LATE: case PARTIAL: case LIVENESS: {
            size_t prefix = fault == PARTIAL ? 1u : 0u;
            if (prefix) deliver(frame, prefix);
            incoming.at = tick + pdMS_TO_TICKS(40);
            incoming.count = length - prefix;
            memcpy(incoming.bytes, frame + prefix, incoming.count);
            expected_discard = (unsigned)incoming.count;
            return (int)count;
        }
        default:
            assert(false);
        }
    }
    incoming.at = tick + 1;
    incoming.count = length;
    memcpy(incoming.bytes, frame, length);
    return (int)count;
}

int uart_read_bytes(int port, void *bytes, size_t count, TickType_t ticks)
{
    assert(port == DP_METER_UART);
    if (ticks == 0) {
        assert(!requests && count == 32);
        assert(++drain_reads <= 8 && "drain must remain bounded");
    } else {
        assert(ticks == pdMS_TO_TICKS(30));
        assert(count == acquisition[requests - 1].width + 1u);
        const TickType_t deadline = tick + ticks;
        if (ring_count < count && incoming.count && incoming.at <= deadline)
            advance(incoming.at);
        if (ring_count < count) advance(deadline);
    }
    const size_t taken = count < ring_count ? count : ring_count;
    for (size_t i = 0; i < taken; ++i) {
        ((uint8_t *)bytes)[i] = ring[ring_head];
        ring_head = (ring_head + 1) % sizeof(ring);
    }
    ring_count -= taken;
    if (ticks == 0) discarded += (unsigned)taken;
    else transaction_bytes += (unsigned)taken;
    return (int)taken;
}

esp_err_t uart_get_buffered_data_len(int port, size_t *buffered)
{
    assert(port == DP_METER_UART);
    if (ring_query_error) return ESP_ERR_INVALID_STATE;
    *buffered = ring_count;
    return ESP_OK;
}

unsigned REG_READ(unsigned reg)
{
    if (reg == UART_STATUS) return (unsigned)fifo_count;
    return reg == UART_INT_ENA ? irq_enabled : 0;
}

static void check_invalid(dp_meter_snapshot_t snapshot)
{
    assert(snapshot.status == DP_METER_INVALID);
    cJSON *json = dp_meter_json(&snapshot);
    assert(json);
    const char *status = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "status"));
    assert(status && strcmp(status, "invalid") == 0);
    const char *fields[] = {"voltage", "current", "power", "frequency", "energy"};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        assert(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(json, fields[i])));
    assert(!cJSON_HasObjectItem(json, "raw"));
    cJSON_Delete(json);
}

static void check_fresh(dp_meter_snapshot_t snapshot, dp_meter_diag_t diag)
{
    assert(snapshot.status == DP_METER_FRESH && "healthy replies must restore freshness");
    assert(requests == 15 && diag.sweep.valid_mask == 0x7fff && !diag.sweep.mismatch_mask);
    assert(snapshot.current_raw == current_value());
    assert(snapshot.sampled_us == diag.completed_us && snapshot.sampled_us == diag.success_us);
    assert(diag.attempt_us < diag.completed_us);
    const dp_meter_values_t values = dp_meter_values(&snapshot);
    assert(!values.voltage_reason && !values.current_reason &&
           !values.power_reason && !values.frequency_reason);
}

static void check_failed(dp_meter_snapshot_t snapshot, dp_meter_diag_t diag)
{
    check_invalid(snapshot);
    assert(diag.sweeps == 2 && diag.successful_sweeps == 1);
    assert(!drain_reads && !diag.resync_attempts && !diag.resync_deferred);
    assert(diag.failure_us == snapshot.sampled_us);
    if (fault == MISMATCH) {
        assert(requests == 15 && diag.sweep.valid_mask == 0x7fff);
        assert(diag.config_mismatches == 1 && diag.sweep.mismatch_mask == 8);
        assert(diag.transaction_counts[DP_METER_TX_OK] == 30 && !diag.failed_read_index);
        return;
    }
    assert(requests == fault_position && diag.failed_read_index == fault_position);
    assert(diag.last_failure.reg == acquisition[fault_position - 1].reg);
    const dp_meter_tx_result_t result = fault == CHECKSUM ? DP_METER_TX_CHECKSUM :
                                      fault == PARTIAL ? DP_METER_TX_LENGTH : DP_METER_TX_TIMEOUT;
    assert(diag.last_failure.result == result && diag.transaction_counts[result] == 1);
    assert(diag.transaction_counts[DP_METER_TX_OK] == 15 + fault_position - 1);
    assert(diag.last_failure.received ==
           (fault == PARTIAL ? 1 : fault == CHECKSUM ? acquisition[fault_position - 1].width + 1 : 0));
    for (unsigned i = 0; i < 15; ++i) {
        assert(diag.position_attempts[i] == (i < fault_position ? 2u : 1u));
        assert(diag.position_timeouts[i] == (result == DP_METER_TX_TIMEOUT &&
                                              i + 1 == fault_position ? 1u : 0u));
    }
}

static void check_deferred(dp_meter_snapshot_t snapshot, dp_meter_diag_t diag,
                           unsigned deferrals)
{
    assert(!requests && total_requests == 15 + fault_position);
    check_invalid(snapshot);
    assert(snapshot.sampled_us == failed.failure_us);
    assert(diag.attempt_us == failed.attempt_us && diag.completed_us == failed.completed_us);
    assert(diag.success_us == failed.success_us && diag.failure_us == failed.failure_us);
    assert(diag.now_us > failed.now_us);
    assert(diag.sweeps == 2 && diag.successful_sweeps == 1);
    assert(diag.resync_attempts == deferrals && diag.resync_deferred == deferrals);
    assert(diag.resync_discarded_bytes == expected_discard);
    assert(drain_reads == (fault == BUDGET ? 8u : 1u));
    for (unsigned i = 0; i < DP_METER_TX_COUNT; ++i)
        assert(diag.transaction_counts[i] == failed.transaction_counts[i]);
}

static void check_pass(void)
{
    const dp_meter_snapshot_t snapshot = dp_meter_snapshot();
    const dp_meter_diag_t diag = dp_meter_diagnostics();
    assert(arrived == transaction_bytes + discarded + ring_count);
    assert(diag.resync_discarded_bytes == discarded);
    if (fault == CLEAN || pass == 1) {
        check_fresh(snapshot, diag);
        assert(!drain_reads && !diag.resync_attempts && !diag.resync_deferred);
        assert(diag.sweeps == pass && diag.successful_sweeps == pass);
        if (pass == 3) longjmp(end_task, 1);
        return;
    }
    if (pass == 2) {
        check_failed(snapshot, diag);
        failed = diag;
        if (fault == FIFO) {
            fifo_count = 2;
            fifo[0] = 0x91;
            fifo[1] = 0x92;
        } else if (fault == RING_ERROR) {
            ring_query_error = true;
        } else if (fault == BUDGET) {
            /* Exactly the maximum budget. Even with an empty ring afterward,
             * the drain has yet to observe a zero-length read. */
            const uint8_t backlog[256] = {0};
            deliver(backlog, sizeof(backlog));
            expected_discard = sizeof(backlog);
        }
        return;
    }
    if (fault == LIVENESS) {
        /* Observe real outcomes without enforcing the RX precondition so
         * unmodified D can continue and expose persistent misalignment. */
        if (snapshot.status == DP_METER_FRESH) {
            check_fresh(snapshot, diag);
            ++liveness_fresh;
        } else {
            check_invalid(snapshot);
        }
        if (pass == 8) {
            fprintf(stderr, "healthy-reply sweeps FRESH after one late reply: %u/6\n",
                    liveness_fresh);
            assert(liveness_fresh == 6);
            longjmp(end_task, 1);
        }
        return;
    }
    const unsigned deferrals = fault == BUDGET ? 1u :
                               (fault == FIFO || fault == RING_ERROR) ? 2u : 0u;
    if (pass <= 2 + deferrals) {
        check_deferred(snapshot, diag, pass - 2);
        if (pass == 2 + deferrals) {
            if (fault == FIFO) {
                deliver(fifo, fifo_count);
                expected_discard = (unsigned)fifo_count;
                fifo_count = 0;
            }
            ring_query_error = false;
        }
        return;
    }
    check_fresh(snapshot, diag);
    assert(diag.sweeps == 3 && diag.successful_sweeps == 2);
    assert(diag.success_us > failed.success_us);
    assert(diag.resync_attempts == (fault == MISMATCH ? 0u : deferrals + 1u));
    assert(diag.resync_deferred == deferrals && diag.resync_discarded_bytes == expected_discard);
    assert(drain_reads == (fault == MISMATCH ? 0u : expected_discard && fault != BUDGET ? 2u : 1u));
    for (unsigned i = 0; i < DP_METER_TX_COUNT; ++i)
        assert(diag.transaction_counts[i] == failed.transaction_counts[i] +
               (i == DP_METER_TX_OK ? 15u : 0u));
    assert(!ring_count && !fifo_count && !incoming.count);
    longjmp(end_task, 1);
}

/* The task runs once per case. Its own locals survive every simulated sleep.
 * Observe publications at the end of each eligible pass, without task hooks. */
TickType_t xTaskGetTickCount(void)
{
    if (tick - last_eligible >= pdMS_TO_TICKS(1000)) {
        eligible = true;
        last_eligible = tick;
        ++pass;
        requests = drain_reads = 0;
    }
    return tick;
}

void vTaskDelay(TickType_t ticks)
{
    assert(ticks == pdMS_TO_TICKS(500));
    assert(++delay_calls <= 24 && "task must reach the expected final pass");
    if (eligible) check_pass();
    eligible = false;
    advance(tick + ticks);
}

int64_t esp_timer_get_time(void) { return (int64_t)tick * 10000; }

unsigned uxTaskGetStackHighWaterMark(void *task)
{
    assert(!task);
    return 2048;
}

int xTaskCreate(void (*task)(void *), const char *name, unsigned stack,
                void *arg, unsigned priority, void *handle)
{
    assert(task && strcmp(name, "dp_meter") == 0 && stack && priority && !arg && !handle);
    task_entry = task;
    return pdPASS;
}

int xQueueReceive(QueueHandle_t queue, uart_event_t *event, TickType_t ticks)
{
    assert(queue == &irq_enabled && event && ticks == 0);
    return 0;
}

bool uart_is_driver_installed(int port)
{
    assert(port == DP_METER_UART);
    return false;
}

esp_err_t uart_param_config(int port, const uart_config_t *cfg)
{
    assert(port == DP_METER_UART && cfg->baud_rate == DP_METER_BAUD);
    return ESP_OK;
}

esp_err_t gpio_set_level(int pin, int level)
{
    assert(pin == DP_PIN_METER_TX && level == 1);
    return ESP_OK;
}

esp_err_t gpio_pullup_en(int pin)
{
    assert(pin == DP_PIN_METER_RX);
    return ESP_OK;
}

esp_err_t uart_set_pin(int port, int tx, int rx, int rts, int cts)
{
    assert(port == DP_METER_UART && tx == DP_PIN_METER_TX && rx == DP_PIN_METER_RX);
    assert(rts == UART_PIN_NO_CHANGE && cts == UART_PIN_NO_CHANGE);
    return ESP_OK;
}

esp_err_t uart_driver_install(int port, int rx, int tx, int queue_size,
                             QueueHandle_t *events, int flags)
{
    assert(port == DP_METER_UART && rx == (int)sizeof(ring) && tx == 256);
    assert(queue_size == 16 && events && flags == 0);
    *events = &irq_enabled;
    return ESP_OK;
}

esp_err_t uart_enable_intr_mask(int port, unsigned mask)
{
    assert(port == DP_METER_UART);
    irq_enabled |= mask;
    return ESP_OK;
}

esp_err_t uart_driver_delete(int port)
{
    assert(port == DP_METER_UART);
    assert(false && "meter startup failed");
    return ESP_OK;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *name = argv[1];
    const char *names[] = {
        "clean", "late", "partial", "drop", "checksum", "mismatch",
        "fifo", "ring-error", "budget", "liveness",
    };
    const size_t length = strcspn(name, ":");
    size_t i = 0;
    while (i < sizeof(names) / sizeof(names[0]) &&
           (strlen(names[i]) != length || strncmp(name, names[i], length) != 0))
        ++i;
    assert(i < sizeof(names) / sizeof(names[0]));
    fault = (enum fault)i;
    fault_position = name[length] ? (unsigned)strtoul(name + length + 1, NULL, 10) : 10;
    assert(fault_position >= 1 && fault_position <= 15);
    assert(dp_meter_start() == ESP_OK && task_entry);
    if (setjmp(end_task) == 0) {
        task_entry(NULL);
        assert(false && "meter task returned");
    }
    return 0;
}
