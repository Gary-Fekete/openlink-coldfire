/*
 * A PID controller in whole numbers for a heater (see pid.h and GUIDE.md).
 *
 * power = kp * error  +  integral  -  kd * (rise since the last step)
 *
 * - The derivative is taken on the measured temperature, not on the
 *   error, so that changing the setpoint does not kick the output.
 * - The integral only grows while the output is not already at its limit
 *   in the same direction ("anti-windup"). Without that, the long climb
 *   from cold, with the heater flat out the whole time, would pile up an
 *   integral that keeps the heater on far past the setpoint; and a heater
 *   cannot undo an overshoot, it can only wait for the water to cool.
 * - The integral is never negative: there is no "negative heat" for it to
 *   stand for.
 */
#include "pid.h"

void pid_reset(struct pid *p) {
    p->integral = 0;
    p->last = 0;
    p->started = 0;
}

int pid_step(struct pid *p, int16_t setpoint, int16_t temperature) {
    int32_t error = (int32_t)setpoint - temperature;
    int32_t rise = p->started ? (int32_t)temperature - p->last : 0;
    int32_t out = p->kp * error + p->integral / 64 - p->kd * rise;

    p->last = temperature;
    p->started = 1;

    /* add to the integral unless that would push further into a limit */
    if (!((out >= PID_OUT_MAX && error > 0) || (out <= 0 && error < 0))) {
        p->integral += p->ki * error;
        if (p->integral < 0) {
            p->integral = 0;
        }
        if (p->integral > PID_OUT_MAX * 64) {
            p->integral = PID_OUT_MAX * 64;
        }
    }
    if (out < 0) {
        out = 0;
    }
    if (out > PID_OUT_MAX) {
        out = PID_OUT_MAX;
    }
    return (int)out;
}

int pid_time_proportion(uint32_t now_ms, uint32_t *window_start, uint32_t window_ms, int power) {
    if (now_ms - *window_start >= window_ms) {
        *window_start += window_ms * ((now_ms - *window_start) / window_ms);
    }
    if (power <= 0) {
        return 0;
    }
    if (power >= PID_OUT_MAX) {
        return 1;
    }
    return (now_ms - *window_start) < (window_ms / PID_OUT_MAX) * (uint32_t)power +
                                      ((window_ms % PID_OUT_MAX) * (uint32_t)power) / PID_OUT_MAX;
}
