/*
 * M52233DEMO board support: clock, time base, LEDs.
 */
#ifndef BOARD_H
#define BOARD_H

#include <stdint.h>

/* Register access */
#define REG8(addr)  (*(volatile uint8_t *)(addr))
#define REG16(addr) (*(volatile uint16_t *)(addr))
#define REG32(addr) (*(volatile uint32_t *)(addr))

/* What board_init() achieved, for inspection with a debugger */
struct board_status {
    uint32_t fsys_hz;       /* system clock in use */
    uint8_t pll_locked;     /* 1 if the PLL locked and drives the system clock */
};
extern volatile struct board_status g_board;

/* Bring up the clock (60 MHz from the 25 MHz crystal), LEDs and time base */
void board_init(void);

/* Milliseconds since board_init(); wraps after 49 days. Must be called at
 * least every two seconds to keep counting correctly (it is polled). */
uint32_t board_millis(void);

/* Busy-wait, keeping the time base running */
void board_delay_ms(uint32_t ms);

/* A fast free-running counter (33 ns per count at 60 MHz). Its value at
 * the moment of an external event, such as the arrival of a frame, is not
 * predictable from outside: a source of entropy on a chip that has no
 * random number generator in use. */
uint16_t board_jitter(void);

/* The four user LEDs, numbered 0 to 3 */
void board_led(int led, int on);
void board_led_toggle(int led);

#endif /* BOARD_H */
