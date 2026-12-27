"""Exercise the region editor in a private Hyprland instance nested on Wayland."""

import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from contextlib import ExitStack

OUTPUT = "SHOTLINE-TEST"
WIDTH, HEIGHT = 1024, 768
BACKGROUND = bytes.fromhex("315478")
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
TIMEOUT = 10


def run(args, env, **kwargs):
    return subprocess.run(args, env=env, capture_output=True, timeout=TIMEOUT, **kwargs)


def checked(args, env, **kwargs):
    result = run(args, env, **kwargs)
    if result.returncode:
        raise RuntimeError(f"{args[0]} exited {result.returncode}: {result.stderr.decode(errors='replace')}")
    return result.stdout


def start(stack, args, env, log, stdout=None):
    log_file = stack.enter_context(log.open("wb"))
    child = subprocess.Popen(args, env=env, stdout=stdout or log_file, stderr=log_file)

    def stop():
        if child.poll() is None:
            child.terminate()
            try:
                child.wait(timeout=2)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()

    stack.callback(stop)
    return child


def wait_for(description, condition, child):
    deadline = time.monotonic() + TIMEOUT
    while time.monotonic() < deadline:
        if child.poll() is not None:
            raise RuntimeError(f"process exited {child.returncode} while waiting for {description}")
        if result := condition():
            return result
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for {description}")


def size(png):
    if png[:8] != PNG_SIGNATURE or png[12:16] != b"IHDR":
        raise RuntimeError("expected a PNG with an IHDR chunk")
    return struct.unpack(">II", png[16:24])


def pixel_data(png, env):
    width, height = size(png)
    rgb = checked(
        ["ffmpeg", "-v", "error", "-threads", "1", "-i", "-", "-f", "rawvideo",
         "-pix_fmt", "rgb24", "-threads", "1", "-"], env, input=png,
    )
    if len(rgb) != width * height * 3:
        raise RuntimeError("decoded PNG has an unexpected pixel count")
    return rgb


def pixel(rgb, width, x, y):
    i = 3 * (y * width + x)
    return rgb[i:i + 3]


def json_command(command, env):
    result = run(command, env)
    if result.returncode == 0:
        try:
            return json.loads(result.stdout)
        except json.JSONDecodeError:
            pass  # IPC can return an incomplete response while the compositor starts.
    return []


