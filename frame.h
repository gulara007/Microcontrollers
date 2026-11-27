/*
 * frame.h - UART frame used in Lab 7 between the STM32 and both ESP32-S3 boards
 *
 *   0xAA  TYPE  LEN  DATA[LEN]  CHK        CHK = TYPE xor LEN xor every DATA byte
 *
 * Message types (same numbers as the Lab 7 sketches)
 *   STM32 -> A (USART1)
 *     0x01 READING          9 B: seq u16, temp i16 (0.01 C), hum u16 (0.01 %),
 *                                soil u16 (0.1 %), batt u8 (%)          all LE
 *     0x02 RESEND           same 9 B, an old reading (catch-up)
 *     0x03 INTERVAL_REPORT  u16 s now in use
 *   A -> STM32
 *     0x11 A_ACK            u16 "acknowledged up to" written by a client
 *     0x12 A_SET_INTERVAL   u16 s written by a client
 *     0x13 A_LINK           u8 1 = connected, 0 = disconnected
 *   STM32 -> B (USART6)
 *     0x21 SEND_ACK         u16 seq: B writes it to "Ack up to"
 *     0x22 WRITE_INTERVAL   u16 s:   B writes it to "Sample interval"
 *     0x23 CONN_PARAMS      u16 interval (1.25 ms), u16 latency, u16 timeout (10 ms)
 *   B -> STM32
 *     0x31 B_RECORD         10 B record (9 B reading + flags, bit0 = resent)
 *     0x32 B_INTERVAL       u16 s reported back by the node
 *     0x33 B_LINK           u8 1 = streaming, 0 = dropped
 *     0x34 B_PARAMS         granted interval, latency, timeout (u16 each)
 */
#ifndef FRAME_H
#define FRAME_H

#include <stdint.h>
#include "usart.h"

#define FRAME_MAX 16            /* the sketches accept at most 16 data bytes */

#define MSG_READING          0x01
#define MSG_RESEND           0x02
#define MSG_INTERVAL_REPORT  0x03
#define MSG_A_ACK            0x11
#define MSG_A_SET_INTERVAL   0x12
#define MSG_A_LINK           0x13
#define MSG_A_PASSKEY        0x14
#define MSG_SEND_ACK         0x21
#define MSG_WRITE_INTERVAL   0x22
#define MSG_CONN_PARAMS      0x23
#define MSG_B_RECORD         0x31
#define MSG_B_INTERVAL       0x32
#define MSG_B_LINK           0x33
#define MSG_B_PARAMS         0x34

typedef struct {
    uint8_t st, type, len, idx, chk;
    uint8_t buf[FRAME_MAX];
} frame_parser_t;

/* feed one received byte; returns 1 when a complete valid frame is in
   p->type, p->len, p->buf */
int  frame_feed(frame_parser_t *p, uint8_t b);

/* send one frame */
void frame_send(UART_HandleTypeDef *h, uint8_t type, const uint8_t *data, uint8_t len);

#endif
