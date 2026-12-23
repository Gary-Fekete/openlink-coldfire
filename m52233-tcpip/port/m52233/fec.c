/*
 * Driver for the MCF52233's Fast Ethernet Controller (FEC) and on-chip
 * PHY (EPHY). Polled: it uses no interrupts.
 *
 * Register addresses, bit positions and the buffer descriptor format are
 * from the MCF52235 Reference Manual, chapters 18 (FEC) and 19 (EPHY).
 */
#include <string.h>
#include "board.h"
#include "fec.h"

/* ---- EPHY ---- */
#define EPHYCTL0        REG8(0x401E0000)
#define EPHYCTL1        REG8(0x401E0001)
#define EPHYCTL0_EPHYEN 0x80
#define EPHYCTL0_ANDIS  0x40
#define EPHYCTL0_DIS100 0x20
#define EPHYCTL0_DIS10  0x10
#define EPHYCTL0_LEDEN  0x08
#define PHY_ADDR        0

/* Pin assignment: port LD pins as the PHY's LED outputs */
#define PLDPAR          REG8(0x40100075)

/* ---- FEC ---- */
#define FEC_EIR         REG32(0x40001004)
#define FEC_EIMR        REG32(0x40001008)
#define FEC_RDAR        REG32(0x40001010)
#define FEC_TDAR        REG32(0x40001014)
#define FEC_ECR         REG32(0x40001024)
#define FEC_MMFR        REG32(0x40001040)
#define FEC_MSCR        REG32(0x40001044)
#define FEC_RCR         REG32(0x40001084)
#define FEC_TCR         REG32(0x400010C4)
#define FEC_PALR        REG32(0x400010E4)
#define FEC_PAUR        REG32(0x400010E8)
#define FEC_IAUR        REG32(0x40001118)
#define FEC_IALR        REG32(0x4000111C)
#define FEC_GAUR        REG32(0x40001120)
#define FEC_GALR        REG32(0x40001124)
#define FEC_ERDSR       REG32(0x40001180)
#define FEC_ETDSR       REG32(0x40001184)
#define FEC_EMRBR       REG32(0x40001188)

#define EIR_MII         (1u << 23)
#define EIR_ERRORS      0xE0780000u     /* HBERR, BABR, BABT, EBERR, LC, RL, UN */
#define ECR_ETHER_EN    0x2u
#define ECR_RESET       0x1u
#define RCR_MAX_FL      (1518u << 16)
#define RCR_MII_MODE    0x4u
#define RCR_DRT         0x2u            /* no reception while transmitting (half duplex) */
#define TCR_FDEN        0x4u
#define DAR_ACTIVE      (1u << 24)

/* Buffer descriptors (big-endian, as the CPU is) */
struct fec_bd {
    volatile uint16_t status;
    volatile uint16_t length;
    volatile uint32_t buffer;
};
#define BD_RX_EMPTY     0x8000
#define BD_RX_WRAP      0x2000
#define BD_RX_LAST      0x0800
#define BD_RX_ERRORS    0x0037  /* too long, non-octet, CRC, overrun, truncated */
#define BD_TX_READY     0x8000
#define BD_TX_WRAP      0x2000
#define BD_TX_LAST      0x0800
#define BD_TX_CRC       0x0400  /* append the CRC (and pad short frames) */

/* One frame fits in one receive buffer: its size is the next multiple of
 * 16 above the 1518-byte maximum frame with CRC. */
#define RX_BUF_SIZE     1520
#define RX_RING         4
#define TX_RING         3       /* the manual asks for at least three */

static struct fec_bd g_rx_ring[RX_RING] __attribute__((aligned(16)));
static struct fec_bd g_tx_ring[TX_RING] __attribute__((aligned(16)));
static uint8_t g_rx_buf[RX_RING][RX_BUF_SIZE] __attribute__((aligned(16)));
/* A frame is sent before the next is copied in, so one buffer serves all
 * transmit descriptors */
static uint8_t g_tx_buf[RX_BUF_SIZE] __attribute__((aligned(16)));

