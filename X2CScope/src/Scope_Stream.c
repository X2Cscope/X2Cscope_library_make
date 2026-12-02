/*
 * This file is licensed according to the BSD 3-clause license as follows:
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *     * Neither the name of the "Linz Center of Mechatronics GmbH" and "LCM" nor
 *       the names of its contributors may be used to endorse or promote products
 *       derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL "Linz Center of Mechatronics GmbH" BE LIABLE FOR ANY
 * DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
 * ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
 * SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
/*
 * This file is part of X2Cscope firmware implementation.
 *
 * Scope streaming, LNet extension (doc/scope_streaming.md): service 0x16 Stream Control and stream
 * frames (SYN 0x02) pushed from a ring at the end of the scope array.
 *
 * Concurrency (§8.7): streamUpdate() runs in X2Cscope_Update() (interrupt), everything else in
 * X2Cscope_Communicate() (main loop). Every shared variable has exactly one writer; counters are
 * free-running and compared by difference. The interrupt publishes sample data before the write
 * count, and a new epoch (start, prescaler change, recovery from drop mode) before its first sample.
 */
#include "Scope_Stream.h"
#include "Services.h"
#include "LNet.h"
#include "X2Cscope.h"

#if !defined(__DATA_WIDTH_8BIT__)
#error Scope streaming supports 8-bit data width targets only
#endif

extern volatile tTableStruct* TableStruct;

/* Stream Control commands (request data byte 0) */
#define STREAM_CMD_STOP          ((uint8)0x00)
#define STREAM_CMD_START         ((uint8)0x01)
#define STREAM_CMD_PRESCALER     ((uint8)0x02)
#define STREAM_CMD_STATUS        ((uint8)0x03)

/* Request sizes including the service ID */
#define STREAM_REQ_SIZE_SHORT     ((uint8)2)    /* stop, status */
#define STREAM_REQ_SIZE_PRESCALER ((uint8)4)
#define STREAM_REQ_SIZE_START     ((uint8)12)   /* without the channel list */

/* Address width of a channel in the start request, as in Get RAM Block */
#if defined(__ADDRESS_WIDTH_8BIT__)
#define STREAM_ADDR_BYTES ((uint8)1)
#elif defined(__ADDRESS_WIDTH_16BIT__)
#define STREAM_ADDR_BYTES ((uint8)2)
#elif defined(__ADDRESS_WIDTH_32BIT__)
#define STREAM_ADDR_BYTES ((uint8)4)
#else
#error ADDRESS WIDTH NOT DEFINED
#endif
#define STREAM_MAX_CHANNEL_SIZE   ((uint8)8)
#define STREAM_RESP_SIZE          ((uint8)18)   /* service ID, error ID, 16 data bytes */

/* Start flags */
#define STREAM_START_AUTO_PRESCALER ((uint8)0x01)

/* Stream frame */
#define STREAM_FRAME_TYPE_SAMPLES ((uint8)0x01)
#define STREAM_HEADER_SIZE        ((uint8)11)
#define STREAM_PREFIX_SIZE        ((uint8)3)    /* SYN, SIZE, NODE */
#define STREAM_MAX_DATA           ((uint8)(255 - 11))
#define STREAM_FLAG_LOST          ((uint8)0x01)
#define STREAM_FLAG_PRESCALER     ((uint8)0x02)
#define STREAM_FLAG_STOPPED       ((uint8)0x04)
#define STREAM_FLAG_CONFIG        ((uint8)0x08)   /* reserved: not set since the stream has its own channels */
#define STREAM_FLAG_HOST_LOST     ((uint8)0x10)

#define STREAM_AUTO_WINDOW        ((uint8)4)    /* two gaps within this many ring sizes double the prescaler */
#define STREAM_MAX_SAMPLE_SIZE    ((uint8)64)

typedef struct {
	uint16 prescaler;
	uint16 ringSamples;
	uint8 flags;
	uint32 keepAlive;
	uint8 sampleSize;
	uint8 noChannels;
	uint8* chAddr[MAX_SCOPE_CHANNELS];
	uint8 chSize[MAX_SCOPE_CHANNELS];
} tStreamConfig;

