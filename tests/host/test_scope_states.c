/*
 * Host test: Save Parameter (0x12) for the scope accepts only the implemented scope states.
 *
 * States 0, 1, 2, 7 and 8 are accepted. 3 and 9+ were never used; 4-6 were the online scope mode,
 * which was removed. These are answered with 0x14 Format error and leave the current configuration
 * unchanged.
 */
#include <stdint.h>
#include <sys/mman.h>

#include "lnet_test.h"

#define SID_LOAD_PARAM 0x11u
#define SID_SAVE_PARAM 0x12u
#define SCOPE_PARAM_ID 0x01u
#define LOAD_STATE_BYTE 2u   /* response: SID, error, then scope data; byte 0 = state */

int8_t X2CscopeArray[256];
const compilationDate_t compilationDate = { "Jan 01 2026", "12:00:00" };

static uint32_t *signal32;   /* sampled variable, below 4 GB (the scope uses 32-bit addresses) */

/* Save Parameter for the scope: one uint32 channel, triggered on the same variable. */
static void saveScope(uint8_t state)
{
    uint8_t d[40];
    unsigned n = 0;
    uint32_t addr = (uint32_t)(uintptr_t)signal32;
    d[n++] = SID_SAVE_PARAM; d[n++] = SCOPE_PARAM_ID; d[n++] = 0x00u;
    d[n++] = state; d[n++] = 1u; d[n++] = 0u; d[n++] = 0u;          /* state, 1 channel, prescaler 0 */
    d[n++] = 0u; put32(&d[n], addr); n += 4u; d[n++] = 4u;          /* address channel, 4 bytes */
    d[n++] = 0x84u; d[n++] = 0u; put32(&d[n], addr); n += 4u;       /* trigger: new format, 4-byte uint */
    put32(&d[n], 100u); n += 4u;                                    /* level */
    put32(&d[n], 0u); n += 4u;                                      /* delay */
    d[n++] = 1u; d[n++] = 0u;                                       /* rising edge, auto mode */
    request(d, n);
}

static int loadedState(void)
{
    const uint8_t load[] = { SID_LOAD_PARAM, SCOPE_PARAM_ID, 0x00u };
    unsigned pos = 0, size = 0;
    uint8_t data[256];
    request(load, sizeof(load));
    if (nextFrame(&pos, data, &size) != LNET_SYN || size < 3u || data[1] != 0x00u) { return -1; }
    return data[LOAD_STATE_BYTE];
}

int main(void)
{
    signal32 = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (signal32 == MAP_FAILED) { printf("mmap failed\n"); return 2; }

    X2Cscope_Config_t config = X2CSCOPE_CONFIG_INIT(
        X2CscopeComm_SendByte, X2CscopeComm_ReceiveByte, X2CscopeComm_IsByteAvailable,
        X2CscopeComm_IsSendReady, X2CscopeComm_Flush,
        (void*)X2CscopeArray, sizeof(X2CscopeArray), 0x0001, compilationDate);
    X2Cscope_InitialiseEx(&config);

    static const uint8_t valid[] = { 0u, 1u, 2u, 7u, 8u };
    for (unsigned i = 0; i < sizeof(valid); i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "save scope state %u", valid[i]);
        saveScope(valid[i]);
        check(isResponse(SID_SAVE_PARAM, 0x00u), name, "expected success");
        check(loadedState() == valid[i], name, "Load Parameter reports another state");
    }

    static const uint8_t reserved[] = { 3u, 4u, 5u, 6u, 9u, 0xFFu };
    for (unsigned i = 0; i < sizeof(reserved); i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "save scope state %u (reserved)", reserved[i]);
        saveScope(1u);                                   /* a valid configuration first */
        saveScope(reserved[i]);
        check(isResponse(SID_SAVE_PARAM, 0x14u), name, "expected 0x14 Format error");
        check(loadedState() == 1, name, "the previous configuration was changed");
    }

    return report("scope states");
}
