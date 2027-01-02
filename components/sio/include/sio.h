#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "driver/gpio.h"

typedef struct {
    gpio_num_t tx;    // to SIO DATA IN
    gpio_num_t rx;    // from SIO DATA OUT
    gpio_num_t cmd;   // SIO COMMAND, active low
    gpio_num_t proc;  // PROCEED, released until sio_proceed(true)
    gpio_num_t intr;  // INTERRUPT, held released
    gpio_num_t cki;   // CLOCK IN, held released
    gpio_num_t led;   // activity LED, active low, or GPIO_NUM_NC
    bool tx_invert;   // DATA IN driven through an inverting stage (NPN open collector)
    bool proc_invert; // PROCEED driven through an inverting stage: push-pull, high = asserted
} sio_pins_t;

typedef struct {
    uint8_t device;
    uint8_t command;
    uint8_t aux1;
    uint8_t aux2;
} sio_cmd_t;

// Called for every valid command frame, after COMMAND has gone high again.
// The handler must answer with sio_ack()/sio_nak() and what follows.
typedef void (*sio_handler_t)(const sio_cmd_t *cmd);

void sio_init(const sio_pins_t *pins);

// One device this board answers as. `enabled` may be NULL (always on); when it
// returns false the device stays silent, as if it were not on the bus.
typedef struct {
    uint8_t device;
    sio_handler_t handler;
    bool (*enabled)(void);
} sio_device_t;

// Runs forever: waits for command frames and passes each to the handler of its device.
void sio_run(const sio_device_t *devices, size_t count);

void sio_ack(void);
void sio_nak(void);
void sio_complete(void);
void sio_error(void);

// Data frame sent to the Atari: data bytes followed by the checksum.
void sio_send_frame(const uint8_t *data, size_t len);

// Data frame from the Atari. Returns true when all bytes and a matching checksum arrived.
bool sio_recv_frame(uint8_t *data, size_t len);

// ACK/NAK for a received data frame.
void sio_data_ack(void);
void sio_data_nak(void);

// PROCEED (SIO pin 9, active low on the bus): true pulls it low to tell the Atari
// a device has data waiting (PIA CA1 interrupt), false releases it. Safe to call
// from any task; does nothing when no PROCEED pin is configured.
void sio_proceed(bool asserted);
bool sio_proceed_asserted(void);

// Line diagnostics: COMMAND falling edges seen so far, bytes waiting in the RX buffer,
// and the current levels of COMMAND and DATA OUT.
void sio_line_stats(uint32_t *cmd_edges, size_t *rx_pending, int *cmd_level, int *rx_level);

// Adds a timestamped marker to the current command's trace (printed after the reply).
void sio_trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// The trace of a command still being handled, or NULL when idle.
const char *sio_busy_trace(int64_t *busy_us);

// The POKEY divisor index the Atari should use for high speed (standard speed here).
uint8_t sio_speed_index(void);

// Microseconds since the last command for one of our devices finished, 0 while one runs
int64_t sio_idle_us(void);
