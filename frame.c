/*
 * frame.c - 0xAA | TYPE | LEN | DATA | CHK   (Lab 7 format, see frame.h)
 */
#include "frame.h"

int frame_feed(frame_parser_t *p, uint8_t b)
{
    switch (p->st) {
    case 0:                                       /* start byte */
        if (b == 0xAA) p->st = 1;
        break;
    case 1:                                       /* type */
        p->type = b; p->chk = b; p->st = 2;
        break;
    case 2:                                       /* length */
        p->len = b; p->chk ^= b; p->idx = 0;
        if (p->len > FRAME_MAX) p->st = 0;
        else p->st = p->len ? 3 : 4;
        break;
    case 3:                                       /* data */
        p->buf[p->idx++] = b; p->chk ^= b;
        if (p->idx == p->len) p->st = 4;
        break;
    case 4:                                       /* checksum */
        p->st = 0;
        return b == p->chk;
    }
    return 0;
}

void frame_send(UART_HandleTypeDef *h, uint8_t type, const uint8_t *data, uint8_t len)
{
    uint8_t f[FRAME_MAX + 4];
    if (len > FRAME_MAX) return;

    f[0] = 0xAA;
    f[1] = type;
    f[2] = len;
    uint8_t chk = type ^ len;
    for (uint8_t i = 0; i < len; i++) {
        f[3 + i] = data[i];
        chk ^= data[i];
    }
    f[3 + len] = chk;
    HAL_UART_Transmit(h, f, (uint16_t)(len + 4), 100);
}
