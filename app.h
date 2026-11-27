/*
 * app.h - Lab 8 application: node side (USART1 <-> board A),
 *         gateway side (USART6 <-> board B) and the console (USART2)
 */
#ifndef APP_H
#define APP_H

#include <stdint.h>

#define RB_SIZE 256
typedef struct {
    volatile uint8_t  d[RB_SIZE];
    volatile uint16_t h, t;
} rb_t;

/* defined in main.c, filled by HAL_UART_RxCpltCallback */
extern rb_t rb1, rb6, rb2;
int rb_get(rb_t *r, uint8_t *b);

void app_init(void);
void app_poll(void);     /* call again and again from while(1) */

#endif
