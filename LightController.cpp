#include <stdio.h>
#include <stdlib.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "btstack.h"
#include "light.h"

#define TOUCH_PIN 15           // GP15 (physical pin 20, bottom-left corner)
#define PULSE_DURATION_MS 20   // How long each "tap" lasts
#define PULSE_GAP_MS 25        // Pause between taps (for double-shift)
#define PARTY_GAP_MS 35        // Delay between shifts during regular party mode

// Fibonacci-based gap durations (in ms), tuned above the 25ms minimum gap
#define FIB_COUNT 8
static uint32_t fib_gaps[FIB_COUNT] = {25, 40, 65, 105, 170, 275, 445, 720};
static int fib_index = 0;

typedef enum {
    MODE_IDLE = 0,
    MODE_SHIFTS,
    MODE_PARTY,
    MODE_FIB_RANDOM
} light_mode_t;

static btstack_timer_source_t pulse_timer;
static btstack_packet_callback_registration_t hci_event_callback_registration;

static int remaining_pulses = 0;
static light_mode_t current_mode = MODE_IDLE;
static bool is_pulsing = false;

static uint8_t adv_data[] = {
    0x02, BLUETOOTH_DATA_TYPE_FLAGS, 0x06,
    0x0C, BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, 'P', 'i', 'c', 'o', 'W', '_', 'L', 'i', 'g', 'h', 't',
    0x03, BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS, 0x10, 0xFF,
};
static const uint8_t adv_data_len = sizeof(adv_data);

static void pulse_timer_handler(btstack_timer_source_t *ts);

// Fisher-Yates shuffle using standard rand()
static void shuffle_fib_sequence() {
    for (int i = FIB_COUNT - 1; i > 0; i--) {
        int j = rand() % (i + 1);
        uint32_t temp = fib_gaps[i];
        fib_gaps[i] = fib_gaps[j];
        fib_gaps[j] = temp;
    }
    printf("Shuffled Fib sequence: ");
    for (int i = 0; i < FIB_COUNT; i++) {
        printf("%lu ", fib_gaps[i]);
    }
    printf("ms\n");
}

static uint32_t get_next_fib_gap() {
    uint32_t gap = fib_gaps[fib_index++];
    if (fib_index >= FIB_COUNT) {
        fib_index = 0;
        shuffle_fib_sequence(); // Re-scramble once the cycle finishes
    }
    return gap;
}

static void set_touch_pin_idle() {
    gpio_set_dir(TOUCH_PIN, GPIO_IN);
    gpio_disable_pulls(TOUCH_PIN);
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 0);
}

static void set_touch_pin_pressed() {
    gpio_set_dir(TOUCH_PIN, GPIO_OUT);
    gpio_put(TOUCH_PIN, 0);
    cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 1);
}

static void schedule_timer(uint32_t ms) {
    btstack_run_loop_remove_timer(&pulse_timer);
    btstack_run_loop_set_timer_handler(&pulse_timer, pulse_timer_handler);
    btstack_run_loop_set_timer(&pulse_timer, ms);
    btstack_run_loop_add_timer(&pulse_timer);
}

static void pulse_timer_handler(btstack_timer_source_t *ts) {
    (void)ts;

    if (is_pulsing) {
        // End of a pulse -> float the pin (finger lifted)
        is_pulsing = false;
        set_touch_pin_idle();

        if (current_mode == MODE_PARTY) {
            schedule_timer(PARTY_GAP_MS);
        } else if (current_mode == MODE_FIB_RANDOM) {
            uint32_t next_gap = get_next_fib_gap();
            printf("Next Fib gap: %lu ms\n", next_gap);
            schedule_timer(next_gap);
        } else if (current_mode == MODE_SHIFTS && remaining_pulses > 0) {
            schedule_timer(PULSE_GAP_MS);
        } else {
            current_mode = MODE_IDLE;
        }
    } else {
        // Start next pulse if active
        if (current_mode == MODE_PARTY || current_mode == MODE_FIB_RANDOM) {
            is_pulsing = true;
            set_touch_pin_pressed();
            printf("Pulse (mode=%d)\n", current_mode);
            schedule_timer(PULSE_DURATION_MS);
        } else if (current_mode == MODE_SHIFTS && remaining_pulses > 0) {
            remaining_pulses--;
            is_pulsing = true;
            set_touch_pin_pressed();
            printf("Shift pulse (remaining=%d)\n", remaining_pulses);
            schedule_timer(PULSE_DURATION_MS);
        }
    }
}

