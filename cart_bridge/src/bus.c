/* MSX cartridge bus driver: bit-banged Z80-style memory cycles through the
 * KZ80-MSXCTRG board. Speed is not critical here (a whole 2MB megarom is
 * ~2M cycles), so plain SIO GPIO with conservative timings is used rather
 * than PIO: easy to read, easy to retune on real hardware via TIMING. */
#include "bus.h"

#include "pico/stdlib.h"
#include "hardware/gpio.h"
#include "hardware/pwm.h"
#include "hardware/clocks.h"

static uint32_t cyc_per_us;          /* clk_sys cycles per microsecond */
static uint32_t rd_cycles;           /* /RD (and /WR) low time */
static uint32_t setup_cycles;        /* address/MREQ setup before strobe */
static uint32_t read_ns = 500;
static int      cur_hi = -1;         /* A8-A15 currently held by the 595 */
static int      cur_slot_b;

static inline void delay_cycles(uint32_t c) {
    busy_wait_at_least_cycles(c);
}

static uint32_t ns_to_cycles(uint32_t ns) {
    return (ns * cyc_per_us + 999u) / 1000u;
}

void bus_set_read_ns(uint32_t ns) {
    if (ns < 100) ns = 100;
    if (ns > 20000) ns = 20000;
    read_ns = ns;
    rd_cycles = ns_to_cycles(ns);
}

uint32_t bus_get_read_ns(void) { return read_ns; }

static void out_pin(uint pin, bool level) {
    gpio_init(pin);                  /* also clears the RP2350 pad isolation */
    gpio_disable_pulls(pin);         /* RP2350 pads reset with pull-down on */
    gpio_put(pin, level);
    gpio_set_dir(pin, GPIO_OUT);
}

static void start_clock(void) {
    /* ~3.58MHz square wave for carts that want the slot CLK (pin 42).
     * Not needed for plain ROM/mapper reads; harmless otherwise. */
    gpio_init(PIN_CLK);
    gpio_disable_pulls(PIN_CLK);
    gpio_set_function(PIN_CLK, GPIO_FUNC_PWM);
    uint slice = pwm_gpio_to_slice_num(PIN_CLK);
    uint32_t sys = clock_get_hz(clk_sys);
    uint32_t top = (sys + 3579545u / 2) / 3579545u;
    if (top < 2) top = 2;
    pwm_config cfg = pwm_get_default_config();
    pwm_config_set_clkdiv_int(&cfg, 1);
    pwm_config_set_wrap(&cfg, top - 1);
    pwm_init(slice, &cfg, false);
    pwm_set_gpio_level(PIN_CLK, top / 2);
    pwm_set_enabled(slice, true);
}

void bus_init(void) {
    /* Level-translator output enable (FXMA108 option): keep the 5V side
     * tri-stated until every bus pin below has a defined level. Harmless
     * when nothing is wired to GP28. */
    out_pin(PIN_XLAT_OE, 1);

    cyc_per_us = clock_get_hz(clk_sys) / 1000000u;
    setup_cycles = ns_to_cycles(120);
    bus_set_read_ns(read_ns);

    /* Data bus: inputs, no pulls (pull-downs hit RP2350-E9, and an
     * internal pull-up would fight the 5V external pull-ups that the
     * wiring guide recommends). */
    for (uint p = PIN_D0; p < PIN_D0 + 8; p++) {
        gpio_init(p);
        gpio_disable_pulls(p);
        gpio_set_dir(p, GPIO_IN);
    }
    for (uint p = PIN_A0; p < PIN_A0 + 8; p++) out_pin(p, 0);
    out_pin(PIN_LATCH, 0);
    /* SER/SRCLK share the A0/A1 bus lines, which run through the cable to
     * the slot and ring; a ringing SRCLK edge double-clocks the 595 and
     * corrupts A8-A15. Slow, weak edges keep the clock clean. */
    for (uint p = PIN_SER; p <= PIN_SRCLK; p++) {
        gpio_set_slew_rate(p, GPIO_SLEW_RATE_SLOW);
        gpio_set_drive_strength(p, GPIO_DRIVE_STRENGTH_2MA);
    }
    gpio_set_slew_rate(PIN_LATCH, GPIO_SLEW_RATE_SLOW);
    gpio_set_drive_strength(PIN_LATCH, GPIO_DRIVE_STRENGTH_2MA);
    out_pin(PIN_RD, 1);
    out_pin(PIN_WR, 1);
    out_pin(PIN_MREQ, 1);
    out_pin(PIN_RESET, 0);           /* held in reset until bus_reset_cart() */

    /* Slot select: emulated open drain (output-low or input). The J5 PA
     * lines have 10k pull-ups to 5V on the board, so this pin must never
     * drive high. */
    gpio_init(PIN_SLOT);
    gpio_disable_pulls(PIN_SLOT);
    gpio_put(PIN_SLOT, 0);
    bus_select_slot(0);

    start_clock();
    cur_hi = -1;
    sleep_us(10);
    gpio_put(PIN_XLAT_OE, 0);
}

