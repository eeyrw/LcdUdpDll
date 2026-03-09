#ifndef UDP_H
#define UDP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------
 *  Protocol constants
 * --------------------------------------------------------------- */

#define PROTOCOL_VERSION     0x01

/* FLAGS bits */
#define FLAG_ACK_REQ         0x01
#define FLAG_FRAG            0x02

/* Command codes */
#define CMD_LCD_INIT          0x01
#define CMD_LCD_SETBACKLIGHT  0x02
#define CMD_LCD_SETCONTRAST   0x03
#define CMD_LCD_SETBRIGHTNESS 0x04
#define CMD_LCD_WRITEDATA     0x05
#define CMD_LCD_SETCURSOR     0x06
#define CMD_LCD_CUSTOMCHAR    0x07
#define CMD_LCD_WRITECMD      0x08
#define CMD_ECHO              0x09
#define CMD_GET_VER_INFO      0x0A
#define CMD_LCD_DE_INIT       0x0B
#define CMD_HEARTBEAT         0x0C
#define CMD_LCD_FULLFRAME     0x0D
#define CMD_ENTER_BOOT        0x19
#define CMD_ACK               0xFF

/* Full-frame payload layout (§13 v2 — lean):
 * CONTRAST(1) + BACKLIGHT(1) + BRIGHTNESS(1) + CUSTOMCHAR_MASK(1)
 * + [index(1)+font(8)]×N   (N = popcount(CUSTOMCHAR_MASK), 0 when no change)
 * + screen_data(COL×ROW)   (COL/ROW known from CMD_LCD_INIT)
 * Min header = 4 bytes, max with 8 custom chars + 8×40 screen = 396 bytes
 */

/* Heartbeat protocol constants (§12) */
#define HB_ROLE_PC            0x01
#define HB_ROLE_DEVICE        0x02
#define HB_INTERVAL_MS        3000  /* 3 seconds */
#define HB_MISS_MAX           3     /* 3 misses = 9s timeout */
#define HB_PAYLOAD_SIZE       4     /* ROLE(1)+HB_SEQ(1)+UPTIME(2) */

/* Packet layout sizes */
#define UDP_HEADER_SIZE       9   /* VER(1)+SEQ(2)+FLAGS(1)+CMD(1)+FRAG_IDX(1)+FRAG_TOTAL(1)+LEN(2) */
#define UDP_CRC_SIZE          2
#define MAX_FRAG_PAYLOAD      1400
#define MAX_UDP_PACKET        1472

/* ACK */
#define ACK_PACKET_SIZE       7   /* VER(1)+SEQ(2)+CMD(1)+STATUS(1)+CRC16(2) */
#define ACK_TIMEOUT_MS        200
#define ACK_MAX_RETRIES       3

/* ---------------------------------------------------------------
 *  Public API
 * --------------------------------------------------------------- */

int  UdpInit(uint32_t ip, uint16_t port);
void UdpClose(void);
int  UdpIsOpen(void);
int  UdpSendCommand(uint8_t cmd, const uint8_t *payload,
                     uint16_t payloadLen, int ackReq);
uint32_t UdpMakeIP(int a, int b, int c, int d);

/**
 * Non-blocking receive: check for an incoming packet.
 * If a valid CMD_HEARTBEAT from the device is received within
 * timeoutMs, parses the payload and returns 1.
 * Also transparently handles ACK packets (discards them).
 *
 * @param timeoutMs  max wait time in milliseconds (0 = poll only)
 * @param outRole    [out] sender role (HB_ROLE_*)
 * @param outHbSeq   [out] heartbeat sequence number
 * @param outUptime  [out] sender uptime in seconds
 * @return 1 if heartbeat received, 0 if timeout/no heartbeat
 */
int UdpRecvHeartbeat(uint16_t timeoutMs,
                     uint8_t *outRole, uint8_t *outHbSeq,
                     uint16_t *outUptime);

#ifdef __cplusplus
}
#endif

#endif /* UDP_H */
