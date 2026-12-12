# VAAPI Recorder

Records Geometry Dash running inside Bottles/Wine by launching a small native Linux helper process through Wine. Frames are captured from the game with an offscreen OpenGL framebuffer and streamed over loopback TCP to the helper, which uses Mesa VAAPI on AMD RDNA3 hardware to encode **AV1** video. The final FMOD mix can also be captured as lossless stereo FLAC through a pass-through DSP.

This is a standalone mod. It does not depend on EclipseMenu or `eclipse.ffmpeg-api`; the EclipseMenu internal recorder is only used as a reference for frame capture and timing.

Use the small **REC** button at the top-left of a level's info screen to launch the level and start recording. In a level, **Ctrl+Shift+R** resets to the start and begins recording; pressing it again stops and finalizes the video. When you die and respawn, footage and audio from the failed attempt are discarded and recording continues with the new attempt. A buffered frame queue keeps capture from stalling gameplay; if it fills, duplicate frames preserve video timing. Video and audio are buffered in RAM and copied to the output folder only when the MP4 is finalized, so failed or discarded attempts never leave partial files. A notice shows the final saved filename, including any `_2` suffix. Helper or ffmpeg failures are reported as error notifications.

## Settings highlights

* **Output resolution**: always matches the game's real framebuffer size; there is no manual override.
* **Record Game Audio** (on by default): captures the final FMOD mix as stereo float PCM and muxes it into lossless 32-bit FLAC.
* **Automatic Stop**: **Wait for Music End** (on by default) waits for the end-screen delay and for the background music channel to stop; turn it off to stop as soon as the delay expires.
* **Advanced**: frame queue depth, async PBO readback, and opt-in timing logs.
* **CQP Quality (-global_quality)**: constant quality from 1-51; lower means higher quality.
* **Async Depth (-async_depth)**: encoder parallelism from 1-64.
* **B-frame Depth (-b_depth)**: compression/speed tradeoff from 1-4.
* **Keyframe Interval (seconds)**: converted to ffmpeg `-g` using Output FPS.
* **Tile Layout (-tiles)**: optional `2x1`, `2x2`, or `4x2`; `Auto` omits the option. Tile groups stay internal at 1.
* **Hide Game Preview While Capturing**: optional; off by default.

## Requirements

* Geometry Dash 2.2091 (Windows) under Wine in a Bottles prefix.
* A Linux VAAPI-capable AMD GPU with `/dev/dri/renderD128` accessible to Bottles.
* `ffmpeg` inside the Bottles sandbox with `av1_vaapi`.

## Current limitations

* Audio is captured from the final FMOD master mix, so it includes the game's music and sound effects but not external voice chat or system audio.
* FLAC is stored inside the MP4 container; ffmpeg and VLC handle it, but some older players may not recognize FLAC-in-MP4.
* Windows/Wine builds only.
* Output resolution always follows the game window.
* Repeated recordings of the same level are saved with `_2`, `_3`, … suffixes.
* Forcing high TPS runs extra 240 Hz simulation substeps. Game speed stays real-time, but the extra work plus synchronous `glReadPixels` can reduce performance; disable **Force High TPS While Recording** if needed.
