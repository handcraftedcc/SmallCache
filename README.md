# SmallCache

An experimental, open-source, and definitely vibe-coded solution to smaller file sizes when caching VDB and geometry sequences in Houdini.

SmallCache adds two SOPs, **SmallCache VDB** and **SmallCache Geo**, that save and load compressed caches on the CPU. Each frame has its own file, so you can scrub or load frames in any order. [How the compression works](#how-the-compression-works) explains what happens to your data; most of the heavy lifting is done by compression libraries that already ship with Houdini.

## Houdini workflow

Open the SOP Tab menu and choose **SmallCache VDB** or **SmallCache Geo**. Both nodes pass through the input, save caches, and switch to **Load from Disk** for playback. You can also create either node with no input and enable **Load from Disk** to open an existing cache. **Reload Cache** rereads the file.

Pick **Single Frame** for the current frame or **Frame Range** for an inclusive range with a custom increment. Use a frame token such as `$F4` in the file path for a range. The combined cache node switches to disk playback after a successful save if it wrote the current frame.

**Save in Background** cooks a snapshot of the scene in a separate Houdini process. **Cancel** stops between frames, and **Resume** continues the snapshot while retaining completed files. Resume cooks through completed frames so dependent simulations can rebuild their state.

### SmallCache Geo

Use `.smallgeo` for point clouds, polygon meshes such as fluid surfaces, and polygonal curves. Geometry topology and ordering, attribute definitions, groups, and data outside the numeric codec are stored using Houdini's native geometry serialization. Geometry with other primitive types, including packed geometry, uses Houdini's native serialization for the whole frame.

**Compression Preset** sits at the top of the compression settings. The presets run from **Lossless**, the default, to **Draft**, which gives the smallest files for blocking and layout where detail doesn't matter. Each menu label shows its position error, assuming 1 Houdini unit is 1 metre. Choosing a preset fills in **Max Position Error**, **Max Attribute Component Error**, and **Secondary Compression** with the values in the table below. All of these settings stay visible, and editing any of them switches the preset to **Custom**. Max Position Error quantizes Float32 point positions within a maximum Euclidean error in Houdini units. A limit of zero keeps positions exact. Scripts that set `preset` with `hou.Parm.set()` should also call `pressButton()` on it to apply the preset's values.

**Quantize Attributes** applies Max Attribute Component Error to Float32 and Float16 tuples that match a Houdini wildcard pattern. The default, `Cd N uv rest v`, covers colour, normals, UVs, rest positions, and velocity, so the presets reduce these as well as `P`. Clear it to keep every attribute other than `P` exact. **Attribute Overrides** lets you target point, vertex, primitive, or detail attributes by pattern and select **Lossless**, **Absolute Error**, or **Relative Error**. The first matching override wins, followed by the general pattern. Relative error is a percentage of each original component's magnitude. A 1% limit allows an error of 0.2 on a value of −20 and keeps zero exact.

Point `P` uses the position setting. Integer attributes, including `id`, are compressed losslessly in all presets. Float16 attributes such as solver velocities keep their storage type, and lossy limits are checked after rounding to Float16. Float64 values, strings, and arrays stay exact in Houdini's native serialization. The encoder verifies the decoded values against the selected limits and uses exact storage for blocks that need it. The cache records vertex numbering when it differs from primitive traversal order.

| Preset | Max position error | Max attribute component error | Mesh frame | Particle frame |
| --- | ---: | ---: | ---: | ---: |
| Lossless | 0 | 0 | 130 MB | 643 MB |
| High Quality | 0.0001 | 0.0001 | 91 MB | 405 MB |
| Balanced | 0.001 | 0.001 | 68 MB | 292 MB |
| Compact | 0.005 | 0.005 | 55 MB | 214 MB |
| Preview | 0.02 | 0.01 | 49 MB | 172 MB |
| Draft | 0.1 | 0.05 | 39 MB | 104 MB |

Every preset uses Zstandard. The sizes are for one frame of the test scenes, which are about 18 units across: a 4.7-million-point fluid mesh (141 MB as `.bgeo.sc`) and 26 million particles (687 MB), each with `P`, `rest`, `v`, and `Cd`. Each frame saves in 2.5–5 seconds and loads in 2.5–4.5 seconds at every preset. **Predictive Encoding** (below) makes mesh frames smaller still but saves and loads more slowly, so no preset turns it on.

**Zstandard Level** (1–9, default 5) appears when Secondary Compression is Zstandard or Entropy (rANS), and sets the compression effort. Presets don't change it. Level 1 saves fastest. Higher levels give smaller files but save more slowly, and level 9 is very slow. Loading speed is about the same at every level. The CLI option is `--zstd-level`.

**Exclude Attributes** leaves attributes of any owner that match a Houdini wildcard pattern out of the cache, in every preset. Use it for data you don't need on playback, such as solver profiling dictionaries (for example `paradigm_profile`). Point `P` is always kept.

**Secondary Compression** also offers **Entropy (rANS)**. It keeps, per chunk, the smaller of a context-modelled rANS coder and Zstandard. It mainly helps the integer streams of **Predictive Encoding** (typically 1–3% smaller files than Zstandard) at the cost of slower encoding and decoding, so no preset uses it by default.

The [Geo format specification](docs/geo_format_spec.md) describes the container. Files use format version 1.0. Cache sizes and speed depend on the geometry and the allowed error. Use the benchmark command below to compare a frame with native `.bgeo.sc`.

#### Predictive Encoding

Enable **Predictive Encoding** on **SmallCache Geo** to code polygon meshes from their own structure. On the test mesh frame it made the cache 15% smaller at Lossless (110 MB instead of 130 MB) and 35–45% smaller with a position error (for example 47 MB instead of 68 MB at Balanced). Saving and loading take about twice as long, so it suits final caches more than caches you rewrite often. Point clouds gain little or nothing. The mode supports triangles, quads, n-gons, open polygons, and point clouds, including mixed polygon sizes. It preserves point numbers, connectivity, topology, groups, and attribute definitions. Only numeric values allowed by the selected tolerances can change. Each frame is independently readable.

Polygon meshes store point references with an adjacency-based connectivity coder or a delta code, whichever is smaller for the frame, and predict positions and per-point UVs from neighbouring corners of each polygon. Quantized vertex UVs are reused across corners while preserving seams. The encoder compares spatial and original point ordering for point clouds and includes the inverse ordering cost in its choice. Exact position settings and data outside the predictive streams use the standard cache representation. Edge groups and special primitives use native connectivity.

The CLI accepts `smallcache geo encode input.bgeo.sc output.smallgeo --preset compact --predictive`. The reader detects the predictive `.smallgeo` layout automatically.

### SmallCache VDB

Use `.smallvdb` for float32 scalar and vector VDB grids. **Grid Pattern** filters fields with Houdini wildcards. **Compression Preset** sits at the top of the compression settings and controls the per-component error budget. The presets run from **Lossless** to **Draft**, and each label shows its relative error. **Balanced** is the default. Choosing a preset fills in **Precision**, **Absolute Error**, **Relative Error**, and **Secondary Compression**, which stay visible, and editing any of them switches the preset to **Custom**. Precision can be adaptive error tolerances, fixed 4-, 8-, or 16-bit quantization, or Lossless. As on SmallCache Geo, scripts should call `pressButton()` on `preset` after setting it. **Per-Grid Overrides** applies the first matching precision rule. **Lossless** stores active values exactly, and float level sets use that mode automatically. Grid metadata, transforms, active masks, tiles, backgrounds and inactive values are preserved, along with primitive attributes Houdini can map to VDB grid metadata.

**Codec** selects Quantization, ZFP Fixed Rate, ZFP Fixed Accuracy, or Haar Wavelet. ZFP takes a rate per voxel or an absolute error in field units and ignores the preset. Haar supports Adaptive and Lossless precision and checks the absolute and relative tolerances against the reconstructed active values. A fixed-precision per-grid override uses quantization for that grid, or raw values for Lossless.

| Preset | Precision | Relative error | Test volume frame |
| --- | --- | ---: | ---: |
| Lossless | Lossless | 0 | 97 MB |
| High Quality | Adaptive | 0.03% | 81 MB |
| Balanced | Adaptive | 0.3% | 43 MB |
| Compact | Adaptive | 1.5% | 38 MB |
| Preview | Adaptive | 3% | 33 MB |
| Draft | Adaptive | 6% | 19 MB |

The test volume frame has density and velocity grids with 41 million active values (89 MB as a half-float `.vdb`).

**Secondary Compression** defaults to **Zstandard**, which every preset uses. On the test volume it gave files 3–37% smaller than **LZ4** at about the same speed. Choose **None** to store the chunks directly. The [VDB format specification](docs/vdb_format_spec.md) describes the container.

## How the compression works

Every cache is made in two stages. First, SmallCache's own code turns the data into compact, predictable bytes: it rounds floating-point values to within your error limits, stores small differences instead of full values, and predicts values from their neighbours. Second, a general-purpose compressor squeezes those bytes. The first stage is a set of fairly simple transforms written for this project. The second stage, and most of the infrastructure, comes from libraries that already ship with Houdini.

| Component | Source | Used for |
| --- | --- | --- |
| C-Blosc with LZ4 and Zstandard | Ships with Houdini | Secondary compression of every chunk |
| OpenVDB | Ships with Houdini | Reading and writing VDB grids, metadata, and transforms |
| oneTBB | Ships with Houdini | Encoding, compressing, and decoding chunks in parallel |
| Houdini geometry serialization (HDK) | Ships with Houdini | Topology, groups, attribute definitions, and any data outside the numeric streams |
| LLNL ZFP 1.0.1 | Downloaded and statically linked at build time | The two ZFP codecs on SmallCache VDB only |
| Quantization, prediction, Haar wavelet, rANS coder, container | SmallCache | Everything described below |

### The container

Both cache types use the same container. Each frame is one file with a 32-byte header, a directory, and a series of chunks. Each chunk holds up to 16 MiB before compression, carries a CRC-32 checksum, and decodes on its own, so SmallCache can compress and decompress chunks on all CPU cores at once and still write them in a fixed order. A chunk that doesn't get smaller is stored as is. Each save writes a temporary file next to the destination and swaps it in at the end, so an interrupted save never leaves a half-written frame. The [Geo](docs/geo_format_spec.md) and [VDB](docs/vdb_format_spec.md) format specifications describe the bytes in full.

### SmallCache VDB

The sparse structure of each grid is kept exactly: tiles, leaf positions, active masks, the background value, and grid metadata and transforms. Inactive voxels that differ from the background are stored raw. Only the values of active voxels are compressed, one 8 × 8 × 8 leaf and one component at a time, using the selected **Codec**:

- **Quantization** stores a leaf's lowest and highest value, then each voxel as a 4-, 8-, or 16-bit step between them. Two codes can be reserved so that exact zeros and the exact background value survive. With **Adaptive** precision, SmallCache picks the fewest bits whose rounding error stays within the larger of **Absolute Error** and **Relative Error** × the largest magnitude in that leaf. If no bit depth fits, the leaf keeps its original floats. A leaf where every value is the same stores one value.
- **ZFP** uses the LLNL ZFP library on the leaf's eight 4 × 4 × 4 blocks, either at a fixed number of bits per voxel or within a fixed absolute error.
- **Haar Wavelet** splits the leaf into averages and differences along X, Y, and Z, three levels deep, so smooth regions turn into mostly zero coefficients. It rounds the coefficients to a step size and stores them as variable-length integers. After reconstructing the leaf, it checks the result against the error tolerances.
- **Lossless** keeps the original floats. Level-set grids always use it, because small errors in a signed distance field move the surface.

The encoded leaves are grouped into chunks and compressed with Blosc using Zstandard or LZ4.

### SmallCache Geo

SmallCache Geo splits each frame in two. Float and integer attributes that it can encode, including `P`, go into their own numeric streams. Everything else is saved with Houdini's own binary geometry format. That includes topology, groups, strings, arrays, attribute definitions, and any primitive types SmallCache doesn't handle. In that native part, the attributes it encodes separately are filled with zeros, which compress to almost nothing.

Each numeric stream is split into blocks of 512 elements. For each component of each block, the encoder tries every valid mode and keeps the smallest:

- **Constant**: one value for the whole block.
- **Range quantization**: the block's minimum and maximum, then 1- to 24-bit steps between them.
- **Grid prediction**: values are snapped to a grid whose spacing is just under twice the allowed error, and only the difference from the previous value is stored. Neighbouring points usually have similar values, so the differences are small. They are written either as byte planes or bit-packed.
- **Lossless modes**: the original bits split into byte planes, or, for Float32 and Float16, the difference between consecutive values in a sign-aware integer form.

The encoder decodes every block again and checks it against your limits before keeping it. Blocks with infinities, NaNs, negative zero, or subnormal numbers use a lossless mode. Float16 attributes are checked after rounding back to Float16. Integer attributes, such as `id`, are always lossless: each block stores a constant, the differences between consecutive values, or offsets from the block's minimum, again as byte planes.

All chunks then go through Blosc using Zstandard at the chosen **Zstandard Level**, or LZ4. The integer streams of Predictive Encoding are also tried with Blosc's bit-shuffle filter, which groups bits of equal significance together, and keep whichever version is smaller.

**Predictive Encoding** adds a layout stream for polygon meshes and point clouds:

- **Connectivity**: each polygon corner is coded relative to the open edges of polygons already written, so a corner that continues the surface usually costs only a small symbol. SmallCache also tries a simpler delta code for point numbers and keeps whichever is smaller for the frame.
- **Positions**: each point is predicted from three already-decoded corners of its polygon (parallelogram prediction), and only the rounded difference is stored.
- **UVs**: values shared by a point's corners are stored once per point, with exceptions listed only at seams.
- **Point clouds**: points can be stored in Z-order (Morton) so that nearby points sit next to each other in the file. SmallCache uses that order only when it saves space, counting the cost of storing the original point numbers.

**Entropy (rANS)** replaces Blosc for a chunk when it does better. It is a range asymmetric numeral system coder written for SmallCache. It codes each byte plane separately with probabilities that depend on the neighbouring values, and per chunk keeps the smaller of rANS and Zstandard.

## Build SmallCache for your Houdini version

SmallCache is a compiled HDK plugin, and there are no prebuilt binaries, so you build it for the Houdini version you use. It was developed and tested with Houdini 22.0.508 on Windows, including Houdini Indie.

**Let your coding agent build it.** If you use a coding agent such as Claude Code, open it in a folder where it can clone the repository and paste this prompt:

```text
Build and install the SmallCache Houdini plugin for my Houdini version. Clone
https://github.com/handcraftedcc/FastVDB.git, then follow the "For agents" section of
BUILD.md in that repository.
```

The agent asks which Houdini version to use if you have several, and shows you the package file before installing it. Review any commands it asks to run that you don't recognise.

**Build it yourself.** [BUILD.md](BUILD.md) lists what you need and walks through building, trying, and permanently installing the plugin.

## Command line and verification

```powershell
$env:PATH = "$hfs/bin;$env:PATH"
ctest --test-dir build -C Release --output-on-failure

build/Release/smallcache.exe geo encode input.bgeo.sc output.smallgeo --preset balanced --attributes 'v'
build/Release/smallcache.exe geo encode input.bgeo.sc output.smallgeo --preset compact --position-error 0 --attribute-relative point:v 1 --keep-attribute vertex:uv
build/Release/smallcache.exe geo encode input.bgeo.sc output.smallgeo --preset compact --predictive --secondary rans --exclude-attributes 'paradigm_*'
build/Release/smallcache.exe geo info output.smallgeo
build/Release/smallcache.exe geo decode output.smallgeo restored.bgeo.sc
build/Release/smallcache.exe geo benchmark input.bgeo.sc results.csv --preset balanced

build/Release/smallcache.exe vdb encode input.vdb output.smallvdb --bits 8
build/Release/smallcache.exe vdb encode input.vdb compact.smallvdb --codec zfp --rate 1 --secondary zstd
build/Release/smallcache.exe vdb decode output.smallvdb restored.vdb --grid density
build/Release/smallcache.exe vdb info output.smallvdb
build/Release/smallcache.exe vdb benchmark input.vdb vdb-results.csv
build/Release/smallcache.exe vdb profile output.smallvdb 7

& "$hfs/bin/hython.exe" tests/houdini_geometry.py build/geo-check --background
& "$hfs/bin/hython.exe" tests/houdini_roundtrip.py samples/TestVolume/v1 build/preview
```

The Geo benchmark measures file size and end-to-end save/load time for one input frame. Geo Decode SOP restores interleaved vertex numbering inside Houdini. The CLI's export to BGEO follows Houdini's native vertex numbering when the BGEO is reopened. The VDB benchmark also measures active-value error against native float32 and half-float VDB. The VDB read profiler reports elapsed time and stage timings across worker threads.

The VDB Houdini test saves a demo scene and JSON report. Add `--full-sequence` to report per-frame timings or `--preview-frame 48` to render a density slice comparison. The tests in `tests/houdini_transform_codecs.py` and `tests/houdini_background.py` verify VDB codec selection and background save/resume, and `tests/houdini_vdb_presets.py build/vdb-presets` checks that VDB presets fill in their settings and save loadable caches.
