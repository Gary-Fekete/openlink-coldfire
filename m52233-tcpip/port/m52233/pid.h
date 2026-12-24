/*
 * A PID controller in whole numbers, for a heater: see GUIDE.md, recipe 4.
 *
 * The chip has no floating-point unit, so temperatures are in tenths of a
 * degree and the output is in thousandths of full power. The controller
 * is one-sided (a heater cannot cool), which is why it is careful with
 * its integral part.
 *
 * Tested against a simulated water tank: tests/test_pid.c.
 */
#ifndef PID_H
#define PID_H

#include <stdint.h>

#define PID_OUT_MAX 1000        /* full power */

struct pid {
    /* settings */
    int32_t kp;                 /* thousandths of power per tenth of a degree of error */
    int32_t ki;                 /* thousandths of power, times 64, added per step per tenth of a degree of error */
    int32_t kd;                 /* thousandths of power per tenth of a degree the temperature rose in one step */
    /* state */
    int32_t integral;           /* the integral part, times 64 */
    int16_t last;               /* the temperature at the previous step */
    uint8_t started;
};

/* Start afresh: at power-up, and whenever the heater has been off for
 * another reason (disabled, sensor fault), so that nothing saved up from
 * before is applied */
void pid_reset(struct pid *p);

/* One step, to be taken at a fixed interval. setpoint and temperature in
 * tenths of a degree. Returns the power wanted, 0 to PID_OUT_MAX. */
int pid_step(struct pid *p, int16_t setpoint, int16_t temperature);

/*
 * Turning "40 % power" into on and off for a heater that is either on or
 * off: within every window of window_ms, on for that share of it. Returns
 * 1 while the heater should be on. window_start is kept by the caller and
 * starts as the time of the first call.
 *
 * For a solid-state relay, with a window of 10 to 30 seconds. Not for a
 * mechanical relay or contactor, which this would wear out in weeks.
 */
int pid_time_proportion(uint32_t now_ms, uint32_t *window_start, uint32_t window_ms, int power);

#endif
