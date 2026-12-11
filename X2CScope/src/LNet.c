/*
 * Copyright (c) 2013, Linz Center of Mechatronics GmbH (LCM) http://www.lcm.at/
 * All rights reserved.
 */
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
 * $LastChangedRevision: 12 $
 * $LastChangedDate:: 2024-09-13 13:00:00 +0200#$
 *
 * Copyright (c) 2013, Linz Center of Mechatronics GmbH (LCM) http://www.lcm.at/
 * All rights reserved.
 */
#include "Services.h"
#include "LNet.h"
#include "Scope_Stream.h"

#define HW_INTERFACE (protocol->hwInterface)

/* private prototypes */
static void enableSend(tLNet* protocol);
static void enableReceive(tLNet* protocol);
static void communicate(tLNet* protocol);
static void checkFill(tLNet* protocol, uint8 data, tLNetFrameState* stateVar, tLNetFrameState state);
static uint8 receiveSize(tLNet* protocol, uint8 size);
static void sendProtocolError(tLNet* protocol, uint8 serviceId, uint8 errorId);

/* TODO move both variables to LNet structure */
static tLNetFrameState nextGlobalState;
static uint8 lastSyn;

/* enable send procedure / disable receive procedure */
static void enableSend(tLNet* protocol)
{
	protocol->ucCommState = SEND_ALLOWED;
	protocol->ucSndState = LNET_STATE_SYN;
}

/* enable receive procedure / disable send procedure */
static void enableReceive(tLNet* protocol)
{
	protocol->ucCommState = RECEIVE_ALLOWED;
	protocol->ucRcvState = LNET_STATE_SYN;
}

static void communicate(tLNet* protocol)
{
	/* service table pointer */
	tSERVICEFunction* svTable;
	/* current received message byte */
	uint8 msg;
	/* scope streaming, NULL unless X2Cscope_EnableStreaming() was called */
	const tScopeStreamHooks* stream = ScopeStreamHooks;
	uint8 streamBusy = 0;

	/* a stream frame that is being sent is finished first: frames are never interrupted */
	if (stream != (const tScopeStreamHooks*)0)
	{
		if (stream->txBusy())
		{
			stream->tx(HW_INTERFACE, protocol->node);
		}
		streamBusy = stream->txBusy();
	}

	/* send procedure (response) */
	while (!streamBusy && (protocol->ucCommState == SEND_ALLOWED) && protocol->hwInterface->isSendReady(HW_INTERFACE))
	{
		switch (protocol->ucSndState)
		{
			case LNET_STATE_SYN:
				protocol->ucFrameCheck = LNET_STD_SYN;
				protocol->ucFrameBufferPtr = 0;
				protocol->hwInterface->send(HW_INTERFACE, LNET_STD_SYN);
				protocol->ucSndState = LNET_STATE_SIZE;
				break;

			case LNET_STATE_SIZE:
				protocol->ucFrameCheck += (protocol->ucFrameSize);
				protocol->hwInterface->send(HW_INTERFACE, protocol->ucFrameSize);
				checkFill(protocol, protocol->ucFrameSize, &protocol->ucSndState, LNET_STATE_NODE);
				break;

			case LNET_STATE_NODE:
				protocol->ucFrameCheck += protocol->node;
				protocol->hwInterface->send(HW_INTERFACE, protocol->node);
				checkFill(protocol, protocol->node, &protocol->ucSndState, LNET_STATE_DATA);
				break;

			case LNET_STATE_DATA:
				protocol->ucFrameData[protocol->ucFrameBufferPtr] &= 0xFF;
				protocol->ucFrameCheck += \
					protocol->ucFrameData[protocol->ucFrameBufferPtr];
				protocol->hwInterface->send(HW_INTERFACE, \
						protocol->ucFrameData[protocol->ucFrameBufferPtr]);

				if ((protocol->ucFrameBufferPtr + 1) >= protocol->ucFrameSize)
				{
					checkFill(protocol, protocol->ucFrameData[protocol->ucFrameBufferPtr], \
						&protocol->ucSndState, LNET_STATE_CRC);
				}
				else
				{
					checkFill(protocol, protocol->ucFrameData[protocol->ucFrameBufferPtr], \
						&protocol->ucSndState, LNET_STATE_DATA);
				}
				protocol->ucFrameBufferPtr++;
				break;

			case LNET_STATE_FILL:
				protocol->hwInterface->send(HW_INTERFACE, LNET_FILL);
				protocol->ucSndState = nextGlobalState;
				break;

			case LNET_STATE_CRC:
				protocol->ucFrameCheck &= 0xFF;
				if ((protocol->ucFrameCheck == LNET_STD_SYN) || (protocol->ucFrameCheck == LNET_STREAM_SYN))
				{
					protocol->ucFrameCheck = (~protocol->ucFrameCheck) & 0xFF;
				}
				protocol->hwInterface->send(HW_INTERFACE, protocol->ucFrameCheck);

				/* frame complete -> flush tx buffer */
				protocol->hwInterface->flush(HW_INTERFACE);

				enableReceive(protocol);
				break;

			default:
				enableReceive(protocol);
				break;
		}	/* switch end */
	}		/* tx while end */

	/* no response pending: send stream samples. Requests are received while a stream frame is
	   being sent (doc/scope_streaming.md §8.2); the stream frame does not use the frame buffer. */
	if ((stream != (const tScopeStreamHooks*)0) && (protocol->ucCommState == RECEIVE_ALLOWED))
	{
		stream->tx(HW_INTERFACE, protocol->node);
	}

	/* receive procedure */
	while ((protocol->ucCommState == RECEIVE_ALLOWED) && protocol->hwInterface->isReceiveDataAvailable(HW_INTERFACE))
	{
		/* get 1 byte from rx buffer */
		msg = protocol->hwInterface->receive(HW_INTERFACE);
		
		switch (protocol->ucRcvState)
		{
			case LNET_STATE_SYN:
				if (msg == LNET_STD_SYN)
				{
					protocol->ucFrameCheck = LNET_STD_SYN;
					protocol->ucRcvState = LNET_STATE_SIZE;
				}
				break;

			case LNET_STATE_SIZE:
				if (receiveSize(protocol, msg))
				{
					checkFill(protocol, msg, &protocol->ucRcvState, protocol->ucRcvState);
				}
				break;

			case LNET_STATE_NODE:
				if (msg == protocol->node)
				{
					protocol->ucFrameCheck += msg;
					checkFill(protocol, msg, &protocol->ucRcvState, LNET_STATE_DATA);
				}
				else
				{
					protocol->ucRcvState = LNET_STATE_SYN;
				}
				break;

			case LNET_STATE_DATA:
				protocol->ucFrameCheck += msg;
				protocol->ucFrameData[protocol->ucFrameBufferPtr] = msg;
				protocol->ucFrameBufferPtr++;
				
				if (protocol->ucFrameBufferPtr >= protocol->ucFrameSize)
				{
					checkFill(protocol, msg, &protocol->ucRcvState, LNET_STATE_CRC);
				}
				else
				{
					checkFill(protocol, msg, &protocol->ucRcvState, LNET_STATE_DATA);
				}	
				break;

			case LNET_STATE_FILL:

				if (msg == LNET_FILL)
				{
					protocol->ucRcvState = nextGlobalState;
				}
				else
				{
					if (lastSyn == LNET_STD_SYN)
					{
						receiveSize(protocol, msg);
					}
					else
					{
						protocol->ucRcvState = LNET_STATE_SYN;
					}
				}	
				break;

			case LNET_STATE_CRC:
				protocol->ucFrameCheck &= 0xFF;
				if ((protocol->ucFrameCheck == LNET_STD_SYN) || (protocol->ucFrameCheck == LNET_STREAM_SYN))
				{
					protocol->ucFrameCheck = (~protocol->ucFrameCheck) & 0xFF;
				}
				if (protocol->ucFrameCheck == msg)
				{
					/* any valid frame from the host restarts the stream keep-alive */
					if (stream != (const tScopeStreamHooks*)0)
					{
						stream->rxFrame();
					}
					if (protocol->ucFrameData[0] <= MAX_SERVICE_ID)
					{
						/* elements are function pointers */
						svTable = (tSERVICEFunction*)protocol->pServiceTable;
						svTable[protocol->ucFrameData[0]]((tProtocol*)protocol);
						/* A service that sends no response (Reboot service: reset accepted) leaves receive enabled:
						   wait for the next frame instead of staying in the CRC state. */
						if (protocol->ucCommState == RECEIVE_ALLOWED)
						{
							protocol->ucRcvState = LNET_STATE_SYN;
						}
					}
					else
					{
						sendError((tProtocol*)protocol, ERRORServiceNotAvail);
					}
				}
				else
				{
					sendError((tProtocol*)protocol, ERRORChksum);
				}
				break;

			default:
				protocol->ucRcvState = LNET_STATE_SYN;
				break;
		}	/* switch end */
	}		/* rx while end */
}