void bus_select_slot(int slot_b) {
    cur_slot_b = slot_b ? 1 : 0;
    gpio_set_dir(PIN_SLOT, cur_slot_b ? GPIO_IN : GPIO_OUT);
    sleep_us(10);
}

int bus_get_slot(void) { return cur_slot_b; }

static void set_addr(uint16_t addr);

/* Debug aid: leave a read cycle asserted (/MREQ and /RD low) so the slot
 * signals can be measured with a meter. Any later bus_read/bus_write ends
 * it, as does bus_release(). */
uint8_t bus_hold(uint16_t addr) {
    set_addr(addr);
    gpio_put(PIN_MREQ, 0);
    delay_cycles(setup_cycles);
    gpio_put(PIN_RD, 0);
    sleep_us(5);
    return (uint8_t)(gpio_get_all() >> PIN_D0);
}

void bus_release(void) {
    gpio_put(PIN_RD, 1);
    gpio_put(PIN_MREQ, 1);
}

void bus_reset_cart(void) {
    gpio_put(PIN_RESET, 0);
    sleep_ms(20);
    gpio_put(PIN_RESET, 1);
    sleep_ms(50);
    cur_hi = -1;
}

/* Load A8-A15 into the 74HC595: shift the high byte in MSB first over the
 * A0 (SER) and A1 (SRCLK) lines, so bit 7 ends up on QH = A15 and bit 0 on
 * QA = A8, then pulse RCLK to copy it to the outputs in one step. /RD and
 * /WR are high throughout, so the cartridge ignores the A0/A1 activity.
 * Only done when the high byte changes (once per 256 sequential reads). */
static void set_addr(uint16_t addr) {
    int hi = addr >> 8;
    if (hi != cur_hi) {
        const uint32_t t = ns_to_cycles(150);
        gpio_put(PIN_SRCLK, 0);
        for (int b = 7; b >= 0; b--) {
            gpio_put(PIN_SER, (hi >> b) & 1);
            delay_cycles(t);
            gpio_put(PIN_SRCLK, 1);
            delay_cycles(t);
            gpio_put(PIN_SRCLK, 0);
        }
        delay_cycles(t);
        gpio_put(PIN_LATCH, 1);
        delay_cycles(t);
        gpio_put(PIN_LATCH, 0);
        delay_cycles(t);
        cur_hi = hi;
    }
    gpio_put_masked(BUS_A_MASK, (uint32_t)(addr & 0xFF) << PIN_A0);
}

uint8_t bus_read(uint16_t addr) {
    set_addr(addr);
    gpio_put(PIN_MREQ, 0);
    delay_cycles(setup_cycles);
    gpio_put(PIN_RD, 0);
    delay_cycles(rd_cycles);
    uint8_t v = (uint8_t)(gpio_get_all() >> PIN_D0);
    gpio_put(PIN_RD, 1);
    gpio_put(PIN_MREQ, 1);
    delay_cycles(setup_cycles);      /* let the cart release the bus */
    return v;
}

void bus_write(uint16_t addr, uint8_t val) {
    set_addr(addr);
    gpio_put_masked(BUS_D_MASK, (uint32_t)val << PIN_D0);
    gpio_set_dir_out_masked(BUS_D_MASK);
    gpio_put(PIN_MREQ, 0);
    delay_cycles(setup_cycles);
    gpio_put(PIN_WR, 0);
    delay_cycles(rd_cycles);
    gpio_put(PIN_WR, 1);
    delay_cycles(ns_to_cycles(30));  /* data hold after /WR rises */
    gpio_put(PIN_MREQ, 1);
    gpio_set_dir_in_masked(BUS_D_MASK);
    delay_cycles(setup_cycles);
}

void bus_read_block(uint16_t addr, uint8_t *dst, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        dst[i] = bus_read((uint16_t)(addr + i));
}
