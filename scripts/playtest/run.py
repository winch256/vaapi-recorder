#!/usr/bin/env python3
"""Host-side orchestrator and verifier for the in-game VAAPI recorder playtest.

The Python process only starts/kills Geometry Dash and inspects artifacts. All
timing and input decisions happen inside the game harness, which is compiled
behind VAAPI_PLAYTEST and only runs when a job file exists.

Run through scripts/playtest/run.sh so the shared bottle configuration is
available in the environment.
"""

from __future__ import annotations

import argparse
import copy
import hashlib
import json
import os
import re
import signal
import socket
import subprocess
import sys
import time
import zipfile
from datetime import datetime, timezone
from pathlib import Path


# ---------------------------------------------------------------------------
# Environment / paths


def env_path(name: str, default: str | None = None) -> Path:
    value = os.environ.get(name) or default
    if not value:
        raise SystemExit(f"missing environment variable {name}; run via scripts/playtest/run.sh")
    return Path(value)


ROOT = env_path("RECORDER_ROOT")
BOTTLE_APP_ID = os.environ.get("BOTTLE_APP_ID", "com.usebottles.bottles")
BOTTLE_NAME = os.environ.get("BOTTLE_NAME", "Geometry Dash")
BOTTLE_PREFIX = env_path("BOTTLE_PREFIX")
GD_DIR = env_path("GD_DIR", str(BOTTLE_PREFIX / "drive_c" / "Geometry Dash"))
MODS_DIR = env_path("MODS_DIR", str(GD_DIR / "geode" / "mods"))
HELPER_BIN = env_path("HELPER_BIN")
OUTPUT_DIR = env_path("OUTPUT_DIR")
MOD_BUILD = env_path("MOD_GEODE")

JOB_DIR = BOTTLE_PREFIX / "drive_c" / "vaapi-recorder-playtest"
JOB_PATH = JOB_DIR / "job.json"
JOB_USED_PATH = JOB_DIR / "job.json.used"
REPORT_PATH = JOB_DIR / "report.json"
GEODE_LOGS = GD_DIR / "geode" / "logs"
INSTALLED_MOD = MODS_DIR / "wing.vaapi-recorder.geode"
HELPER_NAME = "vaapi-recorder-helper"
GD_EXE = "C:/Geometry Dash/GeometryDash.exe"
CASES_DIR = ROOT / "scripts" / "playtest" / "cases"

LOG_MARKERS = (
    "PLAYTEST ready",
    "PLAYTEST level_loaded",
    "PLAYTEST recording_started",
    "PLAYTEST result",
)


# ---------------------------------------------------------------------------
# Small helpers


def stamp() -> str:
    return datetime.now(timezone.utc).strftime("%Y%m%d-%H%M%S")


def iso_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def log(message: str) -> None:
    print(f"[playtest] {message}", flush=True)


def sha256(path: Path) -> str | None:
    try:
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            for chunk in iter(lambda: handle.read(1024 * 1024), b""):
                digest.update(chunk)
        return digest.hexdigest()
    except OSError:
        return None


def read_json(path: Path):
    try:
        return json.loads(path.read_text())
    except (OSError, json.JSONDecodeError):
        return None


def run_capture(cmd: list[str], timeout: float | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
        errors="replace",
    )


# ---------------------------------------------------------------------------
# Process inspection (Linux /proc, no shell globbing surprises)


def proc_cmdline(pid: int) -> str:
    try:
        raw = Path(f"/proc/{pid}/cmdline").read_bytes()
    except OSError:
        return ""
    return raw.replace(b"\0", b" ").decode("utf-8", "replace").strip()


def all_pids() -> list[int]:
    result = []
    try:
        for entry in Path("/proc").iterdir():
            if entry.name.isdigit():
                result.append(int(entry.name))
    except OSError:
        pass
    return result


def find_pids(needle: str, exclude: set[int] | None = None) -> set[int]:
    exclude = exclude or set()
    found = set()
    for pid in all_pids():
        if pid in exclude:
            continue
        if needle in proc_cmdline(pid):
            found.add(pid)
    return found


def gd_pids() -> set[int]:
    return find_pids("GeometryDash.exe")


# Bottles launches the game through `flatpak`/`bwrap` and `start.exe`, and those
# wrappers also carry the exe path in their command line. Killing a wrapper
# tears down the whole sandbox (including the helper), so crash tests target the
# actual game process instead.
_GD_WRAPPER_MARKERS = (
    "bwrap",
    "flatpak",
    "/app/bin/bottles",
    "bottles-cli",
    "start.exe",
)


def game_pids() -> set[int]:
    found = set()
    for pid in gd_pids():
        cmdline = proc_cmdline(pid).lower()
        if any(marker in cmdline for marker in _GD_WRAPPER_MARKERS):
            continue
        found.add(pid)
    return found


def helper_pids() -> set[int]:
    return find_pids(HELPER_NAME) | find_pids(str(HELPER_BIN))


def shm_entries() -> set[str]:
    try:
        return {str(p) for p in Path("/dev/shm").glob("vaapi-recorder-*")}
    except OSError:
        return set()


def terminate_pids(pids: set[int], sig: int) -> None:
    for pid in pids:
        try:
            os.kill(pid, sig)
        except (ProcessLookupError, PermissionError):
            pass


def wait_for_exit(pids: set[int], timeout: float) -> set[int]:
    deadline = time.monotonic() + timeout
    remaining = set(pids)
    while remaining and time.monotonic() < deadline:
        remaining = {pid for pid in remaining if Path(f"/proc/{pid}").exists()}
        if remaining:
            time.sleep(0.1)
    return remaining


# ---------------------------------------------------------------------------
# Build / install gating


def artifact_has_playtest_marker(path: Path) -> bool:
    """A .geode is a zip; check the DLL for the harness marker string."""
    if not path.is_file():
        return False
    try:
        with zipfile.ZipFile(path) as archive:
            for name in archive.namelist():
                if name.lower().endswith(".dll"):
                    if b"PLAYTEST ready" in archive.read(name):
                        return True
        return False
    except (zipfile.BadZipFile, OSError):
        try:
            return b"PLAYTEST ready" in path.read_bytes()
        except OSError:
            return False


