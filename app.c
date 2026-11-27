/*
 * app.c - Lab 8a baseline = the Lab 7 system, NO security
 *         Works with the unchanged Lab 7 sketches (node_A, gateway_B).
 *
 *  node side    : USART1 <-> board A (GATT server)
 *                 a reading every <interval> s; obeys whatever is written to
 *                 "Sample interval" over the air; catch-up buffer of 64 readings
 *  gateway side : USART6 <-> board B (GATT client)
 *                 prints records, acknowledges the highest contiguous seq
 *  console      : USART2 (COM9). End every command with Enter
 *                 (Arduino Serial Monitor: line ending = "Newline")
 *
 *  Commands
 *    i <s>               gateway: set the node's sample interval (s)
 *    p <ms> <lat> <ms>   gateway: connection interval, latency, timeout
 *    c                   catch-up on / off
 *    f                   A4: forged command, interval 1 s nobody decided
 *    r                   A4: replay the last command frame sent to B
 *    s                   status
 *    h                   help
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "main.h"
#include "usart.h"
#include "frame.h"
#include "app.h"

/* ---------------- node state ---------------- */
#define BUF_SLOTS 64
static uint16_t node_interval_s = 5;
static uint32_t node_next_ms    = 0;
static uint16_t node_seq        = 0;
static uint16_t node_last_ack   = 0;
static uint8_t  node_link       = 0;
static uint8_t  catchup_on      = 1;
static uint8_t  catchup_pending = 0;      /* first ack after a reconnection */
static uint8_t  hist[BUF_SLOTS][9];       /* last 64 readings, index seq % 64 */
static uint16_t hist_seq[BUF_SLOTS];

/* ---------------- gateway state ---------------- */
static uint8_t  gw_link   = 0;
static uint8_t  gw_have   = 0;            /* got at least one record */
static uint16_t gw_acked  = 0;            /* highest contiguous seq */
static uint32_t gw_live = 0, gw_resent = 0, gw_dup = 0;
static uint8_t  gw_last_type = 0;         /* last command frame sent to B */
static uint8_t  gw_last[FRAME_MAX];
static uint8_t  gw_last_len = 0;

static frame_parser_t fpA, fpB;
static char     line[48];
static uint8_t  line_len = 0;

static void ts(void);   /* timestamp printer, defined below */

/* ---------------- Lab 8c: signed command (CMAC + counter) ---------------- */
/* command frame (11 B): type 0x21 | counter(4 LE) | arg(2 LE) | tag(4)
   tag = first 4 bytes of CMAC(K_dev) over the first 7 bytes               */
extern void aes_cmac(const uint8_t key[16], const uint8_t *msg, size_t len, uint8_t mac[16]);

#define CMD_TYPE 0x21
static const uint8_t K_dev[16] = {        /* per-device key (RFC key for now) */
    0x2B,0x7E,0x15,0x16, 0x28,0xAE,0xD2,0xA6,
    0xAB,0xF7,0x15,0x88, 0x09,0xCF,0x4F,0x3C };
static uint32_t gw_counter   = 0;         /* gateway side: last counter sent  */
static uint32_t node_last_ctr = 0;        /* node side: highest accepted      */
static uint8_t  last_cmd[11];             /* last built frame (for replay)    */
static uint8_t  have_cmd = 0;