static void checkFill(tLNet* protocol, uint8 data, tLNetFrameState* stateVar, tLNetFrameState state)
{
	if ((data == LNET_STD_SYN) || (data == LNET_STREAM_SYN))
	{
		lastSyn = data;
		nextGlobalState = state;
		*stateVar = LNET_STATE_FILL;
	}
	else
	{
		*stateVar = state;
	}
}


/**
 * @brief Receives and checks size.
 *
 * @param protocol Protocol
 * @param size Size
 *
 * @return 1 (true) in case of valid size otherwise 0 (false)
 */
static uint8 receiveSize(tLNet* protocol, uint8 size)
{
	uint8 isValidSize = 0;

	if (size > 0)
	{
		if (size > protocol->ucMaxCommSize)
		{
			protocol->ucRcvState = LNET_STATE_SYN;
			/* sends size error with 'Device Info' service identifier */
			sendProtocolError(protocol, SV_ID_SVDEVICEINFO, ERRORSizeTooLarge);
		}
		else
		{
			protocol->ucFrameCheck = LNET_STD_SYN + size;
			protocol->ucFrameSize = size;
			protocol->ucFrameBufferPtr = 0;
			protocol->ucRcvState = LNET_STATE_NODE;
			isValidSize = 1;
		}
	}
	else
	{
		protocol->ucRcvState = LNET_STATE_SYN;
	}
	return (isValidSize);
}

static void sendProtocolError(tLNet* protocol, uint8 serviceId, uint8 errorId)
{
	protocol->ucFrameData[0] = serviceId;
	sendError((tProtocol*)protocol, errorId);
}

/*
 * Initializes LNet by using an external buffer.
 * Hence this kind of LNet initialization doesn't use malloc
 * and therefore needs no heap memory.
 */
void initLNet(tLNet* protocol, uint8* dataBuffer, uint8 dataBufferSize, uint8 node)
{
	protocol->ucFrameData = dataBuffer;
	protocol->ucMaxCommSize = dataBufferSize;
	protocol->node = node;

	/* hook functions */
	protocol->pCommunicate = (void (*)(tProtocol*))communicate;
	protocol->pSnd_Enable = (void (*)(tProtocol*))enableSend;

	/* set to receive state at begin */
	enableReceive(protocol);
}