typedef struct {
	/* configuration, written by the main loop while the interrupt does not sample */
	tStreamConfig cfg;
	uint8* ring;
	uint8* ringEnd;

	/* written by the main loop, read by the interrupt */
	volatile uint16 rCount;           /* samples sent (free-running) */
	volatile uint8 adoptedSeq;        /* last epoch the main loop has taken over */
	volatile uint16 pendingPrescaler;
	volatile uint8 pendingSeq;
	volatile uint8 rxCount;           /* valid frames received */

	/* written by the interrupt, read by the main loop */
	volatile uint16 wCount;           /* samples stored (free-running) */
	volatile uint16 lost;             /* samples lost (free-running) */
	volatile uint32 epTick;           /* epoch: tick of its first sample */
	volatile uint16 epPrescaler;      /* epoch: prescaler */
	volatile uint16 epStart;          /* epoch: wCount of its first sample */
	volatile uint16 epLost;           /* epoch: lost samples before its first sample */
	volatile uint8 epSeq;
	volatile uint8 isrStopReason;     /* != 0: stopped by the interrupt */

	/* interrupt only */
	uint16 prescaler;
	uint32 tick;                      /* update tick of this sample point */
	uint32 period;                    /* update ticks since the previous sample point */
	uint8 dropMode;
	uint8* wPtr;
	uint8 appliedSeq;
	uint8 rxSeen;
	uint32 idleTicks;

	/* main loop only */
	uint8* rPtr;
	uint32 nextTick;                  /* tick of the next sample to send */
	uint16 curPrescaler;              /* prescaler of the adopted epoch */
	uint16 reportedPrescaler;         /* prescaler reported by Stream Control */
	uint16 lostReported;
	uint16 epochLost;                 /* lost samples to report in the next frame */
	uint8 lossFrames;                 /* 1: a gap was reported, waiting for a second one */
	uint32 okSamples;                 /* samples sent since the last gap */
	uint8 prescalerChanged;
	uint8 finalFlags;                 /* != 0: final "stopped" frame to send */
	uint8 startPending;
	tStreamConfig pending;

	/* frame being sent (main loop) */
	uint8 txActive;
	uint8 txHeader[STREAM_PREFIX_SIZE + STREAM_HEADER_SIZE];
	uint16 txPos;
	uint16 txLen;
	uint8 txSum;
	uint8 txFill;
	uint8* txSrc;
	uint8 txK;
} tStream;

static tStream s;

/* ------------------------------------------------------------------ interrupt context */

/* Copy one sample into the ring. Kept in local variables: stores through a byte pointer may alias
   any object, so writing via s.wPtr would make the compiler reload the configuration for every byte.
   Copies are unrolled per channel width; the ring may be unaligned, so they stay byte-wise. */
static void storeSample(void)
{
	uint8* w = s.wPtr;
	uint8* const* addr = s.cfg.chAddr;
	const uint8* size = s.cfg.chSize;
	uint8 n = s.cfg.noChannels;

	while (n--)
	{
		const uint8* src = *addr++;
		switch (*size++)
		{
			case 4:
				w[0] = src[0];
				w[1] = src[1];
				w[2] = src[2];
				w[3] = src[3];
				w += 4;
				break;
			case 2:
				w[0] = src[0];
				w[1] = src[1];
				w += 2;
				break;
			case 1:
				*w++ = src[0];
				break;
			default:
			{
				uint8 j = size[-1];
				while (j--)
				{
					*w++ = *src++;
				}
				break;
			}
		}
	}
	s.wPtr = (w >= s.ringEnd) ? s.ring : w;
}

/* Called by Scope_Main_Update() only at a sample point: it counts ScopeStreamCnt down on the other
   X2Cscope_Update() calls, so calls between sample points cost one decrement. */
