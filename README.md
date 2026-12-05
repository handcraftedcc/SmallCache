# FastVDB

FastVDB is a CPU cache for Houdini VDB volumes. It stores each frame in its own `.fvdb` file, so the timeline can read frames in any order. The cache supports float32 scalar and vector grids, including fields with negative values or values outside 0–1.

## Houdini workflow

Find the nodes under **Volume ▸ FastVDB** in the SOP Tab menu.

- **FastVDB File Cache** passes through the input until **Load from Disk** is enabled. Pick **Single Frame** to save the current frame or **Frame Range** to save an inclusive interval with a custom increment. Use a frame token such as `$F4` in the range file path. A successful save switches the node to disk mode when it cached the current frame.
- **FastVDB Write** offers the same save controls with a pass-through geometry output.
- **FastVDB Read** loads a cache or a `$F4` sequence without an upstream input. **Reload Cache** forces a fresh disk read.

**Save in Background** cooks a snapshot of the current scene in a separate Houdini process. Progress is shown on the node. **Cancel** stops after the current frame, and **Resume** continues that snapshot in the same Houdini session while retaining completed files. Resume cooks the upstream simulation as it walks completed frames so dependent simulation state can be rebuilt.

Use **Grid Pattern** to select fields with Houdini wildcards. Compression presets control the per-component error budget. **Custom** exposes adaptive error tolerances or fixed 4-, 8-, and 16-bit precision. **Per-Grid Overrides** applies the first matching precision rule for a field. **Lossless** stores active values exactly, and float level sets use that mode automatically. Grid metadata, transforms, active masks, tiles, backgrounds, and inactive values are preserved. The SOPs also round-trip primitive attributes that Houdini can map to VDB grid metadata.

**Codec** selects Quantization, ZFP Fixed Rate, ZFP Fixed Accuracy, or Haar Wavelet. Quantization remains the default. ZFP takes a rate per voxel or an absolute error in field units. Haar uses the preset's absolute and relative tolerances and checks the reconstructed active values before keeping a wavelet block. A fixed-precision per-grid override uses quantization for that grid, or raw values for Lossless.

**Secondary Compression** defaults to **LZ4**. Choose **Zstandard** for smaller files with the same decoded values and topology, or **None** to store the chunks directly. This setting works with every value codec and with both frame modes. Zstandard caches require a reader that supports FastVDB 1.2.

## Build and launch on Windows

Use CMake, the MSVC v143 x64 toolset, and the HDK from the Houdini build where you intend to load the plugin. The first build was verified with Houdini 22.0.508.

```powershell
$hfs = 'C:/Program Files/Side Effects Software/Houdini 22.0.508'
cmake -S . -B build -A x64 -T v143 "-DHoudini_DIR=$hfs/toolkit/cmake"
cmake --build build --config Release

$repo = (Get-Location).Path.Replace('\', '/')
$env:HOUDINI_PACKAGE_DIR = $repo
& "$hfs/bin/houdinifx.exe"
```

The build places the plugin in `dso/FastVDB.dll`. Launch Houdini with the package directory above so it discovers the repository's `FastVDB.json`. For a persistent installation, copy the JSON into your versioned Houdini `packages` directory and set `FASTVDB` in that copy to the absolute repository path.

The build fetches and statically links [LLNL ZFP 1.0.1](https://github.com/LLNL/zfp/releases/tag/1.0.1). For an offline build, configure with `-DFETCHCONTENT_SOURCE_DIR_FASTVDB_ZFP=<path-to-extracted-zfp-1.0.1>`. The Houdini build uses Houdini's bundled OpenVDB, oneTBB and C-Blosc, including its Zstandard support. FastVDB's codecs run on the CPU and require no CUDA toolkit or GPU runtime.

For a standalone build, configure with `-DFASTVDB_HOUDINI=OFF` and provide OpenVDB, oneTBB and C-Blosc with LZ4. Enable Zstandard in C-Blosc to read or write Zstandard caches.

## Command line and verification

```powershell
$env:PATH = "$hfs/bin;$env:PATH"
ctest --test-dir build -C Release --output-on-failure

build/Release/fvdb.exe encode input.vdb output.fvdb --bits 8
build/Release/fvdb.exe encode input.vdb zfp.fvdb --codec zfp --rate 4
build/Release/fvdb.exe encode input.vdb compact.fvdb --codec zfp --rate 1 --secondary zstd
build/Release/fvdb.exe encode input.vdb zfp-accuracy.fvdb --codec zfp --accuracy 0.01
build/Release/fvdb.exe encode input.vdb haar.fvdb --codec wavelet --rel 0.003
build/Release/fvdb.exe info output.fvdb
build/Release/fvdb.exe decode output.fvdb restored.vdb --grid density
build/Release/fvdb.exe benchmark input.vdb results.csv
build/Release/fvdb.exe profile output.fvdb 7

& "$hfs/bin/hython.exe" tests/houdini_roundtrip.py samples/TestVolume/v1 build/preview
```

The benchmark writes complete file sizes, end-to-end warm save/load times and active-value error metrics for native float32 VDB, native half-float VDB and FastVDB at the requested quality. The read profiler reports elapsed time and stage timings. Disk reads overlap leaf decoding, and worker timings sum across threads.

The Houdini test saves a demo scene and a JSON report. Add `--full-sequence` to verify every sample frame and write per-frame timings. Run `tests/houdini_sequence_preview.py` with that demo scene and an output directory to render paired opacity and velocity-shutter previews using Houdini VEX, NumPy, and Pillow. Add `--preview-frame 48` to the round-trip test for a single density slice comparison with Matplotlib.

Run `tests/houdini_transform_codecs.py` with the sample directory and an output directory to test all codec choices in Houdini. See the [format specification](docs/format_spec.md) for the version 1 layout.
