# Putting the MCF52233 to work

A guide to building something useful with this chip and this stack: a
data logger, a sensor node, or a controller that switches a furnace or a
water heater. It says what the chip offers, what this project has already
made work, how to add your own code, and what to think about before
anything you build is left running unattended.

Read the section "Before it switches a heater" before connecting the
board to anything that burns gas or carries mains voltage. That part is
not optional reading.

Everything described as working here was run on an M52233DEMO board. The
details, test results and limits are in [README.md](README.md).

## What the chip is

The MCF52233 is a 32-bit ColdFire microcontroller: a 60 MHz processor
with 256 kB of flash and 32 kB of RAM, and Ethernet, including the
transceiver, on the chip. A network cable and a power supply are enough
to put it on a network. NXP still makes it.

| On the chip | In this project |
|---|---|
| Ethernet controller with built-in transceiver, 10/100 Mbit/s | Working: driver, link detection |
| 12-bit analogue-to-digital converter, 8 inputs | Working: all 8 inputs scanned in 34 microseconds |
| Digital input/output pins (most pins can be one) | Working for outputs (the four LEDs); the same registers serve inputs |
| Timers: two 16-bit periodic timers, four 32-bit timers with capture and compare | A millisecond clock and a fast counter are in use; capture and compare are not |
| EMAC unit (fast multiply-accumulate) | Working: it does the arithmetic for TLS |
| Three UARTs (serial ports) | No driver written |
| I2C bus, QSPI (serial peripheral bus) | No driver written |
| Pulse-width modulation, 8 channels | No driver written |
| Real-time clock, watchdog timer | Not used yet |
| Flash that the program can rewrite | Not used: see "What is missing" |

What the MCF52233 does not have: a hardware random number generator, a
cryptography unit, CAN (the MCF52235 has all three), a floating-point
unit, and any wireless interface.

## What this project gives you

A network stack written for this chip, with no operating system under it
and no library code from anywhere else:

- **Addresses and names:** DHCP with a fixed fallback address, DNS.
- **A web server** with a password, and HTTPS (TLS 1.3) as a build option.
- **An MQTT client**, for publishing readings to a broker and taking
  commands from it.
- **UDP and TCP** for protocols of your own.

All of it is polled from one loop. There are no interrupts and no
threads, which makes the whole firmware easy to reason about: at any
moment exactly one thing is happening.

## The budget

What is left for your application, as the firmware stands:

| | Plain web server | With HTTPS |
|---|---|---|
| Flash used, of 256 kB | 30 kB | 56 kB |
| RAM used by the firmware's variables, of 32 kB | 25.3 kB | 25.2 kB |
| RAM left for the call stack and for you | about 7.4 kB, of which the stack was seen to use 1 kB | about 7.6 kB, of which the stack was seen to use 1.6 kB |
| Passes of the main loop each second | about 100,000 | about 59,000 |
| Time to set up an encrypted connection | none | 0.33 s |
| Requests each second on an open connection | about 380 | about 110 |

Flash is plentiful. RAM is the scarce thing: budget your own variables
in hundreds of bytes, not thousands. If you need more, the stack's
buffers can be made smaller in `stack/net_config.h` and in the Makefile:
fewer TCP connections (`NET_TCP_SOCKETS`), a smaller request buffer
(`NET_HTTP_REQ_MAX`), and MQTT or TLS left out if you do not use them.

The build prints the sizes, and stops with an error if the RAM is full.
The status page reports how deep the call stack has been (`stack_used`
against `stack_room`): look at it after your code has run for a while.

## How the firmware is built

Everything is in `port/m52233/main.c`. Its shape:

```c
int main(void) {
    board_init();                   /* clock, LEDs, millisecond timer */
    net_init(...);                  /* the stack */
    http_start(...);                /* services */
    noise_at_start();               /* randomness, from the analogue converter */
    fec_init(&MAC);                 /* Ethernet */

    for (;;) {
        uint32_t now = board_millis();
        fec_poll(&g_net, now);      /* frames in */
        net_poll(&g_net, now);      /* timers, frames out */
        ...                         /* your code goes here */
    }
}
```