static void streamUpdate(void)
{
	uint16 used;
	uint8 newEpoch = 0;
	uint8 store = 1;

	if (!ScopeStreamRunning)
	{
		return;
	}

	/* keep-alive (§8.6): any valid frame from the host restarts the timeout */
	if (s.cfg.keepAlive != 0)
	{
		if (s.rxSeen != s.rxCount)
		{
			s.rxSeen = s.rxCount;
			s.idleTicks = 0;
		}
		else if ((s.idleTicks += s.period) >= s.cfg.keepAlive)
		{
			ScopeStreamRunning = 0;
			s.isrStopReason = STREAM_FLAG_HOST_LOST;
			return;
		}
	}

	/* a new prescaler starts a new epoch; only one epoch may wait for the main loop */
	if ((s.pendingSeq != s.appliedSeq) && (s.adoptedSeq == s.epSeq))
	{
		s.appliedSeq = s.pendingSeq;
		s.prescaler = s.pendingPrescaler;
		newEpoch = 1;
	}

	used = (uint16)(s.wCount - s.rCount);
	if (s.dropMode)
	{
		/* drop until the ring is empty (§8.3), so the gap is at a frame boundary */
		if ((used == 0) && (s.adoptedSeq == s.epSeq))
		{
			s.dropMode = 0;
			newEpoch = 1;
		}
		else
		{
			store = 0;
		}
	}
	else if (used >= s.cfg.ringSamples)
	{
		s.dropMode = 1;
		store = 0;
	}

	if (store)
	{
		if (newEpoch)
		{
			s.epTick = s.tick;
			s.epPrescaler = s.prescaler;
			s.epStart = s.wCount;
			s.epLost = s.lost;
			s.epSeq++;
		}
		storeSample();
		s.wCount++;
	}
	else
	{
		s.lost++;
	}
	/* next sample point */
	s.period = (uint32)s.prescaler + 1u;
	s.tick += s.period;
	ScopeStreamCnt = s.prescaler;
}

/* ------------------------------------------------------------------ main loop: configuration */

static void stopStream(uint8 reason)
{
	uint8 wasActive = ScopeStreamRunning || s.startPending;
	ScopeStreamRunning = 0;
	s.startPending = 0;
	if (wasActive)
	{
		s.finalFlags = (uint8)(STREAM_FLAG_STOPPED | reason);
	}
}

static void applyStart(void)
{
	SCOPE_MAIN* scope = TableStruct->piScope;
	uint32 ringBytes = (uint32)s.pending.ringSamples * s.pending.sampleSize;

	s.cfg = s.pending;
	s.ring = (uint8*)scope->arrayAddr + scope->arraySize;
	s.ringEnd = s.ring + ringBytes;
	s.wPtr = s.ring;
	s.rPtr = s.ring;
	s.wCount = 0;
	s.rCount = 0;
	s.lost = 0;
	s.lostReported = 0;
	s.tick = 0;
	s.prescaler = s.cfg.prescaler;
	s.period = 1u;
	ScopeStreamCnt = 0;                 /* first sample at the first tick */
	s.dropMode = 0;
	s.appliedSeq = s.pendingSeq;
	s.epTick = 0;
	s.epPrescaler = s.cfg.prescaler;
	s.epStart = 0;
	s.epLost = 0;
	s.epochLost = 0;
	s.epSeq++;
	s.adoptedSeq = s.epSeq;
	s.nextTick = 0;
	s.curPrescaler = s.cfg.prescaler;
	s.prescalerChanged = 0;
	s.lossFrames = 0;
	s.okSamples = 0;
	s.idleTicks = 0;
	s.rxSeen = s.rxCount;
	s.isrStopReason = 0;
	s.startPending = 0;
	ScopeStreamRunning = 1;                      /* last: the interrupt starts sampling */
}

static void requestPrescaler(uint16 prescaler)
{
	s.pendingPrescaler = prescaler;
	s.pendingSeq++;
	s.reportedPrescaler = prescaler;
}

/* Read a channel address in the target's address width (little endian, as in Get RAM Block) */
static uint8* readAddress(const uint8* p)
{
#if defined(__ADDRESS_WIDTH_8BIT__)
	return (uint8*)((uint8)p[0]);
#elif defined(__ADDRESS_WIDTH_16BIT__)
	return (uint8*)((uint16)p[0] + ((uint16)p[1] << 8));
#else
	return (uint8*)((uint32)p[0] + ((uint32)p[1] << 8) + ((uint32)p[2] << 16) + ((uint32)p[3] << 24));
#endif
}