def run_script(relative: str, extra_env: dict[str, str] | None = None) -> None:
    script = ROOT / relative
    if not script.is_file():
        raise SystemExit(f"missing script: {script}")
    child_env = os.environ.copy()
    if extra_env:
        child_env.update(extra_env)
    log(f"running {relative}")
    result = subprocess.run(["bash", str(script)], env=child_env)
    if result.returncode != 0:
        raise SystemExit(f"{relative} failed with exit code {result.returncode}")


def preflight(args) -> None:
    log(f"bottle: {BOTTLE_NAME} ({BOTTLE_PREFIX})")
    if BOTTLE_PREFIX.name == "Geometry-Dash":
        log("warning: this is the normal bottle; set PLAYTEST_BOTTLE_PATH or "
            "BOTTLE_PATH to use the dedicated test bottle")
    if args.build:
        # The mod package bundles the helper, so build the helper first.
        run_script("container/build-helper.sh")
        env = {"VAAPI_PLAYTEST": "1"}
        async_ipc = os.environ.get("VAAPI_ASYNC_IPC")
        if async_ipc == "1":
            env["VAAPI_ASYNC_IPC"] = "1"
            log("build mode: VAAPI_ASYNC_IPC=ON")
        else:
            log("build mode: VAAPI_ASYNC_IPC=OFF")
        run_script("container/build-mod.sh", env)
    if args.install:
        run_script("scripts/install.sh")

    if not MOD_BUILD.is_file():
        raise SystemExit(f"build artifact missing: {MOD_BUILD} (use --build)")
    if not artifact_has_playtest_marker(MOD_BUILD):
        raise SystemExit(
            "the built mod does not contain the playtest harness; rebuild with "
            "VAAPI_PLAYTEST=1 (or pass --build)"
        )
    if not INSTALLED_MOD.is_file():
        raise SystemExit(f"installed mod missing: {INSTALLED_MOD} (use --install)")
    if not artifact_has_playtest_marker(INSTALLED_MOD):
        raise SystemExit(
            f"installed mod is not a playtest build: {INSTALLED_MOD} (use --build --install)"
        )
    if not HELPER_BIN.is_file():
        raise SystemExit(f"helper missing in bottle: {HELPER_BIN} (use --install)")
    if sha256(MOD_BUILD) != sha256(INSTALLED_MOD):
        log("warning: installed mod differs from the current build; run --build --install")

    running = gd_pids()
    if running:
        raise SystemExit(
            "Geometry Dash is already running; close it before starting a playtest "
            f"(pids: {', '.join(map(str, sorted(running)))})"
        )


# ---------------------------------------------------------------------------
# Case loading / job writing


def list_cases() -> list[str]:
    return sorted(path.stem for path in CASES_DIR.glob("*.json"))


def load_case(name: str) -> dict:
    path = CASES_DIR / f"{name}.json"
    try:
        return json.loads(path.read_text())
    except OSError as exc:
        raise SystemExit(f"cannot read case {name}: {exc}")
    except json.JSONDecodeError as exc:
        raise SystemExit(f"invalid JSON in case {name}: {exc}")


def prepare_job(case: dict, case_name: str, result_dir: Path) -> dict:
    job = copy.deepcopy(case)
    for key in [key for key in job if key.startswith("_")]:
        job.pop(key, None)
    job.setdefault("id", case_name)
    job["id"] = f"{job['id']}-{stamp()}"

    record = job.setdefault("record", {})
    # Isolate this run's output inside the result directory. The helper is a
    # native Linux binary, so a Unix path is what it expects.
    record["output"] = str(result_dir / f"{case_name}.mp4")

    # backstop for the in-game watchdog; the host also enforces a timeout.
    job.setdefault("timeoutSeconds", 120)
    return job


def write_job(job: dict) -> None:
    JOB_DIR.mkdir(parents=True, exist_ok=True)
    for stale in (REPORT_PATH, JOB_USED_PATH):
        try:
            stale.unlink()
        except FileNotFoundError:
            pass
    tmp = JOB_PATH.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(job, indent=2) + "\n")
    tmp.replace(JOB_PATH)


# ---------------------------------------------------------------------------
# Launch / wait / cleanup


def launch_gd() -> subprocess.Popen:
    cmd = [
        "flatpak",
        "run",
        BOTTLE_APP_ID,
        "-b",
        BOTTLE_NAME,
        "-e",
        GD_EXE,
    ]
    log("launching Geometry Dash: " + " ".join(cmd))
    return subprocess.Popen(
        cmd,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
    )


def wait_for_report(process: subprocess.Popen, timeout: float) -> tuple[dict | None, bool]:
    """Poll report.json until it parses or the timeout expires.

    `flatpak run` can detach and exit while Geometry Dash keeps running, so the
    launcher exiting is not evidence that the game is gone. Only report an
    early exit once no Geometry Dash process is visible for a grace period.
    """
    deadline = time.monotonic() + timeout
    no_gd_since: float | None = None
    while time.monotonic() < deadline:
        report = read_json(REPORT_PATH)
        if report is not None:
            return report, False

        if process.poll() is not None:
            if gd_pids():
                no_gd_since = None
            elif no_gd_since is None:
                no_gd_since = time.monotonic()
            elif time.monotonic() - no_gd_since > 15.0:
                time.sleep(0.5)
                return read_json(REPORT_PATH), True
        time.sleep(0.25)
    return read_json(REPORT_PATH), True


def wait_for_log_marker(start: float, marker: str, timeout: float) -> bool:
    """Wait for the final harness line to reach the Geode log.

    Geode buffers log output, so the report file can appear slightly before the
    matching log lines hit disk. Killing the game immediately would lose the
    evidence the verifier checks. This waits for the marker to flush, but never
    fails the run on its own; verification reports the missing marker.
    """
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        path = newest_geode_log(start)
        if path is not None:
            try:
                if marker in path.read_text(errors="replace"):
                    return True
            except OSError:
                pass
        time.sleep(0.2)
    return False