static uint32_t le32(const uint8_t *p)
{ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* ---- counter kept in flash sector 7 (0x08060000..0x0807FFFF) ----
   One word per accepted command. On boot we read the last word that is not
   0xFFFFFFFF. When the sector fills up we erase it and start again. */
#define CTR_BASE 0x08060000u
#define CTR_END  0x08080000u          /* sector 7 is 128 KB */
static uint32_t ctr_addr;             /* next free word */

static void flash_erase_ctr(void)
{
    FLASH_EraseInitTypeDef e = {0};
    uint32_t err = 0;
    e.TypeErase    = FLASH_TYPEERASE_SECTORS;
    e.Sector       = FLASH_SECTOR_7;
    e.NbSectors    = 1;
    e.VoltageRange = FLASH_VOLTAGE_RANGE_3;
    HAL_FLASH_Unlock();
    HAL_FLASHEx_Erase(&e, &err);
    HAL_FLASH_Lock();
}

static void ctr_load(void)
{
    uint32_t a = CTR_BASE, last = 0;
    while (a < CTR_END) {
        uint32_t v = *(volatile uint32_t *)a;
        if (v == 0xFFFFFFFFu) break;      /* empty slot */
        last = v;
        a += 4;
    }
    node_last_ctr = last;
    ctr_addr = a;
}

static void ctr_store(uint32_t v)
{
    if (ctr_addr >= CTR_END) {            /* sector full: erase, keep newest */
        flash_erase_ctr();
        ctr_addr = CTR_BASE;
    }
    HAL_FLASH_Unlock();
    HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, ctr_addr, v);
    HAL_FLASH_Lock();
    ctr_addr += 4;
}

/* build a signed command: set sample interval to arg seconds */
static void cmd_make(uint32_t ctr, uint16_t arg, uint8_t out[11])
{
    out[0] = CMD_TYPE;
    out[1] = ctr & 0xFF; out[2] = ctr >> 8; out[3] = ctr >> 16; out[4] = ctr >> 24;
    out[5] = arg & 0xFF; out[6] = arg >> 8;
    uint8_t tag[16];
    aes_cmac(K_dev, out, 7, tag);
    out[7] = tag[0]; out[8] = tag[1]; out[9] = tag[2]; out[10] = tag[3];
}