**The one rule: never wait.** The loop runs tens of thousands of times a
second and every part of it must return at once. Nothing may sit in a
loop waiting for a sensor, a delay or a reply; while it did, the board
would answer nobody. Instead, remember what you are waiting for and look
again on a later pass:

```c
static uint32_t g_sample_ms;

/* in the main loop */
if (now - g_sample_ms >= 1000) {    /* once a second */
    g_sample_ms = now;
    take_a_sample();
}
```

`board_millis()` counts milliseconds since start and must be called at
least every two seconds to keep counting correctly; the loop does that.
The subtraction `now - g_sample_ms` is the right way to compare times:
it stays correct when the counter wraps round after 49 days.

Your code can live in four places:

- **Before the loop**, to set up pins and state.
- **In the loop**, for anything periodic: sampling, control, publishing.
- **In the web handler**, to answer a request.
- **In the MQTT callbacks**, to act on a message.

## Recipe 1: measuring (data acquisition)

### Reading the analogue inputs

`port/m52233/adc_noise.c` already drives the converter. One call reads
all eight inputs:

```c
#include "adc_noise.h"

uint16_t reading[8];

adc_noise_init();                   /* once, before the loop (the firmware already does) */
if (adc_scan(reading) == 0) {
    /* reading[0] to reading[7]: 0 to 4095 for 0 V to the reference voltage */
}
```

A scan takes 34 microseconds, so calling it from the main loop does not
break the rule above. To turn a reading into millivolts:

```c
#define VREF_MV 3300u               /* the converter's reference on your board: measure it */

static uint32_t millivolts(uint16_t reading) {
    return ((uint32_t)reading * VREF_MV) / 4096u;
}
```

Three things to know about the readings:

- **They flicker.** On the M52233DEMO some inputs move by one count from
  one reading to the next and others by dozens (that flicker is what the
  firmware uses as its source of randomness). Average: add up 16 or 64
  readings and divide. Readings spread evenly over a whole second, as in
  the example below, also cancel mains hum, because a second is a whole
  number of mains cycles.
- **An input with nothing connected reads anything.** It floats. Do not
  conclude that an input "works" because its number moves.
- **The inputs take 0 V to the reference voltage and no more.** A sensor
  that gives 0 to 5 V or 0 to 10 V needs a divider; anything from the
  outside world needs protection (a series resistor and clamp diodes at
  the least). A voltage beyond the supply on an input pin can destroy
  the chip.

### An averaged sample every second

```c
static uint32_t g_sum[8];
static uint16_t g_count;
static uint16_t g_average[8];       /* the latest finished averages */
static uint32_t g_scan_ms, g_averages_made;

/* in the main loop */
if (now - g_scan_ms >= 16) {        /* 62 scans a second */
    uint16_t r[8];
    g_scan_ms = now;
    if (adc_scan(r) == 0) {
        for (int i = 0; i < 8; i++) {
            g_sum[i] += r[i];
        }
        if (++g_count == 64) {      /* about once a second */
            for (int i = 0; i < 8; i++) {
                g_average[i] = (uint16_t)(g_sum[i] / 64u);
                g_sum[i] = 0;
            }
            g_count = 0;
            g_averages_made++;
        }
    }
}
```

That is about 60 bytes of RAM for eight averaged channels.

### Handing the measurements out

**Over the web.** Add a path to the handler in `main.c`. The server
gives each request a scratch buffer to build the answer in:

```c
} else if (http_path_is(req, "/api/inputs")) {
    struct http_text t;
    http_text_begin(&t, http_scratch(c), NET_HTTP_SCRATCH);
    http_put(&t, "{\"millivolts\": [");
    for (int i = 0; i < 8; i++) {
        http_put_uint(&t, millivolts(g_average[i]));
        http_put(&t, i < 7 ? ", " : "], \"samples\": ");
    }
    http_put_uint(&t, g_averages_made);
    http_put(&t, "}\n");
    http_reply(n, c, t.truncated ? 500 : 200, "application/json", t.buf, t.len);
}
```

A script on a PC then collects the readings whenever it likes:
`curl -u admin:PASSWORD http://192.168.50.2/api/inputs`.

**Over MQTT.** Build the firmware with a broker
(`make firmware MQTT_BROKER=192.168.50.1`) and publish from the loop:

