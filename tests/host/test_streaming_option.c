/*
 * Host test for the build option X2CSCOPE_STREAMING of interface/X2Cscope.c.
 *
 * Linked like an application: interface/X2Cscope.c (X2Cscope_Init()) plus the library as a static archive.
 * The application calls only X2Cscope_Init() and X2Cscope_Communicate(). Built twice (see run_host_tests.sh):
 *   -DX2CSCOPE_STREAMING=1: Stream Control (0x16) is answered without error;
 *   without the define:     it is answered with 0x21 (service not available), and run_host_tests.sh checks
 *                           that the streaming code is not linked.
 * In both builds X2Cscope_HostDisconnected() (the optional call of TCP transports) can be called safely.
 */
#include <stdio.h>
#include <string.h>

#include "X2CscopeComm.h"
#include "X2Cscope.h"

/* ---------------------------------------------------------------- in-memory transport */

static uint8_t rxBuf[64];
static unsigned rxHead, rxTail;
static uint8_t txBuf[256];
static unsigned txLen;

void X2CscopeComm_SendByte(uint8_t data) { if (txLen < sizeof(txBuf)) { txBuf[txLen++] = data; } }
uint8_t X2CscopeComm_ReceiveByte(void) { return (rxTail < rxHead) ? rxBuf[rxTail++] : 0u; }
bool X2CscopeComm_IsByteAvailable(void) { return rxTail < rxHead; }
bool X2CscopeComm_IsSendReady(void) { return true; }

/* ---------------------------------------------------------------- helpers */

static int failures, checks;

static void check(int condition, const char *test, const char *what)
{
    checks++;
    if (!condition)
    {
        failures++;
        printf("FAIL  %-44s %s\n", test, what);
    }
}

/* Send one request frame (raw bytes as on the wire) and let X2Cscope process it. */
static void request(const uint8_t *frame, unsigned len)
{
    rxHead = rxTail = 0;
    txLen = 0;
    memcpy(rxBuf, frame, len);
    rxHead = len;
    for (int i = 0; i < 20; i++)
    {
        X2Cscope_Communicate();
    }
}

/* Service ID and error ID of the response, after SYN, SIZE and NODE (fill bytes skipped); -1 if none */
static int responseByte(unsigned index)
{
    unsigned n = 0;
    for (unsigned i = 1; i < txLen; i++)
    {
        if (txBuf[i] == 0x00u && (txBuf[i - 1] == 0x55u || txBuf[i - 1] == 0x02u) && i > 1u)
        {
            continue;   /* fill byte after a SYN value */
        }
        if (n++ == index + 2u)
        {
            return txBuf[i];
        }
    }
    return -1;
}
#define RESPONSE_SERVICE() responseByte(0u)
#define RESPONSE_ERROR() responseByte(1u)

/* Stream Control status: SYN, SIZE 2 (+ fill byte: 0x02 is the stream SYN), NODE, Service ID 0x16,
 * command 0x03, checksum (byte sum without fill bytes) */
static const uint8_t STREAM_STATUS[] = { 0x55, 0x02, 0x00, 0x01, 0x16, 0x03, 0x71 };
#define ERROR_SERVICE_NOT_AVAILABLE 0x21u

/* ---------------------------------------------------------------- main */

int main(void)
{
    X2Cscope_Init();

    request(STREAM_STATUS, sizeof(STREAM_STATUS));
    check(txLen >= 5u && txBuf[0] == 0x55 && RESPONSE_SERVICE() == 0x16, "stream status", "no response");
#if X2CSCOPE_STREAMING
    check(RESPONSE_ERROR() == 0x00, "stream status", "Stream Control not available");
#else
    check(RESPONSE_ERROR() == (int)ERROR_SERVICE_NOT_AVAILABLE, "stream status", "expected error 0x21");
#endif

    X2Cscope_HostDisconnected();        /* TCP transports call it when the connection closes */
    request(STREAM_STATUS, sizeof(STREAM_STATUS));
    check(RESPONSE_SERVICE() == 0x16, "after HostDisconnected", "no response");

    printf("%s: %d of %d checks failed (%s)\n", failures ? "FAILED" : "PASSED", failures, checks,
#if X2CSCOPE_STREAMING
           "X2CSCOPE_STREAMING 1"
#else
           "X2CSCOPE_STREAMING 0"
#endif
    );
    return failures ? 1 : 0;
}
