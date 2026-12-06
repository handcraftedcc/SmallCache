"""Run a snapshot of a SmallCache write node in a Houdini background process."""

from dataclasses import dataclass
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

import hou


@dataclass
class Job:
    directory: Path
    process: subprocess.Popen
    node: hou.OpNode
    completion_seen: bool = False


_jobs = {}
_watching = False
_next_poll = 0.0


def _set_ui(node, message, active=False, resumable=False):
    for name, value in (("background_status", message), ("background_active", int(active)),
                        ("background_resumable", int(resumable))):
        parm = node.parm(name)
        if parm.eval() != value:
            parm.set(value)


def _read(path):
    for attempt in range(6):
        try:
            return json.loads(path.read_text(encoding="utf-8"))
        except PermissionError:
            # Windows can briefly deny access while the worker replaces the progress file.
            if attempt == 5:
                raise
            time.sleep(0.025)


def _write(path, state):
    pending = path.with_suffix(".tmp")
    pending.write_text(json.dumps(state), encoding="utf-8")
    for attempt in range(6):
        try:
            pending.replace(path)
            return
        except PermissionError:
            if attempt == 5:
                raise
            time.sleep(0.025)


def _state(directory):
    return _read(directory / "progress.json")


def _frame_path(node, frame):
    return Path(os.path.abspath(node.parm("file").evalAtFrame(frame)))


def _plan(node):
    if not node.inputs() or node.inputs()[0] is None:
        raise ValueError("Connect a source before saving")
    extension = ".smallgeo" if node.type().name().startswith("smallcache_geo") else ".smallvdb"
    if node.parm("frame_mode").eval() == 0:
        frames = (hou.frame(),)
    else:
        first, end, step = node.parmTuple("frames").eval()
        if first > end or step <= 0 or first < -1000000000 or end > 1000000000:
            raise ValueError("Frame Range requires Start ≤ End and a positive Increment")
        frames = range(first, end + 1, step)
    outputs = []
    unique = set()
    for frame in frames:
        path = _frame_path(node, frame)
        if path.suffix.lower() != extension:
            raise ValueError(f"Cache File must end in {extension}")
        key = os.path.normcase(str(path))
        if key in unique:
            raise ValueError(f"Frame Range requires a unique Cache File per frame, such as $OS.$F4{extension}")
        unique.add(key)
        outputs.append((frame, str(path)))
    return outputs


def _discard(directory):
    for name in ("scene.hip", "scene.hiplc", "scene.hipnc", "job.json", "job.tmp",
                 "progress.json", "progress.tmp", "stop", "worker.log"):
        (directory / name).unlink(missing_ok=True)
    directory.rmdir()


def _check_conflicts(outputs):
    keys = {os.path.normcase(path) for _, path in outputs}
    for job in _jobs.values():
        if job.process.poll() is not None:
            continue
        running = _read(job.directory / "job.json")["outputs"]
        if any(os.path.normcase(path) in keys for _, path in running):
            raise RuntimeError("Another background save is using one of these cache files")


