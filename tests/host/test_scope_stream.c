/*
 * Host test for scope streaming (doc/scope_streaming.md) through the whole library:
 * X2Cscope_Update() as the sample interrupt, X2Cscope_Communicate() as the main loop, and an
 * in-memory transport that accepts a limited number of bytes per main-loop call.
 *
 * Built twice (see run_host_tests.sh):
 *   without -DNO_STREAMING: the application calls X2Cscope_EnableStreaming(); the stream samples the
 *                          scope channels (Save Parameter), capture and stream are exclusive;
 *   with    -DNO_STREAMING: it does not; Stream Control is answered with 0x21 and the scope
 *                          version stays 2.
 */
#include <stdint.h>
#include <sys/mman.h>

#include "lnet_test.h"

#define SID_LOAD_PARAM 0x11u
#define SID_SAVE_PARAM 0x12u
#define SID_STREAM 0x16u
#define SCOPE_PARAM_ID 0x01u
#define SCOPE_SIZE 1000u
#define FLAG_LOST 0x01u
#define FLAG_PRESCALER 0x02u
#define FLAG_STOPPED 0x04u
#define FLAG_CONFIG 0x08u
#define FLAG_HOST_LOST 0x10u

int8_t X2CscopeArray[SCOPE_SIZE];
const compilationDate_t compilationDate = { "Jan 01 2026", "12:00:00" };

/* sampled variables (below 4 GB: the scope uses 32-bit addresses) */
typedef struct { uint32_t tick; uint16_t half; uint8_t pattern; uint8_t spare; } tSignals;
static tSignals *sig;
static uint32_t testTick;          /* ticks since the stream was started */

/* ---------------------------------------------------------------- frame log */

typedef struct {
    uint8_t syn;
    unsigned size;
    uint8_t data[256];
} tFrame;

static tFrame frames[4096];
static unsigned frameCount, parsePos;
static int badFrames;

/* Parse complete frames from txBuf; 1 = frame, 0 = incomplete, -1 = invalid */
static int parseOne(tFrame *f)
{
    unsigned p = parsePos, n = 0;
    uint8_t raw[260], sum;
    if (p >= txLen) { return 0; }
    f->syn = txBuf[p++];
    if (f->syn != LNET_SYN && f->syn != LNET_SYN_STREAM) { parsePos++; return -1; }
    sum = f->syn;
    for (;;)
    {
        if (p >= txLen) { return 0; }
        uint8_t v = txBuf[p++];
        raw[n++] = v;
        sum = (uint8_t)(sum + v);
        if (v == LNET_SYN || v == LNET_SYN_STREAM)
        {
            if (p >= txLen) { return 0; }
            if (txBuf[p++] != 0x00u) { parsePos++; return -1; }
        }
        if (n >= 2u && n == (unsigned)raw[0] + 2u) { break; }
    }
    if (p >= txLen) { return 0; }
    if (sum == LNET_SYN || sum == LNET_SYN_STREAM) { sum = (uint8_t)~sum; }
    if (txBuf[p] != sum || raw[1] != LNET_NODE) { parsePos++; return -1; }
    f->size = raw[0];
    memcpy(f->data, &raw[2], raw[0]);
    parsePos = p + 1u;
    return 1;
}

static void collect(void)
{
    int r;
    while (frameCount < sizeof(frames) / sizeof(frames[0]) && (r = parseOne(&frames[frameCount])) != 0)
    {
        if (r < 0) { badFrames++; } else { frameCount++; }
    }
    if (parsePos == txLen) { txLen = 0; parsePos = 0; }
}

static void resetLog(void) { frameCount = 0; txLen = 0; parsePos = 0; badFrames = 0; }

/* ---------------------------------------------------------------- traffic */

static void queueRequest(const uint8_t *data, unsigned size)
{
    uint8_t frame[600];
    unsigned len = frameRequest(frame, data, size);
    if (rxTail == rxHead) { rxHead = rxTail = 0; }
    memcpy(&rxBuf[rxHead], frame, len);
    rxHead += len;
}

static void mainLoop(int budget)
{
    sendBudget = budget;
    X2Cscope_Communicate();
    collect();
}

/* run ticks: the "interrupt" samples, the main loop runs every commEvery ticks */
static void run(unsigned ticks, unsigned commEvery, int budget)
{
    for (unsigned i = 0; i < ticks; i++)
    {
        sig->tick = testTick;
        sig->half = (uint16_t)(testTick * 3u);
        sig->pattern = (testTick & 1u) ? 0x55u : 0x02u;   /* SYN values: fill bytes in every frame */
        X2Cscope_Update();
        testTick++;
        if (commEvery != 0 && (i % commEvery) == commEvery - 1u)
        {
            mainLoop(budget);
        }
    }
}

