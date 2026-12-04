#!/usr/bin/env python3
"""Protocol v9 self-test: synthetic RGBA video and float PCM on separate sockets."""

import argparse
import array
import math
import os
import socket
import struct
import sys
import time

MAGIC = 0x57415231
VERSION = 9
CODEC_AV1 = 2
FINAL_FRAME_INDEX = 0xFFFFFFFF
RESET_FRAME_INDEX = 0xFFFFFFFE
ABORT_FRAME_INDEX = 0xFFFFFFFD
STATUS_MAGIC = 0x57415354
VIDEO = 0
PCM = 0
AUDIO_RESET = 1
AUDIO_FINAL = 2
AUDIO_ABORT = 3
# magic, version, token, width, height, fps, codec, quality, async depth,
# b depth, gop, tile columns, tile rows, tile groups, flags, audio rate,
# audio channels
HANDSHAKE_FMT = "<IIQ" + "I" * 14
AUDIO_HANDSHAKE_FMT = "<IIQII"  # magic, version, token, rate, channels
FRAME_FMT = "<III"
FINISH_REQUEST_FMT = "<IQ"  # frames, audio samples
AUDIO_HEADER_FMT = "<IIIQ"  # size, type, generation, sample index
ACK_FMT = "<B3sI1024s"
FINAL_FMT = "<IB3sIiI256sI1024s"


def connect_with_retry(port: int, timeout: float = 20.0) -> socket.socket:
    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=20)
        except OSError as exc:
            last_error = exc
            time.sleep(0.1)
    raise SystemExit(f"could not connect to helper on port {port}: {last_error}")


def recv_exact(sock: socket.socket, length: int) -> bytes:
    data = bytearray()
    while len(data) < length:
        chunk = sock.recv(length - len(data))
        if not chunk:
            raise SystemExit(f"helper closed after {len(data)} of {length} bytes")
        data.extend(chunk)
    return bytes(data)


def parse_tiles(value: str) -> tuple[int, int]:
    if "x" not in value:
        raise argparse.ArgumentTypeError("tiles must be Auto/0x0 or CxR, e.g. 2x2")
    columns, rows = value.split("x", 1)
    if not columns.isdigit() or not rows.isdigit():
        raise argparse.ArgumentTypeError("tiles must be Auto/0x0 or CxR, e.g. 2x2")
    return int(columns), int(rows)


def send_video(sock: socket.socket, index: int, payload: bytes) -> None:
    sock.sendall(struct.pack(FRAME_FMT, len(payload), index, VIDEO) + payload)


def send_audio(sock: socket.socket, kind: int, generation: int,
               sample_index: int, payload: bytes = b"") -> None:
    sock.sendall(
        struct.pack(AUDIO_HEADER_FMT, len(payload), kind, generation, sample_index) + payload
    )


def send_finish(sock: socket.socket, frames: int, audio_samples: int) -> None:
    payload = struct.pack(FINISH_REQUEST_FMT, frames, audio_samples)
    sock.sendall(struct.pack(FRAME_FMT, len(payload), FINAL_FRAME_INDEX, VIDEO) + payload)


def sine_pcm(rate: int, channels: int, start_sample: int, frames: int) -> bytes:
    samples = array.array("f")
    for i in range(frames):
        value = 0.2 * math.sin(2.0 * math.pi * 440.0 * (start_sample + i) / rate)
        for _ in range(channels):
            samples.append(value)
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


