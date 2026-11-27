#!/usr/bin/env python3
"""Run one game instance with bounded Modern Shaders diagnostics and a dedicated log."""
import argparse
import datetime
import json
from pathlib import Path
import shlex
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--renderer", choices=("metal", "vulkan"), default="metal")
    parser.add_argument("--modern", choices=("on", "off"), default="on")
    parser.add_argument("--app", type=Path, default=ROOT / "out/build/macos-release/LibertyRecomp/Liberty Recompiled.app")
    parser.add_argument("--output", type=Path, help="New capture directory (must not already exist)")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--watch", action="store_true", help="Print live sky/pipeline evidence while the game runs")
    args = parser.parse_args()
    executable = args.app.resolve() / "Contents/MacOS/Liberty Recompiled"
    if not executable.is_file():
        parser.error(f"Built executable is missing: {executable}")
    stamp = datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S-%f")
    directory = args.output.resolve() if args.output else ROOT / "captures" / f"modern-shader-trace-{stamp}"
    command = [str(executable), f"--gpu_plugin=gta4-{'metal' if args.renderer == 'metal' else 'native'}",
               "--diagnostics", "--diagnostics_categories=logging", "--gta4_trace_modern_shaders=true",
               f"--gta4_trace_modern_shader_gpu={'true' if args.renderer == 'metal' else 'false'}",
               f"--gta4_modern_shaders={'true' if args.modern == 'on' else 'false'}",
               f"--log_file={directory / 'runtime.log'}", "--log_max_file_size_mb=100", "--log_flush_interval=1"]
    if args.renderer == "metal":
        command.append("--gta4_metal_capture_autostart=false")
    print(shlex.join(command), flush=True)
    if args.dry_run:
        return 0
    running = subprocess.run(["pgrep", "-f", r"/Contents/MacOS/Liberty Recompiled([[:space:]]|$)"],
                             capture_output=True, text=True)
    if running.returncode == 0:
        parser.error(f"Quit the running game first (PID(s): {', '.join(running.stdout.split())}). "
                     "This launcher does not stop or attach to an existing game.")
    if running.returncode != 1:
        parser.error(f"Could not check for a running game: {running.stderr.strip()}")
    directory.mkdir(parents=True, exist_ok=False)
    (directory / "launch.json").write_text(json.dumps({"argv": command, "renderer": args.renderer,
                                                      "modern": args.modern}, indent=2) + "\n")
    print(f"Execution log: {directory / 'runtime.log'}", flush=True)
    print("Reproduce the missing sky; toggling Modern shaders records a new diagnostic window.", flush=True)
    with (directory / "console.log").open("w") as console:
        process = subprocess.Popen(command, cwd=ROOT, stdout=console, stderr=subprocess.STDOUT)
        print(f"Game PID: {process.pid}", flush=True)
        try:
            if args.watch:
                watch_log(process, directory / "runtime.log")
            return process.wait()
        except KeyboardInterrupt:
            process.terminate()
            try:
                return process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                print(f"Game PID {process.pid} did not exit; close its window to finish.", flush=True)
                return 130


def watch_log(process, path):
    """Keep the full log on disk; only summarize relevant records on stdout."""
    events = ("event=settings ", "event=sky-state ", "event=sky-gpu", "event=image-",
              "event=sky-probe-unavailable ", "event=failure ", "event=fog-inputs ",
              "event=dof-half-lineage ", "event=sun-eligibility ")
    stream = None
    identity = None
    pending = ""
    try:
        while True:
            try:
                stat = path.stat()
            except FileNotFoundError:
                stat = None
            if stat and (stream is None or stat.st_ino != identity or stat.st_size < stream.tell()):
                if stream:
                    stream.close()
                stream = path.open(errors="replace")
                identity, pending = stat.st_ino, ""
            if stream:
                pending += stream.read()
                lines = pending.split("\n")
                pending = lines.pop()
                for line in lines:
                    if "gta4-modern-exec:" in line and any(event in line for event in events):
                        print(line, flush=True)
            if process.poll() is not None:
                break
            time.sleep(0.25)
    finally:
        if stream:
            stream.close()


if __name__ == "__main__":
    raise SystemExit(main())