static unsigned g_rx_next, g_tx_next;

volatile struct fec_status g_fec;

/* PHY registers */
#define MII_CONTROL     0
#define MII_STATUS      1
#define MII_ID1         2
#define MII_ID2         3
#define MII_ADVERTISE   4
#define MII_PARTNER     5
#define MII_CTL_AN_ENABLE   0x1000
#define MII_CTL_AN_RESTART  0x0200
#define MII_CTL_SPEED100    0x2000
#define MII_CTL_DUPLEX      0x0100
#define MII_ST_AN_DONE      0x0020
#define MII_ST_LINK         0x0004
#define MII_AD_ALL          0x01E1  /* 10/100, half/full, IEEE 802.3 */
#define MII_AD_100FD        0x0100
#define MII_AD_100HD        0x0080
#define MII_AD_10FD         0x0040

/* Link supervision */
#define LINK_POLL_MS        200
#define AN_TIMEOUT_MS       4000    /* then force a mode for a while */
#define FORCED_TIMEOUT_MS   4000    /* then try auto-negotiation again */

static uint32_t g_link_poll_ms;
static uint32_t g_mode_since_ms;

/* ------------------------------------------------------------------ */
/* PHY management interface                                            */
/* ------------------------------------------------------------------ */

static int mii_transfer(uint32_t frame, uint16_t *value) {
    FEC_EIR = EIR_MII;                  /* clear the completion flag */
    FEC_MMFR = frame;

    uint32_t tries = 100000;
    while (!(FEC_EIR & EIR_MII) && --tries) {
    }
    if (!tries) {
        return -1;
    }
    FEC_EIR = EIR_MII;
    if (value) {
        *value = (uint16_t)(FEC_MMFR & 0xFFFFu);
    }
    return 0;
}

static int mii_read(uint8_t reg, uint16_t *value) {
    return mii_transfer(0x60020000u | ((uint32_t)PHY_ADDR << 23) | ((uint32_t)reg << 18), value);
}

static int mii_write(uint8_t reg, uint16_t value) {
    return mii_transfer(0x50020000u | ((uint32_t)PHY_ADDR << 23) | ((uint32_t)reg << 18) | value,
                        NULL);
}

/* ------------------------------------------------------------------ */
/* Controller                                                          */
/* ------------------------------------------------------------------ */

/* (Re)start the controller with the given duplex setting. The duplex
 * bits may only change while the controller is disabled, and disabling
 * it sends both rings back to their first descriptor. */
static void fec_start(int full_duplex) {
    FEC_ECR = 0;

    for (unsigned i = 0; i < RX_RING; i++) {
        g_rx_ring[i].length = 0;
        g_rx_ring[i].buffer = (uint32_t)g_rx_buf[i];
        g_rx_ring[i].status = (uint16_t)(BD_RX_EMPTY | (i == RX_RING - 1 ? BD_RX_WRAP : 0));
    }
    for (unsigned i = 0; i < TX_RING; i++) {
        g_tx_ring[i].length = 0;
        g_tx_ring[i].buffer = (uint32_t)g_tx_buf;
        g_tx_ring[i].status = (uint16_t)(i == TX_RING - 1 ? BD_TX_WRAP : 0);
    }
    g_rx_next = 0;
    g_tx_next = 0;

    FEC_RCR = RCR_MAX_FL | RCR_MII_MODE | (full_duplex ? 0 : RCR_DRT);
    FEC_TCR = full_duplex ? TCR_FDEN : 0;
    FEC_EIR = 0xFFFFFFFFu;

    FEC_ECR = ECR_ETHER_EN;
    FEC_RDAR = DAR_ACTIVE;
}

