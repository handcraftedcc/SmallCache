# How SmallCache compression works

This document explains what SmallCache does to your data, what each setting controls, and how the numbers in the [README](../README.md) were measured. The [Geo](geo_format_spec.md) and [VDB](vdb_format_spec.md) format specifications describe the files byte by byte.

## Two stages

Every cache is made in two stages:

1. **Transform.** SmallCache's own code turns the data into compact, predictable bytes. It rounds floating-point values to within your error limits, stores small differences instead of full values, and predicts values from their neighbours.
2. **Compress.** A general-purpose compressor squeezes those bytes.

The first stage is a set of fairly simple transforms written for this project. The second stage, and most of the infrastructure, comes from libraries that already ship with Houdini.

| Component | Source | Used for |
| --- | --- | --- |
| C-Blosc with LZ4 and Zstandard | Ships with Houdini | Secondary compression of every chunk |
| OpenVDB | Ships with Houdini | Reading and writing VDB grids, metadata, and transforms |
| oneTBB | Ships with Houdini | Encoding, compressing, and decoding chunks in parallel |
| Houdini geometry serialization (HDK) | Ships with Houdini | Topology, groups, attribute definitions, and any data outside the numeric streams |
| LLNL ZFP 1.0.1 | Downloaded and statically linked at build time | The two ZFP codecs on SmallCache VDB only |
| Quantization, prediction, Haar wavelet, rANS coder, container | SmallCache | Everything else described here |

## The container

Both cache types use the same container. Each frame is one file with a 32-byte header, a directory, and a series of chunks:

- Each chunk holds up to 16 MiB before compression, carries a CRC-32 checksum, and decodes on its own. SmallCache compresses and decompresses chunks on all CPU cores at once and still writes them in a fixed order, so the output doesn't depend on the number of threads.
- A chunk that doesn't get smaller is stored as is.
- Each save writes a temporary file next to the destination and swaps it in at the end, so an interrupted save never leaves a half-written frame.
- Files carry format version 1.0. Readers reject any other version.

## SmallCache VDB

### What is kept exactly

The sparse structure of each grid is kept exactly: tiles, leaf positions, active masks, the background value, and grid metadata and transforms, along with primitive attributes Houdini can map to VDB grid metadata. Inactive voxels that differ from the background are stored raw. Only the values of active voxels are compressed, one 8 × 8 × 8 leaf and one component at a time. SmallCache VDB handles float32 scalar and vector grids.

### Codecs

- **Quantization** stores a leaf's lowest and highest value, then each voxel as a 4-, 8-, or 16-bit step between them. Two codes can be reserved so that exact zeros and the exact background value survive. A leaf where every value is the same stores one value.
  - With **Adaptive** precision, SmallCache picks the fewest bits whose rounding error stays within the larger of **Absolute Error** and **Relative Error** × the largest magnitude in that leaf. If no bit depth fits, the leaf keeps its original floats. The relative error is measured against the largest value in the leaf, not each voxel, so small values next to large ones can move by more than the percentage suggests.
  - Fixed **4-, 8-, or 16-bit** precision uses that bit depth for every leaf.
- **ZFP** uses the LLNL ZFP library on the leaf's eight 4 × 4 × 4 blocks, either at a fixed number of bits per voxel (**ZFP Fixed Rate**) or within a fixed absolute error (**ZFP Fixed Accuracy**). ZFP ignores the preset.
- **Haar Wavelet** splits the leaf into averages and differences along X, Y, and Z, three levels deep, so smooth regions turn into mostly zero coefficients. It rounds the coefficients to a step size, stores them as variable-length integers, and checks the reconstructed leaf against the error tolerances. It supports Adaptive and Lossless precision.
- **Lossless** keeps the original floats. Level-set grids always use it, because small errors in a signed distance field move the surface.

**Per-Grid Overrides** apply the first matching precision rule to a grid. A fixed-precision override uses quantization for that grid, or raw values for Lossless.

The encoded leaves are grouped into chunks and compressed with Blosc using **Zstandard** (the default) or **LZ4**, or stored directly with **None**.

### Measured sizes

One frame of the test volume: density and velocity grids with 41 million active values, 89 MB as a half-float `.vdb` and 112 MB as float32.

| Preset | Precision | Relative error | Size | Largest error |
| --- | --- | ---: | ---: | ---: |
| Lossless | Lossless | 0 | 97 MB | 0 |
| High Quality | Adaptive | 0.03% | 81 MB | 0.00014 |
| Balanced | Adaptive | 0.3% | 43 MB | 0.024 |
| Compact | Adaptive | 1.5% | 38 MB | 0.040 |
| Preview | Adaptive | 3% | 33 MB | 0.39 |
| Draft | Adaptive | 6% | 19 MB | 0.42 |

Every preset saves this frame in about 0.1–0.25 seconds and loads it in about 0.1 seconds. Zstandard gave files 3–37% smaller than LZ4 at about the same speed. The largest gap was on lossless data: 97 MB against 155 MB.

## SmallCache Geo

### What goes where

SmallCache Geo splits each frame in two:

- **Numeric streams.** Float32, Float16 and integer point, vertex, primitive and detail attributes that SmallCache can encode, including `P`.
- **Native part.** Everything else, saved with Houdini's own binary geometry format: topology and point order, groups, strings, arrays, Float64 values, attribute definitions, and primitive types SmallCache doesn't handle, such as packed geometry. In the native part, the attributes encoded separately are filled with zeros, which compress to almost nothing.

