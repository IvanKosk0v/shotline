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
WIDTH, HEIGHT = 1000, 750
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


def desktop(stack, root, parent):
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
    return env, ctl, compositor


def area(rgb, stride, x, y, width, height):
    return b"".join(
        rgb[3 * (row * stride + x):3 * (row * stride + x + width)]
        for row in range(y, y + height)
    )


def check_inset(rgb, stride, x, y, detail, width, height):
    doubled = bytearray()
    for row in range(height):
        start = 3 * row * width
        line = b"".join(detail[i:i + 3] * 2 for i in range(start, start + width * 3, 3))
        doubled.extend(line * 2)
    if area(rgb, stride, x, y, width * 2, height * 2) != doubled:
        raise RuntimeError("inset pixels do not exactly double the redacted source")


def redact(rgb, stride, x, y, width, height):
    for row in range(y, y + height):
        start = 3 * (row * stride + x)
        rgb[start:start + 3 * width] = bytes(3 * width)


def smoke(stack, root, parent, shotline, drag):
    env, ctl, compositor = desktop(stack, root, parent)
    target = ["--monitor", OUTPUT]
    # Distinct adjacent rows and columns detect offsets, interpolation, and incorrect rotation.
    pattern = bytes(
        channel
        for y in range(HEIGHT)
        for x in range(WIDTH)
        for channel in (32 + x % 191, 32 + y % 193, 32 + (x + 3 * y) % 197)
    )
    wallpaper = root / "pattern.ppm"
    wallpaper.write_bytes(f"P6\n{WIDTH} {HEIGHT}\n255\n".encode() + pattern)
    background = start(stack, ["swaybg", "-o", OUTPUT, "-i", wallpaper, "-m", "stretch"],
                       env, root / "background.log")

    def capture():
        return checked([shotline, "monitor", *target, "--stdout"], env)

    def background_ready():
        png = capture()
        return size(png) == (WIDTH, HEIGHT) and pixel(pixel_data(png, env), WIDTH, 16, 16) == (
            pixel(pattern, WIDTH, 16, 16)
        )

    def park_pointer(logical):
        # Headless outputs can composite a software cursor into the capture.
        checked([drag, *map(str, (64, 16, *logical))], env)

    park_pointer((WIDTH, HEIGHT))
    wait_for("synthetic pattern in monitor capture", background_ready, background)
    original = pixel_data(capture(), env)
    x, y, w, h = 256, 192, 384, 288
    logical = WIDTH, HEIGHT
    crop = (x, y, x + w, y + h)
    detail_drag = (x + 24, y + 24, x + 72, y + 72)
    placement = (x + 240, y + 144)
    inbox = (192, 96)
    enter = ["-k", "Return"]

    def key(*args):
        checked(["wtype", *args], env)

    def gesture(x1, y1, x2, y2):
        checked([drag, *map(str, (x1, y1, x2, y2, *logical))], env)

    def click(point):
        gesture(*point, *point)

    def open_editor(name, *destination, region=crop):
        park_pointer(logical)
        wait_for("desktop after the previous editor closed", background_ready, background)
        child = start(stack, [shotline, "region", *target, "--edit", *destination],
                      env, root / f"{name}.log", stdout=subprocess.PIPE)

        def ready():
            return b"namespace: shotline" in checked([*ctl, "layers"], env)

        wait_for("Shotline overlay", ready, child)
        gesture(*region)
        return child

    def finish(child, status=0):
        stdout, _ = child.communicate(timeout=TIMEOUT)
        if child.returncode != status:
            raise RuntimeError(f"editor exited {child.returncode}, expected {status}")
        return stdout

    def place():
        key("-k", "5")
        gesture(*detail_drag)
        click(placement)

    def place_step():
        key("-k", "6")
        click((x + 144, y + 144))

    def stdout_crop(child, expected_size=(w, h)):
        key(*enter)
        png = finish(child)
        if size(png) != expected_size:
            raise RuntimeError(f"unexpected crop dimensions {size(png)}, expected {expected_size}")
        return pixel_data(png, env)

    output = root / "shot.png"
    existing = b"keep this existing file\n"
    output.write_bytes(existing)
    editor = open_editor("retry", "--output", output)
    place()
    # Undo a second callout without affecting the first.
    gesture(x + 96, y + 24, x + 112, y + 40)
    click((x + 288, y + 224))
    key("-M", "ctrl", "-k", "z", "-m", "ctrl")
    key("-k", "4")
    gesture(x + 36, y + 36, x + 48, y + 48)
    place_step()
    # Save while the Zoom tool is previewing another inset.
    key("-k", "5")
    gesture(x + 96, y + 24, x + 112, y + 40)
    save = ["-M", "ctrl", "-k", "s", "-m", "ctrl"]
    key(*save)
    wait_for("save collision with the editor still open",
             lambda: b"File exists" in (root / "retry.log").read_bytes(), editor)
    if output.read_bytes() != existing:
        raise RuntimeError("failed export overwrote the existing file")
    output.rename(root / "original")
    key(*save)
    if finish(editor) != (str(output) + "\n").encode():
        raise RuntimeError("save retry did not report the exported path")

    png = output.read_bytes()
    if size(png) != (w, h):
        raise RuntimeError(f"unexpected crop dimensions {size(png)}")
    rgb = pixel_data(png, env)
    expected = bytearray(area(original, WIDTH, x + 24, y + 24, 48, 48))
    redact(expected, 48, 12, 12, 12, 12)
    if area(rgb, w, 24, 24, 48, 48) != expected:
        raise RuntimeError("redaction changed pixels beyond its bounds or left pixels uncovered")
    check_inset(rgb, w, *inbox, expected, 48, 48)
    saved = rgb

    # A too-large source can be replaced without exiting the tool. Esc cancels the
    # next draft only, and changing tools discards a draft before Enter exports.
    editor = open_editor("drafts", "--stdout")
    key("-k", "5")
    gesture(x + 16, y + 16, x + 260, y + 160)
    click(placement)
    gesture(*detail_drag)
    key("-k", "Escape")
    click(placement)
    gesture(*detail_drag)
    key("-k", "1", "-k", "5")
    click(placement)
    gesture(*detail_drag)
    if stdout_crop(editor) != area(original, WIDTH, x, y, w, h):
        raise RuntimeError("a cancelled draft was exported")
    editor = open_editor("escape", "--stdout")
    key("-k", "5")
    gesture(*detail_drag)
    key("-k", "Escape", "-k", "Escape")
    if finish(editor, status=3):
        raise RuntimeError("cancelling the editor emitted stdout")

    editor = open_editor("move", "--stdout")
    place()
    key("-k", "m")
    gesture(x + 150, y + 150, x + 230, y + 150)
    if stdout_crop(editor) != area(original, WIDTH, x + 80, y, w, h):
        raise RuntimeError("moving the crop showed a partially excluded callout")

    editor = open_editor("resize-excluded", "--stdout")
    place()
    gesture(x + w, y + 100, x + 240, y + 100)
    if stdout_crop(editor, (240, h)) != area(original, WIDTH, x, y, 240, h):
        raise RuntimeError("resizing the crop showed a partially excluded callout")

    editor = open_editor("resize-restored", "--stdout")
    place()
    # Resize to cut through the inset, then re-include it at a different crop origin.
    gesture(x + w, y + 100, x + 240, y + 100)
    gesture(x + 240, y + 100, x + w, y + 100)
    gesture(x, y + 100, x + 8, y + 100)
    rgb = stdout_crop(editor, (w - 8, h))
    check_inset(rgb, w - 8, inbox[0] - 8, inbox[1],
                area(original, WIDTH, x + 24, y + 24, 48, 48), 48, 48)

    editor = open_editor("fresh", "--stdout")
    place()
    key("-k", "6")
    click((x + 100, y + 100))
    gesture(x - 16, y - 16, x + w, y + h)
    if stdout_crop(editor, (w + 16, h + 16)) != area(original, WIDTH, x - 16, y - 16, w + 16, h + 16):
        raise RuntimeError("a fresh crop retained an earlier callout or step")

    editor = open_editor("committed", "--stdout")
    place()
    place_step()
    committed = stdout_crop(editor)
    expected = bytearray(committed)
    redact(expected, w, 36, 36, 12, 12)
    redact(expected, w, inbox[0] + 24, inbox[1] + 24, 24, 24)
    if saved != expected:
        raise RuntimeError("save retry included the undone callout or an unplaced draft")

    editor = open_editor("copy", "--stdout")
    place()
    place_step()
    key("-k", "5")
    gesture(x + 96, y + 24, x + 112, y + 40)
    key("-M", "ctrl", "-k", "c", "-m", "ctrl")
    if finish(editor):
        raise RuntimeError("editor Copy emitted stdout")
    clipboard = checked(["wl-paste", "--no-newline", "--type", "image/png"], env)
    if size(clipboard) != (w, h) or pixel_data(clipboard, env) != committed:
        raise RuntimeError("clipboard paste differs from the committed callout")

    # Check the gap between the Redact label and the Zoom lens before and during hover.
    editor = open_editor("colors", "--stdout")

    def toolbar_frame(hovered):
        pixels = pixel_data(capture(), env)
        if (max(pixel(pixels, WIDTH, 158, 493)) < 50 and
                (max(pixel(pixels, WIDTH, 406, 518)) > 75) == hovered):
            return pixels
        return None

    plain = wait_for("unselected Zoom icon", lambda: toolbar_frame(False), editor)
    checked([drag, "409", "530", *map(str, logical)], env)
    hovered = wait_for("hovered Zoom icon", lambda: toolbar_frame(True), editor)
    if any(max(area(frame, WIDTH, 368, 513, 6, 12)) > 125 for frame in (plain, hovered)):
        raise RuntimeError("the Zoom icon has a stray stroke outside its bounds")

    color_button = (497, 518)
    click(color_button)
    key("-k", "Escape")
    click(color_button)
    click((427, 568))  # Red.
    key("-k", "2")
    gesture(x + 32, y + 208, x + 96, y + 248)
    click(color_button)
    click((539, 568))  # Blue.
    place()
    click(color_button)
    click((483, 568))  # Yellow.
    place_step()
    key("-k", "2")
    gesture(x + 104, y + 208, x + 160, y + 248)
    key("-k", "4")
    gesture(x + 160, y + 32, x + 172, y + 44)
    rgb = stdout_crop(editor)
    samples = {(64, 208): "ff626c", (23, 48): "70a9ff",
               (132, 208): "ffdc5c", (134, 144): "ffdc5c", (165, 38): "000000"}
    for (px, py), expected in samples.items():
        actual = pixel(rgb, w, px, py).hex()
        if actual != expected:
            raise RuntimeError(f"annotation at ({px}, {py}) has color {actual}, expected {expected}")

    monitor = (f'hl.monitor({{ output = "{OUTPUT}", mode = "{WIDTH}x{HEIGHT}@60", '
               'position = "0x0", scale = 1.25, transform = 1 })')
    checked([*ctl, "eval", monitor], env)

    def rotated():
        return any(m["name"] == OUTPUT and m["scale"] == 1.25 and m["transform"] == 1
                   for m in json_command([*ctl, "-j", "monitors"], env))

    wait_for("rotated, fractionally scaled output", rotated, compositor)
    logical = (600, 800)
    park_pointer(logical)
    baseline = capture()
    if size(baseline) != (HEIGHT, WIDTH):
        raise RuntimeError(f"unexpected rotated monitor size {size(baseline)}")
    rotated_pixels = pixel_data(baseline, env)

    def background_ready():
        png = capture()
        return size(png) == (HEIGHT, WIDTH) and (
            pixel(pixel_data(png, env), HEIGHT, 16, 16) == pixel(rotated_pixels, HEIGHT, 16, 16)
        )

    x = 128
    crop = (x, y, x + w, y + h)
    detail_drag = (x + 24, y + 24, x + 72, y + 72)
    placement = (x + 240, y + 144)
    config = root / "steps.conf"
    config.write_text("accent = #70a9ff\n", encoding="utf-8")
    editor = open_editor("rotated", "--stdout", "--config", config, region=crop)
    place()
    key("-k", "4")
    gesture(x + 29, y + 29, x + 41, y + 41)
    click((300, 518))  # Steps toolbar button.
    click((x + 80, y + 192))
    click((x + 132, y + 192))
    rgb = stdout_crop(editor, (480, 360))
    expected = bytearray(area(rotated_pixels, HEIGHT, 190, 270, 60, 60))
    redact(expected, 60, 6, 6, 16, 16)
    if area(rgb, 480, 30, 30, 60, 60) != expected:
        raise RuntimeError("rotated source or fractional redaction bounds are incorrect")
    check_inset(rgb, 480, 240, 120, expected, 60, 60)

    def step_pixels(frame, stride, px, py):
        # The centered interior contains only the solid fill and the number glyph.
        return area(frame, stride, px - 9, py - 8, 18, 16)

    first = step_pixels(rgb, 480, 100, 240)
    second = step_pixels(rgb, 480, 165, 240)
    fill = bytes.fromhex("70a9ff")
    ink = bytes.fromhex("11151e")
    for patch in (first, second):
        colors = {patch[i:i + 3] for i in range(0, len(patch), 3)}
        if not {fill, ink} <= colors:
            raise RuntimeError("step glyph or annotation color missing from the exported crop")
    if first == second:
        raise RuntimeError("two consecutive steps rendered the same number")

    undo = ["-M", "ctrl", "-k", "z", "-m", "ctrl"]
    editor = open_editor("steps-move", "--stdout", "--config", config, region=crop)
    key("-k", "6")
    click((x + 80, y + 192))
    click((x + 132, y + 192))
    key(*undo)
    click((x + 172, y + 192))
    key("-k", "m")
    gesture(x + 200, y + 160, x + 216, y + 168)
    gesture(x + 16, y + 160, x + 20, y + 160)
    moved = stdout_crop(editor, (475, 360))
    if (step_pixels(moved, 475, 75, 230) != first or
            step_pixels(moved, 475, 190, 230) != second):
        raise RuntimeError("step numbering or pixel anchors changed after undo, move, or resize")
    if step_pixels(moved, 475, 140, 230) != step_pixels(rotated_pixels, HEIGHT, 325, 480):
        raise RuntimeError("the undone step remained in the export")

    editor = open_editor("steps-fresh", "--stdout", "--config", config, region=crop)
    key("-k", "6")
    click((x + 80, y + 192))
    gesture(x - 16, y - 16, x + w, y + h)
    click((x + 132, y + 192))
    fresh = stdout_crop(editor, (500, 380))
    if step_pixels(fresh, 500, 185, 260) != first:
        raise RuntimeError("a fresh crop did not restart step numbering")


def main():
    for command in ("Hyprland", "hyprctl", "swaybg", "wtype", "ffmpeg", "wl-paste"):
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
    print("Hyprland smoke check passed: editor actions, colors, step markers, Zoom pixels and icon, "
          "redaction, save retry, stdout, clipboard, scaling, and rotation.")


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, OSError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(f"Hyprland smoke check failed: {error}")
