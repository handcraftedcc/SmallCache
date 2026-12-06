"""Render matching orthographic density and shutter previews in Houdini VEX."""

import argparse
import csv
from pathlib import Path

import hou
import numpy as np
from PIL import Image, ImageDraw, ImageFont

from houdini_roundtrip import geometry

RESOLUTION = 144
RAY_STEPS = 56
ERROR_GAIN = 2000

RAY_MARCH = """
vector low = {LOW};
vector high = {HIGH};
vector span = high - low;
float x = ((@ptnum % RESOLUTION) + 0.5) / float(RESOLUTION);
float y = ((@ptnum / RESOLUTION) + 0.5) / float(RESOLUTION);
float step = span.z / STEPS;
vector pos = low + set(x * span.x, y * span.y, 0.5 * step);
float center = 0;
float before = 0;
float after = 0;
for (int i = 0; i < STEPS; ++i)
{
    float d = max(volumesample(1, "density", pos), 0);
    vector shift = (0.125 * @TimeInc) * volumesamplev(1, "vel", pos);
    center += d;
    before += max(volumesample(1, "density", pos + shift), 0);
    after += max(volumesample(1, "density", pos - shift), 0);
    pos.z += step;
}
f@density_opacity = 1.0 - exp(-center * step);
f@shutter_opacity = 1.0 - 0.5 * (exp(-before * step) + exp(-after * step));
"""


def render(node):
    geo = geometry(node)
    return tuple(np.frombuffer(geo.pointFloatAttribValuesAsString(name), dtype=np.float32)
                 .reshape(RESOLUTION, RESOLUTION)[::-1]
                 for name in ("density_opacity", "shutter_opacity"))


def rms(values):
    return float(np.sqrt(np.mean(np.square(values, dtype=np.float64))))


def paint_frame(path, frame, original, compressed):
    size = 288
    image = Image.new("RGB", (3 * size + 48, 2 * size + 96), "#10141a")
    draw = ImageDraw.Draw(image)
    title = ImageFont.load_default(size=19)
    label = ImageFont.load_default(size=15)
    draw.text((12, 10), f"TestVolume  /  Frame {frame:04d}", font=title, fill="#eeeff2")
    for index, heading in enumerate(("Native VDB", "SmallCache VDB Balanced", f"Absolute error x {ERROR_GAIN}")):
        draw.text((12 + index * (size + 12), 40), heading, font=label, fill="#dee3e9")
    for row, (a, b) in enumerate(zip(original, compressed)):
        top = 68 + row * (size + 12)
        for col, values in enumerate((np.sqrt(a), np.sqrt(b), ERROR_GAIN * np.abs(a - b))):
            pixels = np.uint8(np.clip(values, 0, 1) * 255)
            panel = Image.fromarray(pixels).resize((size, size), Image.Resampling.BILINEAR)
            if col == 2:
                panel = Image.merge("RGB", (panel, panel.point(lambda x: x * 0.52), panel.point(lambda x: x * 0.17)))
            image.paste(panel, (12 + col * (size + 12), top))
        draw.text((20, top + 8), ("Instantaneous shutter", "Half-frame shutter (velocity)")[row],
                  font=label, fill="#b7c7db")
    image.save(path)


def vector_literal(value):
    return "{" + ", ".join(format(float(x), ".10g") for x in value) + "}"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("scene", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    pngs = output / "render-frames"
    pngs.mkdir(exist_ok=True)
    hou.hipFile.load(args.scene.resolve().as_posix())
    obj = hou.node("/obj/smallcache_demo")
    source, cache = obj.node("sample_vdb"), obj.node("sequence_cache")
    start, end = (int(f) for f in hou.playbar.playbackRange())
    bounds = hou.BoundingBox()
    for frame in range(start, end + 1):
        hou.setFrame(frame)
        density = next(p for p in geometry(source).prims() if p.attribValue("name") == "density")
        bounds.enlargeToContain(density.boundingBox())
    low, high = np.array(tuple(bounds.minvec())), np.array(tuple(bounds.maxvec()))
    center = (low + high) * 0.5
    radius = (high - low) * 0.54
    radius[0] = radius[1] = max(radius[0], radius[1])
    low, high = center - radius, center + radius

    grid = obj.createNode("grid", "preview_raster")
    grid.parm("rows").set(RESOLUTION)
    grid.parm("cols").set(RESOLUTION)
    assert len(geometry(grid).points()) == RESOLUTION**2
    code = (RAY_MARCH.replace("{LOW}", vector_literal(low))
            .replace("{HIGH}", vector_literal(high))
            .replace("RESOLUTION", str(RESOLUTION))
            .replace("STEPS", str(RAY_STEPS)))
    renders = []
    for volume in (source, cache):
        wrangle = obj.createNode("attribwrangle", f"render_{volume.name()}")
        wrangle.setInput(0, grid)
        wrangle.setInput(1, volume)
        wrangle.parm("class").set(2)
        wrangle.parm("snippet").set(code)
        renders.append(wrangle)

    previous = None
    with (output / "visual-quality.csv").open("w", newline="", encoding="utf-8") as report:
        rows = csv.writer(report)
        rows.writerow(("frame", "opacity_rmse", "shutter_opacity_rmse", "velocity_contribution_rmse",
                       "shutter_temporal_error_rmse"))
        for frame in range(start, end + 1):
            hou.setFrame(frame)
            original, compressed = (render(node) for node in renders)
            delta = tuple(b - a for a, b in zip(original, compressed))
            rows.writerow((frame, rms(delta[0]), rms(delta[1]), rms(delta[1] - delta[0]),
                           rms(delta[1] - previous) if previous is not None else ""))
            previous = delta[1]
            paint_frame(pngs / f"{frame:04d}.png", frame, original, compressed)
            if frame % 8 == 0:
                print(f"Rendered {frame}/{end}", flush=True)


if __name__ == "__main__":
    main()