```c
static uint32_t g_published;

/* in the main loop */
if (g_averages_made != g_published && mqtt_connected(&g_net)) {
    char text[16];
    struct http_text t;
    http_text_begin(&t, text, sizeof(text));
    http_put_uint(&t, millivolts(g_average[0]));
    if (mqtt_publish(&g_net, "coldfire/input0", t.buf, t.len, 0, 0) == 0) {
        g_published = g_averages_made;
    }
}
```

The broker passes each message to whoever has subscribed: a database, a
dashboard, a home automation system. That is usually the better design
for logging, because the board has nowhere to keep data: when the
network is down, readings are lost unless you keep the last few in RAM
and send them later.

### Timing and what the chip is good for

- **Slow measurements** (temperatures, levels, pressures, once a second
  or once a minute): easy, as above.
- **Fast measurements**: a scan on every pass of the loop gives thousands
  of scans a second, with uneven spacing, because the loop takes
  longer when the network is busy. For evenly spaced samples the
  converter can be triggered by a timer and read from an interrupt;
  nothing in this project does that yet.
- **Time of day**: the board knows only how long it has been running.
  Let the receiver put the time on each reading when it arrives.
- **Resolution**: 12 bits is one part in 4,096. With averaging you get
  steadier numbers but not a more accurate converter; for laboratory
  precision use an external converter on the SPI or I2C bus (which needs
  a driver writing first).

## Recipe 2: switching something

### An output pin

The firmware already switches four pins, the LEDs. `board.c` shows the
pattern, which is the same for every port: one register chooses between
"pin belongs to a peripheral" and "plain input/output", one sets the
direction, one holds the value.

```c
#define PTCPAR  REG8(0x4010006F)    /* port TC: 0 = plain input/output */
#define DDRTC   REG8(0x40100027)    /* 1 = output */
#define PORTTC  REG8(0x4010000F)    /* the value driven */

PTCPAR = 0x00;
DDRTC  = 0x0F;                      /* bits 0 to 3 are outputs */
PORTTC |= 0x08;                     /* bit 3 high */
PORTTC &= (uint8_t)~0x08;           /* bit 3 low */
```

For another pin, look up its port in chapter 14 of the reference manual
and its place on your board's connector in the board's schematic.

**A pin cannot drive a relay.** It gives a few milliamperes at 3.3 V.
Between the pin and a relay coil goes a transistor (or a ready-made
relay module with one), a diode across the coil, and for anything
connected to mains an optocoupler or a relay whose contacts are rated
and isolated for it.

**Decide what "off" means before you wire it.** After a reset, and while
the chip is being programmed, the pins are inputs: they drive nothing.
Put a resistor from the driver transistor's input to ground so that an
undriven pin means "relay off", and make "off" the safe state of
whatever the relay switches.

### Switching it from the network

The firmware's LED 3 is the worked example; replace the LED by your
output. Over the web it is a POST (a GET must never change anything):

```c
} else if (http_path_is(req, "/api/output")) {
    char value[4];
    if (req->method != HTTP_POST) {
        http_reply(n, c, 405, "text/plain", "POST only\n", 10);
    } else if (http_form_param(req, "on", value, sizeof(value)) == 1 &&
               (value[0] == '0' || value[0] == '1')) {
        output_request(value[0] == '1');
        http_reply(n, c, 200, "text/plain", "ok\n", 3);
    } else {
        http_reply(n, c, 400, "text/plain", "on=0 or on=1\n", 13);
    }
}
```

`curl -u admin:PASSWORD -d on=1 http://192.168.50.2/api/output`

Note `output_request()`, not "set the pin": the network asks, and one
piece of code in the main loop decides. That piece is where the limits
and the safety rules of the next sections live.

## Recipe 3: a thermostat

A controller for a heater is a measurement, a decision and an output,
with the network only watching and adjusting. The decision must work
with the network cable pulled out.