static void start_shifts(int count) {
    current_mode = MODE_SHIFTS;
    remaining_pulses = count - 1;
    is_pulsing = true;
    set_touch_pin_pressed();
    printf("Starting %d shift(s)\n", count);
    schedule_timer(PULSE_DURATION_MS);
}

static void start_party_mode() {
    current_mode = MODE_PARTY;
    remaining_pulses = 0;
    is_pulsing = true;
    set_touch_pin_pressed();
    printf("Party mode ON\n");
    schedule_timer(PULSE_DURATION_MS);
}

static void start_fib_random_mode() {
    current_mode = MODE_FIB_RANDOM;
    remaining_pulses = 0;
    fib_index = 0;
    srand(time_us_32()); // Seed with microsecond timer when BLE command arrives
    shuffle_fib_sequence();
    is_pulsing = true;
    set_touch_pin_pressed();
    printf("Random Scrambled Fibonacci Party mode ON\n");
    schedule_timer(PULSE_DURATION_MS);
}

static void stop_all() {
    current_mode = MODE_IDLE;
    remaining_pulses = 0;
    is_pulsing = false;
    btstack_run_loop_remove_timer(&pulse_timer);
    set_touch_pin_idle();
    printf("Stopped\n");
}

static uint16_t att_read_callback(hci_con_handle_t connection_handle, uint16_t att_handle,
                                  uint16_t offset, uint8_t *buffer, uint16_t buffer_size) {
    (void)connection_handle;
    (void)att_handle;
    (void)offset;
    (void)buffer;
    (void)buffer_size;
    return 0;
}

static int att_write_callback(hci_con_handle_t connection_handle, uint16_t att_handle,
                              uint16_t transaction_mode, uint16_t offset,
                              uint8_t *buffer, uint16_t buffer_size) {
    (void)connection_handle;
    (void)transaction_mode;
    (void)offset;

    if (att_handle == ATT_CHARACTERISTIC_0000FF11_0000_1000_8000_00805F9B34FB_01_VALUE_HANDLE && buffer_size > 0) {
        uint8_t cmd = buffer[0];
        if (cmd == 1) {
            start_shifts(1);
        } else if (cmd == 2) {
            start_shifts(2);
        } else if (cmd == 5) {
            start_party_mode();
        } else if (cmd == 4) {
            start_fib_random_mode();
        } else if (cmd == 0) {
            stop_all();
        } else if (cmd == 3) {
            start_shifts(3);
        }
    }
    return 0;
}
static void packet_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size) {
    (void)channel;
    (void)size;
    if (packet_type != HCI_EVENT_PACKET) return;

    switch (hci_event_packet_get_type(packet)) {
        case BTSTACK_EVENT_STATE:
            if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
                uint16_t adv_int_min = 0x0030;
                uint16_t adv_int_max = 0x0030;
                uint8_t adv_type = 0;
                bd_addr_t null_addr = {0};

                gap_advertisements_set_params(adv_int_min, adv_int_max, adv_type, 0, null_addr, 0x07, 0x00);
                gap_advertisements_set_data(adv_data_len, adv_data);
                gap_advertisements_enable(1);
                printf("BLE advertising as PicoW_Light...\n");
            }
            break;

        case HCI_EVENT_LE_META:
            if (hci_event_le_meta_get_subevent_code(packet) == HCI_SUBEVENT_LE_CONNECTION_COMPLETE) {
                printf("Connected!\n");
            }
            break;

        case HCI_EVENT_DISCONNECTION_COMPLETE:
            printf("Disconnected - re-advertising...\n");
            gap_advertisements_enable(1);
            break;

        default:
            break;
    }
}

int main() {
    stdio_init_all();

    gpio_init(TOUCH_PIN);
    gpio_set_dir(TOUCH_PIN, GPIO_IN);
    gpio_disable_pulls(TOUCH_PIN);

    if (cyw43_arch_init()) {
        printf("CYW43 init failed\n");
        return -1;
    }

    set_touch_pin_idle();

    l2cap_init();
    sm_init();
    att_server_init(profile_data, att_read_callback, att_write_callback);

    hci_event_callback_registration.callback = &packet_handler;
    hci_add_event_handler(&hci_event_callback_registration);

    hci_power_control(HCI_POWER_ON);

    while (true) {
        tight_loop_contents();
    }
}