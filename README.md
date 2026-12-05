# SmallCache

SmallCache is a CPU cache for Houdini geometry and VDB volumes. Each frame has its own file, so you can scrub or load frames in any order.

## Houdini workflow

Open the SOP Tab menu and choose **SmallCache VDB** or **SmallCache Geo**. Both nodes pass through the input, save caches, and switch to **Load from Disk** for playback. You can also create either node with no input and enable **Load from Disk** to open an existing cache. **Reload Cache** rereads the file.

Pick **Single Frame** for the current frame or **Frame Range** for an inclusive range with a custom increment. Use a frame token such as `$F4` in the file path for a range. The combined cache node switches to disk playback after a successful save if it wrote the current frame.

**Save in Background** cooks a snapshot of the scene in a separate Houdini process. **Cancel** stops between frames, and **Resume** continues the snapshot while retaining completed files. Resume cooks through completed frames so dependent simulations can rebuild their state.

### SmallCache Geo

Use `.fcache` for point clouds, polygon meshes such as fluid surfaces, and polygonal curves. Geometry topology and ordering, attribute definitions, groups, and data outside the numeric codec are stored using Houdini's native geometry serialization. Geometry with other primitive types, including packed geometry, uses Houdini's native serialization for the whole frame.

**Compression Preset** sits at the top of the compression settings. Choosing a preset fills in **Max Position Error**, **Max Attribute Component Error**, and **Secondary Compression** with the values in the table below. All of these settings stay visible, and editing any of them switches the preset to **Custom**. **Lossless** is the default. Max Position Error quantizes Float32 point positions within a maximum Euclidean error in Houdini units. A limit of zero keeps positions exact. Scripts that set `preset` with `hou.Parm.set()` should also call `pressButton()` on it to apply the preset's values.

**Quantize Attributes** applies Max Attribute Component Error to additional Float32 and Float16 tuples that match a Houdini wildcard pattern. **Attribute Overrides** lets you target point, vertex, primitive, or detail attributes by pattern and select **Lossless**, **Absolute Error**, or **Relative Error**. The first matching override wins, followed by the general pattern. Relative error is a percentage of each original component's magnitude. A 1% limit allows an error of 0.2 on a value of −20 and keeps zero exact.

Point `P` uses the position setting. Integer attributes, including `id`, are compressed losslessly in all presets. Float16 attributes such as solver velocities keep their storage type, and lossy limits are checked after rounding to Float16. Float64 values, strings, and arrays stay exact in Houdini's native serialization. The encoder verifies the decoded values against the selected limits and uses exact storage for blocks that need it. The cache records vertex numbering when it differs from primitive traversal order.

| Preset | Max position error | Max matched attribute component error | Secondary compression |
| --- | ---: | ---: | --- |
| Lossless | 0 | 0 | Zstandard |
| Fast | 0.001 | 0.001 | LZ4 |
| Production | 0.0001 | 0.0001 | LZ4 |
| Balanced | 0.001 | 0.001 | Zstandard |
| Compact | 0.005 | 0.005 | Zstandard |
| Preview | 0.025 | 0.025 | LZ4 |

**Zstandard Level** (1–9, default 5) appears when Secondary Compression is Zstandard or Entropy (rANS), and sets the compression effort. Presets don't change it. Level 1 saves fastest. Higher levels give smaller files but save more slowly, and level 9 is very slow. Loading speed is about the same at every level. The CLI option is `--zstd-level`.

**Exclude Attributes** leaves attributes of any owner that match a Houdini wildcard pattern out of the cache, in every preset. Use it for data you don't need on playback, such as solver profiling dictionaries (for example `paradigm_profile`). Point `P` is always kept.

**Secondary Compression** also offers **Entropy (rANS)**. It keeps, per chunk, the smaller of a context-modelled rANS coder and Zstandard. It mainly helps the integer streams of **Experimental Geometry** (typically 1–3% smaller files than Zstandard) at the cost of slower encoding and decoding, so no preset uses it by default.

The [Geo format specification](docs/geo_format_spec.md) describes the container. Files use format version 1.0. Cache sizes and speed depend on the geometry and the allowed error. Use the benchmark command below to compare a frame with native `.bgeo.sc`.

#### Experimental Geometry

Enable **Experimental Geometry** on **SmallCache Geo**, choose your error limits, and save to a `.fcache` path. The mode supports triangles, quads, n-gons, open polygons, and point clouds, including mixed polygon sizes. It preserves point numbers, connectivity, topology, groups, and attribute definitions. Only numeric values allowed by the selected tolerances can change. Each frame is independently readable.

Polygon meshes store point references with an adjacency-based connectivity coder or a delta code, whichever is smaller for the frame, and predict positions and per-point UVs from neighbouring corners of each polygon. Quantized vertex UVs are reused across corners while preserving seams. The encoder compares spatial and original point ordering for point clouds and includes the inverse ordering cost in its choice. Exact position settings and data outside the experimental streams use the standard cache representation. Edge groups and special primitives use native connectivity.

The CLI accepts `smallcache geo encode input.bgeo.sc output.fcache --preset compact --experimental`. The reader detects the experimental `.fcache` layout automatically.