```c
/* Tenths of a degree, so that no floating point is needed */
static int16_t g_setpoint = 200;            /* 20.0 degrees */
static int16_t g_temperature;               /* the latest average */
static uint8_t g_sensor_ok, g_heat, g_enabled;
static uint32_t g_changed_ms, g_control_ms;

#define HYSTERESIS      5                   /* half a degree either side */
#define MIN_ON_MS       (3u * 60u * 1000u)  /* a burner or a compressor must not be */
#define MIN_OFF_MS      (3u * 60u * 1000u)  /*   switched on and off in quick succession */
#define MAX_ON_MS       (2u * 3600u * 1000u)    /* never on for longer than this in one go */
#define SETPOINT_MIN    50                  /*  5.0 degrees */
#define SETPOINT_MAX    250                 /* 25.0 degrees: whatever the network asks */

static void heat_output(int on) {
    board_led(3, on);                       /* your relay pin instead */
}

/* in the main loop */
if (now - g_control_ms >= 1000) {
    uint32_t held = now - g_changed_ms;
    int want = g_heat;

    g_control_ms = now;
    if (!g_enabled || !g_sensor_ok) {
        want = 0;                           /* no reading, no heat */
    } else if (g_temperature <= g_setpoint - HYSTERESIS) {
        want = 1;
    } else if (g_temperature >= g_setpoint + HYSTERESIS) {
        want = 0;
    }
    if (g_heat && held >= MAX_ON_MS) {
        want = 0;                           /* something is wrong: stop and rest */
    }
    if (want != g_heat && (held >= (g_heat ? MIN_ON_MS : MIN_OFF_MS) || !g_sensor_ok || !g_enabled)) {
        g_heat = (uint8_t)want;
        g_changed_ms = now;
        heat_output(g_heat);
    }
}
```

The points that matter are in the code:

- **A sensor that cannot be believed means no heat.** Set `g_sensor_ok`
  only while the readings are inside the range the sensor can really
  give and move no faster than a temperature can. A broken wire reads as
  very cold on many sensors, and "very cold" must not mean "heat for
  ever".
- **The setpoint is clamped** (`SETPOINT_MIN`, `SETPOINT_MAX`) where it
  is taken from the network, so that no message, mistaken or malicious,
  can ask for more than you decided was reasonable when you wrote the
  program.
- **Minimum on and off times** protect the appliance; a maximum on time
  catches a fault that the rest missed.
- **The network only changes `g_setpoint` and `g_enabled`.** It never
  drives the output.
- **After a restart the heat is off** until the first good reading: the
  variables start at zero.

The values survive only until the next reset, because the firmware does
not write to its flash. Either accept the built-in defaults after a
power cut, or have the broker send the setpoint again when the board
reconnects (publish it "retained" and the broker does that by itself).

## Recipe 4: a PID loop

Recipe 3 switches the heater fully on below the setpoint and fully off
above it. A PID controller instead asks for a share of the power, more
the further the temperature is below the setpoint, and trims that share
until the temperature sits on the setpoint and stays there.

### Whether you need one

It depends on what switches the heater.

- **A mechanical relay or a contactor** should switch a few times an
  hour at most. Use recipe 3. A storage tank is slow and forgiving, and
  on/off control with half a degree either side is what its own
  thermostat does.
- **A solid-state relay** can switch every few seconds without wearing,
  so the element can be given 40 % power by being on for 8 seconds in
  every 20. That is what a PID loop needs, and with it the temperature
  can be held much more closely.

The difference, on a simulated 150 litre tank with a 3 kW element
(`tests/test_pid.c`):

| | Plain on/off (recipe 3) | PID with a solid-state relay |
|---|---|---|
| Water temperature once settled, setpoint 55 | 54.5 to 55.9 | 55.0 to 55.1 |
| Highest temperature, heating up from 15 degrees | 55.9 | 55.5 |
| Relay operations in ten hours | 6 | about 1,300 |

So PID buys a steadier temperature at the price of a relay that must be
solid-state. Where it really earns its place is where the water is
flowing or the mass is small: an instantaneous heater, a mixing loop, a
brewing kettle. For a large tank that only has to be "hot enough", the
simple loop is the sound choice.

### The code

`port/m52233/pid.c` is a PID controller in whole numbers (the chip has
no floating-point unit): temperatures in tenths of a degree, power in
thousandths. Add it to `FW_SRC` in the Makefile. It is 328 bytes of
code and 20 bytes of RAM.

