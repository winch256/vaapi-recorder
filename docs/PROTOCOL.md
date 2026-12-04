# VAAPI Recorder — Wire Protocol

Canonical narrative spec for the mod ↔ helper protocol. The executable source of
truth is `shared/protocol.hpp`; update both together. `scripts/helper-selftest.py`
contains an independent client implementation and must stay in sync.

Current version: **v9**. The v9 commit/count delta is described below.

## Transport

- Two loopback TCP connections inside the Bottles sandbox:
  - **video/control** on `ipc-port` (default `27183`),
  - **PCM** on the adjacent port (`ipc-port + 1`, default `27184`).
- The helper currently listens; the mod connects (Phase 4 in `ROADMAP.md` proposes
  inverting or negotiating this).
- Both sides are little-endian x86/Wine. Packed structs are sent in host byte order;
  no network byte-order conversion is performed.
- `TCP_NODELAY` is set on both connections. Packets are framed by the structs below;
  payloads follow immediately.

## Constants

| Name | Value | Meaning |
|---|---:|---|
| `kMagic` | `0x57415231` (`"WAR1"`) | handshake magic |
| `kVersion` | `9` | current protocol version |
| `kStatusMagic` | `0x57415354` (`"WAST"`) | final-status magic |
| `kAckAccepted` | `1` | ack accepted |
| `kAckRejected` | `0` | ack rejected |
| `kFinalFrameIndex` | `0xFFFFFFFF` | stop/final video control |
| `kResetFrameIndex` | `0xFFFFFFFE` | discard attempt, keep session |
| `kAbortFrameIndex` | `0xFFFFFFFD` | discard everything, end session |

Codec: `Codec::AV1 = 2` is the only value. `FrameFlags::FlipVertical = 1 << 0`
requests a vertical flip (helper `vflip` filter). `MessageType::Video = 0`.

## Message layouts

All structs are `#pragma pack(1)` and sized by `static_assert`.

### Handshake — 72 bytes (video connection)

| Field | Type | Notes |
|---|---|---|
| `magic` | `u32` | `kMagic` |
| `version` | `u32` | `kVersion` |
| `token` | `u64` | random per session, non-zero |
| `width`, `height` | `u32` | even, game framebuffer size |
| `fps` | `u32` | output frame rate, 1–120 |
| `codec` | `u32` | must be `2` (AV1) |
| `quality` | `u32` | `-global_quality` CQP, 1–51 |
| `asyncDepth` | `u32` | `-async_depth`, 1–64 |
| `bDepth` | `u32` | `-b_depth`, 1–4 |
| `gop` | `u32` | `-g` in frames, 1–10000 |
| `tileColumns`, `tileRows` | `u32` | `0` = auto; otherwise both non-zero, ≤ 4 |
| `tileGroups` | `u32` | 1–16; only used when tiles are set |
| `flags` | `u32` | `FrameFlags` bits |
| `audioSampleRate` | `u32` | `0` disables audio; else 8000–192000 |
| `audioChannels` | `u32` | `0` when disabled; else 1–8 (mod sends 2) |

Immediately after the handshake the client sends:

- `u32 pathLength` (1–4096),
- `pathLength` bytes of the requested Unix output path (not null-terminated).

The helper replies with an `Ack`. It uses the argv output path if the handshake path
differs (and logs a warning), plans a non-colliding name (`_2`, `_3`, …), and returns
that planned path.

### Ack — 1032 bytes

| Field | Type | Notes |
|---|---|---|
| `accepted` | `u8` | `kAckAccepted` / `kAckRejected` |
| `reserved` | `u8[3]` | zero |
| `pathLength` | `u32` | length of `path` |
| `path` | `char[1024]` | planned output path, null-terminated |

Used for the video handshake, each discard/restart, and the audio handshake.

### Audio handshake — 24 bytes (PCM connection)

| Field | Type | Notes |
|---|---|---|
| `magic` | `u32` | `kMagic` |
| `version` | `u32` | `kVersion` |
| `token` | `u64` | must equal the video handshake token |
| `sampleRate` | `u32` | must equal the video handshake rate |
| `channels` | `u32` | must equal the video handshake channels |

The helper replies with an `Ack`; the mod checks only `accepted`.

### Video frame/control header — 12 bytes

| Field | Type | Notes |
|---|---|---|
| `size` | `u32` | payload bytes; `0` for control |
| `index` | `u32` | frame index or control value |
| `type` | `u32` | `MessageType::Video` (0) |

For a normal frame, `size == width * height * 4` and the payload is RGBA8 with one
row per scanline in the capture path's native orientation. If
`FrameFlags::FlipVertical` is set, the helper reverses row order before encoding;
the current mod compensates with its projection instead and sends flags `None`. The
helper requires
`index` to equal its current frame count (starting at 0 for each attempt). There is
no explicit duplicate flag: a resent/duplicate frame is simply the next index with a
previously captured payload.

Control messages are zero-size unless noted:

- `kResetFrameIndex`: followed by `u32 generation` (`size == 4`). Discards the
  current attempt, restarts ffmpeg, clears RAM buffers, and returns a fresh `Ack`
  with the next planned path. Video index and audio sample index restart at 0.
- `kAbortFrameIndex`: zero-size. Discards the whole session; the helper kills
  ffmpeg, removes `/dev/shm` artifacts, and exits without publishing or writing a
  status file.
- `kFinalFrameIndex`: followed by a `FinishRequest` payload (`size == 12`). This is
  the only message that may commit a recording. The helper drains, validates the
  expected counts, finalizes, muxes, publishes, writes status, and sends
  `FinalStatus`. A zero-size `FINAL` is rejected.

### FinishRequest — 12 bytes (FINAL payload)

