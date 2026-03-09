/* udp.c — UDP transport layer for LCD Smartie protocol */
#include "udp.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>

#pragma comment(lib, "ws2_32.lib")

/* ---------------------------------------------------------------
 *  CRC-16-CCITT (POLY=0x1021, INIT=0xFFFF)
 * --------------------------------------------------------------- */

static uint16_t crc16_ccitt(const uint8_t *data, uint16_t length)
{
    uint16_t crc = 0xFFFF;
    for (uint16_t i = 0; i < length; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            if (crc & 0x8000)
                crc = (crc << 1) ^ 0x1021;
            else
                crc = crc << 1;
        }
    }
    return crc;
}

/* ---------------------------------------------------------------
 *  Module state
 * --------------------------------------------------------------- */

static SOCKET         g_sock     = INVALID_SOCKET;
static struct sockaddr_in g_dest;
static uint16_t       g_seq      = 0;
static int            g_wsaReady = 0;

/* ---------------------------------------------------------------
 *  Sequence number helper
 * --------------------------------------------------------------- */

static uint16_t next_seq(void)
{
    uint16_t s = g_seq;
    g_seq++;
    return s;
}

/* ---------------------------------------------------------------
 *  Build one protocol packet into buf[].
 * --------------------------------------------------------------- */
static uint16_t build_packet(uint8_t *buf, uint16_t bufSize,
                              uint8_t cmd, const uint8_t *payload,
                              uint16_t payloadLen, uint8_t flags,
                              uint8_t fragIdx, uint8_t fragTotal,
                              uint16_t seq)
{
    uint16_t totalLen = UDP_HEADER_SIZE + payloadLen + UDP_CRC_SIZE;
    if (totalLen > bufSize) return 0;

    buf[0] = PROTOCOL_VERSION;
    buf[1] = (uint8_t)(seq & 0xFF);
    buf[2] = (uint8_t)(seq >> 8);
    buf[3] = flags;
    buf[4] = cmd;
    buf[5] = fragIdx;
    buf[6] = fragTotal;
    buf[7] = (uint8_t)(payloadLen & 0xFF);
    buf[8] = (uint8_t)(payloadLen >> 8);

    if (payloadLen > 0 && payload != NULL) {
        memcpy(&buf[UDP_HEADER_SIZE], payload, payloadLen);
    }

    uint16_t crcLen = UDP_HEADER_SIZE + payloadLen;
    uint16_t crc = crc16_ccitt(buf, crcLen);
    buf[crcLen]     = (uint8_t)(crc & 0xFF);
    buf[crcLen + 1] = (uint8_t)(crc >> 8);

    return totalLen;
}

/* ---------------------------------------------------------------
 *  Send raw bytes over UDP
 * --------------------------------------------------------------- */
static int send_raw(const uint8_t *data, uint16_t len)
{
    if (g_sock == INVALID_SOCKET) return 0;
    int ret = sendto(g_sock, (const char *)data, len, 0,
                     (struct sockaddr *)&g_dest, sizeof(g_dest));
    return (ret == (int)len) ? 1 : 0;
}

/* ---------------------------------------------------------------
 *  Wait for ACK
 *
 *  Loops until it receives the expected ACK or the timeout expires.
 *  Non-ACK packets (e.g. heartbeats arriving on the same socket)
 *  are silently discarded so they don't consume a retry attempt.
 * --------------------------------------------------------------- */
