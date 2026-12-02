/*
 * Host test for scope streaming (doc/scope_streaming.md) through the whole library:
 * X2Cscope_Update() as the sample interrupt, X2Cscope_Communicate() as the main loop, and an
 * in-memory transport that accepts a limited number of bytes per main-loop call.
 *
 * Built twice (see run_host_tests.sh):
 *   without -DNO_STREAMING: the application calls X2Cscope_EnableStreaming();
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

/* Save Parameter: channels tick (4 B), half (2 B), pattern (1 B); state and channel count */
static void saveScope(uint8_t state, unsigned channels)
{
    uint8_t d[64];
    unsigned n = 0;
    void *addr[3] = { &sig->tick, &sig->half, &sig->pattern };
    static const uint8_t sizes[3] = { 4u, 2u, 1u };
    d[n++] = SID_SAVE_PARAM; d[n++] = SCOPE_PARAM_ID; d[n++] = 0x00u;
    d[n++] = state; d[n++] = (uint8_t)channels; d[n++] = 0u; d[n++] = 0u;
    for (unsigned i = 0; i < channels; i++)
    {
        d[n++] = 0u; put32(&d[n], (uint32_t)(uintptr_t)addr[i]); n += 4u; d[n++] = sizes[i];
    }
    d[n++] = 0x84u; d[n++] = 0u; put32(&d[n], (uint32_t)(uintptr_t)&sig->tick); n += 4u;
    put32(&d[n], 0xFFFFFFF0u); n += 4u;      /* level: never reached */
    put32(&d[n], 0u); n += 4u;
    d[n++] = 1u; d[n++] = 1u;                /* rising edge, normal mode */
    transact(d, n);
}

#define ADDR_BYTES 4u          /* 32-bit address width of the host test target */

/* Start request with explicit channels (address, size); n channels */
static const tFrame *streamStartChannels(void *const *addr, const uint8_t *size, unsigned n, uint16_t prescaler,
                                         uint16_t ring, uint8_t flags, uint32_t keepAlive)
{
    uint8_t d[12 + 9 * (ADDR_BYTES + 1)];
    unsigned len = 12;
    d[0] = SID_STREAM; d[1] = 0x01u;
    d[2] = (uint8_t)prescaler; d[3] = (uint8_t)(prescaler >> 8);
    d[4] = (uint8_t)ring; d[5] = (uint8_t)(ring >> 8);
    d[6] = flags;
    put32(&d[7], keepAlive);
    d[11] = (uint8_t)n;
    for (unsigned i = 0; i < n; i++)
    {
        put32(&d[len], (uint32_t)(uintptr_t)addr[i]);
        d[len + ADDR_BYTES] = size[i];
        len += ADDR_BYTES + 1;
    }
    const tFrame *r = transact(d, len);
    testTick = 0;
    return r;
}

/* Stream the test signals selected by mask: bit 0 tick (4 B), bit 1 half (2 B), bit 2 pattern (1 B) */
static const tFrame *streamStart(uint8_t mask, uint16_t prescaler, uint16_t ring, uint8_t flags, uint32_t keepAlive)
{
    void *all[3] = { &sig->tick, &sig->half, &sig->pattern };
    static const uint8_t sizes[3] = { 4u, 2u, 1u };
    void *addr[3];
    uint8_t size[3];
    unsigned n = 0;
    for (unsigned i = 0; i < 3; i++)
    {
        if (mask & (1u << i)) { addr[n] = all[i]; size[n] = sizes[i]; n++; }
    }
    const tFrame *r = streamStartChannels(addr, size, n, prescaler, ring, flags, keepAlive);
    testTick = 0;
    return r;
}

static const tFrame *streamCommand(uint8_t cmd)
{
    uint8_t d[2] = { SID_STREAM, cmd };
    return transact(d, sizeof(d));
}

