# X2Cscope Scope Streaming – LNet Extension (Version 1)

Status: **version 1**, released (issue #13). The firmware implements it in `X2CScope/src/Scope_Stream.c` (host tests in `tests/host/test_scope_stream.c`); mchplnet (from 0.7.0) and pyX2Cscope implement the host side. Devices with this version report scope version 3 (section 2).

Version 1 is draft 3 of the design: capture and stream are exclusive, the stream samples the scope channels into a ring over the whole scope array, and the start request has no channel list. Draft 2 replaced the polled design of draft 1; the drafts were not released. Later sections still name the draft in which a detail changed.

This is an extension of the X2Cscope LNet profile ([`lnet/x2cscope_lnet_profile.md`](lnet/x2cscope_lnet_profile.md), §9), which is based on LNet v5 (*LNet Documentation*, LCM, LNet version 5; not published in this repository).

## 1 Overview

- **The scope either captures or streams** (exclusive, two modes of the scope):
  - The **offline capture** (trigger, single shot) works as today.
  - **Streaming** sends the **scope channels** (Save Parameter) continuously at the stream prescaler, without a capture length.
- **The stream ring is the scope array:** by default the whole `X2CscopeArray` (or a ring size chosen by the host). A long ring absorbs pauses of the link, e.g. a TCP retransmission on T1S (section 13.3).
- **`X2Cscope_Update()` samples with the copy of the capture**, at the exact sample time. While a stream runs, Save Parameter is refused (`0x24` Scope busy); the host stops the stream to capture or to change the channels.
- **The device pushes stream frames** (SYN `0x02`, the value reserved by LNet "for future purposes") as soon as samples are available. The host does not poll.
- **Get/Put RAM and all other services keep working** while streaming (section 8, TX scheduling).
- **The stream prescaler** is set by the host; the host raises it when samples are lost (section 8.4).
- **Push mode is for point-to-point links only** (UART, TCP/T1S, CAN with a single device), and only after the host enabled it. Hosts that never send the start command never see a `0x02` frame.
- **Host support:** pyX2Cscope (mchplnet) only. The X2Cscope GUI keeps using the offline capture unchanged.
- **Streaming replaces the online scope mode (OSM)** (scope states 4–6, `LNet_OnlineScope`), which is not functional. See `doc/online_scope_mode.md`.

## 2 Compatibility and versioning

| Item | Value |
|---|---|
| LNet framing | **Version 5, unchanged** (`SYN SIZE(1) NODE DATA CHK`, additive checksum, fill bytes per LNet v5 §3.6). Stream frames use the same rules with SYN `0x02` |
| Monitor version (Get Device Info bytes 0–1) | stays `0x0005` |
| New service | `0x16` Stream Control |
| New error | `0x24` Scope busy |
| Scope version (Load Parameter, scope block, last byte) | `SCOPE_VERSION` 2 → **3** (byte value `0x83`) |

- The monitor version is **not** raised to 6. LNet v6 (LCM 2023) has an incompatible frame layout; see `doc/lnet_v5_v6_comparison.md`. Service `0x16` and error `0x24` are unused in both v5 and v6.
- **Old hosts are not affected:** without a Stream Control start, the firmware behaves exactly as today.
- Load Parameter always reports the whole array. An old host that captures while a pyX2Cscope streams gets `0x24` on Save Parameter (it never starts a stream itself).

**Feature detection by the host:**
1. Load Parameter (0x11), parameter ID 1: the last byte ≥ `0x83` means streaming is supported.
2. Alternatively, Stream Control "status" (section 6). Firmware without streaming answers `0x21` (Service not available).

## 3 Terms

| Term | Meaning |
|---|---|
| Tick | One call of `X2Cscope_Update()` |
| Tick counter | 32-bit count of ticks since the stream was started |
| Stream channels | The scope channels of the last Save Parameter (1 to 8 variables) |
| Stream sample | One value of every scope channel, in channel order, native byte order (LSB first on all supported targets); the same layout as a capture sample |
| `streamSampleSize` | Sum of the data sizes of the scope channels (1 … 64 bytes) |
| Stream prescaler *p* | A stream sample is taken every *p* + 1 ticks |
| Stream ring | `ringSamples` × `streamSampleSize` bytes from the start of `X2CscopeArray` |
| Lost samples | Stream samples that were due but not stored because the ring was full (section 8.3) |

## 4 Memory layout

```
X2CscopeArray, scopeSize bytes
capturing:  ┌──────────────────────────────────────────────────────────────┐
            │ capture (as without streaming)                               │
            └──────────────────────────────────────────────────────────────┘
streaming:  ┌──────────────────────────────────────────────────────────┬───┐
            │ stream ring, ringSamples × sampleSize                    │   │
            └──────────────────────────────────────────────────────────┴───┘
```

- `ringBytes = ringSamples × streamSampleSize`, at most `scopeSize`. Ring samples 0 in the start request means the whole array: `floor(scopeSize / streamSampleSize)` samples (at most 65535).
- The write position of the stream is the capture pointer (`offlinePtr`), which is free because no capture runs. The ring wraps at `ringBytes`.
- Load Parameter always reports the whole array ("array size", bytes 24–27).

**Example:** `scopeSize` 5000 B, 3 channels × 4 B (12 B per sample): the whole-array ring holds 416 samples, 20.8 ms at 20 kHz with prescaler 0 or 208 ms with prescaler 9. Draft 2 used a small ring at the end of the array (host default 2 frames, here 40 samples).

## 5 Capture and stream are exclusive

- **The stream samples the scope channels** of the last Save Parameter (source type "address" and block sources, as the capture). Start needs at least one configured channel and an idle capture (scope state 0); otherwise `0x14` or `0x24`.
- **While a stream uses the scope** (running, starting, or its final frame not yet sent), **Save Parameter is refused with `0x24` Scope busy**, so neither the channels nor the capture can change under the stream. The host stops the stream, then configures or arms the scope.
- **After the stream stops**, the next Save Parameter works as without streaming: the capture uses the whole array again.
- The stream prescaler is independent of the capture sample time factor; hosts usually start the stream with the scope's sample time factor.

## 6 Service 0x16 – Stream Control

Service ID: `0x16`

**Request service data:**

| Data byte | Description |
|---|---|
| 0 | Command: `0x00` stop, `0x01` start, `0x02` set prescaler, `0x03` status |
| 1 … | Command parameters, see below |

| Command | Parameters |
|---|---|
| `0x00` stop | none |
| `0x01` start | bytes 1–2: prescaler (uint16) · bytes 3–4: ring samples (uint16, 0 = whole scope array) · byte 5: flags (reserved, send 0; bit 0 was the automatic prescaler, ignored since draft 3, section 8.4) · bytes 6–9: keep-alive timeout in ticks (uint32, 0 = off; section 8.6). The request has exactly 10 data bytes; the stream channels are the scope channels (section 5). |
| `0x02` set prescaler | bytes 1–2: prescaler (uint16) |
| `0x03` status | none |

**Response service data** (the same for all commands; describes the state after the command):

| Data byte | Description |
|---|---|
| 0 | Stream state: 0 = stopped, 1 = running |
| 1 | Number of stream channels |
| 2 … 3 | Stream prescaler in effect (uint16) |
| 4 … 5 | Ring samples (uint16) |
| 6 | `streamSampleSize` in bytes |
| 7 … 10 | Ring size in bytes (uint32) |
| 11 | Flags of the start request (as sent) |
| 12 … 15 | Keep-alive timeout in ticks (uint32, 0 = off) |

**Behaviour:**
- **start:** allowed only while the offline capture is idle (scope state 0); otherwise error `0x24`. A running stream is restarted with the new parameters. The tick counter, lost counters and ring are reset.
- **stop:** always allowed. If a stream was running, the device sends a final stream frame with the "stopped" flag (section 7); samples still in the ring are discarded. Without a running stream nothing is sent.
- **Restart timing:** a start while a stream frame is being sent is answered at once; the ring is set up when that frame is complete (a frame is never interrupted, and its samples are not overwritten).
- **set prescaler:** allowed at any time while running. It takes effect at the next stream sample, and the first frame with the new prescaler has the "prescaler changed" flag.
- **status:** read only.

**Errors:**

| Error ID | Meaning |
|---|---|
| 0x00 | No error |
| 0x14 | Format error: unknown command, wrong length, no scope channel configured |
| 0x15 | Size too large: ring samples × `streamSampleSize` larger than the scope array |
| 0x21 | Service not available (firmware without streaming) |
| 0x24 | **Scope busy:** start while a capture runs; also the answer to Save Parameter while a stream uses the scope |

## 7 Stream frame (device → host)

```
0x02 | SIZE | NODE | DATA | CHK
```

- Same rules as a standard LNet v5 frame: SIZE counts the data bytes, CHK is the sum of all frame bytes including SYN mod 256, and fill bytes `0x00` follow every `0x55`/`0x02` in SIZE, NODE and DATA.
- The checksum is inverted if it equals `0x55` or `0x02`.

| Data byte | Description |
|---|---|
| 0 | Frame type: `0x01` = stream samples |
| 1 | Flags: bit 0 = samples lost before this frame · bit 1 = prescaler changed · bit 2 = stream stopped (last frame) · bit 3 = reserved (was: channel configuration changed; stream channels are independent now) · bit 4 = stopped because the host was lost (keep-alive timeout or transport disconnect) |
| 2 … 5 | Tick counter of the first sample in this frame (uint32) |
| 6 … 7 | Stream prescaler *p* of all samples in this frame (uint16) |
| 8 … 9 | Samples lost between the previous frame and this one (uint16, saturating) |
| 10 | Number of samples *k* (0 only in a final "stopped" frame) |
| 11 … | *k* stream samples |

**Guarantees:**
- **No gaps inside a frame:** all samples in a frame are consecutive, have the same prescaler, and sample *i* was taken at tick `timestamp + i × (p + 1)`.
- **Gaps only between frames:** they are visible as `timestamp ≠ previous timestamp + previous k × (p + 1)`. The lost counter gives the number of dropped samples (at most 0xFFFF; after a longer stall the timestamps give the real gap).
- **Samples per frame:** at most 255 − 11 = 244 data bytes, so *k* ≤ `floor(244 / streamSampleSize)` (3 channels × 4 B → 20 samples).
- **Frame size follows the load:** frames carry as many samples as are available when the transmitter becomes free, up to that maximum. At low rates they are small with low latency; at high rates they are full with low overhead.

## 8 Firmware behaviour

### 8.1 `X2Cscope_Update()` (interrupt context)
- The offline capture is unchanged; it is idle while a stream runs (section 5).
- **Streaming** (when running):
  - Increment the tick counter.
  - Every *p* + 1 ticks a stream sample is due:
    - If the ring has room and is not in drop mode, copy the scope channels into the ring with the sample copy of the capture (at the capture pointer, which wraps at the ring end), then publish the new write index.
    - Otherwise count the sample as lost and enter **drop mode** (section 8.3).
  - A pending prescaler change is applied at the next due sample.

### 8.2 `X2Cscope_Communicate()` (main loop): TX scheduling
- **A frame is never interrupted.** When a frame is finished:
  1. If a response is pending, send it. There is at most one, because the host has one outstanding request.
  2. Otherwise, if the ring holds at least one sample, send a stream frame.
- A response is therefore delayed by at most one stream frame. A stream frame waits for at most one response.
- **Stream frames are sent directly from the ring.** The 11-byte header is in its own small buffer; checksum and fill bytes are computed while sending. `bufferLNet` is not used.
- **The read index advances only after the frame has been sent completely,** so the interrupt never overwrites samples that are still being sent.
- **RX:** request bytes are received into `bufferLNet` **while a stream frame is being sent**. This is new: today RX is blocked during every transmission. RX remains blocked while a response is pending or being sent, as today.
- `flush()` is called after every stream frame, as after standard frames, so the TCP and CAN examples send it.

### 8.3 Lost samples and drop mode
- **The lost counter of a frame is the gap before its first sample.** The interrupt records the lost total when it resumes after drop mode (new epoch, section 8.7); the first frame of that epoch reports the difference. Frames inside an epoch report 0. So `timestamp = previous timestamp + previous k × (p + 1) + lost × (p + 1)` holds for every frame without the "prescaler changed" flag.
- When a stream sample is due and the ring is full, the device enters **drop mode**. It drops all due samples, counting them, **until the ring is empty**, then resumes with the next due sample.
- **Reason:** the gap is then always at a frame boundary, and the first frame after the gap starts with an exact timestamp. No per-sample timestamps are needed (no extra RAM or bandwidth).
- **Cost:** after an overflow, up to one ring's worth of additional samples is dropped. Overflow is an error case that the ring size (section 9) and the host-side automatic prescaler (section 8.4) should prevent.

### 8.4 Automatic prescaler (host side)
- **The device does not change the prescaler by itself.** Start flag bit 0 is reserved and ignored (draft 2 doubled the prescaler after two gaps; an earlier draft 3 version raised it by one).
- **Why on the host:** with the whole array as ring, a gap means many lost samples, and the device only sees "gap or no gap" per frame. A fixed rule either reacts too slowly (each step needs two gaps; on a UART at 5000 B buffer the factor stopped climbing at 21 while samples were still lost, because the gaps were further apart than the window) or climbs on every link stall. The host sees the received and lost counts and the arrival times, so it can tell a too-slow link (losses while frames keep arriving) from a stall (no frames for a while), jump to the right factor in one step and lower it again.
- The host sets the prescaler with command `0x02`. Every change is reported by the "prescaler changed" flag and the prescaler field of the stream frames.

### 8.6 Keep-alive: stop when the host is gone

The stream stops when the host disconnects. Two mechanisms are available, and either one stops it:

1. **Keep-alive timeout (all transports).**
   - Every complete, valid LNet frame received from the host restarts the timer: any request, e.g. a watch read or Stream Control status.
   - If no valid frame arrives for the configured number of ticks, the device stops the stream.
   - The host must send a request at least once per timeout. Stream Control status (`0x03`) serves as a heartbeat when there is no other traffic.
   - The timeout is given in ticks because the device has no time base other than `X2Cscope_Update()`. The host converts from its sample time, e.g. 2 s at 20 kHz = 40000 ticks.
2. **Transport disconnect (optional, transports that know it).**
   - `X2Cscope_HostDisconnected()` (declared in `X2CscopeComm.h`, the transport interface) stops the stream immediately.
   - The TCP example calls it from the connection-closed callback. UART and CAN have no notion of a connection and rely on the timeout.

After a stop, the device sends the final frame with flags "stopped" and "host lost". It may not reach the host, and that is harmless. On TCP the user's `X2CscopeComm_Flush()` must drop the data if no connection exists.

### 8.7 Concurrency
- **One writer, one reader, no locks.** The interrupt writes the ring write index; the main loop writes the read index.
- **Indices are 16-bit** (`scopeSize` is ≤ 65535), so accesses are atomic on 16-bit targets.
- **Publish order:** the interrupt writes the sample data before it publishes the write index (`volatile` and access order).
- **No shared read-modify-write of counters:**
  - The lost-sample counter is written only by the interrupt. The main loop keeps its own "last reported" value and sends the difference.
  - Drop-mode recovery and prescaler changes are published by the interrupt as an *epoch*: the tick of the first sample and the ring position, written before an epoch counter. The main loop reads the epoch when it starts a frame and ends frames at epoch boundaries.

## 9 Ring size (host side)

The ring must hold the stream samples taken while the transmitter is busy with something else. The longest such time is one maximum-size frame (a response, e.g. offline buffer readout with Get RAM Block, ≈ 261 bytes on the wire) plus the main-loop delay:

**ringSamples ≥ ceil((maxFrameTime + mainLoopDelay) / streamPeriod) + 1**

| Link | maxFrameTime (≈ 261 B) | 2 samples are enough up to (main-loop delay neglected) | 200 Hz stream (20 kHz, *p* = 99), main-loop delay 1 ms |
|---|---|---|---|
| UART 115200 | ≈ 23 ms | ≈ 40 Hz | ≥ 6 samples |
| UART 921600 | ≈ 2.9 ms | ≈ 340 Hz | ≥ 2 samples |
| T1S 10 Mbit/s | ≈ 0.2 ms | ≈ 5 kHz | ≥ 2 samples |

This is the minimum. Since draft 3 the host normally asks for the **whole array** (ring samples 0): no capture runs while streaming, so a longer ring costs nothing and absorbs pauses far beyond one frame (PC hiccups, a TCP retransmission). The host-side automatic prescaler (section 8.4) is a safety net, not the primary sizing. A smaller ring only lowers the latency when the link has just recovered from a stall.

## 10 Bandwidth

Wire bytes per frame = 4 (SYN, SIZE, NODE, CHK) + 11 (header) + *k* × `streamSampleSize` + fill bytes (≈ 1 % for random data).

Example: 3 channels × 4 B at 200 Hz = 2.4 kB/s of samples.

| Samples per frame *k* | Wire load | UART 115200 (≈ 11.5 kB/s usable) |
|---|---|---|
| 1 | ≈ 5.4 kB/s | 47 % of the link |
| 4 | ≈ 3.2 kB/s | 28 % of the link |
| 20 (full) | ≈ 2.6 kB/s | 23 % of the link |

The host checks `rate × streamSampleSize × overhead` against the measured link speed before starting, and leaves room for the offline readout and watch traffic.

### 10.1 Measured (dsPIC33AK512MC510, `X2Cscope_Update()` at 20 kHz, ring 80, watch reads every 100 ms)

| Link | Sample size | Lossless up to | Saturated | Note |
|---|---|---|---|---|
| UART 115200 | 6 B | 1 kHz (prescaler 19) | ≈ 1.0–1.3 k samples/s | Automatic prescaler settles at 15–19 after a few hundred lost samples |
| T1S 10 Mbit/s (TCP) | 8 B | 10 kHz (prescaler 1) | 20 kHz with 99.2–99.4 % | Needs the TCP settings of section 13.3 |

On UART the link is the limit (≈ 11.5 kB/s; 1 kHz × (6 B + frame overhead) is close to it). Every gap matched its lost count, and requests were answered during the stream on both links.

### 10.2 Footprint and CPU time

Measured on dsPIC33AK512MC510 (200 MHz), T1S reference application, X2Cscope library built with XC-DSC v3.31
`-O2`, `X2Cscope_Update()` in the 20 kHz FOC interrupt. Two builds of the same application: with and without
`X2Cscope_EnableStreaming()` (since the build option, `X2CSCOPE_STREAMING` 1 and 0).

**Memory** (linked application):

| Build | Program memory | Data memory |
|---|---|---|
| Without `X2Cscope_EnableStreaming()` | 125,684 B (23 %) | 31,448 B (47 %) |
| With `X2Cscope_EnableStreaming()` | 129,380 B (24 %) | 31,768 B (48 %) |
| Streaming | +3,696 B | +320 B |

Without the call, the streaming code is not linked. The 320 B are the stream state; the stream ring itself is
part of the scope array (section 4) and uses no extra RAM. These figures are of draft 2 (stream with its own
channels).

**Draft 3** (exclusive, stream of the scope channels), UART application (LAB1_HALL, dsPIC33AK512MC510,
XC-DSC v3.31, library `-O2`), the same application with each library:

| Library | Without `X2Cscope_EnableStreaming()`: program / data | With: program / data | Streaming costs |
|---|---|---|---|
| Draft 2 (own stream channels) | 23,772 / 5,814 B | 27,160 / 6,046 B | +3,388 / +232 B |
| Draft 3 (scope channels) | 23,800 / 5,814 B | 26,904 / 5,966 B | +3,104 / +152 B |

- Draft 3 saves 256 B of code and 80 B of RAM with streaming (the second channel table, the channel list of the
  start request and the copy loop); without streaming it is 28 B larger (Save Parameter checks the stream).
- The stream code (`Scope_Stream.o`) is 3,080 B at `-O2` and 2,276 B at `-Os`. Most of it is frame building and
  sending (`streamTx` ≈ 1.6 KB) and Stream Control (≈ 0.9 KB), which the exclusive design does not change.

**Time of one `X2Cscope_Update()` call** (motor stopped, FOC interrupt ≈ 2.6 µs). Average and maximum over
3 s (≈ 60,000 calls), measured with SCCP1 (40 ns resolution) around the call, timer overhead subtracted. The
maximum is the call that stores a sample.

| Case | Without streaming: avg / max | With streaming: avg / max |
|---|---|---|
| Scope idle, no stream | 0.43 / 0.56 µs | 0.51 / 0.60 µs |
| Offline capture, 3 channels (8 B) | – / 1.60 µs | – / 1.68 µs |
| Offline capture, 8 channels (26 B) | – / 2.52 µs | – / 2.56 µs |
| Stream 3 channels (8 B), 200 Hz | | 0.65 / 2.44 µs |
| Stream 3 channels, 2 kHz | | 0.84 / 2.52 µs |
| Stream 3 channels, 20 kHz (every call) | | 2.27 / 2.52 µs |
| Stream 8 channels (26 B), 200 Hz | | 0.66 / 3.36 µs |
| Stream 8 channels, 2 kHz | | 0.93 / 3.40 µs |
| Stream 8 channels, 20 kHz ¹ | | 2.07 / 3.44 µs |

¹ The link cannot carry 8 channels at 20 kHz (≈ 60 % of the samples are dropped in drop mode); dropped calls
are cheaper, so the average is lower than for a stream that stores every sample.

- A call between two stream sample points costs about the same as an idle call: `Scope_Main_Update()` only
  counts the prescaler down. The stream module (keep-alive, drop mode, epochs, copy) runs at sample points.
- CPU share of streaming at 20 kHz `X2Cscope_Update()` (50 µs period), compared with the build without
  streaming: 3 channels at 2 kHz ≈ 0.4 µs per period (< 1 %), 3 channels at 20 kHz ≈ 1.8 µs (≈ 4 %).
- With streaming enabled but no stream running, an idle call took 0.51 µs instead of 0.43 µs. The code
  difference is one flag test; the rest is probably code layout (flash wait states).
- With the motor running (FOC interrupt ≈ 14.5 µs, 600 rpm) the stream sample point took the same time
  (3 channels 2.48 µs, 8 channels 3.40 µs; 3 channels at 2 kHz 0.86 µs average).

**Main loop** (`X2Cscope_Communicate()` sends the stream frames there; iterations per second, motor stopped):

| Case | Main loop |
|---|---|
| Without streaming | 17,700–17,900 /s |
| With streaming, no stream | 17,500 /s |
| Stream 3 channels: 200 Hz / 2 kHz / 20 kHz | 17,200 / 15,300 / 13,800 /s |
| Stream 8 channels: 200 Hz / 2 kHz / 20 kHz | 17,300 / 15,000 / 13,400 /s |


## 11 Host procedure

1. Detect support (section 2).
2. Configure the channels with Save Parameter, state 0 (idle), as for a capture.
3. Check the bandwidth (section 10); ring samples 0 uses the whole array (section 9).
4. Stream Control start (prescaler, ring samples, flags 0, keep-alive timeout). Adjust the prescaler with command 0x02 from the measured losses (section 8.4).
5. Send a request at least once per keep-alive timeout; use Stream Control status if there is no other traffic.
6. **Receive frames by SYN:** `0x02` → stream queue, `0x55` → response to the pending request. Resynchronise on SYN after errors. One outstanding request at a time, as today.
7. Watch reads/writes (Get/Put RAM Block) continue normally. Save Parameter is refused with `0x24` while streaming.
8. Rebuild the time axis from timestamp, prescaler and *k*; mark gaps from the lost counter.
9. Stream Control stop; wait for the final frame with the "stopped" flag. Then the scope can capture again.

## 12 Examples

### 12.1 Stream Control start

The scope channels are three 4-byte variables (Save Parameter before). Prescaler 100, whole array (ring samples 0; `scopeSize` 5000 B → 416 samples), flags 0x01 (reserved, ignored; kept in the example), keep-alive 40000 ticks (2 s at 20 kHz).

Request frame:

| Byte | Value | Description |
|---|---|---|
| 0 | 0x55 | SYN |
| 1 | 0x0B | Data frame size (11) |
| 2 | 0x01 | Slave node ID |
| 3 | 0x16 | Service ID 'Stream Control' |
| 4 | 0x01 | Command: start |
| 5 … 6 | 0x64 0x00 | Prescaler = 100 |
| 7 … 8 | 0x00 0x00 | Ring samples = 0 (whole array) |
| 9 | 0x01 | Flags (reserved bit 0, ignored) |
| 10 … 13 | 0x40 0x9C 0x00 0x00 | Keep-alive = 40000 ticks |
| 14 | 0xB9 | Checksum |

Response frame (stream sample 3 × 4 B = 12 B; 416 ring samples = 4992 B):

| Byte | Value | Description |
|---|---|---|
| 0 | 0x55 | SYN |
| 1 | 0x12 | Data frame size (18) |
| 2 | 0x01 | Slave node ID |
| 3 | 0x16 | Service ID 'Stream Control' |
| 4 | 0x00 | No error |
| 5 | 0x01 | Stream state: running |
| 6 | 0x03 | Number of stream channels |
| 7 … 8 | 0x64 0x00 | Prescaler = 100 |
| 9 … 10 | 0xA0 0x01 | Ring samples = 416 |
| 11 | 0x0C | Stream sample size = 12 |
| 12 … 15 | 0x80 0x13 0x00 0x00 | Ring = 4992 bytes |
| 16 | 0x01 | Flags as sent |
| 17 … 20 | 0x40 0x9C 0x00 0x00 | Keep-alive = 40000 ticks |
| 21 | 0x03 | Checksum |

### 12.2 Stream frame

Two samples, prescaler 100, first sample at tick 1000. Channels: ch0 int32, ch1 float, ch2 int32. *k* = 2 is a reserved value and is followed by a fill byte.

| Byte | Value | Description |
|---|---|---|
| 0 | 0x02 | SYN (stream frame) |
| 1 | 0x23 | Data frame size (35 = 11 header + 2 × 12) |
| 2 | 0x01 | Slave node ID |
| 3 | 0x01 | Frame type: stream samples |
| 4 | 0x00 | Flags: none |
| 5 … 8 | 0xE8 0x03 0x00 0x00 | Timestamp = tick 1000 |
| 9 … 10 | 0x64 0x00 | Prescaler = 100 |
| 11 … 12 | 0x00 0x00 | Lost samples = 0 |
| 13 | 0x02 | *k* = 2 samples |
| 14 | 0x00 | FILL BYTE |
| 15 … 18 | 0xE8 0x03 0x00 0x00 | Sample 0, ch0 = 1000 (tick 1000) |
| 19 … 22 | 0x00 0x00 0xC0 0x3F | Sample 0, ch1 = 1.5 |
| 23 … 26 | 0xFE 0xFF 0xFF 0xFF | Sample 0, ch2 = −2 |
| 27 … 30 | 0xE9 0x03 0x00 0x00 | Sample 1, ch0 = 1001 (tick 1101) |
| 31 … 34 | 0x00 0x00 0xC0 0x3F | Sample 1, ch1 = 1.5 |
| 35 … 38 | 0xFE 0xFF 0xFF 0xFF | Sample 1, ch2 = −2 |
| 39 | 0x43 | Checksum |

## 13 Firmware changes

### 13.1 OSM is removed, not rewritten

Streaming is new code with new names. The OSM code is deleted, because its structure does not fit: it reads values in the main loop, sends with blocking `send()` calls, and needs a hardware FIFO.

| Removed (OSM) | Replaced by |
|---|---|
| `LNet_OnlineScope()` (`LNet.c`) | TX scheduler in `communicate()` that sends stream frames from the ring, e.g. `LNet_SendStreamFrame()` |
| Scope states 4, 5, 6 in `Scope_Main_Update()` | Stream sampling in `Scope_Main_Update()` while the capture is idle, with the capture's sample copy (`Scope_Main_Sample()`) |
| `SCOPE_MAIN.timestamp` (16-bit), `txFrameSize` | Stream fields: prescaler, counters, ring indices, 32-bit tick counter, epoch (the channels are the scope channels) |
| `getTxFifoFree` in `tInterface`, `SerialGeneric.c` stub | – (not needed) |
| `SV_ID_SVOSMCONTROL` (0x1A) | `SV_ID_STREAMCONTROL` (0x16) |

- **Scope states 3–6 stay reserved.** A Save Parameter with state 3, 4, 5 or 6 is answered with `0x14` Format error. No host uses them. (Done: the online scope mode is removed.)
- **Load Parameter (scope block) keeps its byte layout,** with only the scope-version byte changing to `0x83`. Hosts read serialised fields, not the `SCOPE_MAIN` struct, so the struct can change.
- **`checkFill()` keeps treating `0x02` as a reserved value** in received frames, as LNet §3.6 requires.

### 13.2 New API

| Function | Purpose |
|---|---|
The public header `X2Cscope.h` is unchanged (`X2Cscope_Init()`, `X2Cscope_Communicate()`, `X2Cscope_Update()`).
Streaming is a build option of `interface/X2Cscope.c`, like `X2CSCOPE_BUFFER_SIZE`:

| Item | Purpose |
|---|---|
| `X2CSCOPE_STREAMING` (`interface/X2Cscope.c`, default 0) | 1 enables streaming: `X2Cscope_Init()` then calls `X2Cscope_EnableStreaming()`. Set it in `X2Cscope.c` or with `-DX2CSCOPE_STREAMING=1`. Kept as an opt-in in draft 3 because the streaming code is about 3 KB (section 10.2); linking it always was only planned if it cost less than 1 KB. |
| `X2Cscope_EnableStreaming()` (`X2CscopeComm.h`) | Called by `X2Cscope_Init()`, not by the application. Only applications that reference it link `Scope_Stream.o`, register service `0x16` and report scope version 3. Without it, Stream Control is answered with `0x21` and the scope version stays 2. |
| `X2Cscope_HostDisconnected()` (`X2CscopeComm.h`) | Optional, for transports with a connection (TCP/IP): the transport code calls it when the host connection is closed, and the stream stops at once (section 8.6). Without it the keep-alive timeout stops the stream. UART and CAN have no connection and do not need it. Does nothing if streaming is not enabled and does not link the streaming code (it is in `X2CScopeWrapper.c`, which is always linked). |

### 13.3 Transport examples

- **TCP:**
  - `X2CscopeComm_IsSendReady()` returns `true` always, and `X2CscopeComm_Flush()` ignores send failures. With push streaming, frames would then be lost silently when the TCP send buffer is full.
  - Fix: return `false` while the TCP stack cannot take a frame (≥ 516 bytes free). Then the ring absorbs the delay, and losses are counted and adapted.
  - **Limit the queued segments** (`tcp_sndqueuelen() < 2`). Under load the ring then fills and the next frames carry more samples. Without the limit, every frame of 1–2 samples became its own segment; on the T1S board this overran the link and caused retransmission stalls of about 1 s.
  - **Lost segments stall the link for ≈ 1.3 s.** On the T1S board, a TCP segment was lost about every 3–8 s under heavy load (stream plus repeated offline buffer readout), with no frame dropped by the device driver and no main-loop stall on the device. With only 1–2 segments in flight there are no duplicate ACKs, so TCP repeats the segment only after its retransmission timeout. Allowing 6 segments in flight did not remove it. During a stall the ring overflows (the gap is reported) and responses wait: the host must wait ≥ 2 s for a response while streaming instead of reconnecting after its read timeout, because a reconnect stops the stream (`X2Cscope_HostDisconnected()`) and its final frame is lost with the old connection. The cause of the lost segments (bus, adapter or PC) is not known yet.
  - **Disable Nagle** (`tcp_nagle_disable()` on accept). The library already sends one segment per frame; with Nagle, small stream frames wait for the host's delayed ACK (up to 200 ms on Windows) and the ring overflows.
  - Measured on dsPIC33AK512MC510 + LAN865x T1S (10 Mbit/s), 20 kHz `X2Cscope_Update()`, 3 channels (10 B per sample), ring 32: 200 Hz, 2 kHz and 10 kHz lossless; 20 kHz (prescaler 0) 99.4 % of the samples (≈ 200 kB/s), with RAM reads answered during the stream.
  - Call `X2Cscope_HostDisconnected()` from the connection-closed callback.
- **UART:** no change. The keep-alive timeout handles disconnects.
- **CAN:** single device only; check that the fragmentation handles back-to-back stream frames.

### 13.4 CPU load on fast links

- The TCP example already sends **one TCP segment per LNet frame** (TX buffer of 516 bytes, sent in `X2CscopeComm_Flush()`). That makes the network side efficient.
- It does **not** reduce the CPU work inside the library: LNet still calls the send callback once per byte (two indirect calls through the wrapper), plus checksum and fill check.
- At typical streaming rates (≤ 100 kB/s) this is a few percent of CPU. Only at T1S rates of around 1 MB/s would a block-send callback (pointer and length) be worth adding. Not part of this version.

## 14 Open points

- Polled access (for multi-node buses) is not part of this version.
- **Host side (mchplnet):** split frames by SYN and resynchronise, queue stream frames, parse the scope-version byte. See `doc/online_scope_mode.md` §8.