static int wait_ack(uint16_t expectedSeq)
{
    uint8_t ackBuf[MAX_UDP_PACKET];
    fd_set readSet;
    struct timeval tv;

    DWORD deadline = GetTickCount() + ACK_TIMEOUT_MS;

    for (;;) {
        DWORD now = GetTickCount();
        if (now >= deadline) return 0;

        DWORD remaining = deadline - now;
        FD_ZERO(&readSet);
        FD_SET(g_sock, &readSet);
        tv.tv_sec  = (long)(remaining / 1000);
        tv.tv_usec = (long)((remaining % 1000) * 1000);

        int sel = select(0, &readSet, NULL, NULL, &tv);
        if (sel <= 0) return 0;

        int addrLen = sizeof(struct sockaddr_in);
        struct sockaddr_in from;
        int recvLen = recvfrom(g_sock, (char *)ackBuf, sizeof(ackBuf), 0,
                               (struct sockaddr *)&from, &addrLen);

        if (recvLen < ACK_PACKET_SIZE) continue;  /* too short, skip */

        uint8_t  ver    = ackBuf[0];
        uint16_t seq    = (uint16_t)ackBuf[1] | ((uint16_t)ackBuf[2] << 8);
        uint8_t  cmd    = ackBuf[3];
        uint8_t  status = ackBuf[4];
        uint16_t recvCrc = (uint16_t)ackBuf[5] | ((uint16_t)ackBuf[6] << 8);
        uint16_t calcCrc = crc16_ccitt(ackBuf, 5);

        if (recvCrc != calcCrc) continue;          /* bad CRC, skip */
        if (ver != PROTOCOL_VERSION)  continue;    /* wrong version, skip */
        if (cmd != CMD_ACK)           continue;    /* not an ACK (e.g. heartbeat), skip */
        if (seq != expectedSeq)       continue;    /* wrong seq, skip */

        return (status == 0x00) ? 1 : 0;
    }
}

/* ---------------------------------------------------------------
 *  Send a single (possibly fragmented) packet with optional ACK
 * --------------------------------------------------------------- */
static int send_one_packet(uint8_t cmd, const uint8_t *payload,
                            uint16_t payloadLen, uint8_t flags,
                            uint8_t fragIdx, uint8_t fragTotal,
                            uint16_t seq)
{
    uint8_t pktBuf[MAX_UDP_PACKET];
    uint16_t pktLen = build_packet(pktBuf, sizeof(pktBuf),
                                   cmd, payload, payloadLen,
                                   flags, fragIdx, fragTotal, seq);
    if (pktLen == 0) return 0;

    int needAck = (flags & FLAG_ACK_REQ) ? 1 : 0;

    if (!needAck) {
        return send_raw(pktBuf, pktLen);
    }

    for (int attempt = 0; attempt < ACK_MAX_RETRIES; attempt++) {
        if (!send_raw(pktBuf, pktLen)) continue;
        if (wait_ack(seq)) return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------
 *  Public API: UdpInit
 * --------------------------------------------------------------- */

int UdpInit(uint32_t ip, uint16_t port)
{
    if (!g_wsaReady) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
            return 0;
        g_wsaReady = 1;
    }

    if (g_sock != INVALID_SOCKET) {
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
    }

    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) return 0;

    memset(&g_dest, 0, sizeof(g_dest));
    g_dest.sin_family      = AF_INET;
    g_dest.sin_port        = htons(port);
    g_dest.sin_addr.s_addr = htonl(ip);

    g_seq = 0;
    return 1;
}

/* ---------------------------------------------------------------
 *  Public API: UdpClose
 * --------------------------------------------------------------- */

void UdpClose(void)
{
    if (g_sock != INVALID_SOCKET) {
        closesocket(g_sock);
        g_sock = INVALID_SOCKET;
    }
    if (g_wsaReady) {
        WSACleanup();
        g_wsaReady = 0;
    }
}

/* ---------------------------------------------------------------
 *  Public API: UdpIsOpen
 * --------------------------------------------------------------- */

int UdpIsOpen(void)
{
    return (g_sock != INVALID_SOCKET) ? 1 : 0;
}

/* ---------------------------------------------------------------
 *  Public API: UdpSendCommand
 * --------------------------------------------------------------- */

int UdpSendCommand(uint8_t cmd, const uint8_t *payload,
                    uint16_t payloadLen, int ackReq)
{
    if (g_sock == INVALID_SOCKET) return 0;

    uint8_t baseFlags = ackReq ? FLAG_ACK_REQ : 0;

    if (payloadLen <= MAX_FRAG_PAYLOAD) {
        uint16_t seq = next_seq();
        return send_one_packet(cmd, payload, payloadLen,
                               baseFlags, 0, 1, seq);
    }

    uint8_t fragTotal = (uint8_t)((payloadLen + MAX_FRAG_PAYLOAD - 1)
                                   / MAX_FRAG_PAYLOAD);
    uint16_t seq = next_seq();
    uint8_t flags = baseFlags | FLAG_FRAG;

    for (uint8_t i = 0; i < fragTotal; i++) {
        uint16_t offset = (uint16_t)i * MAX_FRAG_PAYLOAD;
        uint16_t chunkLen = payloadLen - offset;
        if (chunkLen > MAX_FRAG_PAYLOAD) chunkLen = MAX_FRAG_PAYLOAD;

        if (!send_one_packet(cmd, payload + offset, chunkLen,
                             flags, i, fragTotal, seq)) {
            return 0;
        }
        if (i < fragTotal - 1) Sleep(1);
    }
    return 1;
}

