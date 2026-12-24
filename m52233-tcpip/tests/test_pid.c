/*
 * The PID controller of port/m52233/pid.c against a simulated electric
 * water heater: a 150 litre tank, a 3 kW element switched by a
 * solid-state relay, a sensor that answers slowly, heat lost to the room,
 * and hot water drawn off and replaced by cold.
 *
 * The simulation is in floating point (this runs on a PC); the controller
 * is the whole-number code that goes on the chip, called as the firmware
 * would call it. It is a model, not a tank: it shows that the controller
 * is put together properly, not what gains a real tank needs.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "pid.h"

static int g_checks, g_failures;
#define CHECK(cond, ...) do { \
        g_checks++; \
        if (!(cond)) { g_failures++; printf("FAILED: "); printf(__VA_ARGS__); printf("\n"); } \
    } while (0)

#define STEP_MS     10000u      /* the controller runs every 10 seconds */
#define WINDOW_MS   20000u      /* the relay's on/off window */

struct tank {
    double water;               /* degrees C */
    double sensor;              /* what the sensor shows: follows the water with a delay */
    double room;
    int relay;
};

/* one second of the tank's life */
static void tank_second(struct tank *t, double draw_litres_per_min) {
    const double mass = 150.0, c = 4186.0;      /* kg, J/(kg K) */
    const double element = 3000.0;              /* W */
    const double loss = 2.5;                    /* W per K above the room */
    const double cold_in = 12.0;
    double heat = (t->relay ? element : 0.0) - loss * (t->water - t->room);
    heat -= (draw_litres_per_min / 60.0) * c * (t->water - cold_in);    /* 1 l = 1 kg */
    t->water += heat / (mass * c);
    t->sensor += (t->water - t->sensor) / 90.0; /* a sensor in a pocket: 90 s to follow */
}

struct run {
    double max, min_after, final;       /* of the water temperature */
    long switches;
    long relay_on_s;
};

/* hours of the tank under the controller; draw: litres a minute during the
 * given hours, as a string of digits, one per hour */
static struct run simulate(struct pid *p, double start, int setpoint_tenths, int hours, const char *draw,
                           int settle_hours) {
    struct tank t = {start, start, 20.0, 0};
    struct run r = {start, 1000.0, 0, 0, 0};
    uint32_t now = 5000, window = now;
    int power = 0;

    pid_reset(p);
    for (long s = 0; s < (long)hours * 3600; s++, now += 1000) {
        double litres = draw[s / 3600] - '0';
        if (s % (STEP_MS / 1000) == 0) {
            power = pid_step(p, (int16_t)setpoint_tenths, (int16_t)lround(t.sensor * 10.0));
            CHECK(power >= 0 && power <= PID_OUT_MAX, "power %d out of range", power);
        }
        int on = pid_time_proportion(now, &window, WINDOW_MS, power);
        r.switches += on != t.relay;
        t.relay = on;
        r.relay_on_s += on;
        tank_second(&t, litres);
        if (t.water > r.max) r.max = t.water;
        if (s >= (long)settle_hours * 3600 && t.water < r.min_after) r.min_after = t.water;
    }
    r.final = t.water;
    return r;
}

int main(void) {
    struct pid p = {.kp = 30, .ki = 8, .kd = 60};
    struct run r;

    /* 1: from cold to 55 degrees, then left alone */
    r = simulate(&p, 15.0, 550, 10, "0000000000", 5);
    printf("from 15 to 55 degrees: highest %.2f, lowest after 5 h %.2f, at the end %.2f; relay switched %ld times in 10 h\n",
           r.max, r.min_after, r.final, r.switches);
    CHECK(r.max < 55.8, "overshoot: %.2f", r.max);
    CHECK(r.min_after > 54.6 && fabs(r.final - 55.0) < 0.3, "does not hold the setpoint: %.2f to %.2f", r.min_after, r.final);

    /* 2: the integral stayed within its bounds through the hours flat out */
    CHECK(p.integral <= PID_OUT_MAX * 64 && p.integral >= 0, "integral out of range: %ld", (long)p.integral);

    /* For comparison, not a test of the PID code: the same tank under the
     * plain on/off control of GUIDE.md's recipe 3 (half a degree either
     * side of the setpoint, at least three minutes on and off) */
    {
        struct tank t = {15.0, 15.0, 20.0, 0};
        double hi = 0, lo = 1000, peak = 0;
        long switches = 0, held = 100000;
        for (long s = 0; s < 10L * 3600; s++, held++) {
            int want = t.relay;
            if (t.sensor <= 54.5) want = 1;
            if (t.sensor >= 55.5) want = 0;
            if (want != t.relay && held >= 180) {
                t.relay = want;
                held = 0;
                switches++;
            }
            tank_second(&t, 0);
            if (t.water > peak) peak = t.water;
            if (s >= 5L * 3600) {
                if (t.water > hi) hi = t.water;
                if (t.water < lo) lo = t.water;
            }
        }
        printf("for comparison, plain on/off control: highest %.2f, between %.2f and %.2f once settled; "
               "relay switched %ld times in 10 h\n", peak, lo, hi, switches);
    }

    /* 3: hot water drawn off for an hour (4 litres a minute), then recovery */
    r = simulate(&p, 55.0, 550, 12, "000400000000", 9);
    printf("an hour's draw of 4 l/min: lowest after recovery %.2f, highest %.2f, at the end %.2f\n",
           r.min_after, r.max, r.final);
    CHECK(r.max < 55.8, "overshoot after the draw: %.2f", r.max);
    CHECK(fabs(r.final - 55.0) < 0.3, "does not come back to the setpoint: %.2f", r.final);

    /* 4: a setpoint lowered: nothing but waiting, and no heating meanwhile */
    r = simulate(&p, 60.0, 500, 3, "000", 0);
    printf("setpoint lowered from 60 to 50: the relay was on for %ld s in 3 h while the water cooled to %.2f\n",
           r.relay_on_s, r.final);
    CHECK(r.relay_on_s == 0, "heats while above the setpoint");

    /* 5: the on/off window: the share asked for is the share given */
    for (int power = 0; power <= PID_OUT_MAX; power += 125) {
        uint32_t window = 777, on_ms = 0;
        for (uint32_t now = 777; now < 777 + 10 * WINDOW_MS; now += 10) {
            on_ms += 10u * (uint32_t)pid_time_proportion(now, &window, WINDOW_MS, power);
        }
        CHECK(labs((long)on_ms - (long)(10 * WINDOW_MS / PID_OUT_MAX * (uint32_t)power)) <= 100,
              "power %d gave %u ms on in %u", power, (unsigned)on_ms, 10 * WINDOW_MS);
    }
    /* ... and across the millisecond counter wrapping round */
    {
        uint32_t window = 0xFFFFF000u, on_ms = 0;
        for (uint32_t i = 0; i < 4 * WINDOW_MS; i += 10) {
            on_ms += 10u * (uint32_t)pid_time_proportion(0xFFFFF000u + i, &window, WINDOW_MS, 250);
        }
        CHECK(labs((long)on_ms - (long)WINDOW_MS) <= 100, "wrap-around: %u ms on", (unsigned)on_ms);
    }

    /* 6: a wild sensor value does not produce a wild output */
    pid_reset(&p);
    CHECK(pid_step(&p, 550, -32768) == PID_OUT_MAX && pid_step(&p, 550, 32767) == 0, "extreme inputs");

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