def newest_geode_log(start: float) -> Path | None:
    candidates: list[tuple[float, Path]] = []
    try:
        for path in GEODE_LOGS.glob("*.log"):
            try:
                mtime = path.stat().st_mtime
            except OSError:
                continue
            # Each launch creates a fresh log. A one-second slack absorbs
            # filesystem timestamp rounding; a looser window would let a
            # previous case's log (and its markers) masquerade as this run's.
            if mtime >= start - 1.0:
                candidates.append((mtime, path))
    except OSError:
        return None
    if not candidates:
        return None
    candidates.sort(key=lambda item: item[0])
    return candidates[-1][1]


def copy_log(result_dir: Path, start: float) -> str:
    path = newest_geode_log(start)
    if path is None:
        return ""
    try:
        text = path.read_text(errors="replace")
    except OSError:
        return ""
    (result_dir / "geode.log").write_text(text)
    return text


def cleanup(
    process: subprocess.Popen | None,
    pre_gd: set[int],
    pre_helper: set[int],
    pre_shm: set[str],
    result_dir: Path,
) -> dict:
    """Stop the game and helper, then remove only artifacts this run created."""
    info: dict = {"killed_pids": [], "leftover_helpers": [], "leftover_shm": []}

    if process is not None and process.poll() is None:
        try:
            os.killpg(os.getpgid(process.pid), signal.SIGTERM)
        except (ProcessLookupError, PermissionError):
            process.terminate()
        try:
            process.wait(timeout=8)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(process.pid), signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                process.kill()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass

    # Anything that appeared after preflight belongs to this run.
    new_gd = gd_pids() - pre_gd
    new_helper = helper_pids() - pre_helper
    terminate_pids(new_gd, signal.SIGTERM)
    terminate_pids(new_helper, signal.SIGTERM)
    info["killed_pids"] = sorted(new_gd | new_helper)

    survivors = wait_for_exit(new_helper, 10.0)
    if survivors:
        terminate_pids(survivors, signal.SIGKILL)
        wait_for_exit(survivors, 5.0)
    gd_survivors = wait_for_exit(new_gd, 5.0)
    if gd_survivors:
        terminate_pids(gd_survivors, signal.SIGKILL)
        wait_for_exit(gd_survivors, 5.0)

    info["leftover_helpers"] = sorted(helper_pids() - pre_helper)
    info["leftover_shm"] = sorted(shm_entries() - pre_shm)
    # Clean up only files this run left behind. Never touch pre-existing shm or
    # unrelated recordings.
    for entry in info["leftover_shm"]:
        try:
            Path(entry).unlink()
        except OSError:
            pass

    # A job file left behind after a failed launch would auto-run on the next
    # manual start of a playtest build. The runner already copied it into the
    # result directory for diagnosis. The report lives in result.json.
    for stale in (JOB_PATH, JOB_USED_PATH, REPORT_PATH):
        try:
            stale.unlink()
        except OSError:
            pass
    return info


# ---------------------------------------------------------------------------
# ffprobe / ffmpeg verification