/* Validate a start request and prepare it in s.pending. Returns the LNet error ID.
   Request: [SID][0x01][prescaler 2][ring 2][flags][keep-alive 4][n] then n x ([address][size]).
   The stream channels are independent of the scope channels (section 6.1). */
static uint8 prepareStart(const uint8* d, uint8 frameSize)
{
	SCOPE_MAIN* scope = TableStruct->piScope;
	tStreamConfig* c = &s.pending;
	uint32 ringBytes, offline;
	uint8 i, n;
	uint16 size = 0;
	const uint8* ch;

	if (frameSize < STREAM_REQ_SIZE_START)
	{
		return ERRORFormat;
	}
	c->prescaler = (uint16)(d[2] + ((uint16)d[3] << 8));
	c->ringSamples = (uint16)(d[4] + ((uint16)d[5] << 8));
	c->flags = d[6];
	c->keepAlive = (uint32)d[7] + ((uint32)d[8] << 8) + ((uint32)d[9] << 16) + ((uint32)d[10] << 24);
	n = d[11];

	if ((n == 0) || (n > MAX_SCOPE_CHANNELS) || (c->ringSamples == 0) || (scope == (SCOPE_MAIN*)0) ||
	    (frameSize != (uint8)(STREAM_REQ_SIZE_START + n * (STREAM_ADDR_BYTES + 1))))
	{
		return ERRORFormat;
	}
	ch = &d[STREAM_REQ_SIZE_START];
	for (i = 0; i < n; i++)
	{
		uint8 width = ch[STREAM_ADDR_BYTES];
		if ((width == 0) || (width > STREAM_MAX_CHANNEL_SIZE))
		{
			return ERRORFormat;
		}
		c->chAddr[i] = readAddress(ch);
		c->chSize[i] = width;
		size += width;
		ch += STREAM_ADDR_BYTES + 1;
	}
	if ((size == 0) || (size > STREAM_MAX_SAMPLE_SIZE))
	{
		return ERRORFormat;
	}
	if (scope->state != SCOPE_IDLE)
	{
		return ERRORScopeBusy;
	}
	ringBytes = (uint32)c->ringSamples * size;
	if (ringBytes >= scope->scopeSize)
	{
		return ERRORSizeTooLarge;
	}
	offline = ((uint32)scope->scopeSize - ringBytes) & ~(uint32)3;
	if (offline < scope->dataSizeTotal)
	{
		return ERRORSizeTooLarge;
	}

	c->noChannels = n;
	c->sampleSize = (uint8)size;

	/* the offline capture is idle: it uses the reduced region from now on (§4) */
	scope->arraySize = offline;
	scope->maxUsedLength = (scope->dataSizeTotal != 0) ? (offline - (offline % scope->dataSizeTotal)) : 0;
	return ERRORSuccess;
}

static void put16(uint8* p, uint16 v)
{
	p[0] = (uint8)v;
	p[1] = (uint8)(v >> 8);
}

static void put32(uint8* p, uint32 v)
{
	p[0] = (uint8)v;
	p[1] = (uint8)(v >> 8);
	p[2] = (uint8)(v >> 16);
	p[3] = (uint8)(v >> 24);
}