The cache also records vertex numbering when it differs from primitive traversal order.

### Which values may change

- `P` uses **Max Position Error**, the largest allowed distance in Houdini units between each original and decoded point. Zero keeps positions exact.
- Float attributes matching **Quantize Attributes** (default `Cd N uv rest v`) use **Max Attribute Component Error**, an absolute limit per component.
- **Attribute Overrides** target attributes by owner and pattern, choosing Lossless, Absolute Error, or Relative Error. The first matching override wins, then the general pattern. Relative error is a percentage of each original value's magnitude: a 1% limit allows an error of 0.2 on a value of −20 and keeps zero exact.
- Everything else, including all integer attributes such as `id`, stays exact.
- **Exclude Attributes** leaves matching attributes out of the cache entirely. `P` is always kept.

### Block modes

Each numeric stream is split into blocks of 512 elements. For each component of each block, the encoder tries every valid mode and keeps the smallest:

- **Constant**: one value for the whole block.
- **Range quantization**: the block's minimum and maximum, then 1- to 24-bit steps between them.
- **Grid prediction**: values are snapped to a grid whose spacing is just under twice the allowed error, and only the difference from the previous value is stored. Neighbouring points usually have similar values, so the differences are small. They are written either as byte planes or bit-packed.
- **Lossless modes**: the original bits split into byte planes, or, for Float32 and Float16, the difference between consecutive values in a sign-aware integer form.

The encoder decodes every block again and checks it against your limits before keeping it. Blocks with infinities, NaNs, negative zero, or subnormal numbers use a lossless mode. Float16 attributes keep their storage type and are checked after rounding back to Float16.

Integer blocks store a constant, the differences between consecutive values, or offsets from the block's minimum, as byte planes. They are always lossless.

### Secondary compression

All chunks then go through Blosc:

- **Zstandard** is used by every preset. **Zstandard Level** (1–9, default 5) sets the effort. Higher levels give somewhat smaller lossless files but save much more slowly, and level 9 is very slow. On lossy data the level barely changes the size. Loading speed is about the same at every level.
- **LZ4** saves a little faster, but lossy files can be twice as large.
- **Entropy (rANS)** is a range asymmetric numeral system coder written for SmallCache. It codes each byte plane separately, with probabilities that depend on the neighbouring values, and per chunk keeps the smaller of rANS and Zstandard. It mainly helps the integer streams of Predictive Encoding, typically by 1–3%, and encodes and decodes more slowly.
- **None** stores the chunks directly.

### Predictive Encoding

**Predictive Encoding** adds a layout stream for polygon meshes and point clouds. It supports triangles, quads, n-gons, open polygons, mixed polygon sizes, and point clouds, and preserves point numbers, connectivity, topology, groups, and attribute definitions. Edge groups and special primitives use native connectivity.

- **Connectivity**: each polygon corner is coded relative to the open edges of polygons already written, so a corner that continues the surface usually costs only a small symbol. SmallCache also tries a simpler delta code for point numbers and keeps whichever is smaller for the frame. This part is lossless, so it also helps at the Lossless preset.
- **Positions**: each point is predicted from three already-decoded corners of its polygon (parallelogram prediction), and only the rounded difference is stored. This needs a position error above zero.
- **UVs**: values shared by a point's corners are stored once per point, with exceptions listed only at seams.
- **Point clouds**: points can be stored in Z-order (Morton) so that nearby points sit next to each other in the file. SmallCache uses that order only when it saves space, counting the cost of storing the original point numbers.

The integer streams of the layout are also tried with Blosc's bit-shuffle filter, which groups bits of equal significance together, and the smaller version is kept. The reader detects the layout automatically.

### Measured sizes

Frame 90 of two test scenes about 18 units across, each with `P`, `rest`, `v` (Float16), and `Cd`:

- a fluid mesh with 4.7 million points, 141 MB as `.bgeo.sc`;
- 26 million particles, 687 MB as `.bgeo.sc`.

| Preset | Max position error | Max attribute error | Mesh | Particles |
| --- | ---: | ---: | ---: | ---: |
| Lossless | 0 | 0 | 130 MB | 643 MB |
| High Quality | 0.0001 | 0.0001 | 91 MB | 405 MB |
| Balanced | 0.001 | 0.001 | 68 MB | 292 MB |
| Compact | 0.005 | 0.005 | 55 MB | 214 MB |
| Preview | 0.02 | 0.01 | 49 MB | 172 MB |
| Draft | 0.1 | 0.05 | 39 MB | 104 MB |

Each frame saves in 2.5–5 seconds and loads in 2.5–4.5 seconds at every preset.

- **Quantize Attributes matters most.** With the pattern cleared, so only `P` is reduced, Balanced gave 104 MB for the mesh and 487 MB for the particles.
- **Predictive Encoding** made the mesh 15% smaller at Lossless (110 MB) and 35–45% smaller with a position error (47 MB at Balanced, 25 MB at a 0.025 error). Saving and loading took about twice as long. Particles didn't get smaller.
- **Entropy (rANS) with Predictive Encoding** gave the smallest mesh measured: 22 MB at a 0.025 error, about 7 seconds to save.

Cache sizes and speed depend on your geometry and the allowed error. `smallcache geo benchmark` compares one of your frames with native `.bgeo.sc`.
