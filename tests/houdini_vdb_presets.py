"""Verify that SmallCache VDB presets fill in their visible settings and drive the saved cache."""

import argparse
from pathlib import Path

import hou

PRESETS = ("lossless", "high", "balanced", "compact", "preview", "draft")
CODECS = ("quantization", "wavelet")
EXPECTED = {
    "lossless": ("raw", 0.0, 0.0),
    "high": ("adaptive", 0.0000001, 0.0003),
    "balanced": ("adaptive", 0.000001, 0.003),
    "compact": ("adaptive", 0.00001, 0.015),
    "preview": ("adaptive", 0.00001, 0.03),
    "draft": ("adaptive", 0.00001, 0.06),
}


def set_preset(node, name):
    node.parm("preset").set(name)
    node.parm("preset").pressButton()


def close(a, b):
    return abs(a - b) <= 1e-6 * max(abs(b), 1e-12)


def save(node, path):
    node.parm("file").set(path.as_posix())
    node.parm("save").pressButton()
    assert node.parm("status").eval().startswith("Saved 1 frame"), node.parm("status").eval()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    output = args.directory.resolve()
    output.mkdir(parents=True, exist_ok=True)
    sample = Path(__file__).resolve().parent.parent / "samples" / "TestVolume" / "v1" / "TestVolume_v1.0001.vdb"

    hou.hipFile.clear(suppress_save_prompt=True)
    obj = hou.node("/obj").createNode("geo", "vdb_presets")
    source = obj.createNode("file", "source")
    source.parm("file").set(sample.as_posix())

    node = obj.createNode("smallcache_vdb", "presets")
    node.setInput(0, source)
    assert node.parm("preset").evalAsString() == "balanced"
    assert node.parm("secondary").evalAsString() == "zstd"
    assert [item for item in node.parm("preset").menuItems() if item != "custom"] == list(PRESETS)
    for name, (precision, absolute, relative) in EXPECTED.items():
        set_preset(node, name)
        assert node.parm("precision").evalAsString() == precision, name
        assert close(node.parm("absolute").eval(), absolute), (name, node.parm("absolute").eval())
        assert close(node.parm("relative").eval(), relative), (name, node.parm("relative").eval())
        assert node.parm("secondary").evalAsString() == "zstd", name
    set_preset(node, "compact")
    node.parm("relative").set(0.02)
    node.parm("relative").pressButton()
    assert node.parm("preset").evalAsString() == "custom"
    set_preset(node, "draft")
    node.parm("secondary").set("lz4")
    node.parm("secondary").pressButton()
    assert node.parm("preset").evalAsString() == "custom"
    set_preset(node, "balanced")
    node.parm("precision").set("q8")
    node.parm("precision").pressButton()
    assert node.parm("preset").evalAsString() == "custom"
    node.updateParmStates()
    assert not node.parm("precision").isHidden() and node.parm("absolute").isHidden()
    node.parm("codec").set("zfp_rate")
    node.updateParmStates()
    assert node.parm("precision").isHidden() and node.parm("preset").isDisabled()
    print("Presets fill in visible settings")

    # Every preset saves and loads with both codecs that use it, and each gives a different cache.
    node.parm("codec").set("quantization")
    reader = obj.createNode("smallcache_vdb", "reader")
    reader.parm("loadfromdisk").set(1)
    sizes = {}
    for preset in PRESETS:
        for codec in CODECS:
            node.parm("codec").set(codec)
            set_preset(node, preset)
            path = output / f"{preset}_{codec}.smallvdb"
            save(node, path)
            reader.parm("file").set(path.as_posix())
            reader.cook(force=True)
            assert not reader.errors() and reader.geometry().prims(), (preset, codec, reader.errors())
            sizes[preset, codec] = path.stat().st_size
    assert len(set(sizes.values())) >= len(sizes) - 1, sizes
    print("Preset caches:", ", ".join(f"{p}/{c} {size}" for (p, c), size in sizes.items()))
    print("SmallCache VDB preset checks passed")


if __name__ == "__main__":
    main()