/* Service 0x16 Stream Control (§6) */
static void streamControl(tProtocol* protocol)
{
	uint8* d = protocol->ucFRAMEData;
	uint8 size = protocol->ucFRAMESize;
	const tStreamConfig* c;
	uint8 error = ERRORSuccess;
	uint8 running;

	if (size < STREAM_REQ_SIZE_SHORT)
	{
		sendError(protocol, ERRORFormat);
		return;
	}

	switch (d[1])
	{
		case STREAM_CMD_STOP:
			error = (size == STREAM_REQ_SIZE_SHORT) ? ERRORSuccess : ERRORFormat;
			if (error == ERRORSuccess)
			{
				stopStream(0);
			}
			break;
		case STREAM_CMD_START:
			error = prepareStart(d, size);
			if (error == ERRORSuccess)
			{
				/* a running stream is restarted; the ring is set up when no frame is being sent */
				ScopeStreamRunning = 0;
				s.reportedPrescaler = s.pending.prescaler;
				s.startPending = 1;
			}
			break;
		case STREAM_CMD_PRESCALER:
			error = (size == STREAM_REQ_SIZE_PRESCALER) ? ERRORSuccess : ERRORFormat;
			if (error == ERRORSuccess)
			{
				uint16 prescaler = (uint16)(d[2] + ((uint16)d[3] << 8));
				if (s.startPending)
				{
					s.pending.prescaler = prescaler;
					s.reportedPrescaler = prescaler;
				}
				else
				{
					requestPrescaler(prescaler);
				}
			}
			break;
		case STREAM_CMD_STATUS:
			error = (size == STREAM_REQ_SIZE_SHORT) ? ERRORSuccess : ERRORFormat;
			break;
		default:
			error = ERRORFormat;
			break;
	}

	if (error != ERRORSuccess)
	{
		sendError(protocol, error);
		return;
	}

	running = (uint8)(ScopeStreamRunning || s.startPending);
	c = s.startPending ? &s.pending : &s.cfg;
	d[1] = ERRORSuccess;
	d[2] = running;
	d[3] = c->noChannels;
	put16(&d[4], s.reportedPrescaler);
	put16(&d[6], c->ringSamples);
	d[8] = c->sampleSize;
	put32(&d[9], (TableStruct->piScope != (SCOPE_MAIN*)0) ? TableStruct->piScope->arraySize : 0u);
	d[13] = c->flags;
	put32(&d[14], c->keepAlive);
	protocol->ucFRAMESize = STREAM_RESP_SIZE;
	protocol->pSnd_Enable(protocol);
}

/* ------------------------------------------------------------------ main loop: stream frames */

static void adoptEpoch(void)
{
	s.nextTick = s.epTick;
	if (s.epPrescaler != s.curPrescaler)
	{
		s.prescalerChanged = 1;
	}
	s.curPrescaler = s.epPrescaler;
	/* the samples lost before this epoch are reported by its first frame (gap at that frame) */
	s.epochLost = (uint16)(s.epLost - s.lostReported);
	s.lostReported = s.epLost;
	s.adoptedSeq = s.epSeq;
}

static void beginFrame(uint8 node)
{
	uint16 w, used, k = 0, lostNow, lostDiff;
	uint8 seq, flags = 0;
	uint8* h = s.txHeader;

	if ((s.isrStopReason != 0) && (s.finalFlags == 0))
	{
		s.finalFlags = (uint8)(STREAM_FLAG_STOPPED | s.isrStopReason);
		s.isrStopReason = 0;
	}

	if (s.finalFlags == 0)
	{
		if (s.startPending)
		{
			applyStart();
		}
		if (!ScopeStreamRunning)
		{
			return;
		}
		w = s.wCount;                    /* before the epoch: see the publish order in streamUpdate() */
		seq = s.epSeq;
		if ((seq != s.adoptedSeq) && (s.rCount == s.epStart))
		{
			adoptEpoch();
		}
		used = (uint16)(w - s.rCount);
		k = (uint16)(STREAM_MAX_DATA / s.cfg.sampleSize);
		if (used < k)
		{
			k = used;
		}
		if (seq != s.adoptedSeq)
		{
			/* the next epoch starts inside the ring: end the frame there */
			uint16 toBoundary = (uint16)(s.epStart - s.rCount);
			if (k > toBoundary)
			{
				k = toBoundary;
			}
		}
		if (k == 0)
		{
			return;
		}
	}

	if (s.finalFlags != 0)
	{
		lostNow = s.lost;
		lostDiff = (uint16)(s.epochLost + (uint16)(lostNow - s.lostReported));
		s.lostReported = lostNow;
	}
	else
	{
		lostDiff = s.epochLost;
	}
	s.epochLost = 0;
	if (lostDiff != 0)
	{
		flags |= STREAM_FLAG_LOST;
	}
	if (s.prescalerChanged)
	{
		flags |= STREAM_FLAG_PRESCALER;
		s.prescalerChanged = 0;
	}
	flags |= s.finalFlags;

	/* automatic prescaler (§8.4): two gaps within STREAM_AUTO_WINDOW ring sizes double the sample
	   period. Losses are reported only by the first frame after a gap, so the frames in between
	   are counted as samples, not as "frames without losses". */
	if ((s.finalFlags == 0) && (s.cfg.flags & STREAM_START_AUTO_PRESCALER))
	{
		if (lostDiff != 0)
		{
			if (s.lossFrames && (s.okSamples < (uint32)STREAM_AUTO_WINDOW * s.cfg.ringSamples))
			{
				uint32 doubled = 2u * ((uint32)s.reportedPrescaler + 1u) - 1u;
				requestPrescaler((doubled > 0xFFFFu) ? (uint16)0xFFFFu : (uint16)doubled);
				s.lossFrames = 0;
			}
			else
			{
				s.lossFrames = 1;
			}
			s.okSamples = 0;
		}
		else if (s.okSamples < 0xFFFF0000u)
		{
			s.okSamples += k;
		}
	}

	h[0] = LNET_STREAM_SYN;
	h[1] = (uint8)(STREAM_HEADER_SIZE + k * s.cfg.sampleSize);
	h[2] = node;
	h[3] = STREAM_FRAME_TYPE_SAMPLES;
	h[4] = flags;
	put32(&h[5], s.nextTick);
	put16(&h[9], s.curPrescaler);
	put16(&h[11], lostDiff);
	h[13] = (uint8)k;

	s.txLen = (uint16)(STREAM_PREFIX_SIZE + STREAM_HEADER_SIZE + k * s.cfg.sampleSize);
	s.txPos = 0;
	s.txSum = 0;
	s.txFill = 0;
	s.txSrc = s.rPtr;
	s.txK = (uint8)k;
	s.txActive = 1;
}