void fec_init(const mac_t *mac) {
    memset((void *)&g_fec, 0, sizeof(g_fec));

    /* PHY: address 0, auto-negotiation allowed, both speeds powered,
     * LEDs driven by the PHY. The settings are latched when it is enabled. */
    PLDPAR = 0x7F;
    EPHYCTL1 = PHY_ADDR;
    EPHYCTL0 = EPHYCTL0_LEDEN;
    EPHYCTL0 = EPHYCTL0_LEDEN | EPHYCTL0_EPHYEN;
    board_delay_ms(10);                 /* PHY start-up time */

    /* Controller: reset, then program everything while it is disabled */
    FEC_ECR = ECR_RESET;
    /* The reset takes a few clock cycles, and the controller must be left
     * alone until it is over. Found the hard way: read or written at once,
     * the processor took an exception a few instructions later, in a build
     * whose code happened to be laid out differently from the one that had
     * worked. A millisecond is thousands of times what is needed. */
    board_delay_ms(1);
    for (uint32_t tries = 100000; (FEC_ECR & ECR_RESET) && tries; tries--) {
    }

    FEC_EIMR = 0;                       /* no interrupts: polled */
    FEC_EIR = 0xFFFFFFFFu;

    /* Management clock: system clock / (2 x field) must not exceed 2.5 MHz */
    uint32_t field = (g_board.fsys_hz + 4999999u) / 5000000u;
    FEC_MSCR = field << 1;

    FEC_PALR = ((uint32_t)mac->b[0] << 24) | ((uint32_t)mac->b[1] << 16) |
               ((uint32_t)mac->b[2] << 8) | mac->b[3];
    FEC_PAUR = ((uint32_t)mac->b[4] << 24) | ((uint32_t)mac->b[5] << 16);
    FEC_IAUR = 0;                       /* no hash-table matches */
    FEC_IALR = 0;
    FEC_GAUR = 0;
    FEC_GALR = 0;

    FEC_EMRBR = RX_BUF_SIZE;
    FEC_ERDSR = (uint32_t)g_rx_ring;
    FEC_ETDSR = (uint32_t)g_tx_ring;

    fec_start(0);

    /* PHY registers: identify it, then start auto-negotiation */
    uint16_t v = 0;
    if (mii_read(MII_ID1, &v) == 0) {
        g_fec.phy_id1 = v;
        g_fec.mdio_ok = 1;
    }
    if (mii_read(MII_ID2, &v) == 0) {
        g_fec.phy_id2 = v;
    }
    mii_write(MII_ADVERTISE, MII_AD_ALL);
    mii_write(MII_CONTROL, MII_CTL_AN_ENABLE | MII_CTL_AN_RESTART);

    g_mode_since_ms = board_millis();
    g_link_poll_ms = g_mode_since_ms;
}

