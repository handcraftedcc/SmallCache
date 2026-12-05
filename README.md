# SmallCache

SmallCache is a CPU cache for Houdini geometry and VDB volumes. Each frame has its own file, so you can scrub or load frames in any order.

## Houdini workflow

Open the SOP Tab menu and choose **SmallCache VDB** or **SmallCache Geo**. Both nodes pass through the input, save caches, and switch to **Load from Disk** for playback. You can also create either node with no input and enable **Load from Disk** to open an existing cache. **Reload Cache** rereads the file. Encode and Decode node types are hidden from the menu and remain available to existing scenes.

Pick **Single Frame** for the current frame or **Frame Range** for an inclusive range with a custom increment. Use a frame token such as `$F4` in the file path for a range. The combined cache node switches to disk playback after a successful save if it wrote the current frame.

**Save in Background** cooks a snapshot of the scene in a separate Houdini process. **Cancel** stops between frames, and **Resume** continues the snapshot while retaining completed files. Resume cooks through completed frames so dependent simulations can rebuild their state.

### SmallCache Geo

Use `.fcache` for point clouds, polygon meshes such as fluid surfaces, and polygonal curves. Geometry topology and ordering, attribute definitions, groups, and data outside the numeric codec are stored using Houdini's native geometry serialization. Geometry with other primitive types, including packed geometry, uses Houdini's native serialization for the whole frame.

**Lossless** is the default. Choose a lossy preset to quantize Float32 point positions within a maximum Euclidean error in Houdini units. Enable **Set Position Error** to change the preset's limit. A limit of zero keeps positions exact. **Custom** also exposes the default attribute error and secondary compression.

**Quantize Attributes** applies the preset's default absolute error to additional Float32 tuples that match a Houdini wildcard pattern. **Attribute Overrides** lets you target point, vertex, primitive, or detail attributes by pattern and select **Lossless**, **Absolute Error**, or **Relative Error**. The first matching override wins, followed by the general pattern. Relative error is a percentage of each original component's magnitude. A 1% limit allows an error of 0.2 on a value of −20 and keeps zero exact.

Point `P` uses the position setting. Integer IDs, the attribute named `id`, Float64 values, strings, and arrays stay exact in all presets. The encoder verifies the decoded values against the selected limits and uses exact storage for blocks that need it. The cache records vertex numbering when it differs from primitive traversal order.

| Preset | Max position error | Max matched attribute component error | Secondary compression |
| --- | ---: | ---: | --- |
| Lossless | 0 | 0 | Zstandard |
| Fast | 0.001 | 0.001 | LZ4 |
| Production | 0.0001 | 0.0001 | LZ4 |
| Balanced | 0.001 | 0.001 | Zstandard |
| Compact | 0.005 | 0.005 | Zstandard |
| Preview | 0.025 | 0.025 | LZ4 |

The [Geo format specification](docs/geo_format_spec.md) describes the container. Cache sizes and speed depend on the geometry and the allowed error. Use the benchmark command below to compare a frame with native `.bgeo.sc`.

#### Experimental Geometry

Enable **Experimental Geometry** on **SmallCache Geo**, choose your error limits, and save to a `.fcache` path. The mode supports triangles, quads, n-gons, open polygons, and point clouds, including mixed polygon sizes. It preserves point numbers, connectivity, topology, groups, and attribute definitions. Only numeric values allowed by the selected tolerances can change. Each frame is independently readable.

Polygon meshes can store point references separately and reuse quantized vertex UVs across corners while preserving seams. The encoder compares spatial and original point ordering for point clouds and includes the inverse ordering cost in its choice. Exact position settings and data outside the experimental streams use the standard cache representation. Edge groups and special primitives use native connectivity.

The CLI accepts `smallcache geo encode input.bgeo.sc output.fcache --preset compact --experimental`. The reader detects the experimental `.fcache` layout automatically.

Earlier `.scgeo-probe` frames can also be opened with **Experimental Geometry** and **Load from Disk** enabled.

The HDK-linked CLI also supports `smallcache geo decode input.scgeo-probe output.bgeo.sc --experimental`.

### SmallCache VDB

Use `.fvdb` for float32 scalar and vector VDB grids. **Grid Pattern** filters fields with Houdini wildcards. Compression presets control the per-component error budget. **Custom** exposes adaptive error tolerances or fixed 4-, 8-, and 16-bit precision. **Per-Grid Overrides** applies the first matching precision rule. **Lossless** stores active values exactly, and float level sets use that mode automatically. Grid metadata, transforms, active masks, tiles, backgrounds and inactive values are preserved, along with primitive attributes Houdini can map to VDB grid metadata.

**Codec** selects Quantization, ZFP Fixed Rate, ZFP Fixed Accuracy, or Haar Wavelet. ZFP takes a rate per voxel or an absolute error in field units. Haar checks the preset's absolute and relative tolerances against the reconstructed active values. A fixed-precision per-grid override uses quantization for that grid, or raw values for Lossless.

**Secondary Compression** defaults to **LZ4**. Choose **Zstandard** for smaller files with the same decoded values and topology, or **None** to store the chunks directly. Zstandard requires a reader that supports [the VDB 1.2 format](docs/format_spec.md).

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

When upgrading an existing FastVDB installation, remove its package file and move the old FastVDB DSO out of Houdini's search path. SmallCache recognizes the original SOP type names in saved scenes and reads existing `.fvdb` files. The `fvdb` command also remains available.

The build fetches and statically links [LLNL ZFP 1.0.1](https://github.com/LLNL/zfp/releases/tag/1.0.1). For an offline build, configure with `-DFETCHCONTENT_SOURCE_DIR_FASTVDB_ZFP=<path-to-extracted-zfp-1.0.1>`. The Houdini build uses bundled OpenVDB, oneTBB and C-Blosc with LZ4 and Zstandard. For a standalone build configure with `-DSMALLCACHE_HOUDINI=OFF` and provide these dependencies. Geo container inspection works in the standalone build. Geo encode, decode, and benchmarking use the Houdini adapter.

## Command line and verification

```powershell
$env:PATH = "$hfs/bin;$env:PATH"
ctest --test-dir build -C Release --output-on-failure

build/Release/smallcache.exe geo encode input.bgeo.sc output.fcache --preset balanced --attributes 'v'
build/Release/smallcache.exe geo encode input.bgeo.sc output.fcache --preset compact --position-error 0 --attribute-relative point:v 1 --keep-attribute vertex:uv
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

The VDB Houdini test saves a demo scene and JSON report. Add `--full-sequence` to report per-frame timings or `--preview-frame 48` to render a density slice comparison. The tests in `tests/houdini_transform_codecs.py` and `tests/houdini_background.py` verify VDB codec selection and background save/resume.