/* last response frame (SYN 0x55) in the log for sid, or 0 */
static const tFrame *response(uint8_t sid)
{
    for (unsigned i = frameCount; i-- > 0;)
    {
        if (frames[i].syn == LNET_SYN && frames[i].size >= 2u && frames[i].data[0] == sid) { return &frames[i]; }
    }
    return 0;
}

static const tFrame *transact(const uint8_t *data, unsigned size)
{
    queueRequest(data, size);
    for (int i = 0; i < 40; i++) { mainLoop(-1); }
    return response(data[0]);
}

/* main loop without new samples: send what is still in the ring */
static void drain(void) { for (int i = 0; i < 20; i++) { mainLoop(-1); } }

static unsigned streamFrames(void)
{
    unsigned n = 0;
    for (unsigned i = 0; i < frameCount; i++) { n += frames[i].syn == LNET_SYN_STREAM; }
    return n;
}

/* ---------------------------------------------------------------- requests */

static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* Save Parameter of the test signals selected by mask: bit 0 tick (4 B), bit 1 half (2 B),
   bit 2 pattern (1 B); the scope channels are also the stream channels. Returns the response. */
static const tFrame *saveScope(uint8_t state, uint8_t mask)
{
    uint8_t d[64];
    unsigned n = 0, count = 0;
    void *addr[3] = { &sig->tick, &sig->half, &sig->pattern };
    static const uint8_t sizes[3] = { 4u, 2u, 1u };
    for (unsigned i = 0; i < 3; i++) { count += (mask >> i) & 1u; }
    d[n++] = SID_SAVE_PARAM; d[n++] = SCOPE_PARAM_ID; d[n++] = 0x00u;
    d[n++] = state; d[n++] = (uint8_t)count; d[n++] = 0u; d[n++] = 0u;
    for (unsigned i = 0; i < 3; i++)
    {
        if (!(mask & (1u << i))) { continue; }
        d[n++] = 0u; put32(&d[n], (uint32_t)(uintptr_t)addr[i]); n += 4u; d[n++] = sizes[i];
    }
    d[n++] = 0x84u; d[n++] = 0u; put32(&d[n], (uint32_t)(uintptr_t)&sig->tick); n += 4u;
    put32(&d[n], 0xFFFFFFF0u); n += 4u;      /* level: never reached */
    put32(&d[n], 0u); n += 4u;
    d[n++] = 1u; d[n++] = 1u;                /* rising edge, normal mode */
    return transact(d, n);
}

static const tFrame *streamCommand(uint8_t cmd)
{
    uint8_t d[2] = { SID_STREAM, cmd };
    return transact(d, sizeof(d));
}

/* Start request: [SID][0x01][prescaler 2][ring 2][flags][keep-alive 4]; streams the scope channels */
static const tFrame *streamStartRequest(uint16_t prescaler, uint16_t ring, uint8_t flags, uint32_t keepAlive)
{
    uint8_t d[11];
    d[0] = SID_STREAM; d[1] = 0x01u;
    d[2] = (uint8_t)prescaler; d[3] = (uint8_t)(prescaler >> 8);
    d[4] = (uint8_t)ring; d[5] = (uint8_t)(ring >> 8);
    d[6] = flags;
    put32(&d[7], keepAlive);
    const tFrame *r = transact(d, sizeof(d));
    testTick = 0;
    return r;
}

/* Stream the test signals of mask: stop a running stream (final frame), set the scope channels,
   start. The frame log is cleared after the stop. */
static const tFrame *streamStart(uint8_t mask, uint16_t prescaler, uint16_t ring, uint8_t flags, uint32_t keepAlive)
{
    streamCommand(0x00u);
    drain();
    resetLog();
    saveScope(0u, mask);
    return streamStartRequest(prescaler, ring, flags, keepAlive);
}

static const tFrame *loadScope(void)
{
    uint8_t d[3] = { SID_LOAD_PARAM, SCOPE_PARAM_ID, 0x00u };
    return transact(d, sizeof(d));
}

static int isSaveError(const tFrame *r, uint8_t error)
{
    return r != 0 && r->size >= 2u && r->data[1] == error;
}

/* ---------------------------------------------------------------- stream checks */