static void endFrame(void)
{
	s.txActive = 0;
	if (s.txHeader[4] & STREAM_FLAG_STOPPED)
	{
		/* final frame sent; the interrupt no longer samples, remaining samples are discarded */
		s.finalFlags = 0;
		s.rPtr = s.ring;
		s.rCount = s.wCount;
		return;
	}
	s.rPtr = s.txSrc;
	s.nextTick += (uint32)s.txK * ((uint32)s.curPrescaler + 1u);
	s.rCount = (uint16)(s.rCount + s.txK);   /* after the frame: the samples can now be overwritten */
}

static void streamTx(tInterface* hw, uint8 node)
{
	uint8 b;

	if (!s.txActive)
	{
		beginFrame(node);
	}
	while (s.txActive && hw->isSendReady(hw))
	{
		if (s.txFill)
		{
			hw->send(hw, (uint8)0x00);
			s.txFill = 0;
		}
		else if (s.txPos < s.txLen)
		{
			if (s.txPos < (uint16)(STREAM_PREFIX_SIZE + STREAM_HEADER_SIZE))
			{
				b = s.txHeader[s.txPos];
			}
			else
			{
				b = *s.txSrc++;
				if (s.txSrc >= s.ringEnd)
				{
					s.txSrc = s.ring;
				}
			}
			hw->send(hw, b);
			s.txSum = (uint8)(s.txSum + b);
			/* fill byte after SIZE, NODE and data bytes that look like a SYN (LNet v5 §3.6) */
			if ((s.txPos != 0) && ((b == LNET_STD_SYN) || (b == LNET_STREAM_SYN)))
			{
				s.txFill = 1;
			}
			s.txPos++;
		}
		else
		{
			b = s.txSum;
			if ((b == LNET_STD_SYN) || (b == LNET_STREAM_SYN))
			{
				b = (uint8)~b;
			}
			hw->send(hw, b);
			hw->flush(hw);
			endFrame();
		}
	}
}

/* ------------------------------------------------------------------ hooks */

static uint8 streamIsRunning(void)
{
	return (uint8)(ScopeStreamRunning || s.startPending);
}

static uint8 streamTxBusy(void)
{
	return s.txActive;
}

static void streamRxFrame(void)
{
	s.rxCount++;
}

static void streamHostLost(void)
{
	stopStream(STREAM_FLAG_HOST_LOST);
}

static const tScopeStreamHooks streamHooks = {
	streamUpdate, streamIsRunning, streamTxBusy, streamTx, streamRxFrame, streamHostLost
};

void X2Cscope_EnableStreaming(void)
{
	X2Cscope_AddService(SV_ID_STREAMCONTROL, streamControl);
	ScopeStreamHooks = &streamHooks;
}