### SmallCache VDB

Use `.fvdb` for float32 scalar and vector VDB grids. **Grid Pattern** filters fields with Houdini wildcards. **Compression Preset** sits at the top of the compression settings and controls the per-component error budget. Choosing a preset fills in **Precision**, **Absolute Error**, and **Relative Error**, which stay visible, and editing any of them switches the preset to **Custom**. Precision can be adaptive error tolerances, fixed 4-, 8-, or 16-bit quantization, or Lossless. As on SmallCache Geo, scripts should call `pressButton()` on `preset` after setting it. **Per-Grid Overrides** applies the first matching precision rule. **Lossless** stores active values exactly, and float level sets use that mode automatically. Grid metadata, transforms, active masks, tiles, backgrounds and inactive values are preserved, along with primitive attributes Houdini can map to VDB grid metadata.

**Codec** selects Quantization, ZFP Fixed Rate, ZFP Fixed Accuracy, or Haar Wavelet. ZFP takes a rate per voxel or an absolute error in field units and ignores the preset. Haar supports Adaptive and Lossless precision and checks the absolute and relative tolerances against the reconstructed active values. A fixed-precision per-grid override uses quantization for that grid, or raw values for Lossless.

**Secondary Compression** defaults to **LZ4**. Choose **Zstandard** for smaller files with the same decoded values and topology, or **None** to store the chunks directly. The [VDB format specification](docs/format_spec.md) describes the container.

## Build and launch on Windows

Use CMake, MSVC v143 x64, and the HDK for the Houdini build where you intend to load the plugin. SmallCache was built with Houdini 22.0.508.

```powershell
$hfs = 'C:/Program Files/Side Effects Software/Houdini 22.0.508'
cmake -S . -B build -A x64 -T v143 "-DHoudini_DIR=$hfs/toolkit/cmake"
cmake --build build --config Release

$repo = (Get-Location).Path.Replace('\', '/')
$env:HOUDINI_PACKAGE_DIR = $repo
& "$hfs/bin/houdinifx.exe"
```

The build creates `dso/SmallCache.dll`. The package directory lets Houdini discover `SmallCache.json`. For a persistent installation, copy the JSON into your versioned Houdini `packages` directory and set `SMALLCACHE` in that copy to the absolute repository path.

The build fetches and statically links [LLNL ZFP 1.0.1](https://github.com/LLNL/zfp/releases/tag/1.0.1). For an offline build, configure with `-DFETCHCONTENT_SOURCE_DIR_FASTVDB_ZFP=<path-to-extracted-zfp-1.0.1>`. The Houdini build uses bundled OpenVDB, oneTBB and C-Blosc with LZ4 and Zstandard. For a standalone build configure with `-DSMALLCACHE_HOUDINI=OFF` and provide these dependencies. Geo container inspection works in the standalone build. Geo encode, decode, and benchmarking use the Houdini adapter.

## Command line and verification

```powershell
$env:PATH = "$hfs/bin;$env:PATH"
ctest --test-dir build -C Release --output-on-failure

build/Release/smallcache.exe geo encode input.bgeo.sc output.fcache --preset balanced --attributes 'v'
build/Release/smallcache.exe geo encode input.bgeo.sc output.fcache --preset compact --position-error 0 --attribute-relative point:v 1 --keep-attribute vertex:uv
build/Release/smallcache.exe geo encode input.bgeo.sc output.fcache --preset compact --experimental --secondary rans --exclude-attributes 'paradigm_*'
build/Release/smallcache.exe geo info output.fcache
build/Release/smallcache.exe geo decode output.fcache restored.bgeo.sc
build/Release/smallcache.exe geo benchmark input.bgeo.sc results.csv --preset balanced

build/Release/smallcache.exe vdb encode input.vdb output.fvdb --bits 8
build/Release/smallcache.exe vdb encode input.vdb compact.fvdb --codec zfp --rate 1 --secondary zstd
build/Release/smallcache.exe vdb decode output.fvdb restored.vdb --grid density
build/Release/smallcache.exe vdb info output.fvdb
build/Release/smallcache.exe vdb benchmark input.vdb vdb-results.csv
build/Release/smallcache.exe vdb profile output.fvdb 7

& "$hfs/bin/hython.exe" tests/houdini_geometry.py build/geo-check --background
& "$hfs/bin/hython.exe" tests/houdini_roundtrip.py samples/TestVolume/v1 build/preview
```

The Geo benchmark measures file size and end-to-end save/load time for one input frame. Geo Decode SOP restores interleaved vertex numbering inside Houdini. The CLI's export to BGEO follows Houdini's native vertex numbering when the BGEO is reopened. The VDB benchmark also measures active-value error against native float32 and half-float VDB. The VDB read profiler reports elapsed time and stage timings across worker threads.

The VDB Houdini test saves a demo scene and JSON report. Add `--full-sequence` to report per-frame timings or `--preview-frame 48` to render a density slice comparison. The tests in `tests/houdini_transform_codecs.py` and `tests/houdini_background.py` verify VDB codec selection and background save/resume, and `tests/houdini_vdb_presets.py build/vdb-presets` checks that VDB presets fill in their settings and save loadable caches.
