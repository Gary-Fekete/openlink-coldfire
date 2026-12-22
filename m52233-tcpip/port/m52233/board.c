/*
 * M52233DEMO board support: clock, time base, LEDs.
 *
 * Register addresses and values are from the MCF52235 Reference Manual
 * (clock module, programmable interrupt timer and GPIO chapters).
 */
#include "board.h"

/* Clock module */
#define SYNCR       REG16(0x40120000)   /* synthesizer control */
#define SYNSR       REG8(0x40120002)    /* synthesizer status */
#define SYNSR_LOCK  0x08

/* System control module: lets bus masters other than the core use the SRAM */
#define SCM_RAMBAR  REG32(0x40000008)

/* Programmable interrupt timer 0, used as a free-running counter */
#define PIT0_PCSR   REG16(0x40150000)
#define PIT0_PMR    REG16(0x40150002)
#define PIT0_PCNTR  REG16(0x40150004)
#define PIT_PRESCALE_LOG2   10          /* count bus clock / 1024 */

/* Programmable interrupt timer 1: counts the bus clock itself, for entropy */
#define PIT1_PCSR   REG16(0x40160000)
#define PIT1_PMR    REG16(0x40160002)
#define PIT1_PCNTR  REG16(0x40160004)

/* User LEDs on port TC, bits 0-3 */
#define PTCPAR      REG8(0x4010006F)
#define DDRTC       REG8(0x40100027)
#define PORTTC      REG8(0x4010000F)

#define CRYSTAL_HZ  25000000u

volatile struct board_status g_board;

static uint16_t g_last_count;
static uint32_t g_ms;
static uint32_t g_bus_cycles;   /* bus clock cycles not yet counted as milliseconds */

static void clock_init(void) {
    /* After reset the system runs straight from the 25 MHz crystal with
     * the PLL off. The PLL reference is the crystal divided by 5; times
     * 12 gives 60 MHz. Lock with the output divided by 2 first, then
     * remove the divider, then switch the system clock over. */
    SYNCR = 0x4103;     /* x12, divide by 2, PLL enabled, still on the crystal */

    uint32_t tries = 200000;
    while (!(SYNSR & SYNSR_LOCK) && --tries) {
    }

    if (tries) {
        SYNCR = 0x4003; /* divide by 1 */
        SYNCR = 0x4007; /* system clock from the PLL */
        g_board.pll_locked = 1;
        g_board.fsys_hz = 60000000u;
    } else {
        SYNCR = 0x1002; /* PLL off again: stay on the crystal */
        g_board.pll_locked = 0;
        g_board.fsys_hz = CRYSTAL_HZ;
    }
}

void board_init(void) {
    clock_init();

    /* The Ethernet controller reads and writes its buffers in SRAM by itself */
    SCM_RAMBAR = 0x20000200;

    PTCPAR = 0x00;      /* port TC pins as GPIO */
    DDRTC = 0x0F;       /* outputs */
    PORTTC = 0x00;

    /* Free-running down-counter: reload 0xFFFF, no interrupt */
    PIT0_PCSR = (uint16_t)((PIT_PRESCALE_LOG2 << 8) | 0x0012);   /* overwrite + reload, stopped */
    PIT0_PMR = 0xFFFF;
    PIT0_PCSR = (uint16_t)((PIT_PRESCALE_LOG2 << 8) | 0x0013);   /* enabled */
    g_last_count = PIT0_PCNTR;

    PIT1_PCSR = 0x0012;
    PIT1_PMR = 0xFFFF;
    PIT1_PCSR = 0x0013;
}

uint16_t board_jitter(void) {
    return PIT1_PCNTR;
}

uint32_t board_millis(void) {
    uint16_t now = PIT0_PCNTR;
    uint16_t elapsed = (uint16_t)(g_last_count - now);  /* it counts down */
    g_last_count = now;

    /* The timer counts the bus clock, which is half the system clock */
    uint32_t cycles_per_ms = g_board.fsys_hz / 2000u;
    g_bus_cycles += (uint32_t)elapsed << PIT_PRESCALE_LOG2;
    g_ms += g_bus_cycles / cycles_per_ms;
    g_bus_cycles %= cycles_per_ms;
    return g_ms;
}

void board_delay_ms(uint32_t ms) {
    uint32_t start = board_millis();
    while (board_millis() - start < ms) {
    }
}

void board_led(int led, int on) {
    if (on) {
        PORTTC |= (uint8_t)(1u << led);
    } else {
        PORTTC &= (uint8_t)~(1u << led);
    }
}

void board_led_toggle(int led) {
    PORTTC ^= (uint8_t)(1u << led);
}
