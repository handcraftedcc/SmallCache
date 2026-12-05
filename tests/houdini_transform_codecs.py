"""Verify the selectable codecs through the Houdini write and read SOPs."""

import argparse
import csv
import os
from pathlib import Path
import time

import hou

from houdini_roundtrip import compare, geometry, press_save, verify


MODES = (
    ("balanced", "Balanced", 0, None),
    ("zfp_rate", "ZFP · 4 bits", 1, ("zfp_rate", 4)),
    ("zfp_accuracy", "ZFP · 0.01 error", 2, ("zfp_accuracy", 0.01)),
    ("haar", "Haar · Balanced", 3, None),
)


def density(geometry):
    return next(prim for prim in geometry.prims() if prim.attribValue("name") == "density")


def plot_slices(frame, source, volumes, output):
    import matplotlib
    matplotlib.use("Agg")
    from matplotlib import pyplot as plt
    from matplotlib.colors import LogNorm
    import numpy as np

    bbox = source.activeVoxelBoundingBox()
    x0, y0, z0 = map(int, bbox.minvec())
    x1, y1, z1 = map(int, bbox.maxvec())

    def sample(prim, z):
        slab = hou.BoundingBox(x0, y0, z, x1, y1, z + 1)
        return np.asarray(prim.voxelRangeAsFloat(slab)).reshape(y1 - y0, x1 - x0)

    slices = np.linspace(z0, z1 - 1, 9, dtype=int)
    z = int(max(slices, key=lambda index: np.count_nonzero(sample(source, int(index)) > 0)))
    reference = sample(source, z)
    images = [reference] + [sample(prim, z) for _, prim in volumes]
    errors = [np.abs(samples - reference) for samples in images[1:]]
    density_scale = np.quantile(reference[reference > 0], 0.995)
    error_scale = max(1e-4, max(err.max() for err in errors))

    figure, axes = plt.subplots(2, len(images), figsize=(14, 6.5), layout="constrained")
    figure.suptitle(f"TestVolume · Frame {frame:04d} · Density slice at Z = {z}", weight="semibold")
    for axis, title, samples in zip(axes[0], ["Source VDB", *(title for title, _ in volumes)], images):
        density_map = axis.imshow(samples, origin="lower", cmap="gray", vmin=0, vmax=density_scale)
        axis.set_title(title)
        axis.set_axis_off()
    axes[1][0].set_axis_off()
    axes[1][0].text(0.5, 0.5, "Absolute density error\nShared logarithmic scale",
                    ha="center", va="center", transform=axes[1][0].transAxes)
    for axis, error in zip(axes[1][1:], errors):
        error_map = axis.imshow(np.where(error > 0, np.maximum(error, 1e-5), np.nan),
                                origin="lower", cmap="magma", norm=LogNorm(1e-5, error_scale))
        axis.set_facecolor("black")
        error_map.cmap.set_bad("black")
        axis.set_axis_off()
    figure.colorbar(density_map, ax=axes[0], orientation="vertical", label="Density", shrink=0.86)
    figure.colorbar(error_map, ax=axes[1], orientation="vertical", label="Absolute error", shrink=0.86)
    figure.savefig(output / "codec-comparison.png", dpi=150)
    plt.close(figure)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("sample_dir", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    source_path = Path(os.path.relpath(args.sample_dir.resolve(), output)).as_posix()
    source_files = sorted(args.sample_dir.glob("TestVolume_v1.*.vdb"))
    frames = [int(source_files[index].stem.rsplit(".", 1)[1]) for index in (0, len(source_files) - 1)]
    hou.hipFile.clear(suppress_save_prompt=True)
    hou.hipFile.setName((output / "FastVDB_Codecs.hiplc").as_posix())
    hou.playbar.setFrameRange(*frames)
    hou.playbar.setPlaybackRange(frames[-1], frames[-1])
    obj = hou.node("/obj").createNode("geo", "fastvdb_codecs")
    source = obj.createNode("file", "source_vdb")
    source.parm("file").set(f"$HIP/{source_path}/TestVolume_v1.$F4.vdb")
    writers, readers = {}, {}
    for key, _, mode, setting in MODES:
        writer = obj.createNode("smallcache_vdb_encode", f"write_{key}")
        writer.setInput(0, source)
        writer.parm("codec").set(mode)
        if setting:
            writer.parm(setting[0]).set(setting[1])
        file = f"$HIP/codec-cache/{key}.$F4.fvdb"
        writer.parm("file").set(file)
        reader = obj.createNode("smallcache_vdb_decode", key)
        reader.parm("file").set(file)
        writers[key], readers[key] = writer, reader
    verify(writers["balanced"].parm("codec").menuItems() ==
           ("quantization", "zfp_rate", "zfp_accuracy", "wavelet"), "Houdini codec menu is incomplete")

    with (output / "houdini-codecs.csv").open("w", newline="", encoding="utf-8") as report:
        rows = csv.writer(report)
        rows.writerow(("mode", "frame", "bytes", "sop_save_ms", "sop_load_ms", "density_active", "vel_active"))
        for frame in frames:
            hou.setFrame(frame)
            original = geometry(source)
            for key, _, mode, _ in MODES:
                save_ms = press_save(writers[key], "Saved 1 frame")
                start = time.perf_counter()
                decoded = geometry(readers[key], force=True)
                load_ms = (time.perf_counter() - start) * 1000
                counts = compare(original, decoded)
                path = output / f"codec-cache/{key}.{frame:04d}.fvdb"
                with path.open("rb") as cache:
                    header = cache.read(8)
                verify(header == b"FVDB\x01\x00" + bytes((int(mode != 0), 0)),
                       f"{key}: wrong FVDB file version")
                rows.writerow((key, frame, path.stat().st_size, save_ms, round(load_ms, 3),
                               counts["density"], counts["vel"]))
                print(f"Verified {key} on frame {frame}", flush=True)

    plot_slices(frames[-1], density(geometry(source)),
                [(label, density(geometry(readers[key]))) for key, label, _, _ in MODES], output)
    readers["zfp_accuracy"].setDisplayFlag(True)
    readers["zfp_accuracy"].setRenderFlag(True)
    readers["zfp_accuracy"].setCurrent(True, clear_all_selected=True)
    obj.layoutChildren()
    hou.hipFile.save()


if __name__ == "__main__":
    main()