typedef struct {
    unsigned frames, samples, lost, gaps, maxK;
    unsigned valueErrors, orderErrors, gapErrors;
    uint8_t flagsOr;
    uint16_t lastPrescaler;
} tStreamStats;

/* Sample layouts: which channels a stream sample holds */
#define LAYOUT_TICK 0          /* mask 0x01: tick (4 B) */
#define LAYOUT_TICK_PATTERN 1  /* mask 0x05: tick, pattern (5 B) */
#define LAYOUT_ALL 2           /* mask 0x07: tick, half, pattern (7 B) */

/* Check all stream frames in the log: consecutive timestamps, every gap exactly the lost samples,
   and sample values equal to the tick they were taken at. */
static tStreamStats checkStream(unsigned sampleSize, int layout)
{
    tStreamStats st = { 0 };
    uint32_t expected = 0;
    int first = 1;
    for (unsigned i = 0; i < frameCount; i++)
    {
        const tFrame *f = &frames[i];
        if (f->syn != LNET_SYN_STREAM) { continue; }
        st.frames++;
        uint8_t flags = f->data[1];
        uint32_t ts = rd32(&f->data[2]);
        uint16_t p = rd16(&f->data[6]);
        uint16_t lost = rd16(&f->data[8]);
        unsigned k = f->data[10];
        st.flagsOr |= flags;
        st.lastPrescaler = p;
        if (f->size != 11u + k * sampleSize || f->data[0] != 0x01u) { st.orderErrors++; continue; }
        if (!first && !(flags & FLAG_STOPPED))
        {
            /* a gap is exactly the lost samples; a prescaler change mixes old and new periods */
            if (lost != 0) { st.gaps++; }
            if (!(flags & FLAG_PRESCALER) && ts != expected + (uint32_t)lost * ((uint32_t)p + 1u)) { st.gapErrors++; }
            if ((flags & FLAG_PRESCALER) && ts < expected) { st.gapErrors++; }
        }
        first = 0;
        st.lost += lost;
        if (k > st.maxK) { st.maxK = k; }
        for (unsigned j = 0; j < k; j++)
        {
            const uint8_t *smp = &f->data[11 + j * sampleSize];
            uint32_t tick = ts + j * ((uint32_t)p + 1u);
            if (rd32(smp) != tick) { st.valueErrors++; }
            if (layout == LAYOUT_ALL && rd16(&smp[4]) != (uint16_t)(tick * 3u)) { st.valueErrors++; }
            if (layout != LAYOUT_TICK && smp[layout == LAYOUT_ALL ? 6 : 4] != ((tick & 1u) ? 0x55u : 0x02u))
            {
                st.valueErrors++;
            }
        }
        st.samples += k;
        if (k != 0) { expected = ts + k * ((uint32_t)p + 1u); }
    }
    return st;
}

static int isStreamResponse(const tFrame *r, uint8_t error)
{
    return r != 0 && r->data[1] == error && (error != 0 || r->size == 18u);
}


/* ---------------------------------------------------------------- main */

