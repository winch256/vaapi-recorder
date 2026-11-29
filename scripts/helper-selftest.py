#!/usr/bin/env python3
"""Protocol v7 self-test: stream synthetic RGBA frames and float PCM to the helper."""

import argparse
import array
import math
import os
import socket
import struct
import sys
import time

MAGIC = 0x57415231
VERSION = 7
CODEC_AV1 = 2
FINAL_FRAME_INDEX = 0xFFFFFFFF
RESET_FRAME_INDEX = 0xFFFFFFFE
ABORT_FRAME_INDEX = 0xFFFFFFFD
STATUS_MAGIC = 0x57415354
VIDEO = 0
AUDIO = 1
# magic, version, token, width, height, fps, codec, quality, async depth,
# b depth, gop, tile columns, tile rows, tile groups, flags, audio rate,
# audio channels
HANDSHAKE_FMT = "<IIQ" + "I" * 14
FRAME_FMT = "<III"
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


def send_message(sock: socket.socket, kind: int, index: int, payload: bytes) -> None:
    sock.sendall(struct.pack(FRAME_FMT, len(payload), index, kind) + payload)


def sine_pcm(rate: int, channels: int, start_sample: int, frames: int) -> bytes:
    samples = array.array("f")
    for i in range(frames):
        value = 0.2 * math.sin(2.0 * math.pi * 440.0 * (start_sample + i) / rate)
        for _ in range(channels):
            samples.append(value)
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes()


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=27183)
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
        "--reset-after", type=int, action="append", default=[],
        help="after this many frames in an attempt, discard it and keep streaming (repeatable)",
    )
    parser.add_argument(
        "--abort", action="store_true",
        help="abort the session instead of finalizing; no video should be written",
    )
    parser.add_argument("--output", required=True)
    args = parser.parse_args()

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
    path = args.output.encode("utf-8")

    sock = connect_with_retry(args.port)
    sock.sendall(handshake)
    sock.sendall(struct.pack("<I", len(path)) + path)

    ack_bytes = recv_exact(sock, struct.calcsize(ACK_FMT))
    accepted, _, path_length, ack_path = struct.unpack(ACK_FMT, ack_bytes)
    if accepted != 1:
        raise SystemExit("helper rejected the handshake")
    actual_path = ack_path[:path_length].decode("utf-8", "replace")
    print(f"audio: {audio_rate} Hz / {audio_channels} ch" if audio_enabled else "audio: disabled")

    row = bytearray(args.width * 4)
    frame = bytearray(args.width * args.height * 4)
    send_failed = False
    index = 0
    audio_samples = 0

    for n in range(args.frames):
        # A bright marker moves horizontally so orientation/motion is easy to check.
        marker = (index * 4) % args.width
        for x in range(args.width):
            value = 255 if abs(x - marker) < 8 else 40
            row[x * 4 : x * 4 + 4] = bytes((value, value // 2, 0, 255))
        for y in range(args.height):
            start = y * args.width * 4
            frame[start : start + len(row)] = row

        try:
            if audio_enabled:
                target = (index + 1) * audio_rate // args.fps
                wanted = target - audio_samples
                if wanted > 0:
                    pcm = sine_pcm(audio_rate, audio_channels, audio_samples, wanted)
                    send_message(sock, AUDIO, index, pcm)
                    audio_samples = target
            send_message(sock, VIDEO, index, bytes(frame))
        except OSError as exc:
            print(f"frame send failed after {n + 1} frames: {exc}")
            send_failed = True
            break

        if n + 1 in args.reset_after:
            try:
                send_message(sock, VIDEO, RESET_FRAME_INDEX, b"")
                reset_ack = recv_exact(sock, struct.calcsize(ACK_FMT))
                reset_accepted, _, reset_length, reset_path = struct.unpack(ACK_FMT, reset_ack)
                if reset_accepted != 1:
                    raise SystemExit("helper rejected the discard request")
                actual_path = reset_path[:reset_length].decode("utf-8", "replace")
                print(f"discarded {n + 1} frames; continuing at {actual_path}")
                index = 0
                audio_samples = 0
            except OSError as exc:
                print(f"discard request failed: {exc}")
                send_failed = True
                break
        else:
            index += 1

    if args.abort:
        if not send_failed:
            send_message(sock, VIDEO, ABORT_FRAME_INDEX, b"")
        print(f"abort requested; no video should be written to {actual_path}")
        sock.close()
        return

    # Explicit stop marker; if ffmpeg already died the helper still replies
    # with a failed FinalStatus, so try to read it in either case.
    if not send_failed:
        try:
            send_message(sock, VIDEO, FINAL_FRAME_INDEX, b"")
        except OSError as exc:
            print(f"stop marker send failed: {exc}")

    final_bytes = recv_exact(sock, struct.calcsize(FINAL_FMT))
    magic, ok, _, frames, ffmpeg_exit, reason_length, reason, path_length, final_path_bytes = (
        struct.unpack(FINAL_FMT, final_bytes)
    )
    if magic != STATUS_MAGIC:
        raise SystemExit(f"invalid final status magic: {magic:#x}")
    sock.close()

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
