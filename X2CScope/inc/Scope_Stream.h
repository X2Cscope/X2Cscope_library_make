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
 * Scope streaming (doc/scope_streaming.md). The streaming code is in Scope_Stream.c and is linked
 * only if the application calls X2Cscope_EnableStreaming(). The rest of the library reaches it
 * through ScopeStreamHooks, which stays NULL otherwise.
 */
#ifndef SCOPE_STREAM_H
#define SCOPE_STREAM_H

#include "CommonFcts.h"

/** Entry points of the streaming code, used by Scope_Main.c, LNet.c and X2CScopeWrapper.c */
typedef struct {
	void  (*update)(void);                          /**< every X2Cscope_Update() (interrupt context) */
	uint8 (*isRunning)(void);                       /**< 1 if a stream is running or about to start */
	void  (*afterSave)(const SCOPE_MAIN* scope);    /**< scope configured with Save Parameter */
	uint8 (*txBusy)(void);                          /**< 1 while a stream frame is being sent */
	void  (*tx)(tInterface* hwInterface, uint8 node); /**< continue or start a stream frame */
	void  (*rxFrame)(void);                         /**< a valid frame was received (keep-alive) */
	void  (*hostLost)(void);                        /**< X2Cscope_HostDisconnected() */
} tScopeStreamHooks;

/** NULL unless X2Cscope_EnableStreaming() was called (defined in Scope_Main.c) */
extern const tScopeStreamHooks* volatile ScopeStreamHooks;

/** 1 while a stream samples. Written by Scope_Stream.c (the interrupt clears it on a keep-alive
    timeout); Scope_Main_Update() calls the stream update only while it is set (defined in Scope_Main.c). */
extern volatile uint8 ScopeStreamRunning;

/** X2Cscope_Update() calls until the next stream sample point; counted down by Scope_Main_Update(),
    set by the stream update at each sample point (defined in Scope_Main.c). */
extern volatile uint16 ScopeStreamCnt;

/** Registers a service in the LNet service table (X2CScopeWrapper.c) */
void X2Cscope_AddService(uint8 serviceId, void (*service)(tProtocol* protocol));

#endif