def smoke(stack, root, parent, shotline, drag):
    config = root / "hyprland.lua"
    config.write_text(
        "hl.config({\n"
        "  misc = { disable_hyprland_logo = true, disable_splash_rendering = true },\n"
        "  animations = { enabled = false },\n"
        "  xwayland = { enabled = false }\n"
        "})\n"
        'hl.monitor({ output = "", disabled = true })\n'
        f'hl.monitor({{ output = "{OUTPUT}", mode = "{WIDTH}x{HEIGHT}@60", '
        'position = "0x0", scale = 1 })\n',
        encoding="utf-8",
    )
    env = os.environ.copy()
    for name in ("WAYLAND_SOCKET", "HYPRLAND_INSTANCE_SIGNATURE", "DISPLAY"):
        env.pop(name, None)
    env.update(
        XDG_RUNTIME_DIR=str(root), XDG_CONFIG_HOME=str(root / "config"),
        XDG_CACHE_HOME=str(root / "cache"), XDG_STATE_HOME=str(root / "state"),
        XDG_DATA_HOME=str(root / "data"), DBUS_SESSION_BUS_ADDRESS="disabled:",
    )
    compositor = start(stack, ["Hyprland", "-c", config], env | {"WAYLAND_DISPLAY": str(parent)},
                       root / "compositor.log")

    def instance():
        sockets = [path for path in root.glob("wayland-*") if path.is_socket()]
        if len(sockets) == 1:
            for entry in json_command(["hyprctl", "-j", "instances"], env):
                if entry["pid"] == compositor.pid:
                    return entry["instance"], sockets[0]
        return None

    signature, socket = wait_for("private Wayland socket and Hyprland IPC", instance, compositor)
    env["WAYLAND_DISPLAY"] = str(socket)
    ctl = ["hyprctl", "-i", signature]

    # Use a virtual output so the parent desktop cannot resize the test canvas.
    reply = checked([*ctl, "output", "create", "headless", OUTPUT], env)
    if reply.strip() != b"ok":
        raise RuntimeError(f"could not create test output: {reply.decode(errors='replace')}")

    def test_output_ready():
        return any(
            monitor["name"] == OUTPUT and (monitor["width"], monitor["height"]) == (WIDTH, HEIGHT)
            and monitor["scale"] == 1
            for monitor in json_command([*ctl, "-j", "monitors"], env)
        )

    wait_for("headless test output", test_output_ready, compositor)
    background = start(stack, ["swaybg", "-o", OUTPUT, "-c", "#315478"], env, root / "background.log")
    target = ["--monitor", OUTPUT]
    x, y = 256, 192
    crop_width, crop_height = 384, 288

    def background_ready():
        png = checked([shotline, "monitor", *target, "--stdout"], env)
        return size(png) == (WIDTH, HEIGHT) and pixel(pixel_data(png, env), WIDTH, x, y) == BACKGROUND

    wait_for("known background color in monitor capture", background_ready, background)
    output = root / "shot.png"
    existing = b"keep this existing file\n"
    output.write_bytes(existing)
    editor_log = root / "editor.log"
    editor = start(stack, [shotline, "region", *target, "--edit", "--output", output],
                   env, editor_log, stdout=subprocess.PIPE)

    def editor_ready():
        result = run([*ctl, "layers"], env)
        return result.returncode == 0 and b"namespace: shotline" in result.stdout

    wait_for("Shotline overlay", editor_ready, editor)
    checked([drag, *map(str, (x, y, x + crop_width, y + crop_height, WIDTH, HEIGHT))], env)
    checked(["wtype", "-k", "4"], env)
    checked([drag, *map(str, (x + 24, y + 24, x + 72, y + 72, WIDTH, HEIGHT))], env)
    save = ["wtype", "-M", "ctrl", "-k", "s", "-m", "ctrl"]
    checked(save, env)
    wait_for("save collision with the editor still open",
             lambda: b"File exists" in editor_log.read_bytes(), editor)
    if output.read_bytes() != existing:
        raise RuntimeError("failed export overwrote the existing file")

    output.rename(root / "original")
    checked(save, env)
    stdout, _ = editor.communicate(timeout=TIMEOUT)
    if editor.returncode != 0 or stdout != (str(output) + "\n").encode():
        raise RuntimeError(f"retry failed (exit {editor.returncode}, stdout {stdout!r})")

    png = output.read_bytes()
    if size(png) != (crop_width, crop_height):
        raise RuntimeError(f"unexpected crop dimensions {size(png)}")
    rgb = pixel_data(png, env)
    black = bytes(3)
    for row in range(24, 72):
        start_at = 3 * (row * crop_width + 24)
        if rgb[start_at:start_at + 48 * 3] != black * 48:
            raise RuntimeError(f"redaction did not replace all covered pixels in row {row}")
    neighbors = ((23, 24), (72, 24), (24, 23), (24, 72), (0, 0))
    if any(pixel(rgb, crop_width, px, py) != BACKGROUND for px, py in neighbors):
        raise RuntimeError("pixels outside the redaction changed")


def main():
    for command in ("Hyprland", "hyprctl", "swaybg", "wtype", "ffmpeg"):
        if shutil.which(command) is None:
            raise RuntimeError(f"missing test dependency: {command}")
    parent = Path(os.environ.get("WAYLAND_DISPLAY", "wayland-0"))
    if not parent.is_absolute():
        parent = Path(os.environ.get("XDG_RUNTIME_DIR", "/nonexistent")) / parent
    if not parent.is_socket():
        raise RuntimeError("run this check from a Wayland session to start nested Hyprland")
    shotline, drag = (Path(argument).resolve() for argument in sys.argv[1:])
    # Hyprland IPC paths include a 60-character instance name and must fit in sun_path.
    with tempfile.TemporaryDirectory(prefix="sl", dir="/tmp") as directory:
        root = Path(directory)
        try:
            with ExitStack() as stack:
                smoke(stack, root, parent, shotline, drag)
        except (RuntimeError, OSError, ValueError, subprocess.TimeoutExpired):
            for log in sorted(root.glob("*.log")):
                with log.open("rb") as file:
                    file.seek(max(0, log.stat().st_size - 1500))
                    contents = file.read().decode(errors="replace").strip()
                if contents:
                    print(f"{log.name}:\n{contents}", file=sys.stderr)
            raise
    print("Hyprland smoke check passed: crop size, solid redaction, and save retry.")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(f"Hyprland smoke check failed: {error}")