def ffprobe(path: Path) -> dict | None:
    try:
        result = run_capture(
            [
                "ffprobe",
                "-v",
                "error",
                "-print_format",
                "json",
                "-show_streams",
                "-show_format",
                str(path),
            ],
            timeout=60,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    if result.returncode != 0:
        return None
    try:
        return json.loads(result.stdout)
    except json.JSONDecodeError:
        return None


def stream_of(probe: dict, codec_type: str) -> dict | None:
    for stream in probe.get("streams", []):
        if stream.get("codec_type") == codec_type:
            return stream
    return None


def decode_check(path: Path) -> tuple[bool, str]:
    try:
        result = run_capture(
            ["ffmpeg", "-v", "error", "-i", str(path), "-f", "null", "-"],
            timeout=120,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return False, str(exc)
    if result.returncode != 0:
        return False, result.stderr.strip()[:500]
    errors = result.stderr.strip()
    return (not errors), errors[:500]


def middle_frame_stats(path: Path, duration: float) -> tuple[bool, str]:
    """Decode one frame near the middle and reject an entirely black image."""
    position = max(0.0, duration / 2.0)
    try:
        result = subprocess.run(
            [
                "ffmpeg",
                "-v",
                "error",
                "-ss",
                f"{position:.3f}",
                "-i",
                str(path),
                "-frames:v",
                "1",
                "-vf",
                "scale=64:36",
                "-pix_fmt",
                "gray",
                "-f",
                "rawvideo",
                "-",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=60,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return False, str(exc)
    data = result.stdout
    if not data:
        return False, "no frame decoded"
    if max(data) < 10:
        return False, f"frame is black (max={max(data)})"
    return True, f"max luma={max(data)}, mean={sum(data) / len(data):.1f}"


def extract_rgb_frame(path: Path, second: float, width: int, height: int) -> bytes | None:
    try:
        result = subprocess.run(
            [
                "ffmpeg", "-v", "error", "-ss", f"{second:.3f}", "-i", str(path),
                "-frames:v", "1", "-vf", f"scale={width}:{height}:flags=area",
                "-pix_fmt", "rgb24", "-f", "rawvideo", "-",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=60,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    expected = width * height * 3
    return result.stdout if result.returncode == 0 and len(result.stdout) == expected else None


def compare_golden_frame(
    video: Path, golden: Path, second: float, width: int, height: int,
    max_mean_error: float,
) -> tuple[bool, str]:
    try:
        reference = golden.read_bytes()
    except OSError as exc:
        return False, f"cannot read golden frame: {exc}"
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    if not reference.startswith(header):
        return False, f"invalid PPM header or dimensions in {golden}"
    reference = reference[len(header):]
    actual = extract_rgb_frame(video, second, width, height)
    if actual is None:
        return False, "could not decode requested video frame"
    if len(reference) != len(actual):
        return False, f"reference has {len(reference)} bytes; expected {len(actual)}"
    mean_error = sum(abs(a - b) for a, b in zip(actual, reference)) / len(actual)
    return mean_error <= max_mean_error, (
        f"mean RGB absolute error={mean_error:.2f}, limit={max_mean_error:.2f}; "
        f"frame={second:.3f}s {width}x{height}"
    )


def audio_peak_db(path: Path) -> float | None:
    try:
        result = run_capture(
            ["ffmpeg", "-hide_banner", "-i", str(path), "-af", "volumedetect", "-f", "null", "-"],
            timeout=120,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None
    match = re.search(r"max_volume:\s*(-?(?:\d+(?:\.\d+)?|inf))\s*dB", result.stderr)
    if not match:
        return None
    try:
        return float(match.group(1))
    except ValueError:
        return None


def parse_status(path: Path) -> dict | None:
    return read_json(path)


# ---------------------------------------------------------------------------
# Verification


class Checks:
    def __init__(self) -> None:
        self.items: list[dict] = []

    def add(self, name: str, ok: bool, detail: str = "") -> None:
        self.items.append({"name": name, "ok": bool(ok), "detail": detail})
        log(("PASS " if ok else "FAIL ") + name + (f": {detail}" if detail else ""))

    @property
    def ok(self) -> bool:
        return all(item["ok"] for item in self.items)


def verify(
    case: dict,
    case_name: str,
    report: dict | None,
    result_dir: Path,
    log_text: str,
    cleanup_info: dict,
    job_consumed: bool,
    setup_info: dict,
) -> tuple[bool, list[dict]]:
    checks = Checks()
    verify_cfg = case.get("_verify", {})
    record = case.get("record", {})
    expected_audio = bool(record.get("audio", True))
    expected_fps = int(record.get("fps", 60))
    expected_outcome = verify_cfg.get("outcome", "completed")
    expected_outcomes = (
        list(expected_outcome) if isinstance(expected_outcome, (list, tuple))
        else [expected_outcome]
    )
    expected_ok = bool(verify_cfg.get("ok", True))
    artifact_mode = verify_cfg.get("artifacts", "present")
    report_mode = verify_cfg.get("report", "present")
    output_status = None

    if report_mode == "present":
        checks.add("report present", report is not None)
    elif report_mode == "absent":
        checks.add("report absent", report is None, str(report.get("outcome") if report else ""))
    if report is not None:
        checks.add("report ok", report.get("ok") is expected_ok,
                   json.dumps(report.get("error", ""))[:200])
        checks.add(
            "report outcome",
            report.get("outcome") in expected_outcomes,
            f"expected {expected_outcomes}, got {report.get('outcome')}",
        )
        errors = report.get("error") or ""
        if verify_cfg.get("requireRecordButton"):
            ui = report.get("ui") or {}
            seen = ui.get("recordButtonSeen") is True
            checks.add("REC button was observed", seen, json.dumps(ui)[:300])
            if seen:
                x = float(ui.get("buttonX", 0))
                y = float(ui.get("buttonY", 0))
                width = float(ui.get("buttonWidth", 0))
                height = float(ui.get("buttonHeight", 0))
                screen_width = float(ui.get("screenWidth", 0))
                screen_height = float(ui.get("screenHeight", 0))
                checks.add("REC button is inside screen",
                    width > 0 and height > 0 and x - width / 2 >= 0
                    and y - height / 2 >= 0
                    and x + width / 2 <= screen_width
                    and y + height / 2 <= screen_height,
                    f"button=({x:.1f},{y:.1f},{width:.1f},{height:.1f}) "
                    f"screen={screen_width:.1f}x{screen_height:.1f}")
                checks.add("REC button is in top-left utility area",
                    x < screen_width / 2 and y > screen_height / 2,
                    f"center=({x:.1f},{y:.1f}) screen={screen_width:.1f}x{screen_height:.1f}")
                controls = ui.get("levelInfoControls") or []
                checks.add("level-info controls were measured", bool(controls),
                           f"count={len(controls)}")
                rec_left, rec_right = x - width / 2, x + width / 2
                rec_bottom, rec_top = y - height / 2, y + height / 2
                overlaps = []
                for control in controls:
                    if (rec_left < float(control.get("right", 0))
                            and rec_right > float(control.get("left", 0))
                            and rec_bottom < float(control.get("top", 0))
                            and rec_top > float(control.get("bottom", 0))):
                        overlaps.append(control)
                checks.add("REC button does not overlap level-info controls",
                           not overlaps,
                           json.dumps(overlaps[:5])[:500] if overlaps else
                           f"checked {len(controls)} control bounds")
        for expected in verify_cfg.get("notificationTexts", []):
            notifications = report.get("notifications") or []
            matched = [n for n in notifications if expected in str(n.get("text", ""))]
            checks.add(f"notification contains {expected!r}", bool(matched),
                       json.dumps(matched[:2])[:300])
        for expected_icon in verify_cfg.get("notificationIcons", []):
            notifications = report.get("notifications") or []
            matched = [n for n in notifications if n.get("icon") == expected_icon]
            checks.add(f"notification icon {expected_icon}", bool(matched),
                       json.dumps(matched[:2])[:300])
        error_needles = verify_cfg.get("errorContains", [])
        if isinstance(error_needles, str):
            error_needles = [error_needles]
        for needle in error_needles:
            checks.add(f"report error contains {needle!r}", needle in errors, errors[:200])
        level = report.get("level") or {}
        expected_source = verify_cfg.get("levelSource", "embedded")
        checks.add(
            "level source",
            level.get("source") == expected_source,
            f"expected {expected_source}, got {level.get('source')}",
        )
        if verify_cfg.get("requireCompletedLevel"):
            checks.add(
                "level completed",
                report.get("completedLevel") is True,
                str(report.get("completedLevel")),
            )
        settings = report.get("settings") or {}
        checks.add(
            "report audio setting",
            bool(settings.get("audio")) == expected_audio,
            f"audio={settings.get('audio')}",
        )
        checks.add(
            "report fps setting",
            int(settings.get("fps", -1)) == expected_fps,
            f"fps={settings.get('fps')}",
        )
        if "forceTps" in verify_cfg:
            checks.add(
                "report forceTps setting",
                bool(settings.get("forceTps")) is bool(verify_cfg["forceTps"]),
                f"forceTps={settings.get('forceTps')}",
            )
        if "queueDepth" in verify_cfg:
            checks.add(
                "report queue depth",
                int(settings.get("queueDepth", -1)) == int(verify_cfg["queueDepth"]),
                f"expected {verify_cfg['queueDepth']}, got {settings.get('queueDepth')}",
            )
        if "discards" in verify_cfg:
            expected_discards = int(verify_cfg["discards"])
            checks.add(
                "report discards",
                int(report.get("discards", -1)) == expected_discards,
                f"expected {expected_discards}, got {report.get('discards')}",
            )
        if "minDiscards" in verify_cfg:
            minimum = int(verify_cfg["minDiscards"])
            checks.add(
                "report minimum discards",
                int(report.get("discards", -1)) >= minimum,
                f"expected >= {minimum}, got {report.get('discards')}",
            )
        if "reason" in verify_cfg:
            checks.add(
                "report reason",
                report.get("reason") == verify_cfg["reason"],
                f"expected {verify_cfg['reason']!r}, got {report.get('reason')!r}",
            )
        if "soakCycles" in verify_cfg:
            cycles = int(verify_cfg["soakCycles"])
            outputs = report.get("outputs") or []
            expected_names = [f"{case_name}.mp4"] + [
                f"{case_name}_{index}.mp4" for index in range(2, cycles + 1)
            ]
            actual_names = [Path(item).name for item in outputs]
            checks.add(
                "report soak output count",
                len(outputs) == cycles,
                f"expected {cycles}, got {len(outputs)}",
            )
            checks.add(
                "soak suffix sequence",
                actual_names == expected_names,
                f"expected {expected_names}, got {actual_names}",
            )
            missing = [item for item in outputs if not Path(item).is_file()]
            checks.add("soak outputs exist", not missing, ", ".join(missing))

    omit = set(verify_cfg.get("omitLogMarkers", []))
    required_markers = [marker for marker in LOG_MARKERS if marker not in omit]
    for marker in verify_cfg.get("logMarkers", []):
        if marker not in omit and marker not in required_markers:
            required_markers.append(marker)
    for marker in required_markers:
        checks.add(f"log marker {marker!r}", marker in log_text)
    for marker in verify_cfg.get("forbidLogMarkers", []):
        checks.add(f"log marker {marker!r} absent", marker not in log_text)
    if "logMarkerCounts" in verify_cfg:
        for marker, count in verify_cfg["logMarkerCounts"].items():
            found = log_text.count(marker)
            checks.add(
                f"log marker {marker!r} count",
                found == int(count),
                f"expected {count}, found {found}",
            )
    require_recording_start = bool(verify_cfg.get("requireRecordingStart", True))
    if require_recording_start:
        checks.add("log has recording start", "Recording started:" in log_text)
    started_line = next(
        (line for line in log_text.splitlines() if "Recording started:" in line), ""
    )
    expected_quality = int(record.get("quality", 20))
    expected_async = int(record.get("asyncDepth", 4))
    expected_bdepth = int(record.get("bDepth", 1))
    expected_gop = int(record.get("gop", 120))
    expected_tiles = str(record.get("tiles", "0x0"))
    wanted = [
        f"@{expected_fps}",
        f"AV1 CQP {expected_quality}",
        f"async_depth {expected_async}",
        f"b_depth {expected_bdepth}",
        f"gop {expected_gop}",
        f"tiles {expected_tiles}",
    ]
    if "queueDepth" in verify_cfg:
        wanted.append(f"frame queue {int(verify_cfg['queueDepth'])}")
    if started_line:
        missing = [item for item in wanted if item not in started_line]
        checks.add("log recording settings match job", not missing, ", ".join(missing))
        checks.add(
            "log audio setting matches job",
            ("audio disabled" in started_line) != expected_audio,
            started_line[started_line.find("audio ") :][:40] if "audio " in started_line else "",
        )
    elif require_recording_start:
        checks.add("log recording settings match job", False, "no Recording started line")
    if "fixedDelaySeconds" in verify_cfg:
        match = re.search(
            r"PLAYTEST level_complete frame=(\d+) stopFrame=(\d+)", log_text
        )
        checks.add("log has level complete timing", match is not None)
        if match:
            complete_frame = int(match.group(1))
            stop_frame = int(match.group(2))
            if verify_cfg.get("fixedDelayFromHandoff"):
                # `stopFrame` is the harness's predicted frame. For the real
                # recorder auto-stop path, compare the actual frames handed to
                # the encoder instead.
                handoff = re.search(r"Frame handoff: sent (\d+)", log_text)
                checks.add("log has frame handoff for timing", handoff is not None)
                actual_frames = (
                    int(handoff.group(1)) - complete_frame if handoff else -1
                )
            else:
                actual_frames = stop_frame - complete_frame
            expected_frames = float(verify_cfg["fixedDelaySeconds"]) * expected_fps
            tolerance = max(2.0, expected_frames * 0.1)
            checks.add(
                "fixed delay timing",
                abs(actual_frames - expected_frames) <= tolerance,
                f"expected {expected_frames:.1f} frames, got {actual_frames}",
            )
    if verify_cfg.get("requireFrameHandoff", artifact_mode == "present"):
        checks.add("log has frame handoff", "Frame handoff: sent " in log_text)
    if "maxStartRequestMs" in verify_cfg:
        m = re.search(r"Start request: ([0-9.]+) ms on the main thread", log_text)
        checks.add("log has start request timing", m is not None)
        if m:
            ms = float(m.group(1))
            checks.add(
                "start request under limit",
                ms < float(verify_cfg["maxStartRequestMs"]),
                f"{ms:.2f} ms < {float(verify_cfg['maxStartRequestMs']):.2f} ms",
            )
    if verify_cfg.get("requireOverlapProbe"):
        # Report fields come from the harness; log confirms probe ran.
        checks.add("log has overlap probe", "PLAYTEST overlap_probe" in log_text)
        if report is not None:
            checks.add("overlap probe done", report.get("overlapProbeDone") is True,
                       str(report.get("overlapProbeDone")))
            checks.add("overlap probe rejected", report.get("overlapProbeRejected") is True,
                       f"error={report.get('overlapProbeError')}")
            err = str(report.get("overlapProbeError", ""))
            checks.add("overlap probe reports busy/finalizing",
                       ("finalizing" in err.lower() or "busy" in err.lower() or "starting" in err.lower()),
                       err[:200])
    handoff_cfg = verify_cfg.get("frameHandoff")
    if handoff_cfg:
        handoff = re.search(
            r"Frame handoff: sent (\d+) \(captured (\d+), duplicated (\d+), "
            r"dropped (\d+)\)",
            log_text,
        )
        checks.add("log has frame handoff counters", handoff is not None)
        if handoff:
            sent, captured, duplicated, dropped = map(int, handoff.groups())
            checks.add(
                "frame handoff sent covers captured",
                sent >= captured,
                f"sent={sent} captured={captured}",
            )
            max_dropped = int(handoff_cfg.get("maxDropped", 0))
            checks.add(
                "frame handoff dropped within limit",
                dropped <= max_dropped,
                f"dropped={dropped} limit={max_dropped}",
            )
            max_duplicated = int(handoff_cfg.get("maxDuplicated", 0))
            checks.add(
                "frame handoff duplicated within limit",
                duplicated <= max_duplicated,
                f"duplicated={duplicated} limit={max_duplicated}",
            )
    if expected_ok:
        checks.add("log has no recorder error", "Recorder error:" not in log_text)
        checks.add("log has no recorder failure", "Recorder failed:" not in log_text)
    checks.add(
        "log has no hook priority failures",
        re.search(r"Failed to set .* hook priority", log_text) is None,
    )
    checks.add("job file consumed", job_consumed)
    output = Path(report["outputPath"]) if report and report.get("outputPath") else None

    if artifact_mode == "absent":
        if verify_cfg.get("emptyOutputPath", True):
            checks.add("report output path empty", output is None, str(output))
        strays = sorted(
            path.name
            for path in result_dir.iterdir()
            if path.name.endswith((".mp4", ".status.json", ".ffmpeg.log"))
        )
        checks.add("no recording artifacts", not strays, ", ".join(strays))
    elif artifact_mode == "error":
        mp4s = sorted(
            path.name for path in result_dir.iterdir() if path.name.endswith(".mp4")
        )
        checks.add("no final mp4", not mp4s, ", ".join(mp4s))
        statuses = sorted(result_dir.glob("*.status.json"))
        checks.add("error status present", bool(statuses), ", ".join(p.name for p in statuses))
        if statuses:
            status = parse_status(statuses[0])
            checks.add("error status parses", status is not None)
            if status is not None:
                checks.add("error status not ok", status.get("ok") is False,
                           str(status.get("reason", "")))
                checks.add("error status has reason", bool(status.get("reason")),
                           str(status.get("reason", "")))
        if verify_cfg.get("requireFfmpegLog"):
            logs = sorted(result_dir.glob("*.ffmpeg.log"))
            checks.add("error ffmpeg log present", bool(logs), ", ".join(p.name for p in logs))
    else:
        checks.add("output path recorded", output is not None, str(output))
        if output is not None:
            checks.add("output file exists", output.is_file(), str(output))
            checks.add("output is inside result dir", result_dir in output.parents, str(output))
        if verify_cfg.get("existingOutput"):
            sentinel = Path(setup_info.get("sentinelPath", ""))
            checks.add(
                "original output unchanged",
                sentinel.is_file() and sha256(sentinel) == setup_info.get("sentinelHash"),
                str(sentinel),
            )
            expected_name = f"{case_name}_2.mp4"
            checks.add(
                "suffix output name",
                output is not None and output.name == expected_name,
                f"expected {expected_name}, got {output.name if output else None}",
            )

        probe = ffprobe(output) if output and output.is_file() else None
        checks.add("ffprobe opens output", probe is not None)
        if probe:
            video = stream_of(probe, "video")
            audio = stream_of(probe, "audio")
            checks.add("video stream present", video is not None)
            if video:
                checks.add(
                    "video codec av1",
                    video.get("codec_name") == "av1",
                    str(video.get("codec_name")),
                )
                width = int(video.get("width", 0))
                height = int(video.get("height", 0))
                checks.add("video dimensions even", width % 2 == 0 and height % 2 == 0,
                           f"{width}x{height}")
                if report:
                    settings = report.get("settings") or {}
                    checks.add(
                        "video dimensions match report",
                        width == int(settings.get("width", 0))
                        and height == int(settings.get("height", 0)),
                        f"{width}x{height} vs {settings.get('width')}x{settings.get('height')}",
                    )
            if expected_audio:
                checks.add("audio stream present", audio is not None)
                if audio:
                    checks.add(
                        "audio codec flac",
                        audio.get("codec_name") == "flac",
                        str(audio.get("codec_name")),
                    )
            else:
                checks.add("audio stream absent", audio is None,
                           str(audio.get("codec_name")) if audio else "")

            duration = 0.0
            try:
                duration = float(probe.get("format", {}).get("duration", 0.0))
            except (TypeError, ValueError):
                duration = 0.0
            if duration <= 0.0 and video:
                try:
                    duration = float(video.get("duration", 0.0))
                except (TypeError, ValueError):
                    duration = 0.0
            checks.add(
                "duration in range",
                duration >= float(verify_cfg.get("minDurationSeconds", 0.5))
                and duration <= float(verify_cfg.get("maxDurationSeconds", 120.0)),
                f"{duration:.3f}s",
            )

            ok, detail = decode_check(output)
            checks.add("full decode succeeds", ok, detail)
            ok, detail = middle_frame_stats(output, duration)
            checks.add("frame is not black", ok, detail)
            if "goldenFrame" in verify_cfg:
                golden_cfg = verify_cfg["goldenFrame"]
                if isinstance(golden_cfg, str):
                    golden_cfg = {"path": golden_cfg}
                golden_path = Path(golden_cfg["path"])
                if not golden_path.is_absolute():
                    golden_path = ROOT / "scripts" / "playtest" / golden_path
                ok, detail = compare_golden_frame(
                    output,
                    golden_path,
                    float(golden_cfg.get("second", 2.0)),
                    int(golden_cfg.get("width", 96)),
                    int(golden_cfg.get("height", 54)),
                    float(golden_cfg.get("maxMeanError", 12.0)),
                )
                checks.add("golden frame comparison", ok, detail)
            if expected_audio:
                peak = audio_peak_db(output)
                checks.add("audio is not silent", peak is not None and peak > -60.0,
                           f"max_volume={peak} dB" if peak is not None else "no audio stats")

            status_path = Path(str(output) + ".status.json")
            checks.add("status file exists", status_path.is_file(), str(status_path))
            if status_path.is_file() and verify_cfg.get("requireStatus", True):
                output_status = parse_status(status_path)
                checks.add("status parses", output_status is not None)
                if output_status is not None:
                    checks.add("status ok", output_status.get("ok") is True,
                               str(output_status.get("reason", "")))
                    checks.add("status ffmpeg exit 0",
                               output_status.get("ffmpeg_exit") == 0,
                               str(output_status.get("ffmpeg_exit")))
                    frames = int(output_status.get("frames", 0))
                    checks.add("status has frames", frames > 0, str(frames))
                    if "expectedStatusFrames" in verify_cfg:
                        target = int(verify_cfg["expectedStatusFrames"])
                        tolerance = float(verify_cfg.get("statusFrameTolerance", 5))
                        checks.add(
                            "status frames match requested stop",
                            abs(frames - target) <= tolerance,
                            f"expected {target}±{tolerance:g}, got {frames}",
                        )
                    expected_frames = duration * expected_fps
                    checks.add(
                        "status frames match duration",
                        expected_frames <= 0 or abs(frames - expected_frames) <= max(5.0, expected_frames * 0.05),
                        f"frames={frames}, duration*{expected_fps}={expected_frames:.1f}",
                    )

    helper_log = None
    if report and report.get("helperLog"):
        helper_log = Path(report["helperLog"])
    elif setup_info.get("outputPath"):
        helper_log = Path(str(setup_info["outputPath"]) + ".helper.log")
    if verify_cfg.get("requireHelperLog", True):
        checks.add(
            "helper log present",
            helper_log is not None and helper_log.is_file(),
            str(helper_log),
        )
        if helper_log is not None and helper_log.is_file():
            helper_text = helper_log.read_text(errors="replace")
            if verify_cfg.get("requireHelperFinished", True):
                checks.add("helper log finished", "finished frames=" in helper_text)
            if verify_cfg.get("requireHelperAbort", artifact_mode == "absent"):
                aborted = (
                    "recording aborted" in helper_text
                    or "outcome=aborted" in helper_text
                    or "outcome=canceled" in helper_text
                    or "session ended: aborted" in helper_text
                    or "session ended: canceled" in helper_text
                )
                checks.add("helper log recorded abort", aborted, helper_text[-300:])
            for marker in verify_cfg.get("helperLogMarkers", []):
                checks.add(f"helper log marker {marker!r}", marker in helper_text)
            for marker in verify_cfg.get("forbidHelperLogMarkers", []):
                checks.add(f"helper log marker {marker!r} absent", marker not in helper_text)
            expected_discard_logs = verify_cfg.get("helperDiscardLogs")
            if expected_discard_logs is not None:
                found = helper_text.count("discarding attempt after")
                checks.add(
                    "helper log discard count",
                    found == int(expected_discard_logs),
                    f"expected {expected_discard_logs}, found {found}",
                )
            if verify_cfg.get("discardDropsFrames"):
                discarded = [
                    int(value)
                    for value in re.findall(
                        r"discarding attempt after (\d+) frames", helper_text
                    )
                ]
                final_frames = (
                    int(output_status.get("frames", 0)) if output_status else None
                )
                checks.add(
                    "helper discard log reports frame counts",
                    bool(discarded),
                    str(discarded),
                )
                checks.add(
                    "discard removed pre-death frames",
                    bool(discarded) and final_frames is not None
                    and max(discarded) > final_frames,
                    f"discarded={discarded[-1] if discarded else None} "
                    f"final={final_frames}",
                )
            if verify_cfg.get("forbidHelperDiscardLog"):
                checks.add(
                    "helper log has no discard",
                    "discarding attempt after" not in helper_text,
                )

    checks.add("no leftover helper process", not cleanup_info.get("leftover_helpers"),
               str(cleanup_info.get("leftover_helpers")))
    # `cleanup` removes the files after recording them; assert on what it found
    # before deletion rather than the now-clean directory.
    leftover_shm = cleanup_info.get("leftover_shm", [])
    checks.add("no new /dev/shm leftovers", not leftover_shm, str(leftover_shm))

    return checks.ok, checks.items


# ---------------------------------------------------------------------------
# One case / matrix


def run_case(case_name: str, args) -> dict:
    case = load_case(case_name)
    result_dir = OUTPUT_DIR / f"playtest-{stamp()}-{case_name}"
    result_dir.mkdir(parents=True, exist_ok=True)

    log(f"case {case_name}: result dir {result_dir}")
    setup_info: dict = {"outputPath": str(result_dir / f"{case_name}.mp4")}
    if case.get("_verify", {}).get("existingOutput"):
        # The helper appends _2, _3, ... when the requested name already
        # exists. Pre-create the requested file with known bytes so the
        # verifier can prove it was not overwritten.
        sentinel = result_dir / f"{case_name}.mp4"
        sentinel.write_bytes(b"existing output sentinel\n")
        setup_info["sentinelPath"] = str(sentinel)
        setup_info["sentinelHash"] = sha256(sentinel)
    busy_socket: socket.socket | None = None
    if case.get("_setup", {}).get("busyPort"):
        # Bind but do not listen: the helper cannot bind the port and the mod
        # cannot complete a handshake with anything that accepts it.
        busy_socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        busy_socket.bind(("127.0.0.1", 0))
        setup_info["busyPort"] = busy_socket.getsockname()[1]
    job = prepare_job(case, case_name, result_dir)
    if "busyPort" in setup_info:
        job.setdefault("record", {})["ipcPort"] = setup_info["busyPort"]
    write_job(job)
    (result_dir / "job.json").write_text(json.dumps(job, indent=2) + "\n")

    # Snapshot pre-existing state so cleanup can be precise.
    pre_gd = gd_pids()
    pre_helper = helper_pids()
    pre_shm = shm_entries()

    process: subprocess.Popen | None = None
    report: dict | None = None
    job_consumed = False
    exited = False
    started = time.time()
    timeout = float(args.timeout or (int(job.get("timeoutSeconds", 120)) + 90))

    runner_cfg = case.get("_runner", {})
    kill_marker = runner_cfg.get("killGdAfterMarker")
    try:
        process = launch_gd()
        if kill_marker:
            # Kill only the game after the harness reaches the requested
            # marker. The helper must notice the closed socket and clean up
            # by itself; cleanup below is only a safety net.
            found = wait_for_log_marker(started, kill_marker, min(timeout, 60.0))
            log(
                f"kill marker {kill_marker!r}: "
                + ("found" if found else "not found before timeout")
            )
            time.sleep(float(runner_cfg.get("killDelaySeconds", 0.75)))
            victims = game_pids() - pre_gd
            terminate_pids(victims, signal.SIGKILL)
            wait_for_exit(victims, 5.0)
            wait_for_exit(
                helper_pids() - pre_helper,
                float(runner_cfg.get("helperExitTimeoutSeconds", 20.0)),
            )
            report = read_json(REPORT_PATH)
            if report is not None:
                (result_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
        else:
            report, exited = wait_for_report(process, timeout)
            if report is None:
                log("no report.json before timeout/exit")
            else:
                (result_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
                # The report is written just before the final log line. Wait for
                # that line to reach disk so cleanup does not discard it.
                wait_for_log_marker(started, "PLAYTEST result", 10.0)
            # Let the helper finalize and exit before inspecting its state.
            wait_for_exit(helper_pids() - pre_helper, 12.0)
        job_consumed = not JOB_PATH.exists()
    finally:
        log_text = copy_log(result_dir, started)
        cleanup_info = cleanup(process, pre_gd, pre_helper, pre_shm, result_dir)
        if busy_socket is not None:
            busy_socket.close()
        # Re-read the log after the game has fully stopped so trailing lines are
        # included.
        log_text = copy_log(result_dir, started) or log_text

    ok, checks = verify(
        case, case_name, report, result_dir, log_text, cleanup_info, job_consumed,
        setup_info,
    )

    result = {
        "case": case_name,
        "ok": ok,
        "startedAt": datetime.fromtimestamp(started, timezone.utc).strftime(
            "%Y-%m-%dT%H:%M:%SZ"
        ),
        "finishedAt": iso_now(),
        "resultDir": str(result_dir),
        "report": report,
        "processExitedEarly": exited,
        "cleanup": cleanup_info,
        "checks": checks,
    }
    (result_dir / "result.json").write_text(json.dumps(result, indent=2) + "\n")

    failed = [item for item in checks if not item["ok"]]
    if ok:
        log(f"case {case_name}: PASS ({len(checks)} checks)")
    else:
        log(f"case {case_name}: FAIL ({len(failed)}/{len(checks)} checks failed)")
        for item in failed:
            log(f"  - {item['name']}: {item['detail']}")

    return result


def result_output(result: dict) -> Path | None:
    report = result.get("report") or {}
    path = report.get("outputPath")
    return Path(path) if path else None


def result_status(result: dict) -> dict | None:
    output = result_output(result)
    if output is None:
        return None
    return parse_status(Path(str(output) + ".status.json"))


def result_duration(result: dict) -> float | None:
    output = result_output(result)
    if output is None or not output.is_file():
        return None
    probe = ffprobe(output)
    if probe is None:
        return None
    try:
        return float(probe.get("format", {}).get("duration", 0.0))
    except (TypeError, ValueError):
        return None


def matrix_cross_checks(results: list[dict]) -> list[dict]:
    """Checks that need two cases from the same matrix run."""
    by_name = {item.get("case"): item for item in results}
    checks: list[dict] = []

    def add(name: str, ok: bool, detail: str = "") -> None:
        checks.append({"name": name, "ok": bool(ok), "detail": detail})
        log(("PASS " if ok else "FAIL ") + name + (f": {detail}" if detail else ""))

    on = by_name.get("force-tps-on") or {}
    off = by_name.get("force-tps-off") or {}
    on_status = result_status(on)
    off_status = result_status(off)
    on_frames = int(on_status.get("frames", 0)) if on_status else None
    off_frames = int(off_status.get("frames", 0)) if off_status else None
    frame_ok = (
        on_frames is not None
        and off_frames is not None
        and abs(on_frames - off_frames) <= max(5, int(max(on_frames, off_frames) * 0.05))
    )
    add(
        "force-TPS frame count consistency",
        frame_ok,
        f"on={on_frames} off={off_frames}",
    )
    on_duration = result_duration(on)
    off_duration = result_duration(off)
    duration_ok = (
        on_duration is not None
        and off_duration is not None
        and abs(on_duration - off_duration) <= max(0.25, max(on_duration, off_duration) * 0.05)
    )
    add(
        "force-TPS duration consistency",
        duration_ok,
        f"on={on_duration:.3f}s off={off_duration:.3f}s"
        if on_duration is not None and off_duration is not None
        else f"on={on_duration} off={off_duration}",
    )
    return checks


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    selection = parser.add_mutually_exclusive_group(required=True)
    selection.add_argument("--case", help="case name from scripts/playtest/cases")
    selection.add_argument("--matrix", action="store_true", help="run every case")
    selection.add_argument("--list", action="store_true", help="list case names")
    parser.add_argument("--build", action="store_true", help="build mod/helper with playtest enabled")
    parser.add_argument("--install", action="store_true", help="install the built artifacts")
    parser.add_argument("--timeout", type=float, default=None, help="host timeout in seconds")
    args = parser.parse_args()

    if args.list:
        for name in list_cases():
            print(name)
        return 0

    preflight(args)

    names = list_cases() if args.matrix else [args.case]
    if args.case and args.case not in list_cases():
        raise SystemExit(
            f"unknown case {args.case!r}; available: {', '.join(list_cases())}"
        )

    results = []
    for name in names:
        try:
            results.append(run_case(name, args))
        except SystemExit:
            raise
        except Exception as exc:  # keep the matrix going, report the failure
            log(f"case {name}: crashed: {exc!r}")
            results.append({"case": name, "ok": False, "error": repr(exc)})

    if args.matrix:
        cross_checks = matrix_cross_checks(results)
        summary = {
            "ok": all(item.get("ok") for item in results)
            and all(item.get("ok") for item in cross_checks),
            "finishedAt": iso_now(),
            "cases": results,
            "matrixChecks": cross_checks,
        }
        summary_path = OUTPUT_DIR / f"playtest-matrix-{stamp()}.json"
        summary_path.write_text(json.dumps(summary, indent=2) + "\n")
        log(f"matrix summary: {summary_path}")
        log("matrix: " + ("PASS" if summary["ok"] else "FAIL"))
        return 0 if summary["ok"] else 1

    return 0 if results and results[0].get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