static const tFrame *loadScope(void)
{
    uint8_t d[3] = { SID_LOAD_PARAM, SCOPE_PARAM_ID, 0x00u };
    return transact(d, sizeof(d));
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

    /* offline capture (state 2, sampling without trigger) stores consecutive samples of all channels */
    saveScope(2u, 3u);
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

    saveScope(0u, 3u);                       /* channels configured, offline capture idle */
    r = loadScope();
    check(r != 0 && r->size >= 31u && rd32(&r->data[26]) == SCOPE_SIZE, "array size without stream", "not the whole array");

#ifdef NO_STREAMING
    check(r != 0 && r->data[30] == 0x82u, "scope version without streaming", "expected 0x82");
    r = streamCommand(0x03u);
    check(isStreamResponse(r, 0x21u), "stream control without streaming", "expected 0x21 Service not available");
    r = streamStart(0x01u, 0u, 4u, 0u, 0u);
    run(200, 1, -1);
    check(streamFrames() == 0, "no stream frames without streaming", "stream frames were sent");
    return report("streaming not enabled");
#else
    check(r != 0 && r->data[30] == 0x83u, "scope version with streaming", "expected 0x83");

    /* ---- requests are validated */
    resetLog();
    r = streamCommand(0x03u);
    check(isStreamResponse(r, 0u) && r->data[2] == 0u, "status before start", "not stopped");
    check(isStreamResponse(streamStart(0x00u, 0u, 4u, 0u, 0u), 0x14u), "start, no channel", "expected 0x14");
    {
        void *a[9] = { &sig->tick, &sig->tick, &sig->tick, &sig->tick, &sig->tick, &sig->tick, &sig->tick,
                       &sig->tick, &sig->tick };
        const uint8_t one[9] = { 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u };
        const uint8_t zero[1] = { 0u }, nine[1] = { 9u };
        check(isStreamResponse(streamStartChannels(a, one, 9u, 0u, 4u, 0u, 0u), 0x14u), "start, 9 channels", "expected 0x14");
        check(isStreamResponse(streamStartChannels(a, zero, 1u, 0u, 4u, 0u, 0u), 0x14u), "start, size 0", "expected 0x14");
        check(isStreamResponse(streamStartChannels(a, nine, 1u, 0u, 4u, 0u, 0u), 0x14u), "start, size 9", "expected 0x14");
        uint8_t shortReq[12] = { SID_STREAM, 0x01u, 0, 0, 4, 0, 0, 0, 0, 0, 0, 2u };   /* 2 channels announced, none sent */
        check(isStreamResponse(transact(shortReq, sizeof(shortReq)), 0x14u), "start, channel list too short", "expected 0x14");
    }
    check(isStreamResponse(streamStart(0x01u, 0u, 0u, 0u, 0u), 0x14u), "start, ring 0", "expected 0x14");
    check(isStreamResponse(streamStart(0x01u, 0u, 250u, 0u, 0u), 0x15u), "start, ring = whole array", "expected 0x15");
    { const uint8_t bad[] = { SID_STREAM, 0x07u }; check(isStreamResponse(transact(bad, 2), 0x14u), "unknown command", "expected 0x14"); }
    saveScope(1u, 3u);                       /* offline capture waiting for its trigger */
    check(isStreamResponse(streamStart(0x01u, 0u, 4u, 0u, 0u), 0x24u), "start while offline capture runs", "expected 0x24 Scope busy");
    saveScope(0u, 3u);
    run(50, 1, -1);
    check(streamFrames() == 0, "no stream frames before start", "a stream frame was sent");

    /* ---- continuous stream: channels tick + pattern (5 B), prescaler 1, the main loop keeps up */
    resetLog();
    r = streamStart(0x05u, 1u, 8u, 0u, 0u);
    check(isStreamResponse(r, 0u) && r->data[2] == 1u && r->data[3] == 2u && r->data[8] == 5u
          && rd16(&r->data[4]) == 1u && rd16(&r->data[6]) == 8u, "start response", "wrong fields");
    check(isStreamResponse(r, 0u) && rd32(&r->data[9]) == ((SCOPE_SIZE - 40u) & ~3u), "offline region", "expected 960");
    r = loadScope();
    check(r != 0 && rd32(&r->data[26]) == 960u, "load parameter reports offline region", "array size not 960");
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

    /* ---- re-arming with the same channels keeps the stream; Save Parameter uses the offline region */
    resetLog();
    saveScope(0u, 3u);
    run(100, 1, -1);
    st = checkStream(5u, LAYOUT_TICK_PATTERN);
    check(!(st.flagsOr & FLAG_STOPPED) && st.samples > 0u, "re-arm, same channels", "the stream stopped");
    r = loadScope();
    check(r != 0 && rd32(&r->data[26]) == 960u, "re-arm keeps offline region", "array size changed");

    /* ---- the host cannot keep up: drop mode, gaps at frame boundaries equal to the lost count */
    streamCommand(0x00u);
    run(20, 1, -1);
    resetLog();
    streamStart(0x07u, 0u, 4u, 0u, 0u);      /* tick + half + pattern (7 B), every tick */
    run(3000, 10, -1);
    st = checkStream(7u, LAYOUT_ALL);
    check(badFrames == 0 && st.valueErrors == 0u, "overload: samples correct", "wrong values");
    check(st.lost > 0u && st.gaps > 0u && st.gapErrors == 0u, "overload: losses reported at gaps", "no or wrong gaps");
    check(st.samples + st.lost >= 2900u, "overload: every due sample stored or counted", "samples unaccounted");

    /* ---- irregular main loop: every gap still equals the samples lost in it */
    streamCommand(0x00u);
    run(20, 1, -1);
    resetLog();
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

    /* ---- automatic prescaler doubles the period after two frames with losses */
    resetLog();
    streamStart(0x07u, 0u, 2u, 0x01u, 0u);
    run(4000, 10, -1);
    st = checkStream(7u, LAYOUT_ALL);
    check((st.flagsOr & FLAG_PRESCALER) && st.lastPrescaler >= 7u, "auto prescaler", "prescaler not raised");
    check(st.valueErrors == 0u, "auto prescaler: samples correct", "wrong values after prescaler change");
    r = streamCommand(0x03u);
    check(isStreamResponse(r, 0u) && rd16(&r->data[4]) == st.lastPrescaler, "status reports raised prescaler", "mismatch");

    /* ---- automatic prescaler with a ring larger than one frame (gaps are separated by lossless frames) */
    resetLog();
    streamStart(0x07u, 0u, 32u, 0x01u, 0u);
    for (int i = 0; i < 80; i++)
    {
        run(50, 1, -1);                      /* main loop keeps up: many small frames */
        run(50, 0, -1);                      /* transmitter stalled (e.g. TCP send buffer full) */
    }
    run(2000, 1, -1);                        /* no more stalls */
    drain();
    st = checkStream(7u, LAYOUT_ALL);
    check((st.flagsOr & FLAG_PRESCALER) && st.lastPrescaler >= 1u, "auto prescaler, ring 32", "prescaler not raised");
    check(st.valueErrors == 0u, "auto prescaler, ring 32: samples correct", "wrong values");
    {
        /* after the stalls end, the stream has no more gaps */
        unsigned lateGaps = 0, seen = 0, total = streamFrames();
        for (unsigned i = 0; i < frameCount; i++)
        {
            if (frames[i].syn != LNET_SYN_STREAM) { continue; }
            if (++seen > (total * 3u) / 4u && rd16(&frames[i].data[8]) != 0u) { lateGaps++; }
        }
        check(lateGaps == 0u, "auto prescaler, ring 32: stable afterwards", "still losing samples");
    }

    /* ---- set prescaler from the host */
    resetLog();
    streamStart(0x05u, 0u, 8u, 0u, 0u);
    run(100, 1, -1);
    { const uint8_t sp[4] = { SID_STREAM, 0x02u, 4u, 0u }; transact(sp, 4); }
    run(500, 1, -1);
    st = checkStream(5u, LAYOUT_TICK_PATTERN);
    check(st.lastPrescaler == 4u && (st.flagsOr & FLAG_PRESCALER), "set prescaler", "not applied or not flagged");
    check(st.valueErrors == 0u && st.gapErrors == 0u, "set prescaler: timestamps", "wrong after the change");

    /* ---- stop: final frame, then silence */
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
    saveScope(0u, 3u);
    r = loadScope();
    check(r != 0 && rd32(&r->data[26]) == SCOPE_SIZE, "offline region after stop and save", "not the whole array");

    /* ---- the stream channels are independent: other scope channels and an offline capture
       while streaming do not stop or change the stream */
    resetLog();
    streamStart(0x01u, 0u, 4u, 0u, 0u);
    run(50, 1, -1);
    saveScope(0u, 2u);                       /* other scope channel list */
    run(50, 1, -1);
    saveScope(2u, 1u);                       /* offline capture of one channel while streaming */
    run(300, 1, -1);
    drain();
    st = checkStream(4u, LAYOUT_TICK);
    check(!(st.flagsOr & FLAG_STOPPED) && st.valueErrors == 0u && st.gapErrors == 0u && st.samples >= 390u,
          "independent of scope channels", "stream stopped or wrong");
    {
        /* the offline capture filled its region below the ring with consecutive ticks */
        unsigned bad = 0, count = 960u / 4u;
        uint32_t first = rd32((const uint8_t*)&X2CscopeArray[0]);
        for (unsigned i = 0; i < count; i++) { bad += rd32((const uint8_t*)&X2CscopeArray[4 * i]) != first + i; }
        r = loadScope();
        check(bad == 0u && r != 0 && r->data[2] == 0u, "offline capture while streaming", "capture wrong or not finished");
    }
    streamCommand(0x00u);
    run(20, 1, -1);
    saveScope(0u, 3u);

    /* ---- keep-alive: no request for 100 ticks stops the stream */
    resetLog();
    streamStart(0x01u, 9u, 4u, 0u, 100u);
    run(300, 1, -1);
    st = checkStream(4u, LAYOUT_TICK);
    check((st.flagsOr & (FLAG_STOPPED | FLAG_HOST_LOST)) == (FLAG_STOPPED | FLAG_HOST_LOST), "keep-alive timeout", "stream not stopped");
    resetLog();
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