int fec_send(void *drv, const uint8_t *frame, uint16_t len) {
    (void)drv;
    struct fec_bd *bd = &g_tx_ring[g_tx_next];
    struct fec_bd *prev = &g_tx_ring[(g_tx_next + TX_RING - 1) % TX_RING];

    if (len > NET_FRAME_MAX) {
        return -1;
    }

    /* The shared buffer is free once the previous frame has left. That
     * takes 1.2 ms at most for a full frame at 10 Mbit/s. */
    uint32_t tries = 200000;
    while ((prev->status & BD_TX_READY) && --tries) {
    }
    if (!tries || (bd->status & BD_TX_READY)) {
        g_fec.tx_busy++;
        return -1;
    }

    memcpy(g_tx_buf, frame, len);
    bd->length = len;
    bd->status = (uint16_t)(BD_TX_READY | BD_TX_LAST | BD_TX_CRC |
                            (g_tx_next == TX_RING - 1 ? BD_TX_WRAP : 0));
    FEC_TDAR = DAR_ACTIVE;

    g_tx_next = (g_tx_next + 1) % TX_RING;
    g_fec.tx_frames++;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Link                                                                */
/* ------------------------------------------------------------------ */

static void link_poll(struct net *n, uint32_t now_ms) {
    uint16_t status = 0, partner = 0;

    /* The link bit latches a drop until it is read: read twice for the
     * current state */
    if (mii_read(MII_STATUS, &status) != 0 || mii_read(MII_STATUS, &status) != 0) {
        g_fec.mdio_ok = 0;
        return;
    }
    g_fec.mdio_ok = 1;
    g_fec.phy_status = status;

    int link = (status & MII_ST_LINK) != 0;

    if (link && !g_fec.link) {
        int speed100, full;

        if (g_fec.forced) {
            speed100 = 1;
            full = 0;
        } else {
            if (!(status & MII_ST_AN_DONE)) {
                return;     /* link pulses seen, negotiation still running */
            }
            mii_read(MII_PARTNER, &partner);
            g_fec.phy_partner = partner;
            /* Best mode both ends offer. A partner that does not negotiate
             * offers nothing here and is detected as half duplex. */
            uint16_t common = partner & MII_AD_ALL;
            speed100 = (common & (MII_AD_100FD | MII_AD_100HD)) != 0;
            full = (common & MII_AD_100FD) || (!speed100 && (common & MII_AD_10FD));
            if (!common) {
                speed100 = 1;   /* unknown: assume what parallel detection usually finds */
                full = 0;
            }
        }
        g_fec.speed100 = (uint8_t)speed100;
        g_fec.full_duplex = (uint8_t)full;
        g_fec.link = 1;
        g_fec.link_changes++;
        net_add_entropy(n, ((uint32_t)board_jitter() << 16) ^ now_ms);  /* when the link came up */
        fec_start(full);
        net_announce(n);    /* tell the neighbours we are here */
    } else if (!link && g_fec.link) {
        g_fec.link = 0;
        g_fec.link_changes++;
        g_mode_since_ms = now_ms;
    }

    if (g_fec.link) {
        return;
    }

    /* No link. Auto-negotiation on this PHY is known to fail with some
     * partners, so alternate: negotiate for a while, then force
     * 100 Mbit/s half duplex (what a negotiating partner falls back to
     * when it sees no negotiation), then negotiate again. */
    if (!g_fec.forced && now_ms - g_mode_since_ms >= AN_TIMEOUT_MS) {
        mii_write(MII_CONTROL, MII_CTL_SPEED100);
        g_fec.forced = 1;
        g_mode_since_ms = now_ms;
    } else if (g_fec.forced && now_ms - g_mode_since_ms >= FORCED_TIMEOUT_MS) {
        mii_write(MII_ADVERTISE, MII_AD_ALL);
        mii_write(MII_CONTROL, MII_CTL_AN_ENABLE | MII_CTL_AN_RESTART);
        g_fec.forced = 0;
        g_mode_since_ms = now_ms;
    }
}

/* ------------------------------------------------------------------ */
/* Receive                                                             */
/* ------------------------------------------------------------------ */

void fec_poll(struct net *n, uint32_t now_ms) {
    /* Note and clear error events */
    uint32_t events = FEC_EIR & EIR_ERRORS;
    if (events) {
        FEC_EIR = events;
        g_fec.events |= events;
    }

    /* A bounded number of frames per call, so that timers keep running */
    for (int budget = 8; budget > 0; budget--) {
        struct fec_bd *bd = &g_rx_ring[g_rx_next];
        uint16_t status = bd->status;

        if (status & BD_RX_EMPTY) {
            break;
        }

        if ((status & BD_RX_LAST) && !(status & BD_RX_ERRORS) && bd->length > 4 &&
            bd->length <= NET_FRAME_MAX + 4) {
            g_fec.rx_frames++;
            /* The exact moment each frame is noticed feeds the stack's secret key */
            net_add_entropy(n, ((uint32_t)board_jitter() << 16) | bd->length);
            /* The length includes the 4-byte CRC, which the stack does not want */
            net_input(n, g_rx_buf[g_rx_next], (uint16_t)(bd->length - 4));
        } else {
            g_fec.rx_errors++;
        }

        bd->status = (uint16_t)(BD_RX_EMPTY | (g_rx_next == RX_RING - 1 ? BD_RX_WRAP : 0));
        FEC_RDAR = DAR_ACTIVE;
        g_rx_next = (g_rx_next + 1) % RX_RING;
    }

    if (now_ms - g_link_poll_ms >= LINK_POLL_MS) {
        g_link_poll_ms = now_ms;
        link_poll(n, now_ms);
    }
}