```c
#include "pid.h"

static struct pid g_pid = {.kp = 30, .ki = 8, .kd = 60};   /* see "Tuning" */
static uint32_t g_pid_ms, g_window_ms;
static int g_power;                         /* 0 to 1000 */
static uint8_t g_pid_was_off = 1;

#define PID_STEP_MS     10000u              /* a tank changes slowly: every 10 s is plenty */
#define PID_WINDOW_MS   20000u              /* the relay's on/off window */
#define HARD_LIMIT      650                 /* 65.0 degrees: off above this, whatever the loop says */

/* in the main loop */
if (!g_enabled || !g_sensor_ok || g_temperature >= HARD_LIMIT) {
    g_power = 0;
    g_pid_was_off = 1;                      /* start afresh when it may run again */
} else if (g_pid_was_off || now - g_pid_ms >= PID_STEP_MS) {
    if (g_pid_was_off) {
        pid_reset(&g_pid);
        g_window_ms = now;
        g_pid_was_off = 0;
    }
    g_pid_ms = now;
    g_power = pid_step(&g_pid, g_setpoint, g_temperature);
}
heat_output(pid_time_proportion(now, &g_window_ms, PID_WINDOW_MS, g_power));
```

`g_enabled`, `g_sensor_ok`, `g_setpoint`, `g_temperature` and
`heat_output()` are those of recipe 3, and everything said there still
holds: no believable reading means no heat, and the setpoint is clamped
where it comes in from the network. Two things are different:

- **There is a hard limit in the code**, separate from the loop. A PID
  loop with bad settings can overshoot or oscillate; the limit switches
  the heater off regardless. It is in addition to the appliance's own
  over-temperature cut-out, not a replacement for it.
- **The loop is started afresh** whenever the heater has been held off
  for another reason, so that nothing it had saved up is applied when it
  resumes.

### What the three parts do, and what is special about a heater

- **Proportional** (`kp`): power in proportion to how far the
  temperature is below the setpoint. With `kp = 30`, full power until
  3.3 degrees below, tapering to nothing at the setpoint. By itself it
  settles a little below the setpoint, at the point where the power just
  balances the heat lost.
- **Integral** (`ki`): closes that gap, by slowly adding power for as
  long as the temperature stays below.
- **Derivative** (`kd`): eases off while the temperature is rising fast,
  which matters when the sensor answers late.

A heater can add heat and cannot take it away. An overshoot cannot be
corrected, only waited out. That makes the integral part the dangerous
one: during the long climb from cold the heater is flat out for hours,
and an integral that kept growing all that time would hold the heater
on far past the setpoint. The code prevents that (the integral only
grows while the output is not already at its limit, and is never
negative), and it takes the derivative from the measured temperature so
that changing the setpoint does not jolt the output.

### Tuning

The numbers above were chosen for the simulated tank. Yours will be
different: they depend on the element's power, the amount of water and
above all on where the sensor is and how late it answers.

1. Start with `ki = 0` and `kd = 0` and a cautious `kp` (say 20: full
   power until five degrees below).
2. Heat up from cold and watch. If the temperature goes past the
   setpoint, lower `kp`. If it creeps up very slowly at the end, raise
   it.
3. It will settle a little below the setpoint. Add `ki` in small steps
   (2, 4, 8) until the gap closes within some tens of minutes. If the
   temperature starts to swing slowly above and below, halve it.
4. Add `kd` only if step 2 overshoots because the sensor is slow. Too
   much makes the output twitch with every flicker of the reading:
   feed the loop an averaged temperature (recipe 1).
5. Then test the disturbances: draw off hot water, change the setpoint
   up and down, and check that the hard limit works by setting it just
   above the present temperature.

Publish `g_power` and the temperature over MQTT while you tune, and
plot them on the PC: tuning by looking at a graph takes an afternoon;
tuning by guessing takes a week.

## Before it switches a heater

A furnace or a water heater can burn a house down, scald somebody or
fill a room with gas. A hobby board must never be the thing that
prevents that.

- **Leave every safety device of the appliance in place and working.**
  The flame sensor, the high-limit switch, the pressure switch, a water
  heater's own thermostat, its over-temperature cut-out and its relief
  valve are what make the appliance safe. Your controller is added in
  front of them, never instead of them and never around them.
- **Take the place of the room thermostat and nothing more.** Most
  furnaces are told to heat by a low-voltage contact (commonly 24 V AC)
  closing, and that is the right place to connect: your relay's contact
  where the thermostat's was. You then cannot make the furnace do
  anything its own controls would not allow.