/* constant-time 4-byte compare (no early exit) */
static int tag_equal(const uint8_t *a, const uint8_t *b)
{
    uint8_t diff = 0;
    for (int i = 0; i < 4; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0;
}

/* verify + execute a signed command. Order: counter, then CMAC, then store,
   then execute (slide 100). */
static void cmd_verify(const uint8_t in[11])
{
    uint32_t ctr = le32(in + 1);
    uint16_t arg = (uint16_t)(in[5] | (in[6] << 8));

    /* 1. counter must be strictly newer */
    if (ctr <= node_last_ctr) {
        ts();
        if (ctr == node_last_ctr) printf("REJECT replay: ctr %lu == last %lu\r\n",
                                          (unsigned long)ctr, (unsigned long)node_last_ctr);
        else printf("REJECT old: ctr %lu < last %lu\r\n",
                    (unsigned long)ctr, (unsigned long)node_last_ctr);
        return;
    }

    /* 2. CMAC */
    uint8_t tag[16];
    aes_cmac(K_dev, in, 7, tag);
    if (!tag_equal(tag, in + 7)) {
        ts(); printf("REJECT bad tag: ctr %lu\r\n", (unsigned long)ctr);
        return;
    }

    /* 3. store the counter in flash (survives reset) BEFORE executing */
    node_last_ctr = ctr;
    ctr_store(ctr);

    /* 4. execute */
    node_interval_s = arg ? arg : node_interval_s;
    node_next_ms = HAL_GetTick() + (uint32_t)node_interval_s * 1000u;
    ts(); printf("ACCEPT: ctr %lu, set interval = %u s\r\n",
                 (unsigned long)ctr, node_interval_s);
}

static void ts(void)
{
    uint32_t t = HAL_GetTick();
    printf("[%4lu.%03lu] ", (unsigned long)(t / 1000), (unsigned long)(t % 1000));
}
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* ======================= node side ======================= */

static void node_report_interval(void)
{
    uint8_t d[2] = { node_interval_s & 0xFF, node_interval_s >> 8 };
    frame_send(&huart1, MSG_INTERVAL_REPORT, d, 2);
}

static void node_make_reading(void)
{
    node_seq++;
    int16_t  temp = (int16_t)(2300 + node_seq % 100);   /* 23.00 .. 23.99 C */
    uint16_t hum  = (uint16_t)(4500 + node_seq % 50);   /* 45.00 .. 45.49 % */
    uint16_t soil = (uint16_t)(500  + node_seq % 30);   /* 50.0 .. 52.9 %   */
    uint8_t  batt = 87;

    uint8_t *r = hist[node_seq % BUF_SLOTS];
    r[0] = node_seq & 0xFF;  r[1] = node_seq >> 8;
    r[2] = (uint16_t)temp & 0xFF; r[3] = (uint16_t)temp >> 8;
    r[4] = hum & 0xFF;  r[5] = hum >> 8;
    r[6] = soil & 0xFF; r[7] = soil >> 8;
    r[8] = batt;
    hist_seq[node_seq % BUF_SLOTS] = node_seq;

    frame_send(&huart1, MSG_READING, r, 9);
    ts(); printf("node: reading seq=%u -> A (interval %u s)\r\n", node_seq, node_interval_s);
}

static void node_catch_up(uint16_t ack)
{
    uint16_t n = 0;
    for (uint16_t s = (uint16_t)(ack + 1); s != (uint16_t)(node_seq + 1); s++) {
        if (hist_seq[s % BUF_SLOTS] != s) continue;     /* already overwritten */
        frame_send(&huart1, MSG_RESEND, hist[s % BUF_SLOTS], 9);
        n++;
        HAL_Delay(2);
    }
    ts(); printf("node: ack %u after reconnection -> resent %u\r\n", ack, n);
}

static void node_on_frame(const frame_parser_t *f)
{
    switch (f->type) {
    case MSG_A_SET_INTERVAL:                       /* written over the air */
        if (f->len == 2) {
            uint16_t v = le16(f->buf);
            if (v == 0) { ts(); printf("node: interval 0 ignored\r\n"); break; }
            node_interval_s = v;
            node_next_ms = HAL_GetTick() + (uint32_t)v * 1000u;
            ts(); printf("node: SAMPLE INTERVAL = %u s (written over the air)\r\n", v);
            node_report_interval();
        }
        break;

    case MSG_A_ACK:
        if (f->len == 2) {
            node_last_ack = le16(f->buf);
            if (catchup_pending) {
                catchup_pending = 0;
                if (catchup_on) node_catch_up(node_last_ack);
            }
        }
        break;

    case MSG_A_LINK:
        if (f->len == 1) {
            node_link = f->buf[0];
            ts(); printf("node: A link %s\r\n", node_link ? "UP" : "DOWN");
            if (node_link) catchup_pending = 1;
        }
        break;

    case MSG_A_PASSKEY:
        if (f->len == 4) {
            uint32_t k = (uint32_t)f->buf[0] | ((uint32_t)f->buf[1] << 8) |
                         ((uint32_t)f->buf[2] << 16) | ((uint32_t)f->buf[3] << 24);
            ts(); printf("******** PAIRING PASSKEY: %06lu ********\r\n", (unsigned long)k);
        }
        break;

    default:
        ts(); printf("node: unknown frame 0x%02X from A\r\n", f->type);
    }
}

/* ======================= gateway side ======================= */

static void gw_send(uint8_t type, const uint8_t *d, uint8_t len)
{
    gw_last_type = type;
    memcpy(gw_last, d, len);
    gw_last_len = len;
    frame_send(&huart6, type, d, len);
}

static void gw_send_ack(void)
{
    uint8_t d[2] = { gw_acked & 0xFF, gw_acked >> 8 };
    frame_send(&huart6, MSG_SEND_ACK, d, 2);
}

static void gw_set_interval(uint16_t s)
{
    uint8_t d[2] = { s & 0xFF, s >> 8 };
    ts(); printf("GW: asked B to write interval %u s (bytes %02X %02X)\r\n", s, d[0], d[1]);
    gw_send(MSG_WRITE_INTERVAL, d, 2);
}

static void gw_on_frame(const frame_parser_t *f)
{
    const uint8_t *d = f->buf;
    switch (f->type) {
    case MSG_B_RECORD:
        if (f->len == 10) {
            uint16_t seq  = le16(&d[0]);
            int16_t  temp = (int16_t)le16(&d[2]);
            uint16_t hum  = le16(&d[4]);
            uint16_t soil = le16(&d[6]);
            uint8_t  batt = d[8];
            uint8_t  resent = d[9] & 0x01;
            int t_abs = temp < 0 ? -temp : temp;

            if (gw_have && (int16_t)(seq - gw_acked) <= 0) {
                gw_dup++;
                ts(); printf("GW: seq=%u duplicate, dropped\r\n", seq);
                gw_send_ack();
                break;
            }
            if (!gw_have || seq == (uint16_t)(gw_acked + 1)) gw_acked = seq;
            gw_have = 1;
            if (resent) gw_resent++; else gw_live++;

            ts(); printf("GW: seq=%u  T=%s%d.%02d C  H=%u.%02u %%  soil=%u.%u %%  batt=%u %%%s\r\n",
                         seq, temp < 0 ? "-" : "", t_abs / 100, t_abs % 100,
                         hum / 100, hum % 100, soil / 10, soil % 10, batt,
                         resent ? "  (resent by the node)" : "");
            gw_send_ack();
        }
        break;

    case MSG_B_INTERVAL:
        if (f->len == 2) { ts(); printf("GW: node reports interval %u s\r\n", le16(d)); }
        break;

    case MSG_B_LINK:
        if (f->len == 1) {
            gw_link = d[0];
            ts(); printf("GW: link %s\r\n", gw_link ? "UP + subscribed" : "DOWN");
            if (gw_link && gw_have) gw_send_ack();      /* tells the node where we are */
        }
        break;

    case MSG_B_PARAMS:
        if (f->len == 6) {
            uint16_t i = le16(&d[0]), l = le16(&d[2]), t = le16(&d[4]);
            ts(); printf("GW: granted interval 0x%04X = %lu.%02lu ms, latency %u, timeout %u ms\r\n",
                         i, (unsigned long)(i * 125 / 100), (unsigned long)(i * 125 % 100), l, t * 10);
        }
        break;

    default:
        ts(); printf("GW: unknown frame 0x%02X from B\r\n", f->type);
    }
}

/* ======================= console ======================= */

static void help(void)
{
    printf("Commands (end with Enter):\r\n"
           "  i <s>              set the node's sample interval via the gateway\r\n"
           "  p <ms> <lat> <ms>  connection interval, latency, timeout\r\n"
           "  c                  catch-up on/off\r\n"
           "  f                  A4: forged command, interval 1 s nobody decided\r\n"
           "  g                  8c: send a GOOD signed command (accepted)\r\n"
           "  r                  8c: replay the last signed command (reject)\r\n"
           "  b                  8c: tampered command, one bit flipped (reject)\r\n"
           "  o                  8c: command with an old counter (reject)\r\n"
           "  s                  status\r\n"
           "  h                  help\r\n");
}

static void status(void)
{
    printf("node: interval %u s, last seq %u, acked %u, A link %s, catch-up %s\r\n",
           node_interval_s, node_seq, node_last_ack, node_link ? "UP" : "DOWN",
           catchup_on ? "on" : "off");
    printf("GW  : link %s, acked up to %u, live %lu, resent %lu, duplicates %lu\r\n",
           gw_link ? "UP" : "DOWN", gw_acked,
           (unsigned long)gw_live, (unsigned long)gw_resent, (unsigned long)gw_dup);
}

static void console_line(char *s)
{
    while (*s == ' ') s++;
    if (*s == 0) return;
    printf("> %s\r\n", s);

    switch (s[0]) {
    case 'i': {
        long v = strtol(s + 1, NULL, 10);
        if (v < 1 || v > 65535) { printf("usage: i <1..65535>\r\n"); break; }
        gw_set_interval((uint16_t)v);
        break;
    }
    case 'p': {
        char *e;
        long ms  = strtol(s + 1, &e, 10);
        long lat = strtol(e, &e, 10);
        long to  = strtol(e, NULL, 10);
        if (ms < 8 || lat < 0 || to < 100) { printf("usage: p <ms> <latency> <timeout ms>\r\n"); break; }
        uint16_t iu = (uint16_t)(ms * 100 / 125), tu = (uint16_t)(to / 10);
        uint8_t d[6] = { iu & 0xFF, iu >> 8, (uint8_t)lat, (uint8_t)(lat >> 8), tu & 0xFF, tu >> 8 };
        frame_send(&huart6, MSG_CONN_PARAMS, d, 6);
        ts(); printf("GW: requested %ld ms, latency %ld, timeout %ld ms\r\n", ms, lat, to);
        break;
    }
    case 'c':
        catchup_on = !catchup_on;
        printf("catch-up %s\r\n", catchup_on ? "ON" : "OFF");
        break;
    case 'f':
        ts(); printf("A4 FORGE: gateway-side code sends interval 1 s (nobody decided this)\r\n");
        gw_set_interval(1);
        break;

    /* ---- Lab 8c: signed command tests ---- */
    case 'g': {                                   /* good command */
        uint16_t arg = (node_interval_s == 5) ? 1 : 5;   /* flip 1<->5 so it is visible */
        cmd_make(++gw_counter, arg, last_cmd);
        have_cmd = 1;
        ts(); printf("CMD g: send ctr=%lu arg=%u s\r\n", (unsigned long)gw_counter, arg);
        cmd_verify(last_cmd);
        break;
    }
    case 'r':                                     /* replay the last command */
        if (!have_cmd) { printf("do 'g' first\r\n"); break; }
        ts(); printf("CMD r: replay last frame (ctr=%lu)\r\n", (unsigned long)le32(last_cmd + 1));
        cmd_verify(last_cmd);
        break;
    case 'b': {                                   /* bad tag: flip one data bit */
        uint8_t f[11];
        cmd_make(++gw_counter, 1, f);
        f[5] ^= 0x01;                             /* flip a bit AFTER signing */
        ts(); printf("CMD b: tampered frame (ctr=%lu, one bit flipped)\r\n",
                     (unsigned long)gw_counter);
        cmd_verify(f);
        break;
    }
    case 'o': {                                   /* old counter, valid tag */
        uint32_t old = node_last_ctr ? node_last_ctr - 1 : 0;
        uint8_t f[11];
        cmd_make(old, 1, f);
        ts(); printf("CMD o: old counter %lu (last %lu)\r\n",
                     (unsigned long)old, (unsigned long)node_last_ctr);
        cmd_verify(f);
        break;
    }
    case 's': status(); break;
    case 'h': case '?': help(); break;
    default: printf("unknown command, h = help\r\n");
    }
}

/* ======================= main hooks ======================= */

void app_init(void)
{
    node_next_ms = HAL_GetTick() + 2000;      /* first reading after 2 s */
    ctr_load();                                /* restore command counter from flash */
    gw_counter = node_last_ctr;                /* gateway continues above it */
    printf("Lab 8c: command counter restored from flash = %lu\r\n",
           (unsigned long)node_last_ctr);
    help();
}

void app_poll(void)
{
    uint8_t c;

    while (rb_get(&rb1, &c))
        if (frame_feed(&fpA, c)) node_on_frame(&fpA);

    while (rb_get(&rb6, &c))
        if (frame_feed(&fpB, c)) gw_on_frame(&fpB);

    while (rb_get(&rb2, &c)) {
        if (c == '\r' || c == '\n') {
            line[line_len] = 0;
            console_line(line);
            line_len = 0;
        } else if (line_len < sizeof(line) - 1) {
            line[line_len++] = (char)c;
        }
    }

    if ((int32_t)(HAL_GetTick() - node_next_ms) >= 0) {
        node_next_ms += (uint32_t)node_interval_s * 1000u;
        node_make_reading();
    }
}