def read_ack(sock: socket.socket, what: str) -> str:
    accepted, _, path_length, path = struct.unpack(
        ACK_FMT, recv_exact(sock, struct.calcsize(ACK_FMT))
    )
    if accepted != 1:
        raise SystemExit(f"helper rejected the {what} handshake")
    return path[:path_length].decode("utf-8", "replace")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=27183)
    parser.add_argument("--audio-port", type=int, default=None,
                        help="defaults to --port + 1")
    parser.add_argument("--token", type=int, default=123456789)
    parser.add_argument("--width", type=int, default=640)
    parser.add_argument("--height", type=int, default=360)
    parser.add_argument("--fps", type=int, default=60)
    parser.add_argument("--codec", type=int, default=CODEC_AV1)
    parser.add_argument("--global-quality", type=int, default=20)
    parser.add_argument("--async-depth", type=int, default=4)
    parser.add_argument("--b-depth", type=int, default=1)
    parser.add_argument("--gop", type=int, default=120)
    parser.add_argument("--tiles", type=parse_tiles, default=(0, 0))
    parser.add_argument("--tile-groups", type=int, default=1)
    parser.add_argument("--frames", type=int, default=120)
    parser.add_argument("--audio-rate", type=int, default=48000)
    parser.add_argument("--audio-channels", type=int, default=2)
    parser.add_argument(
        "--no-audio", action="store_true",
        help="send video only (audio rate/channels become 0 in the handshake)",
    )
    parser.add_argument(
        "--audio-lead", action="store_true",
        help="send the entire PCM stream before any video, simulating a video stall",
    )
    parser.add_argument(
        "--reset-after", type=int, action="append", default=[],
        help="after this many frames in an attempt, discard both streams (repeatable)",
    )
    parser.add_argument(
        "--abort", action="store_true",
        help="abort the session instead of finalizing; no video should be written",
    )
    parser.add_argument(
        "--drop-without-final", action="store_true",
        help="close sockets without sending FINAL/abort; helper must not publish",
    )
    parser.add_argument(
        "--kill-after", type=int, default=None,
        help="close sockets after this many frames without FINAL/abort",
    )
    parser.add_argument(
        "--hung-client", type=float, default=None,
        help="after first frame, stop sending and keep sockets open for N seconds",
    )
    parser.add_argument(
        "--final-count-mismatch", choices=["frames", "audio"], default=None,
        help="send an explicit FINAL with a deliberately wrong count",
    )
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

    audio_port = args.audio_port if args.audio_port is not None else args.port + 1
    if args.audio_lead and args.reset_after:
        raise SystemExit("--audio-lead cannot be combined with --reset-after")
    bad_modes = sum(bool(x) for x in [args.abort, args.drop_without_final, args.kill_after is not None, args.hung_client is not None, args.final_count_mismatch is not None])
    if bad_modes > 1:
        raise SystemExit("failure-injection modes are mutually exclusive")

    audio_enabled = not args.no_audio
    audio_rate = args.audio_rate if audio_enabled else 0
    audio_channels = args.audio_channels if audio_enabled else 0
    if audio_enabled and (audio_rate < 8000 or audio_rate > 192000):
        raise SystemExit("audio rate must be between 8000 and 192000")
    if audio_enabled and not 1 <= audio_channels <= 8:
        raise SystemExit("audio channels must be between 1 and 8")

    tile_columns, tile_rows = args.tiles
    handshake = struct.pack(
        HANDSHAKE_FMT,
        MAGIC,
        VERSION,
        args.token,
        args.width,
        args.height,
        args.fps,
        args.codec,
        args.global_quality,
        args.async_depth,
        args.b_depth,
        args.gop,
        tile_columns,
        tile_rows,
        args.tile_groups,
        0,  # flags
        audio_rate,
        audio_channels,
    )
    assert len(handshake) == 72, len(handshake)
    assert struct.calcsize(FRAME_FMT) == 12
    assert struct.calcsize(AUDIO_HEADER_FMT) == 20
    path = args.output.encode("utf-8")

    sock = connect_with_retry(args.port)
    sock.sendall(handshake)
    sock.sendall(struct.pack("<I", len(path)) + path)
    actual_path = read_ack(sock, "video")

    audio_sock = None
    if audio_enabled:
        audio_sock = connect_with_retry(audio_port)
        audio_handshake = struct.pack(
            AUDIO_HANDSHAKE_FMT, MAGIC, VERSION, args.token, audio_rate, audio_channels
        )
        assert len(audio_handshake) == 24, len(audio_handshake)
        audio_sock.sendall(audio_handshake)
        read_ack(audio_sock, "audio")
    print(
        f"audio: {audio_rate} Hz / {audio_channels} ch on port {audio_port}"
        if audio_enabled else "audio: disabled"
    )

    row = bytearray(args.width * 4)
    frame = bytearray(args.width * args.height * 4)
    send_failed = False
    index = 0
    generation = 0
    audio_samples = 0
    total_samples = args.frames * audio_rate // args.fps if audio_enabled else 0

    def emit_audio(count: int) -> None:
        nonlocal audio_samples
        if not audio_enabled or count <= 0:
            return
        pcm = sine_pcm(audio_rate, audio_channels, audio_samples, count)
        send_audio(audio_sock, PCM, generation, audio_samples, pcm)
        audio_samples += count

    if args.audio_lead:
        # Push the whole soundtrack first. The helper must accept it without
        # requiring audio.index to match any video frame.
        remaining = total_samples
        while remaining > 0:
            chunk = min(remaining, 4096)
            emit_audio(chunk)
            remaining -= chunk
        print(f"audio leading video by {total_samples} samples")

    for n in range(args.frames):
        marker = (index * 4) % args.width
        for x in range(args.width):
            value = 255 if abs(x - marker) < 8 else 40
            row[x * 4 : x * 4 + 4] = bytes((value, value // 2, 0, 255))
        for y in range(args.height):
            start = y * args.width * 4
            frame[start : start + len(row)] = row

        try:
            if audio_enabled and not args.audio_lead:
                target = (index + 1) * audio_rate // args.fps
                emit_audio(target - audio_samples)
            send_video(sock, index, bytes(frame))
        except OSError as exc:
            print(f"frame send failed after {n + 1} frames: {exc}")
            send_failed = True
            break

        index += 1

        if args.kill_after is not None and index >= args.kill_after:
            print(f"kill-after reached {args.kill_after}; closing without FINAL")
            sock.close()
            if audio_sock is not None:
                audio_sock.close()
            return

        if n + 1 in args.reset_after:
            try:
                generation += 1
                send_video(sock, RESET_FRAME_INDEX, struct.pack("<I", generation))
                if audio_enabled:
                    send_audio(audio_sock, AUDIO_RESET, generation, 0)
                actual_path = read_ack(sock, "discard")
                print(
                    f"discarded {n + 1} frames; continuing generation {generation} at {actual_path}"
                )
                index = 0
                audio_samples = 0
            except OSError as exc:
                print(f"discard request failed: {exc}")
                send_failed = True
                break

    if args.drop_without_final:
        print(f"drop-without-final requested after {index} frames; no publish expected")
        sock.close()
        if audio_sock is not None:
            audio_sock.close()
        return

    if args.kill_after is not None and index >= args.kill_after:
        print(f"kill-after reached {args.kill_after}; closing without FINAL")
        sock.close()
        if audio_sock is not None:
            audio_sock.close()
        return

    if args.hung_client is not None:
        print(f"hung-client: sleeping {args.hung_client}s without FINAL")
        time.sleep(args.hung_client)
        sock.close()
        if audio_sock is not None:
            audio_sock.close()
        return

    if args.abort:
        try:
            if not send_failed:
                send_video(sock, ABORT_FRAME_INDEX, b"")
            if audio_enabled and audio_sock is not None:
                send_audio(audio_sock, AUDIO_ABORT, generation, 0)
        except OSError:
            pass
        print(f"abort requested; no video should be written to {actual_path}")
        sock.close()
        if audio_sock is not None:
            audio_sock.close()
        return

    if args.final_count_mismatch == "frames":
        final_frames = index + 1
        final_audio = audio_samples
    elif args.final_count_mismatch == "audio":
        final_frames = index
        final_audio = audio_samples + (audio_channels if audio_enabled else 1)
    else:
        final_frames = index
        final_audio = audio_samples

    try:
        if not send_failed:
            send_finish(sock, final_frames, final_audio)
        if audio_enabled and audio_sock is not None:
            send_audio(audio_sock, AUDIO_FINAL, generation, final_audio)
    except OSError as exc:
        print(f"final marker send failed: {exc}")

    final_bytes = recv_exact(sock, struct.calcsize(FINAL_FMT))
    magic, ok, _, frames, ffmpeg_exit, reason_length, reason, path_length, final_path_bytes = (
        struct.unpack(FINAL_FMT, final_bytes)
    )
    if magic != STATUS_MAGIC:
        raise SystemExit(f"invalid final status magic: {magic:#x}")
    sock.close()
    if audio_sock is not None:
        audio_sock.close()

    final_path = final_path_bytes[:path_length].decode("utf-8", "replace") if path_length else ""
    print(f"acknowledged output: {actual_path}")
    print(f"final output: {final_path}")
    print(f"ok: {bool(ok)} frames: {frames} ffmpeg_exit: {ffmpeg_exit}")
    if reason_length:
        print(f"reason: {reason[:reason_length].decode('utf-8', 'replace')}")
    if not ok:
        raise SystemExit(1)
    if final_path != actual_path:
        print(f"warning: final path differs from ack ({actual_path})")
    if not os.path.isfile(final_path):
        raise SystemExit(f"final video was not written: {final_path}")


if __name__ == "__main__":
    main()
