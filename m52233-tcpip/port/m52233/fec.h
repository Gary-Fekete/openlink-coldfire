/*
 * Driver for the MCF52233's Fast Ethernet Controller (FEC) and on-chip
 * PHY (EPHY). Polled: it uses no interrupts.
 */
#ifndef FEC_H
#define FEC_H

#include <stdint.h>
#include "net.h"

/* Link state and counters, for inspection with a debugger */
struct fec_status {
    uint16_t phy_id1, phy_id2;  /* PHY identification registers 2 and 3 */
    uint16_t phy_status;        /* PHY register 1 at the last link poll */
    uint16_t phy_partner;       /* PHY register 5: what the link partner offers */
    uint8_t link;               /* 1 = link is up */
    uint8_t speed100;           /* 1 = 100 Mbit/s, 0 = 10 Mbit/s */
    uint8_t full_duplex;
    uint8_t forced;             /* 1 = auto-negotiation gave up; mode was forced */
    uint8_t mdio_ok;            /* 1 = the PHY answers on the management interface */
    uint32_t link_changes;
    uint32_t rx_frames;         /* good frames handed to the stack */
    uint32_t rx_errors;         /* frames the controller flagged as bad */
    uint32_t tx_frames;
    uint32_t tx_busy;           /* frames dropped because the transmitter was busy */
    uint32_t events;            /* error bits seen in the interrupt event register */
};
extern volatile struct fec_status g_fec;

/* Start the PHY and the controller. The link comes up later, in fec_poll(). */
void fec_init(const mac_t *mac);

/* Transmit hook for the stack (net_tx_fn) */
int fec_send(void *drv, const uint8_t *frame, uint16_t len);

/* Hand received frames to the stack and follow the link state.
 * Call it from the main loop with the current time. */
void fec_poll(struct net *n, uint32_t now_ms);

#endif /* FEC_H */
