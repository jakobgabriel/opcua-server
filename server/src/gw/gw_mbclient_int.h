/* Internal to the Modbus client (gw_mbclient*.c). Not for other modules: use gw_mbclient.h. */
#ifndef GW_MBCLIENT_INT_H
#define GW_MBCLIENT_INT_H

#include "gw_mbclient.h"

struct mbcli {
    int fd;
    bool rtu;
    int in_flight;           /* TCP requests in flight at most (auto: the current level) */
    int max_in_flight;       /* auto: the configured top */
    bool auto_in_flight;     /* adapt in_flight to how the device copes */
    int ceiling;             /* auto: the level that is known to work at most */
    int clean;               /* auto: batches in a row that went well and wanted more */
    int rts;                 /* RTU: this client switches RTS, 1 high or -1 low while sending */
    int64_t rts_delay_us;
    mbcl_trace_fn trace;
    void *trace_ctx;
    bool quickack;           /* TCP with requests in flight: acknowledge replies at once */
    int64_t timeout_us;      /* for the first byte of a reply */
    int64_t byte_timeout_us; /* between bytes of a reply */
    int64_t delay_us;        /* before each request */
    int64_t broadcast_us;    /* RTU: after a broadcast */
    int64_t silence_us;      /* RTU: 3.5 characters, the gap that ends a frame */
    int64_t last_io;         /* RTU: when the line was last busy */
    uint16_t tid;            /* TCP: the last transaction id */
    uint8_t *rx;             /* received bytes; the current frame starts at rx_off */
    size_t rx_off, rx_n;
};

/* Open and configure the serial port: raw, baud, parity, data and stop bits, RS-485. The fd,
 * or -1 with the reason in why. */
int mbcl_serial_open(const mbcl_opts *o, char *why, size_t n);
/* The 3.5-character silence for the line's settings (1750 us above 19200 baud). */
int64_t mbcl_silence_us(const mbcl_opts *o);

#endif
