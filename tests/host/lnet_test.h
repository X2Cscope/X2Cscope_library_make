/*
 * Helpers for host tests that talk to the whole library through LNet frames (LNet v5):
 * an in-memory transport, request framing and response/stream frame decoding.
 *
 * Include this file in exactly one test source per executable; it defines the transport functions.
 */
#ifndef LNET_TEST_H
#define LNET_TEST_H

#include <stdio.h>
#include <string.h>

#include "X2CscopeComm.h"
#include "X2Cscope.h"

#define LNET_SYN 0x55u
#define LNET_SYN_STREAM 0x02u
#define LNET_NODE 0x01u

/* ---------------------------------------------------------------- in-memory transport */

static uint8_t rxBuf[1024];
static unsigned rxHead, rxTail;
static uint8_t txBuf[8192];
static unsigned txLen;
static int flushCount;
/* bytes the transport accepts until the next refill; negative = unlimited */
static int sendBudget = -1;
/* every n-th readiness query answers 'not ready' (a FIFO that is briefly full); 0 = never */
static unsigned sendStallEvery;
static unsigned sendQueries;

void X2CscopeComm_SendByte(uint8_t data)
{
    if (txLen < sizeof(txBuf)) { txBuf[txLen++] = data; }
    if (sendBudget > 0) { sendBudget--; }
}
uint8_t X2CscopeComm_ReceiveByte(void) { return (rxTail < rxHead) ? rxBuf[rxTail++] : 0u; }
bool X2CscopeComm_IsByteAvailable(void) { return rxTail < rxHead; }
bool X2CscopeComm_IsSendReady(void)
{
    if (sendStallEvery != 0u && (++sendQueries % sendStallEvery) == 0u) { return false; }
    return sendBudget != 0;
}
void X2CscopeComm_Flush(void) { flushCount++; }
void X2CscopeComm_PostInit(void) { }

/* ---------------------------------------------------------------- checks */

static int failures, checks;

static void check(int condition, const char *test, const char *what)
{
    checks++;
    if (!condition)
    {
        failures++;
        printf("FAIL  %-44s %s\n      sent %u bytes:", test, what, txLen);
        for (unsigned i = 0; i < txLen && i < 32u; i++)
        {
            printf(" %02X", txBuf[i]);
        }
        printf("\n");
    }
}

static int report(const char *variant)
{
    printf("%s: %d of %d checks failed (%s)\n", failures ? "FAILED" : "PASSED", failures, checks, variant);
    return failures ? 1 : 0;
}

/* ---------------------------------------------------------------- framing */

static unsigned putByte(uint8_t *out, unsigned n, uint8_t value, int fill)
{
    out[n++] = value;
    if (fill && (value == LNET_SYN || value == LNET_SYN_STREAM))
    {
        out[n++] = 0x00u;    /* fill byte, LNet v5 §3.6 */
    }
    return n;
}

/* Frame "SYN SIZE NODE DATA CHK" with fill bytes; data[0] is the service ID. Returns the length. */
static unsigned frameRequest(uint8_t *out, const uint8_t *data, unsigned size)
{
    unsigned n = 0;
    uint8_t sum = (uint8_t)(LNET_SYN + size + LNET_NODE);
    out[n++] = LNET_SYN;
    n = putByte(out, n, (uint8_t)size, 1);
    n = putByte(out, n, LNET_NODE, 1);
    for (unsigned i = 0; i < size; i++)
    {
        sum = (uint8_t)(sum + data[i]);
        n = putByte(out, n, data[i], 1);
    }
    if (sum == LNET_SYN || sum == LNET_SYN_STREAM) { sum = (uint8_t)~sum; }
    out[n++] = sum;
    return n;
}

/* Load a request into the receive buffer and run X2Cscope_Communicate() until it is answered. */
static void request(const uint8_t *data, unsigned size)
{
    uint8_t frame[600];
    unsigned len = frameRequest(frame, data, size);
    rxHead = rxTail = 0;
    txLen = 0;
    memcpy(rxBuf, frame, len);
    rxHead = len;
    for (int i = 0; i < 20; i++)
    {
        X2Cscope_Communicate();
    }
}

/*
 * Decode the next frame in txBuf starting at *pos (fill bytes removed, checksum verified).
 * Returns the SYN (0x55 or 0x02), or 0 if there is no complete valid frame. data receives SIZE bytes.
 */
static uint8_t nextFrame(unsigned *pos, uint8_t *data, unsigned *size)
{
    unsigned p = *pos;
    uint8_t raw[260];
    unsigned n = 0;
    if (p >= txLen || (txBuf[p] != LNET_SYN && txBuf[p] != LNET_SYN_STREAM)) { return 0; }
    uint8_t syn = txBuf[p++];
    uint8_t sum = syn;
    /* SIZE, NODE, DATA with fill bytes */
    while (p < txLen)
    {
        uint8_t v = txBuf[p++];
        raw[n++] = v;
        sum = (uint8_t)(sum + v);
        if (v == LNET_SYN || v == LNET_SYN_STREAM)
        {
            if (p >= txLen || txBuf[p] != 0x00u) { return 0; }
            p++;
        }
        if (n >= 2u && n == (unsigned)raw[0] + 2u) { break; }
    }
    if (n < 2u || n != (unsigned)raw[0] + 2u || p >= txLen) { return 0; }
    if (sum == LNET_SYN || sum == LNET_SYN_STREAM) { sum = (uint8_t)~sum; }
    if (txBuf[p] != sum || raw[1] != LNET_NODE) { return 0; }
    *size = raw[0];
    memcpy(data, &raw[2], raw[0]);
    *pos = p + 1u;
    return syn;
}

/* The only frame sent is a response to sid with this error ID. */
static int isResponse(uint8_t sid, uint8_t error)
{
    unsigned pos = 0, size = 0;
    uint8_t data[256];
    return nextFrame(&pos, data, &size) == LNET_SYN && pos == txLen && size >= 2u
           && data[0] == sid && data[1] == error;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

#endif