/* ---------------------------------------------------------------
 *  Public API: UdpMakeIP
 * --------------------------------------------------------------- */

uint32_t UdpMakeIP(int a, int b, int c, int d)
{
    return ((uint32_t)(a & 0xFF) << 24) |
           ((uint32_t)(b & 0xFF) << 16) |
           ((uint32_t)(c & 0xFF) <<  8) |
           ((uint32_t)(d & 0xFF));
}

/* ---------------------------------------------------------------
 *  Public API: UdpRecvHeartbeat
 *
 *  Non-blocking receive with timeout.  Waits up to timeoutMs for
 *  an incoming CMD_HEARTBEAT packet from the device.  Silently
 *  discards ACK packets or packets with bad CRC / wrong version.
 *  Returns 1 and fills out-params on success, 0 on timeout.
 * --------------------------------------------------------------- */

int UdpRecvHeartbeat(uint16_t timeoutMs,
                     uint8_t *outRole, uint8_t *outHbSeq,
                     uint16_t *outUptime)
{
    if (g_sock == INVALID_SOCKET) return 0;

    uint8_t buf[MAX_UDP_PACKET];
    fd_set readSet;
    struct timeval tv;

    /* Convert total timeout into a select() deadline */
    DWORD deadline = GetTickCount() + timeoutMs;

    for (;;) {
        DWORD now = GetTickCount();
        if (now >= deadline) return 0;      /* overall timeout */

        DWORD remaining = deadline - now;
        FD_ZERO(&readSet);
        FD_SET(g_sock, &readSet);
        tv.tv_sec  = (long)(remaining / 1000);
        tv.tv_usec = (long)((remaining % 1000) * 1000);

        int sel = select(0, &readSet, NULL, NULL, &tv);
        if (sel <= 0) return 0;             /* timeout or error */

        struct sockaddr_in from;
        int addrLen = sizeof(from);
        int recvLen = recvfrom(g_sock, (char *)buf, sizeof(buf), 0,
                               (struct sockaddr *)&from, &addrLen);
        if (recvLen < (int)(UDP_HEADER_SIZE + UDP_CRC_SIZE)) continue;

        /* Verify CRC */
        uint16_t pktPayloadLen = (uint16_t)buf[7] | ((uint16_t)buf[8] << 8);
        uint16_t expectedTotal = UDP_HEADER_SIZE + pktPayloadLen + UDP_CRC_SIZE;
        if (recvLen < (int)expectedTotal) continue;

        uint16_t crcOffset = UDP_HEADER_SIZE + pktPayloadLen;
        uint16_t recvCrc = (uint16_t)buf[crcOffset] |
                           ((uint16_t)buf[crcOffset + 1] << 8);
        uint16_t calcCrc = crc16_ccitt(buf, crcOffset);
        if (recvCrc != calcCrc) continue;

        /* Check version */
        if (buf[0] != PROTOCOL_VERSION) continue;

        /* Extract CMD */
        uint8_t cmd = buf[4];

        /* Silently discard ACK packets (they are handled by wait_ack) */
        if (cmd == CMD_ACK) continue;

        /* We only care about CMD_HEARTBEAT */
        if (cmd != CMD_HEARTBEAT) continue;
        if (pktPayloadLen < HB_PAYLOAD_SIZE) continue;

        /* Parse heartbeat payload: ROLE(1) + HB_SEQ(1) + UPTIME(2 LE) */
        const uint8_t *pl = &buf[UDP_HEADER_SIZE];
        if (outRole)   *outRole   = pl[0];
        if (outHbSeq)  *outHbSeq  = pl[1];
        if (outUptime) *outUptime = (uint16_t)pl[2] | ((uint16_t)pl[3] << 8);

        return 1;
    }
}
