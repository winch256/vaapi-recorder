# VAAPI Recorder — Design Notes

Concise record of the current design. For implementation details, see `ARCHITECTURE.md`; for verification, see `TESTING.md`; for the ordered execution plan, see `ROADMAP.md`.

## Status

**v0.9.1 / protocol v8** is implemented and buildable. Audio-first capture, RAM buffering, discard/abort controls, AV1 VAAPI encoding, and auto-stop modes are in place. In-game verification remains manual after restarting GD.

## Goal

Record Geometry Dash 2.2091 inside a Bottles/Wine prefix with a standalone Geode mod. The mod captures frames/audio and launches a native Linux helper through Wine `start /unix`; the helper encodes AV1 with VAAPI and muxes optional lossless FLAC.

## Key decisions

| Area | Decision | Why |
|---|---|---|
| Helper boundary | Native ELF in the same Bottles sandbox, launched by `start /unix` | Mod is a Windows DLL; helper needs native libva/ffmpeg and `/dev/dri` |
| Codec | AV1 VAAPI only, CQP | Keeps settings small; this stack has usable `av1_vaapi` CQP |
| Resolution | Always game framebuffer, even-dimension rounded | Faithful capture; manual resize caused crop/UI complexity |
| Audio | Pass-through FMOD master DSP, dedicated PCM socket, sample-index clock | Audio cannot be dropped/padded/resampled; video may duplicate |
| Files | Buffer in `/dev/shm`, never overwrite, no artifacts on abort | Avoid partial outputs and storage churn |
| Auto-stop | Default `Delay + music end`; fallback `Fixed delay` | Captures post-complete tail while keeping a manual escape hatch |

## Protocol v8 summary

Two loopback sockets: video on `ipc-port`, PCM on `ipc-port+1`.

- **Video handshake (72B)** + requested path: token, WxH, fps, codec=2 (AV1), CQP/async/b-depth/GOP/tiles, audio format. Ack returns accepted + planned output path.
- **Audio handshake (24B)**: token, sample rate, channels. Separate ack.
- **Video messages (12B header)**: RGBA frames; control indices for reset(generation), abort, final.
- **Audio messages (20B header)**: contiguous `f32le` chunks with type, generation, monotonic `sampleIndex`.
- **Stop:** drain video+PCM finals, mux FLAC by sample timing, copy MP4, send `FinalStatus`.
- **Abort/discard:** abort removes session artifacts; discard restarts ffmpeg and clears RAM buffers for the next attempt.

`scripts/helper-selftest.py` is the protocol regression harness.

## Current risks / follow-ups

- **AMD 1080p AV1 padding:** coded `1920x1082`, displayed `1920x1080` via `clap`; Nautilus may still show coded size.
- **Music-end signal:** uses background music channel `isPlaying()`. It captures the tail while the song plays, but does not wait for the completion fanfare if music already ended.
- **Force TPS cost:** real-time-correct, but `glReadPixels`/extra simulation can still hurt performance.
- **Old Wine helper-start crash:** one pre-probe session ended after `Launching helper` with no diagnostic lines; not reproduced since probe removal. Investigate only if it recurs.
- **A/V drift from missing render frames:** understood and intentionally deferred; do not implement duplicate-frame audio-clock compensation unless requested.