int main(void)
{
    sig = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (sig == MAP_FAILED) { printf("mmap failed\n"); return 2; }

    X2Cscope_Config_t config = X2CSCOPE_CONFIG_INIT(
        X2CscopeComm_SendByte, X2CscopeComm_ReceiveByte, X2CscopeComm_IsByteAvailable,
        X2CscopeComm_IsSendReady, X2CscopeComm_Flush,
        (void*)X2CscopeArray, sizeof(X2CscopeArray), 0x0001, compilationDate);
    X2Cscope_InitialiseEx(&config);
#ifndef NO_STREAMING
    X2Cscope_EnableStreaming();
#endif
    const tFrame *r;

#ifndef NO_STREAMING
    /* no scope channels configured yet: nothing to stream */
    check(isStreamResponse(streamStartRequest(0u, 0u, 0u, 0u), 0x14u), "start without scope channels", "expected 0x14");
#endif

    /* offline capture (state 2, sampling without trigger) stores consecutive samples of all channels */
    saveScope(2u, 0x07u);
    testTick = 0;
    run(200, 1, -1);
    {
        const unsigned dataset = 7u, count = SCOPE_SIZE / dataset;
        unsigned bad = 0;
        uint32_t first = rd32((const uint8_t*)&X2CscopeArray[0]);
        for (unsigned i = 0; i < count; i++)
        {
            const uint8_t* d = (const uint8_t*)&X2CscopeArray[i * dataset];
            uint32_t tick = first + i;
            bad += rd32(d) != tick;
            bad += rd16(&d[4]) != (uint16_t)(tick * 3u);
            bad += d[6] != ((tick & 1u) ? 0x55u : 0x02u);
        }
        check(bad == 0u, "offline capture values", "wrong sample values in the scope buffer");
    }

    saveScope(0u, 0x07u);                    /* channels configured, offline capture idle */
    r = loadScope();
    check(r != 0 && r->size >= 31u && rd32(&r->data[26]) == SCOPE_SIZE, "array size", "not the whole array");

#ifdef NO_STREAMING
    check(r != 0 && r->data[30] == 0x82u, "scope version without streaming", "expected 0x82");
    r = streamCommand(0x03u);
    check(isStreamResponse(r, 0x21u), "stream control without streaming", "expected 0x21 Service not available");
    r = streamStartRequest(0u, 4u, 0u, 0u);
    run(200, 1, -1);
    check(streamFrames() == 0, "no stream frames without streaming", "stream frames were sent");
    return report("streaming not enabled");
#else
    check(r != 0 && r->data[30] == 0x83u, "scope version with streaming", "expected 0x83");

    /* ---- requests are validated */
    resetLog();
    r = streamCommand(0x03u);
    check(isStreamResponse(r, 0u) && r->data[2] == 0u, "status before start", "not stopped");
    {
        /* request of the earlier format with a channel list */
        uint8_t old[17] = { SID_STREAM, 0x01u, 0, 0, 4, 0, 0, 0, 0, 0, 0, 1u, 0, 0, 0, 0, 4u };
        check(isStreamResponse(transact(old, sizeof(old)), 0x14u), "start with a channel list", "expected 0x14");
        uint8_t shortReq[10] = { SID_STREAM, 0x01u, 0, 0, 4, 0, 0, 0, 0, 0 };
        check(isStreamResponse(transact(shortReq, sizeof(shortReq)), 0x14u), "start too short", "expected 0x14");
    }
    check(isStreamResponse(streamStartRequest(0u, (uint16_t)(SCOPE_SIZE / 7u + 1u), 0u, 0u), 0x15u),
          "start, ring larger than the array", "expected 0x15");
    { const uint8_t bad[] = { SID_STREAM, 0x07u }; check(isStreamResponse(transact(bad, 2), 0x14u), "unknown command", "expected 0x14"); }
    saveScope(1u, 0x07u);                    /* offline capture waiting for its trigger */
    check(isStreamResponse(streamStartRequest(0u, 4u, 0u, 0u), 0x24u), "start while a capture runs", "expected 0x24 Scope busy");
    saveScope(0u, 0x07u);
    run(50, 1, -1);
    check(streamFrames() == 0, "no stream frames before start", "a stream frame was sent");

    /* ---- ring 0: the whole scope array */
    r = streamStart(0x07u, 0u, 0u, 0u, 0u);
    check(isStreamResponse(r, 0u) && rd16(&r->data[6]) == SCOPE_SIZE / 7u && rd32(&r->data[9]) == (SCOPE_SIZE / 7u) * 7u,
          "ring 0 uses the whole array", "wrong ring size");

    /* ---- continuous stream of the scope channels tick + pattern (5 B), prescaler 1 */
    r = streamStart(0x05u, 1u, 8u, 0u, 0u);
    check(isStreamResponse(r, 0u) && r->data[2] == 1u && r->data[3] == 2u && r->data[8] == 5u
          && rd16(&r->data[4]) == 1u && rd16(&r->data[6]) == 8u && rd32(&r->data[9]) == 40u, "start response", "wrong fields");
    r = loadScope();
    check(r != 0 && rd32(&r->data[26]) == SCOPE_SIZE && r->data[2] == 0u, "load parameter while streaming", "array or state changed");
    resetLog();
    run(2000, 3, -1);
    drain();
    tStreamStats st = checkStream(5u, LAYOUT_TICK_PATTERN);
    check(badFrames == 0, "continuous: frames valid", "invalid frame or fill byte");
    check(st.samples == 1000u && st.lost == 0u, "continuous: all samples", "samples lost or missing");
    check(st.valueErrors == 0u && st.gapErrors == 0u && st.orderErrors == 0u, "continuous: values and timestamps", "wrong");

    /* ---- requests are answered while stream frames are sent; frames are never interrupted */
    resetLog();
    for (int i = 0; i < 20; i++)
    {
        const uint8_t status[2] = { SID_STREAM, 0x03u };
        queueRequest(status, 2);
        run(20, 1, 9);                       /* 9 bytes per main-loop call: frames span calls */
        queueRequest(status, 2);
        sendStallEvery = 5u;                 /* transmitter briefly not ready inside a frame */
        run(20, 1, -1);
        sendStallEvery = 0u;
    }
    run(200, 1, -1);
    unsigned responses = 0;
    for (unsigned i = 0; i < frameCount; i++) { responses += frames[i].syn == LNET_SYN && frames[i].data[0] == SID_STREAM; }
    st = checkStream(5u, LAYOUT_TICK_PATTERN);
    check(badFrames == 0, "interleaved: no interrupted frame", "invalid frame in the byte stream");
    check(responses == 40u, "interleaved: every request answered", "responses missing");
    check(st.valueErrors == 0u && st.gapErrors == 0u, "interleaved: stream intact", "wrong values or gaps");

    /* ---- exclusive: Save Parameter is refused while streaming, the stream goes on */
    resetLog();
    check(isSaveError(saveScope(0u, 0x07u), 0x24u), "save parameter while streaming", "expected 0x24 Scope busy");
    check(isSaveError(saveScope(2u, 0x01u), 0x24u), "capture while streaming", "expected 0x24 Scope busy");
    run(100, 1, -1);
    st = checkStream(5u, LAYOUT_TICK_PATTERN);
    check(!(st.flagsOr & FLAG_STOPPED) && st.samples > 0u && st.valueErrors == 0u, "stream unchanged", "stopped or wrong");

    /* ---- the host cannot keep up: drop mode, gaps at frame boundaries equal to the lost count */
    streamStart(0x07u, 0u, 4u, 0u, 0u);      /* tick + half + pattern (7 B), every tick */
    run(3000, 10, -1);
    st = checkStream(7u, LAYOUT_ALL);
    check(badFrames == 0 && st.valueErrors == 0u, "overload: samples correct", "wrong values");
    check(st.lost > 0u && st.gaps > 0u && st.gapErrors == 0u, "overload: losses reported at gaps", "no or wrong gaps");
    check(st.samples + st.lost >= 2900u, "overload: every due sample stored or counted", "samples unaccounted");

    /* ---- the whole array as ring absorbs a stall that a small ring does not */
    {
        unsigned lostSmall, lostWhole;
        streamStart(0x07u, 0u, 4u, 0u, 0u);
        run(100, 1, -1); run(120, 0, -1); run(300, 1, -1); drain();
        lostSmall = checkStream(7u, LAYOUT_ALL).lost;
        streamStart(0x07u, 0u, 0u, 0u, 0u);
        run(100, 1, -1); run(120, 0, -1); run(300, 1, -1); drain();
        st = checkStream(7u, LAYOUT_ALL);
        lostWhole = st.lost;
        check(lostSmall > 0u && lostWhole == 0u && st.valueErrors == 0u && st.samples == 520u,
              "whole-array ring absorbs a 120-tick stall", "samples lost with the whole array");
    }

    /* ---- a stall of more than 65535 samples: the lost count saturates at 0xFFFF (16-bit frame field)
       instead of wrapping; the timestamp of the next frame shows the real gap */
    streamStart(0x01u, 0u, 4u, 0u, 0u);
    run(20, 1, -1); run(70000, 0, -1); run(100, 1, -1); drain();
    {
        uint16_t maxLost = 0;
        uint32_t lastTs = 0, gapTs = 0;
        for (unsigned i = 0; i < frameCount; i++)
        {
            const tFrame *f = &frames[i];
            if (f->syn != LNET_SYN_STREAM) { continue; }
            uint16_t lost = rd16(&f->data[8]);
            uint32_t ts = rd32(&f->data[2]);
            if (lost > maxLost) { maxLost = lost; gapTs = ts - lastTs; }
            if (f->data[10] != 0u) { lastTs = ts + (uint32_t)(f->data[10] - 1u); }
        }
        check(maxLost == 0xFFFFu && gapTs > 0x10000u, "lost count saturates", "lost count wrapped or gap missing");
    }

    /* ---- irregular main loop: every gap still equals the samples lost in it */
    streamStart(0x07u, 0u, 4u, 0u, 0u);
    {
        uint32_t lcg = 12345u;
        for (int i = 0; i < 4000; i++)
        {
            lcg = lcg * 1103515245u + 12345u;
            run(1, 0, -1);
            if (((lcg >> 16) & 15u) < 2u) { mainLoop(-1); }   /* about every 8th tick, irregular */
        }
    }
    drain();
    st = checkStream(7u, LAYOUT_ALL);
    check(badFrames == 0 && st.valueErrors == 0u, "irregular: samples correct", "wrong values");
    check(st.gaps > 10u && st.gapErrors == 0u, "irregular: gaps equal lost samples", "gap does not match lost count");
    check(st.samples + st.lost == 4000u, "irregular: every due sample stored or counted", "samples unaccounted");

    /* ---- the start flag "automatic prescaler" is reserved: the device never changes the prescaler itself,
       the host sets it (section 8.4); losses are still counted */
    streamStart(0x07u, 0u, 2u, 0x01u, 0u);
    run(4000, 10, -1);
    st = checkStream(7u, LAYOUT_ALL);
    check(!(st.flagsOr & FLAG_PRESCALER) && st.lastPrescaler == 0u && st.lost > 0u, "no device-side prescaler change",
          "the device changed the prescaler");
    r = streamCommand(0x03u);
    check(isStreamResponse(r, 0u) && rd16(&r->data[4]) == 0u, "status: prescaler unchanged", "mismatch");

    /* ---- set prescaler from the host */
    streamStart(0x05u, 0u, 8u, 0u, 0u);
    run(100, 1, -1);
    { const uint8_t sp[4] = { SID_STREAM, 0x02u, 4u, 0u }; transact(sp, 4); }
    run(500, 1, -1);
    st = checkStream(5u, LAYOUT_TICK_PATTERN);
    check(st.lastPrescaler == 4u && (st.flagsOr & FLAG_PRESCALER), "set prescaler", "not applied or not flagged");
    check(st.valueErrors == 0u && st.gapErrors == 0u, "set prescaler: timestamps", "wrong after the change");

    /* ---- stop: final frame, then silence; the scope can be configured and capture again */
    resetLog();
    r = streamCommand(0x00u);
    run(50, 1, -1);
    check(isStreamResponse(r, 0u) && r->data[2] == 0u, "stop response", "still running");
    check(frames[frameCount - 1u].syn == LNET_SYN_STREAM && (frames[frameCount - 1u].data[1] & FLAG_STOPPED)
          && frames[frameCount - 1u].data[10] == 0u, "stop: final frame", "no final frame");
    resetLog();
    run(100, 1, -1);
    check(streamFrames() == 0u, "after stop: no frames", "frames after stop");
    check(isStreamResponse(streamCommand(0x00u), 0u) && streamFrames() == 0u, "stop when stopped", "final frame sent again");
    check(isSaveError(saveScope(2u, 0x01u), 0u), "save parameter after stop", "refused");
    testTick = 0;
    run(400, 1, -1);
    {
        unsigned bad = 0, count = SCOPE_SIZE / 4u;
        uint32_t first = rd32((const uint8_t*)&X2CscopeArray[0]);
        for (unsigned i = 0; i < count; i++) { bad += rd32((const uint8_t*)&X2CscopeArray[4 * i]) != first + i; }
        r = loadScope();
        check(bad == 0u && r != 0 && r->data[2] == 0u, "capture after the stream, whole array", "capture wrong or not finished");
    }

    /* ---- keep-alive: no request for 100 ticks stops the stream */
    streamStart(0x01u, 9u, 4u, 0u, 100u);
    run(300, 1, -1);
    st = checkStream(4u, LAYOUT_TICK);
    check((st.flagsOr & (FLAG_STOPPED | FLAG_HOST_LOST)) == (FLAG_STOPPED | FLAG_HOST_LOST), "keep-alive timeout", "stream not stopped");
    streamStart(0x01u, 9u, 4u, 0u, 100u);
    for (int i = 0; i < 10; i++) { streamCommand(0x03u); run(60, 1, -1); }
    st = checkStream(4u, LAYOUT_TICK);
    check(!(st.flagsOr & FLAG_STOPPED), "keep-alive with traffic", "stopped although the host sent requests");

    /* ---- transport disconnect */
    resetLog();
    X2Cscope_HostDisconnected();
    run(20, 1, -1);
    st = checkStream(4u, LAYOUT_TICK);
    check((st.flagsOr & (FLAG_STOPPED | FLAG_HOST_LOST)) == (FLAG_STOPPED | FLAG_HOST_LOST), "host disconnected", "stream not stopped");

    return report("streaming enabled");
#endif
}