| Field | Type | Notes |
|---|---|---|
| `frames` | `u32` | expected video frame count for this attempt |
| `audioSamples` | `u64` | expected audio sample frames for this attempt; `0` when audio is disabled |

Sent as the payload of the `kFinalFrameIndex` video control. The helper publishes
only when `frames` matches the frames it actually wrote to the encoder and
`audioSamples` matches both the audio `Final` index and its buffered sample count.

### Audio header — 20 bytes

| Field | Type | Notes |
|---|---|---|
| `size` | `u32` | payload bytes; `0` for control |
| `type` | `u32` | `AudioMessageType` |
| `generation` | `u32` | attempt generation; must match |
| `sampleIndex` | `u64` | first sample frame in this payload, per attempt |

`AudioMessageType`:

| Value | Name | Semantics |
|---:|---|---|
| `0` | `Pcm` | interleaved `f32le`, `channels` per frame |
| `1` | `Reset` | truncate buffered PCM, set generation, restart sample clock |
| `2` | `Final` | audio fully drained; `sampleIndex` is the final sample count |
| `3` | `Abort` | discard the whole session |

`sampleIndex` is a frame count (not bytes) from the start of the current attempt.
The helper writes received PCM to a `/dev/shm` file, drops stale generation or
already-written samples, records forward gaps without padding silence, and never
resamples. In v9 the audio `Final` carries the final sample count in `sampleIndex`;
`size` must be `0`.

### FinalStatus — 1304 bytes (video connection, after final)

| Field | Type | Notes |
|---|---|---|
| `magic` | `u32` | `kStatusMagic` |
| `ok` | `u8` | 1 = published |
| `reserved` | `u8[3]` | zero |
| `frames` | `u32` | encoded frame count |
| `ffmpegExit` | `i32` | ffmpeg exit code |
| `reasonLength` | `u32` | length of `reason` |
| `reason` | `char[256]` | failure reason (often includes log path) |
| `pathLength` | `u32` | length of `path` |
| `path` | `char[1024]` | actual published path, null-terminated |

The path in `FinalStatus` is authoritative: the helper may have picked a different
`_N` name while the recording was buffered in RAM.

## Connection and session flow (v9)

1. Helper validates argv, creates the output directory, plans the first output path,
   binds the video listener on `127.0.0.1:ipc-port`, and waits up to 20 s for a
   client.
2. Mod connects the video socket, sends `Handshake` + path, and reads `Ack`.
3. Helper creates the `/dev/shm` video/PCM buffers and sends the accepted `Ack`.
4. Helper opens the PCM listener only after the video handshake. It waits up to 20 s
   for the audio client while also watching the video socket for an early abort
   (any early video payload is treated as canceled).
5. Mod connects the PCM socket, sends `AudioHandshake`, and reads `Ack`.
6. Helper starts ffmpeg (rawvideo RGBA on stdin → VAAPI AV1 in `/dev/shm`).
7. Mod streams video frames and sample-indexed PCM continuously. The mod gates the
   PCM worker until the first real video frame and clears the ring at the producer's
   current head, so audio sample 0 matches video frame 0. Audio is the clock; video
   may duplicate frames but PCM is never padded, dropped, or resampled after the
   gate opens.
8. On death/respawn the mod sends `kResetFrameIndex` + generation on video and a
   `Reset` on audio. The helper pauses audio, kills ffmpeg, clears the RAM files,
   resets the PCM buffer, restarts ffmpeg, and acks a new planned path.
9. On stop the mod sends `FinishRequest` under `kFinalFrameIndex` on video and
   `Final` with the final sample index on audio. The helper closes ffmpeg stdin,
   waits for it with a bounded timeout, joins the audio reader, validates both
   counts, probes one decoded frame, normalizes the AV1 crop (`clap`), muxes FLAC
   by sample timing (no `-shortest`), copies the MP4 to storage, writes status, and
   sends `FinalStatus`. A missing `FINAL`, EOF, timeout, signal, or count mismatch
   is an abort: nothing is published.
10. On abort the mod sends `kAbortFrameIndex` (and `Abort` on audio). The helper
    kills ffmpeg, removes artifacts, and exits without publishing.

Early failures before any client connects write `<planned>.status.json`. Encoder or
publish failures after the ack write diagnostic `.status.json`/`.ffmpeg.log` files.
Explicit aborts, EOF/watchdog cancellations, signals, and count mismatches write no
artifacts at all; the helper log is the only diagnostic.

## Validation rules

The helper rejects a handshake unless: magic/version/token match; dimensions are
non-zero and even; fps is non-zero; codec is AV1; quality is 1–51; async depth is
1–64; B-depth is 1–4; GOP is 1–10000; tile columns/rows are both zero or both
non-zero and ≤ 4; tile groups are 1–16; and audio is either fully disabled or has a
rate in 8000–192000 with 1–8 channels. The audio handshake must also match the video
handshake's token, rate, and channel count.

## Versioning and commit rule (v9)

Bump `kVersion` for any layout or semantic change; both sides must reject a mismatch.

v9 makes the commit rule explicit:

- `kVersion = 9`.
- `FINAL` carries the expected video frame count and audio sample count; the helper
  validates them against the frames it wrote and the PCM it buffered.
- Audio `Final` carries the final sample index.
- Publish only on explicit `FINAL` with matching counts and a successful encoder
  exit. EOF, partial reads, watchdog expiry, signals, and count mismatch are aborts.
- A count/version mismatch is an error, never a silent publish. It leaves no MP4,
  status, or log artifact.
- Post-connection reads use `SO_RCVTIMEO` and a quiet-period watchdog; process
  waits (`ffmpeg`, `ffprobe`, mux) are bounded and escalate to `SIGKILL`.

See `ROADMAP.md` Phase 1 for the implementation plan.