- **Do not touch gas valves, burner controls or their wiring.**
- **Mains voltage is work for an electrician.** An electric water heater
  switches several kilowatts. That needs a contactor rated for the load,
  proper enclosures and fusing, and in most places a licensed person and
  an inspection. A relay module from a hobby shop is not it.
- **A solid-state relay fails "on".** When one breaks it usually
  conducts for good, and it leaks a little current even when off. If
  you use one for the PID loop, put a contactor in series with it that
  your controller can open (and that opens by itself without power),
  give the relay the heat sink its maker specifies, and never work on
  the element with only the solid-state relay "off".
- **Keep the low-voltage side and the mains side apart**: isolation
  rated for the voltage, separate wiring, the board in its own
  enclosure.
- **The safe state is "off", and everything must fall to it**: no power,
  reset, a crashed program, a pulled cable, a failed sensor.
- **Use the watchdog.** The chip has a timer that resets it when the
  program stops looking after it. This firmware does not enable it yet;
  a controller left alone should, with the outputs going to "off" on
  every reset.
- **Stored hot water has a health side.** Water kept lukewarm for long
  lets Legionella bacteria grow; water kept very hot scalds. Follow your
  local guidance on storage temperature and do not let a schedule or a
  setpoint from the network go outside it.
- **Check the rules that apply to you**: building and electrical codes,
  the appliance's warranty and your home insurance may all have
  something to say about added controls.
- **Test the failures, not only the function.** Pull the sensor wire.
  Pull the network cable. Cut the power and restore it. Send it a
  setpoint of 500 degrees. Each time, see for yourself that the heat
  goes off or stays within bounds.

## Who can talk to it

The stack is home-made and nobody has reviewed it. Treat it as you would
a device with a known weakness: it stays on a network you control.

- **Local network only.** The web server refuses clients from outside
  its own subnet. Do not forward a port to it from the internet, and do
  not use a router's UPnP to do so.
- **Set the web password** (`WEB_PASSWORD` in `local.mk`). Wrong guesses
  are slowed down.
- **Use the HTTPS build** (`make firmware TLS=1`) if anyone else shares
  the network; without it the password crosses the network readable.
- **MQTT is not encrypted here.** The broker's password and every
  message are readable on the network, and anyone who may publish to the
  command topic commands the device. Run the broker on the same private
  network, give the board its own account, and let that account read
  only its own command topic.
- **For access from outside**, put something with established software
  in front: a VPN into your network, or a home automation server that
  does the logging in and the encryption and talks to the board locally.
- **Whatever arrives from the network is a request, not an order.** The
  limits in your control code are the last word (recipe 3). Then the
  worst a stranger can do is choose a value you already decided was
  acceptable.

## What is missing

Things a finished product would have and this project does not:

- **Settings that survive a power cut.** The firmware does not write to
  its own flash. The manual warns that a wrong clock setting for flash
  programming can destroy the flash, and the right one for this firmware
  was not established with certainty.
- **Drivers** for the serial ports, I2C, SPI, pulse-width modulation,
  the real-time clock and the watchdog. Digital temperature sensors,
  displays and external converters all wait on these.
- **Interrupts.** Everything is polled, which is simple and fast enough
  for control and slow measurement, and not enough for evenly spaced
  fast sampling.
- **Time of day** (no clock is set from the network).
- **Firmware update over the network.** Programming is by the debug
  connector.
- **A review by anyone else, and any kind of certification.** The
  network stack and above all its cryptography are one author's work,
  tested as described in the README. That is good enough for learning
  and for a private network, and not for anything where a failure
  costs more than an evening.

## A checklist before you leave it running

1. It does the right thing with the network cable unplugged.
2. It goes to the safe state on reset, power loss, a failed sensor and a
   crashed program (watchdog).
3. Every value that can come from the network is clamped in the code.
4. Minimum on, minimum off and maximum on times are in.
5. The appliance's own safety devices are untouched.
6. The web password is set; nothing is forwarded from the internet.
7. `stack_used` on the status page is well below `stack_room` after a
   day of running.
8. Somebody other than you knows how to switch it off and go back to
   the ordinary thermostat.
