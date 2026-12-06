# SmallCache

An experimental, open-source, and definitely vibe-coded solution to smaller file sizes when caching VDB and geometry sequences in Houdini.

SmallCache adds two SOPs, **SmallCache VDB** (`.smallvdb`) and **SmallCache Geo** (`.smallgeo`). They save one compressed file per frame and load it back on the CPU. Most of the compression is done by libraries that already ship with Houdini; [docs/compression.md](docs/compression.md) explains how it works.

## Install

There are no prebuilt binaries, so you build SmallCache for your Houdini version. It was tested with Houdini 22.0.508 on Windows, including Houdini Indie.

**With a coding agent**, such as Claude Code, paste this prompt:

```text
Build and install the SmallCache Houdini plugin for my Houdini version. Clone
https://github.com/handcraftedcc/FastVDB.git, then follow the "For agents" section of
BUILD.md in that repository.
```

**By hand**, follow [BUILD.md](BUILD.md).

## Use

1. In a SOP network, add **SmallCache VDB** or **SmallCache Geo** from the Tab menu, after the geometry you want to cache.
2. Set **Cache File**, using a frame token such as `$F4` for a frame range.
3. Choose a **Compression Preset**, then click **Save to Disk**, or **Save in Background** to keep working while it saves.
4. Turn on **Load from Disk** to play back the cache.

To read an existing cache, create either node without an input and turn on **Load from Disk**.

## Presets

Presets run from **Lossless** to **Draft**. Choosing one fills in the settings below it, and editing any of those switches the preset to **Custom**. Sizes are for one frame of the test scenes.

| Preset | Geo position error | Mesh (141 MB `.bgeo.sc`) | Particles (687 MB) | VDB relative error | Volume (89 MB `.vdb`) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Lossless | exact | 130 MB | 643 MB | exact | 97 MB |
| High Quality | 0.1 mm | 91 MB | 405 MB | 0.03% | 81 MB |
| Balanced | 1 mm | 68 MB | 292 MB | 0.3% | 43 MB |
| Compact | 5 mm | 55 MB | 214 MB | 1.5% | 38 MB |
| Preview | 2 cm | 49 MB | 172 MB | 3% | 33 MB |
| Draft | 10 cm | 39 MB | 104 MB | 6% | 19 MB |

Geo errors assume 1 Houdini unit is 1 metre. Geo defaults to Lossless, VDB to Balanced.

## Good to know

- **Quantize Attributes** (Geo) lists the attributes that presets may round, by default `Cd N uv rest v`. Everything else, including `id` and other integers, stays exact. Clear it to round only `P`.
- **Exclude Attributes** (Geo) leaves attributes out of the cache entirely, such as solver profiling data.
- **Predictive Encoding** (Geo) makes meshes 15–45% smaller but saves and loads about twice as slowly. It doesn't help particles.
- Level-set VDBs are always stored losslessly.
- In scripts, call `pressButton()` on `preset` after `set()` so the preset's values are applied.

## Command line

The build also produces `build/Release/smallcache.exe` for converting and comparing files. It needs Houdini's `bin` folder on `PATH`.

```powershell
smallcache geo encode input.bgeo.sc output.smallgeo --preset balanced
smallcache geo decode output.smallgeo restored.bgeo.sc
smallcache vdb encode input.vdb output.smallvdb
smallcache vdb benchmark input.vdb results.csv
```

Run `smallcache geo` or `smallcache vdb` without arguments for all options.

## More

- [docs/compression.md](docs/compression.md): how the compression works, what every setting does, and how the numbers were measured
- [BUILD.md](BUILD.md): building, installing, and running the tests
- [docs/geo_format_spec.md](docs/geo_format_spec.md) and [docs/vdb_format_spec.md](docs/vdb_format_spec.md): the file formats
