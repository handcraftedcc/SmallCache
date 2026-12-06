"""Run with Houdini 22 hython after building the SmallCache VDB DSO."""

import argparse
import csv
import json
import math
import os
from pathlib import Path
import time

import hou


def cache_reader(obj, family, name):
    """A SmallCache node with no input that plays back a cache from disk."""
    node = obj.createNode(f"smallcache_{family}", name)
    node.parm("loadfromdisk").set(1)
    return node


def verify(condition, message):
    if not condition:
        raise RuntimeError(message)


def geometry(node, force=False):
    if force:
        node.cook(force=True)
    geo = node.geometry()
    verify(not node.errors(), f"{node.path()}: {node.errors()}")
    return geo


def signatures(geo):
    names = (
        "vdb_value_type", "vdb_class", "vdb_vector_type", "vdb_is_local_space",
        "activevoxelcount", "activevoxeldimensions", "background", "transform",
    )
    return {
        prim.attribValue("name"): {key: prim.intrinsicValue(key) for key in names}
        for prim in geo.prims()
    }


def compare(original, decoded):
    src = signatures(original)
    dst = signatures(decoded)
    verify(src.keys() == dst.keys() == {"density", "vel"}, f"Unexpected grids: {src.keys()}, {dst.keys()}")
    for field in src:
        for key, left in src[field].items():
            right = dst[field][key]
            if key == "transform":
                verify(all(math.isclose(a, b, abs_tol=1e-9) for a, b in zip(left, right)),
                       f"{field}: changed {key}: {left} != {right}")
            else:
                verify(left == right, f"{field}: changed {key}: {left} != {right}")
    return {field: settings["activevoxelcount"] for field, settings in dst.items()}


def press_save(node, expected):
    start = time.perf_counter()
    node.parm("save").pressButton()
    status = node.parm("status").eval()
    verify(status == expected, f"{node.path()}: {status}, expected {expected}")
    return round(1000 * (time.perf_counter() - start), 3)


def set_range(node, start, end, increment):
    frame_range = node.parmTuple("frames")
    for component in frame_range:
        component.deleteAllKeyframes()
    frame_range.set((start, end, increment))


def modified(path):
    return path.stat().st_mtime_ns if path.exists() else None


