"""Exercise the background save buttons and resumable writes with Houdini."""

import argparse
from pathlib import Path
import time

import hou

import smallcache_jobs
from houdini_roundtrip import cache_reader, compare, geometry, set_range, verify


def wait_for(node, condition, seconds=90):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        state = smallcache_jobs.refresh(node)
        if state and condition(state):
            return state
        if state and state["phase"] == "failed":
            raise RuntimeError(state["error"])
        time.sleep(0.025)
    raise RuntimeError(f"Background save timed out: {node.parm('background_status').eval()}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("scene", type=Path)
    parser.add_argument("--codec", type=int, choices=range(4), default=0)
    args = parser.parse_args()
    source_scene = args.scene.resolve().as_posix()
    hou.hipFile.load(source_scene)
    obj = hou.node("/obj/smallcache_demo")
    source = obj.node("sample_vdb")
    node = obj.createNode("smallcache_vdb", "background_test")
    node.setInput(0, source)
    node.parm("codec").set(args.codec)
    if args.codec == 2:
        node.parm("zfp_accuracy").set(0.01)
    node.parm("file").set("$HIP/background-check/test.$F4.smallvdb")
    node.parm("frame_mode").set(1)
    set_range(node, 35, 48, 1)
    hou.setFrame(40)
    node.parm("background_save").pressButton()
    verify(hou.hipFile.path() == source_scene, "Background save changed the open scene path")
    verify(hou.frame() == 40, "Background save moved the current scene frame")
    wait_for(node, lambda state: bool(state["completed"]))
    verify(node.parm("background_active").eval(), "Background job ended before cancellation")
    node.parm("background_cancel").pressButton()
    state = wait_for(node, lambda state: state["phase"] == "cancelled" and not node.parm("background_active").eval())
    completed = dict(state["completed"])
    verify(0 < len(completed) < 14, "The cancelled job did not leave partial progress")
    verify(node.parm("background_resumable").eval(), "Cancel did not enable Resume")
    node.parm("background_resume").pressButton()
    state = wait_for(node, lambda state: state["phase"] == "complete" and not node.parm("background_active").eval())
    verify(len(state["completed"]) == 14, "Resume did not finish the requested range")
    verify(all(state["completed"][frame] == signature for frame, signature in completed.items()),
           "Resume overwrote a completed frame")
    reader = cache_reader(obj, "vdb", "background_read")
    reader.parm("file").set("$HIP/background-check/test.$F4.smallvdb")
    hou.setFrame(48)
    compare(geometry(source), geometry(reader))
    print(f"Cancelled after {len(completed)} frame(s). Resumed to 14/14 and preserved completed output.")


if __name__ == "__main__":
    main()