def _spawn(directory, node):
    executable = Path(hou.expandString("$HFS")) / "bin" / ("hython.exe" if os.name == "nt" else "hython")
    (directory / "stop").unlink(missing_ok=True)
    state = _state(directory)
    state.update(phase="running", error="")
    _write(directory / "progress.json", state)
    with (directory / "worker.log").open("ab") as log:
        process = subprocess.Popen([str(executable), str(Path(__file__).resolve()), str(directory)],
                                   stdout=log, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
    _jobs[node.sessionId()] = Job(directory, process, node)
    refresh(node)
    _watch()


def start(node):
    current = _jobs.get(node.sessionId())
    if current and current.process.poll() is None:
        return
    directory = None
    try:
        outputs = _plan(node)
        _check_conflicts(outputs)
        original = Path(hou.hipFile.path()).resolve()
        directory = Path(tempfile.mkdtemp(prefix="smallcache-job-"))
        snapshot = directory / ("scene" + original.suffix)
        # mwrite -n keeps the name and saved state of the open scene.
        quoted = snapshot.as_posix()
        for character in ('"', '$', '`'):
            quoted = quoted.replace(character, "\\" + character)
        _, error = hou.hscript(f'mwrite -n "{quoted}"')
        if not snapshot.is_file():
            raise RuntimeError(error.strip() or "Could not save a background copy of the Houdini scene")
        _write(directory / "job.json", {"node": node.path(), "outputs": outputs,
                                        "scene": str(snapshot), "original_scene": str(original)})
        _write(directory / "progress.json", {"phase": "queued", "total": len(outputs),
                                             "completed": {}, "error": ""})
        _spawn(directory, node)
    except (OSError, ValueError, RuntimeError, hou.Error) as error:
        if directory is not None:
            _discard(directory)
        _set_ui(node, str(error), resumable=bool(current and _state(current.directory)["phase"] != "complete"))
        return
    if current:
        _discard(current.directory)


def cancel(node):
    job = _jobs.get(node.sessionId())
    if job and job.process.poll() is None:
        (job.directory / "stop").touch()
        refresh(node)


def resume(node):
    job = _jobs.get(node.sessionId())
    if not job or job.process.poll() is None:
        return
    if _state(job.directory)["phase"] == "complete":
        return
    try:
        _check_conflicts(_read(job.directory / "job.json")["outputs"])
        _spawn(job.directory, node)
    except (OSError, RuntimeError) as error:
        _set_ui(node, str(error), resumable=True)


def refresh(node):
    job = _jobs.get(node.sessionId())
    if not job:
        return
    state = _state(job.directory)
    active = job.process.poll() is None
    completed = len(state["completed"])
    suffix = f"{completed}/{state['total']} frames"
    phase = state["phase"]
    if active:
        message = ("Stopping after the current frame" if (job.directory / "stop").exists() else "Saving")
        _set_ui(node, f"{message} · {suffix}", active=True)
    elif phase == "complete":
        _set_ui(node, f"Saved {suffix}")
        if not job.completion_seen:
            job.completion_seen = True
            load = node.parm("loadfromdisk")
            if load is not None:
                frame = hou.frame()
                path = _frame_path(node, frame)
                outputs = _read(job.directory / "job.json")["outputs"]
                if any(abs(frame - saved_frame) < 1e-8 and path == Path(saved_path)
                       for saved_frame, saved_path in outputs):
                    load.set(1)
                    node.parm("reload").pressButton()
    elif phase == "cancelled":
        _set_ui(node, f"Stopped · {suffix}", resumable=True)
    else:
        error = state["error"] or f"Worker exited with code {job.process.returncode}"
        _set_ui(node, f"{error} · {suffix}", resumable=True)
    return state


def _watch():
    global _watching
    if hou.isUIAvailable() and not _watching:
        hou.ui.addEventLoopCallback(_poll)
        _watching = True


def _poll():
    global _watching, _next_poll
    now = time.monotonic()
    if now < _next_poll:
        return
    _next_poll = now + 0.25
    for key, job in list(_jobs.items()):
        try:
            refresh(job.node)
        except hou.ObjectWasDeleted:
            if job.process.poll() is None:
                (job.directory / "stop").touch()
            else:
                del _jobs[key]
                _discard(job.directory)
    active = any(job.process.poll() is None for job in _jobs.values())
    if not active:
        hou.ui.removeEventLoopCallback(_poll)
        _watching = False


def _signature(path):
    if not path.is_file():
        return None
    info = path.stat()
    return [info.st_size, info.st_mtime_ns]


def _worker(directory):
    config = _read(directory / "job.json")
    progress_path = directory / "progress.json"
    state = _read(progress_path)
    try:
        hou.hipFile.load(config["scene"], suppress_save_prompt=True)
        hou.hipFile.setName(config["original_scene"])
        node = hou.node(config["node"])
        if node is None:
            raise RuntimeError("The SmallCache node is missing from the saved scene")
        node.parm("background_active").set(0)
        node.parm("background_frameonly").set(1)
        for frame, expected in config["outputs"]:
            if (directory / "stop").exists():
                state["phase"] = "cancelled"
                break
            hou.setFrame(frame)
            path = _frame_path(node, frame)
            if path != Path(expected):
                raise RuntimeError(f"Cache File changed while preparing frame {frame:g}")
            key = str(frame)
            if key in state["completed"] and state["completed"][key] == _signature(path):
                # Replay upstream simulation as needed while keeping the completed output.
                node.cook(force=True)
                if node.errors():
                    raise RuntimeError("; ".join(node.errors()))
                continue
            state["completed"].pop(key, None)
            node.parm("save").pressButton()
            status = node.parm("status").eval()
            if status != "Saved 1 frame":
                raise RuntimeError(f"Frame {frame:g} · {status}")
            signature = _signature(path)
            if signature is None:
                raise RuntimeError(f"Frame {frame:g} · Cache File is missing after save")
            state["completed"][key] = signature
            _write(progress_path, state)
        else:
            state["phase"] = "complete"
    except Exception as error:
        state.update(phase="failed", error=str(error))
        raise
    finally:
        _write(progress_path, state)


if __name__ == "__main__":
    _worker(Path(sys.argv[1]))