def save_density_preview(original, decoded, frame, output):
    import matplotlib
    matplotlib.use("Agg")
    from matplotlib import pyplot as plt
    import numpy as np

    def density(geo):
        return next(prim for prim in geo.prims() if prim.attribValue("name") == "density")

    src, dst = density(original), density(decoded)
    bbox = src.activeVoxelBoundingBox()
    x0, y0, z0 = map(int, bbox.minvec())
    x1, y1, z1 = map(int, bbox.maxvec())

    def sample(prim, z):
        slab = hou.BoundingBox(x0, y0, z, x1, y1, z + 1)
        return np.array(prim.voxelRangeAsFloat(slab)).reshape(y1 - y0, x1 - x0)

    slices = np.linspace(z0, z1 - 1, 9, dtype=int)
    z = int(max(slices, key=lambda index: np.count_nonzero(sample(src, int(index)) > 0)))
    original_slice = sample(src, z)
    cached_slice = sample(dst, z)
    delta = np.abs(original_slice - cached_slice)
    scale = np.quantile(original_slice[original_slice > 0], 0.995)

    fig, axes = plt.subplots(1, 3, figsize=(12, 4.6), layout="constrained")
    fig.suptitle(f"TestVolume · Frame {frame:04d} · Density slice at Z = {z}", weight="semibold")
    for axis, header, values in zip(axes[:2], ("Source VDB", "SmallCache VDB · Balanced"), (original_slice, cached_slice)):
        density_map = axis.imshow(values, origin="lower", cmap="gray", vmin=0, vmax=scale)
        axis.set_title(header)
    error_map = axes[2].imshow(delta, origin="lower", cmap="magma", vmin=0, vmax=max(delta.max(), 1e-8))
    axes[2].set_title("Absolute difference")
    for axis in axes:
        axis.set_axis_off()
    fig.colorbar(density_map, ax=axes[:2], orientation="horizontal", shrink=0.7, label="Density")
    fig.colorbar(error_map, ax=axes[2], orientation="horizontal", shrink=0.85, label="Density error")
    fig.savefig(output / "density-comparison.png", dpi=165)
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("sample_dir", type=Path)
    parser.add_argument("output_dir", type=Path)
    parser.add_argument("--preview-frame", type=int)
    parser.add_argument("--full-sequence", action="store_true")
    args = parser.parse_args()
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    sample_dir = args.sample_dir.resolve()
    frames = sorted(sample_dir.glob("TestVolume_v1.*.vdb"))
    verify(len(frames) >= 5, "Need at least five TestVolume_v1 frames")
    last = int(frames[-1].stem.split(".")[-1])
    hip = output / "SmallCache_Demo.hiplc"
    hou.hipFile.clear(suppress_save_prompt=True)
    hou.hipFile.setName(hip.as_posix())
    hou.playbar.setFrameRange(1, last)
    hou.playbar.setPlaybackRange(1, 5)
    hou.setFrame(1)
    obj = hou.node("/obj").createNode("geo", "smallcache_demo")
    for child in obj.children():
        child.destroy()
    source = obj.createNode("file", "sample_vdb")
    relative = Path(os.path.relpath(sample_dir, output)).as_posix()
    source.parm("file").set(f"$HIP/{relative}/TestVolume_v1.$F4.vdb")
    cache = obj.createNode("smallcache_vdb", "sequence_cache")
    cache.setInput(0, source)
    cache.parm("file").set("$HIP/houdini-cache/sequence.$F4.smallvdb")
    verify(cache.parm("frame_mode").menuLabels() == ("Single Frame", "Frame Range"), "Frame modes missing")
    verify(cache.parmTuple("frames").eval() == (1, last, 1),
           f"Incorrect range defaults: {cache.parmTuple('frames').eval()}")
    verify(not cache.parm("loadfromdisk").eval(), "Cache should initially pass input through")
    compare(geometry(source), geometry(cache))

    writer = obj.createNode("smallcache_vdb", "single_frame")
    writer.setInput(0, source)
    writer.parm("file").set("$HIP/houdini-cache/single.$F4.smallvdb")
    writer.parm("overrides").set(1)
    writer.parm("field1").set("vel")
    writer.parm("fieldprecision1").set(3)
    hou.setFrame(2)
    single_time = press_save(writer, "Saved 1 frame")
    read = cache_reader(obj, "vdb", "read_cache")
    read.parm("file").set("$HIP/houdini-cache/single.0002.smallvdb")
    single_counts = compare(geometry(source), geometry(read))
    read.parm("gridpattern").set("vel")
    verify(list(signatures(geometry(read))) == ["vel"], "Reader grid filter failed")
    read.parm("reload").pressButton()
    verify(list(signatures(geometry(read))) == ["vel"], "Reload failed")
    read.parm("gridpattern").set("*")

    hou.setFrame(1)
    cache.parm("frame_mode").set(1)
    set_range(cache, 1, 5, 2)
    duplicate = output / "houdini-cache/duplicate.smallvdb"
    previous_duplicate = modified(duplicate)
    cache.parm("file").set("$HIP/houdini-cache/duplicate.smallvdb")
    cache.parm("save").pressButton()
    verify("unique Cache File" in cache.parm("status").eval(), "Duplicate path validation did not run")
    verify(modified(duplicate) == previous_duplicate, "Duplicate path wrote a partial cache")
    cache.parm("file").set("$HIP/houdini-cache/sequence.$F4.smallvdb")
    skipped = {output / f"houdini-cache/sequence.{frame:04d}.smallvdb": None for frame in (2, 4)}
    skipped = {path: modified(path) for path in skipped}
    range_time = press_save(cache, "Saved 3 frames")
    verify(cache.parm("loadfromdisk").eval() == 1, "Saving did not enable disk mode")
    cache.setInput(0, None)
    results = []
    for frame in (5, 1, 3):
        hou.setFrame(frame)
        started = time.perf_counter()
        restored = geometry(cache, force=True)
        load_ms = round(1000 * (time.perf_counter() - started), 3)
        counts = compare(geometry(source), restored)
        native = sample_dir / f"TestVolume_v1.{frame:04d}.vdb"
        encoded = output / f"houdini-cache/sequence.{frame:04d}.smallvdb"
        results.append({
            "frame": frame, "native_bytes": native.stat().st_size, "smallvdb_bytes": encoded.stat().st_size,
            "smallvdb_load_ms": load_ms, "active_voxels": counts,
        })
    for path, previous in skipped.items():
        verify(modified(path) == previous, "Frame increment was ignored")
    cache.setInput(0, source)
    if args.preview_frame is not None:
        frame = args.preview_frame
        verify(1 <= frame <= last, "Preview frame is outside the input sequence")
        late_writer = obj.createNode("smallcache_vdb", "preview_writer")
        late_writer.setInput(0, source)
        late_writer.parm("file").set("$HIP/houdini-cache/preview.$F4.smallvdb")
        hou.setFrame(frame)
        press_save(late_writer, "Saved 1 frame")
        late_reader = cache_reader(obj, "vdb", "preview_frame")
        late_reader.parm("file").set(f"$HIP/houdini-cache/preview.{frame:04d}.smallvdb")
        original = geometry(source)
        decoded = geometry(late_reader)
        compare(original, decoded)
        save_density_preview(original, decoded, frame, output)
        late_writer.destroy()
    hou.setFrame(3)
    end = last if args.full_sequence else 5
    if args.full_sequence:
        verify(len(frames) == last, "The sample sequence must be contiguous and start at frame 1")
    set_range(cache, 1, end, 1)
    full_save_ms = press_save(cache, f"Saved {end} frames")
    hou.playbar.setPlaybackRange(1, end)
    if args.full_sequence:
        with (output / "sequence.csv").open("w", newline="", encoding="utf-8") as report:
            rows = csv.writer(report)
            rows.writerow(("frame", "native_bytes", "smallvdb_bytes", "native_ms", "smallvdb_ms",
                           "density_active", "vel_active"))
            for frame in range(1, end + 1):
                hou.setFrame(frame)
                start = time.perf_counter()
                native = geometry(source, force=True)
                load_native = (time.perf_counter() - start) * 1000
                start = time.perf_counter()
                compressed = geometry(cache, force=True)
                load_compressed = (time.perf_counter() - start) * 1000
                counts = compare(native, compressed)
                rows.writerow((frame, frames[frame - 1].stat().st_size,
                               (output / f"houdini-cache/sequence.{frame:04d}.smallvdb").stat().st_size,
                               round(load_native, 3), round(load_compressed, 3),
                               counts["density"], counts["vel"]))
                report.flush()
        hou.setFrame(end)
    cache.setDisplayFlag(True)
    cache.setRenderFlag(True)
    cache.setCurrent(True, clear_all_selected=True)
    obj.layoutChildren()
    hou.hipFile.save()
    report = {
        "houdini": hou.applicationVersionString(), "single_frame": 2, "single_save_ms": single_time,
        "single_active_voxels": single_counts, "range_save_ms": range_time, "range_playback": results,
        "demo_frame_count": end, "demo_save_ms": full_save_ms,
    }
    (output / "houdini-results.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
