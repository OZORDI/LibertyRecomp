#!/usr/bin/env python3
"""Prepare the bundled touch-control icons from the source icon pack.

Each output file is named after the action icon id the touch layout assigns
(ActionIconId in src/input/context_touch_layout.cpp), so the overlay loads
Resources/touch_icons/<id>.png without a lookup table at runtime.

The source pack ships white glyphs with a black outline on transparent
backgrounds. A few files carry a faint baked checkerboard in their alpha
channel; that background is removed here. Output icons are trimmed, padded,
resampled in premultiplied space to fit ICON_EXTENT (the UI textures have no
mipmaps, so they are stored near their on-screen size), and fully transparent
texels are set to black so bilinear filtering never brightens the outline.

Usage:
  prepare_touch_icons.py --source <pack>/icons --output gta4-recomp/res/touch_icons
"""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image

ICON_EXTENT = 192
PADDING = 3

# Action icon id -> source file (relative to the pack's icons/ folder).
# Revised files (10_*, 16_*) supersede the originals they replace.
ICON_SOURCES = {
    # The movement stick deliberately has no icon; its base and thumb suffice.
    "activity_right_stick": "17_virtual_joysticks/02_camera_joystick.png",
    "edit_floating": "17_virtual_joysticks/03_floating_repositionable_movement_joystick.png",
    "run_sprint": "03_movement_minimal/01_sprint.png",
    "jump_climb": "03_movement_minimal/02_jump.png",
    "crouch": "03_movement_minimal/03_crouch.png",
    "cover": "03_movement_minimal/04_take_cover.png",
    "fire": "04_combat/01_fire.png",
    "vehicle_fire": "04_combat/01_fire.png",
    "aim": "04_combat/02_aim.png",
    "free_aim": "04_combat/03_free_aim.png",
    "reload": "04_combat/04_reload.png",
    "melee": "16_melee_five_finger_revised/01_melee.png",
    "accelerate": "05_driving_primary/01_accelerator.png",
    "brake": "05_driving_primary/02_brake.png",
    "handbrake": "05_driving_primary/03_handbrake.png",
    "horn": "05_driving_primary/04_horn.png",
    "context": "06_driving_secondary/01_enter_exit_vehicle.png",
    "headlights": "06_driving_secondary/02_headlights.png",
    "camera_cycle": "06_driving_secondary/03_change_camera.png",
    "look_behind": "06_driving_secondary/04_look_behind.png",
    "radio_previous": "07_audio/01_previous_radio_station.png",
    "radio_next": "07_audio/02_next_radio_station.png",
    "heli_ascend": "08_helicopter/01_ascend.png",
    "heli_descend": "08_helicopter/02_descend.png",
    "heli_yaw_left": "08_helicopter/03_yaw_left.png",
    "heli_yaw_right": "08_helicopter/04_yaw_right.png",
    "deploy": "09_parachuting/01_deploy_parachute.png",
    "parachute_brake_left": "09_parachuting/02_steer_left.png",
    "parachute_brake_right": "09_parachuting/03_steer_right.png",
    "detach": "09_parachuting/04_detach_parachute.png",
    "smoke": "10_parachute_smoke_revised/01_smoke_trail.png",
    "phone": "11_interface/01_phone.png",
    "pause": "11_interface/02_pause.png",
    "more": "11_interface/03_more.png",
    "settings": "11_interface/04_settings.png",
    "weapon_wheel": "11_interface/05_weapon_wheel.png",
    "phone_up": "12_directional_arrows/01_up.png",
    "phone_down": "12_directional_arrows/02_down.png",
    "phone_left": "12_directional_arrows/03_left.png",
    "phone_right": "12_directional_arrows/04_right.png",
    "phone_accept": "13_navigation/01_confirm.png",
    "edit_done": "13_navigation/01_confirm.png",
    "phone_back": "13_navigation/02_back.png",
    "zoom_in": "13_navigation/03_zoom_in.png",
    "zoom_out": "13_navigation/04_zoom_out.png",
    "edit_reset": "14_layout_customization/01_reset_layout.png",
    "edit_smaller": "14_layout_customization/02_reduce_control_size.png",
    "edit_larger": "14_layout_customization/03_increase_control_size.png",
    "edit_opacity": "14_layout_customization/04_opacity.png",
    "edit_handedness": "14_layout_customization/05_switch_handedness.png",
    "edit_camera_speed": "15_sensitivity_settings/01_camera_sensitivity.png",
    "edit_aim_speed": "15_sensitivity_settings/02_aim_sensitivity.png",
    "edit_vehicle_speed": "15_sensitivity_settings/03_vehicle_sensitivity.png",
    "edit_flight_speed": "15_sensitivity_settings/04_flight_sensitivity.png",
    "edit_invert_y": "15_sensitivity_settings/05_invert_vertical_camera.png",
}

# Alpha below BACKGROUND_ALPHA is the baked checkerboard; glyph texels sit
# at or above GLYPH_ALPHA. The ramp between keeps antialiased edges.
BACKGROUND_ALPHA = 100
GLYPH_ALPHA = 230


def has_baked_background(image: Image.Image) -> bool:
    alpha = image.getchannel("A")
    clear = sum(alpha.histogram()[:1])
    return clear < image.width * image.height * 0.05


def remove_baked_background(image: Image.Image) -> Image.Image:
    span = GLYPH_ALPHA - BACKGROUND_ALPHA
    lut = [0 if a <= BACKGROUND_ALPHA else 255 if a >= GLYPH_ALPHA
           else round((a - BACKGROUND_ALPHA) * 255 / span) for a in range(256)]
    r, g, b, a = image.split()
    return Image.merge("RGBA", (r, g, b, a.point(lut)))


def premultiplied_resize(image: Image.Image, size: tuple[int, int]) -> Image.Image:
    premultiplied = image.convert("RGBa")
    resized = premultiplied.resize(size, Image.Resampling.LANCZOS, reducing_gap=3.0)
    return resized.convert("RGBA")


def prepare(source: Path) -> Image.Image:
    image = Image.open(source).convert("RGBA")
    if has_baked_background(image):
        image = remove_baked_background(image)
    bounds = image.getchannel("A").point(lambda a: 255 if a > 8 else 0).getbbox()
    if bounds is None:
        raise RuntimeError(f"{source} has no visible pixels")
    image = image.crop(bounds)
    inner = ICON_EXTENT - PADDING * 2
    scale = inner / max(image.width, image.height)
    size = (max(1, round(image.width * scale)), max(1, round(image.height * scale)))
    image = premultiplied_resize(image, size)
    canvas = Image.new("RGBA", (size[0] + PADDING * 2, size[1] + PADDING * 2), (0, 0, 0, 0))
    canvas.paste(image, (PADDING, PADDING))
    pixels = canvas.load()
    for y in range(canvas.height):
        for x in range(canvas.width):
            if pixels[x, y][3] == 0:
                pixels[x, y] = (0, 0, 0, 0)
    return canvas


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for stale in args.output.glob("*.png"):
        if stale.stem not in ICON_SOURCES:
            stale.unlink()
    for icon_id, relative in sorted(ICON_SOURCES.items()):
        prepared = prepare(args.source / relative)
        prepared.save(args.output / f"{icon_id}.png", optimize=True)
        print(f"{icon_id:24} {prepared.width}x{prepared.height}  <- {relative}")


if __name__ == "__main__":
    main()
