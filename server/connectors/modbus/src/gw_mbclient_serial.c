/* Modbus client (gw_mbclient.h): the serial port for Modbus RTU. Raw mode with the line's baud
 * rate, parity, data and stop bits, and the kernel's RS-485 mode where asked for. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/serial.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include "gw_mbclient_int.h"

static speed_t speed_of(int baud) {
    static const struct {
        int baud;
        speed_t speed;
    } SPEEDS[] = {
        {300, B300},       {600, B600},       {1200, B1200},     {2400, B2400},     {4800, B4800},
        {9600, B9600},     {19200, B19200},   {38400, B38400},   {57600, B57600},   {115200, B115200},
        {230400, B230400}, {460800, B460800}, {500000, B500000}, {576000, B576000}, {921600, B921600},
        {1000000, B1000000}, {1152000, B1152000}, {1500000, B1500000}, {2000000, B2000000},
    };
    for (size_t i = 0; i < sizeof SPEEDS / sizeof *SPEEDS; i++)
        if (SPEEDS[i].baud == baud) return SPEEDS[i].speed;
    return 0;
}

bool mbcl_baud_supported(int baud) { return speed_of(baud) != 0; }

int64_t mbcl_silence_us(const mbcl_opts *o) {
    if (!o->rtu) return 0;
    int baud = o->baud > 0 ? o->baud : 19200;
    if (baud > 19200) return 1750;
    int bits = 1 + (o->data_bits ? o->data_bits : 8) + (o->parity == 'E' || o->parity == 'O') + (o->stop_bits == 2 ? 2 : 1);
    return (int64_t)bits * 3500000 / baud; /* 3.5 characters */
}

int mbcl_serial_open(const mbcl_opts *o, char *why, size_t n) {
    const char *dev = o->device ? o->device : "";
    int baud = o->baud > 0 ? o->baud : 19200, db = o->data_bits ? o->data_bits : 8;
    speed_t sp = speed_of(baud);
    if (!sp) return snprintf(why, n, "baud rate %d is not supported", baud), -1;
    if (db < 5 || db > 8) return snprintf(why, n, "data_bits %d: 5 to 8", db), -1;
    int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return snprintf(why, n, "cannot open %s: %s", dev, strerror(errno)), -1;
    struct termios t;
    if (tcgetattr(fd, &t) != 0) {
        snprintf(why, n, "%s is not a serial port: %s", dev, strerror(errno));
        close(fd);
        return -1;
    }
    cfmakeraw(&t);
    cfsetispeed(&t, sp);
    cfsetospeed(&t, sp);
    t.c_cflag &= ~(tcflag_t)(CSIZE | PARENB | PARODD | CSTOPB | CRTSCTS);
    t.c_cflag |= CLOCAL | CREAD | (db == 5 ? CS5 : db == 6 ? CS6 : db == 7 ? CS7 : CS8);
    if (o->parity == 'E') t.c_cflag |= PARENB;
    if (o->parity == 'O') t.c_cflag |= PARENB | PARODD;
    if (o->stop_bits == 2) t.c_cflag |= CSTOPB;
    t.c_iflag &= ~(tcflag_t)(IXON | IXOFF | IXANY);
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &t) != 0) {
        snprintf(why, n, "cannot configure %s: %s", dev, strerror(errno));
        close(fd);
        return -1;
    }
    if (o->rs485) {
        struct serial_rs485 rs;
        memset(&rs, 0, sizeof rs);
        ioctl(fd, TIOCGRS485, &rs);
        rs.flags |= SER_RS485_ENABLED | SER_RS485_RTS_ON_SEND;
        rs.flags &= ~(uint32_t)SER_RS485_RTS_AFTER_SEND;
        if (ioctl(fd, TIOCSRS485, &rs) != 0) {
            snprintf(why, n, "%s does not support RS-485 mode: %s", dev, strerror(errno));
            close(fd);
            return -1;
        }
    }
    tcflush(fd, TCIOFLUSH);
    return fd;
}
