# **FastVDB — Implementation Guide**

*Working title for a high-throughput, lossy volumetric cache format for Houdini.*

## **1. Project objective**

Develop an open-source volumetric compression library and Houdini plugin optimized for fast saving, loading and playback of large volumetric simulations.

The goal is to create something closer to **Apple ProRes for volumetric data** than an extremely compressed distribution format.

The primary use cases are smoke, fog, fire, clouds and other VFX volumes, with particular emphasis on production caching and rendering.

### **Core design principles**

- Prioritize end-to-end encoding and decoding speed.
- Preserve visually important volumetric detail.
- Provide adjustable compression quality.
- Support independent frame decoding and random access.
- Preserve sparse volume representation.
- Avoid neural networks and trained model dependencies.
- Support multithreaded CPU processing.
- Allow optional GPU acceleration.
- Remain independent of Houdini outside the integration layer.

### **Initial performance targets**

These should be treated as engineering goals, not guaranteed results.

| Metric                                     | Initial target | Stretch target |
| ------------------------------------------ | -------------- | -------------- |
| Compression relative to raw float32 data   | 4–8×           | 16–32×         |
| Compression throughput                     | 2 GB/s         | 10+ GB/s       |
| Decompression throughput                   | 4 GB/s         | 20+ GB/s       |
| Compression relative to standard VDB files | 2×             | 5–10×          |
| Random frame access                        | Supported      | Supported      |
| GPU dependency                             | None           | Optional       |

Compression performance should always be evaluated using complete file sizes and end-to-end loading and saving times, not only the compressed voxel payload.

## **2. System architecture**

Separate the compression library, file format and Houdini integration so each can be developed and tested independently.

**Host application**

Houdini · Standalone CLI · Future Blender integration

**OpenVDB adapter**

Extract sparse topology, metadata and leaf buffers

#### **FastVDB core library**

Block quantization

ZFP backend

Wavelet backend

Parallel scheduler

**Lossless compression layer**

Blosc2 · LZ4 · Optional Zstandard

**FastVDB file container**

Header · Grid metadata · Topology · Chunk index · Payload

The core compression library should not depend on the Houdini HDK. Ideally, it should not even require OpenVDB internally. It should simply receive arrays of volumetric blocks and return compressed buffers.

## **3. Technology stack**

| Component               | Technology                           |
| ----------------------- | ------------------------------------ |
| Core language           | C++20                                |
| Build system            | CMake                                |
| Volume representation   | OpenVDB                              |
| Parallel processing     | oneTBB                               |
| Lossless compression    | Blosc2 / LZ4                         |
| Transform compression   | ZFP                                  |
| Custom compression      | Adaptive quantization, Haar wavelets |
| GPU acceleration        | CUDA, optional                       |
| Houdini integration     | HDK                                  |
| Testing                 | Catch2                               |
| Benchmarking            | Google Benchmark                     |
| Initial platform        | Windows x64                          |
| Initial Houdini version | 22.0                                 |

### **Dependencies**

- [OpenVDB](https://github.com/AcademySoftwareFoundation/openvdb?utm_source=chatgpt.com)
- [ZFP](https://github.com/LLNL/zfp?utm_source=chatgpt.com)
- [Blosc2](https://github.com/Blosc/c-blosc2?utm_source=chatgpt.com)
- [LZ4](https://github.com/lz4/lz4?utm_source=chatgpt.com)
- [oneTBB](https://github.com/uxlfoundation/oneTBB?utm_source=chatgpt.com)
- [Houdini HDK](https://www.sidefx.com/docs/hdk/?utm_source=chatgpt.com)

For the Houdini plugin, use Houdini's bundled OpenVDB and compatible TBB libraries to avoid ABI conflicts.

## **4. Repository structure**

```
FastVDB/
├── CMakeLists.txt
├── README.md
├── LICENSE
│
├── include/fastvdb/
│   ├── codec.hpp
│   ├── block.hpp
│   ├── container.hpp
│   └── settings.hpp
│
├── src/
│   ├── core/
│   │   ├── encoder.cpp
│   │   ├── decoder.cpp
│   │   └── scheduler.cpp
│   │
│   ├── codecs/
│   │   ├── raw.cpp
│   │   ├── quantization.cpp
│   │   ├── zfp.cpp
│   │   └── wavelet.cpp
│   │
│   ├── compression/
│   │   ├── blosc.cpp
│   │   └── lz4.cpp
│   │
│   ├── io/
│   │   ├── reader.cpp
│   │   └── writer.cpp
│   │
│   └── openvdb/
│       ├── extractor.cpp
│       └── reconstruction.cpp
│
├── cuda/
│   ├── quantization.cu
│   └── wavelet.cu
│
├── houdini/
│   ├── SOP_FastVDBRead.cpp
│   ├── SOP_FastVDBWrite.cpp
│   ├── GEO_FastVDBTranslator.cpp
│   └── package.json
│
├── cli/
│   └── main.cpp
│
├── tests/
├── benchmarks/
└── docs/
    └── format_spec.md
```

The CUDA directory and native geometry translator should be deferred until the CPU implementation works.

## **5. OpenVDB data extraction**

Standard OpenVDB float grids contain sparse leaf nodes with dimensions of 8 × 8 × 8 voxels.

Each leaf contains up to 512 floating-point values.

Compress the leaf payloads while preserving the information required to reconstruct the sparse tree.

Use `openvdb::tree::LeafManager` to obtain a linear collection of leaf nodes suitable for multithreaded processing. OpenVDB explicitly provides this class for efficient parallel operations on leaf data.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://www.openvdb.org\&sz=32)

openvdb.org



### **Internal block representation**

An initial in-memory representation could look like this:

```
struct VolumeBlock
{
    int32_t origin[3];

    uint64_t activeMask[8];

    alignas(64) float values[512];
};
```

Each block contains:

| Property             | Size        |
| -------------------- | ----------- |
| Origin coordinates   | 12 bytes    |
| Active voxel mask    | 64 bytes    |
| Float32 voxel values | 2,048 bytes |

For the optimized implementation, use separate contiguous arrays for origins, masks and values instead of copying every leaf into a structure.

### **Information that must be preserved**

- Grid name and type.
- Grid transform and voxel size.
- Background value.
- Grid class.
- Active voxel topology.
- Inactive voxel values.
- Active and inactive tile values.
- Leaf coordinates.
- Grid metadata.

**Important:** OpenVDB is not simply a collection of active leaf voxels. Internal nodes can contain constant-valued tiles, and inactive voxels can still carry meaningful values. A codec that ignores these may reconstruct an incorrect volume.

For the initial implementation, support standard `FloatGrid` fog volumes. Add vector grids, SDFs and other grid types later.

## **6. Compression backend A — Adaptive quantization**

This should be the first fully implemented codec. It provides the simplest path to high compression throughput.

### **6.1 Quantization algorithm**

For each leaf:

1. Find the minimum and maximum voxel values.
2. Determine the required precision.
3. Normalize values to the local range.
4. Quantize them into integers.
5. Bit-pack the integer values.
6. Store the range alongside the quantized payload.

The encoding formula is:

\\[ q=\operatorname{round} \left( \frac{x-x\_{\min}}{x\_{\max}-x\_{\min}} (2^b-1) \right) \\]

The decoding formula is:

\\[ x'=x\_{\min}+ \frac{q}{2^b-1} (x\_{\max}-x\_{\min}) \\]

Where \\(b\\) is the number of bits per voxel.

### **Quantization behavior**

2 bit4 bit8 bit12 bit

Block minimum

0.00

Block maximum

1.00

Available values

# **16**

Maximum quantization error

# **0.0333**

Encoded leaf payload + range

# **264 B**

Value compression ratio

# **7.76×**

Excludes topology, block headers and additional lossless compression. Error assumes exact range arithmetic and rounding to the nearest level.

### **6.2 Reference C++ implementation**

Begin with a simple 8-bit implementation before adding variable bit packing or SIMD.

```
struct QuantizedBlock8
{
    float minimum;
    float maximum;

    std::array<uint8_t, 512> values;
};

QuantizedBlock8 encode8(
    const std::array<float, 512>& src)
{
    QuantizedBlock8 dst{};

    const auto [lo, hi] =
        std::minmax_element(src.begin(), src.end());

    dst.minimum = *lo;
    dst.maximum = *hi;

    const float range = *hi - *lo;

    if (range == 0.0f)
        return dst;

    const float scale = 255.0f / range;

    for (size_t i = 0; i < 512; ++i)
    {
        dst.values[i] = static_cast<uint8_t>(
            std::clamp(
                std::round((src[i] - *lo) * scale),
                0.0f,
                255.0f
            )
        );
    }

    return dst;
}
```

Decoder:

```
void decode8(
    const QuantizedBlock8& src,
    std::array<float, 512>& dst)
{
    const float scale =
        (src.maximum - src.minimum) / 255.0f;

    for (size_t i = 0; i < 512; ++i)
    {
        dst[i] =
            src.minimum + src.values[i] * scale;
    }
}
```

This reference implementation assumes finite, reasonably ranged floating-point values. Production code must explicitly handle NaNs, infinities, overflow and exact background preservation.

### **6.3 Supported encoding modes**

| Mode     | Value payload per leaf | Use case                       |
| -------- | ---------------------- | ------------------------------ |
| Constant | 4 B                    | Uniform blocks                 |
| Q2       | 136 B                  | Aggressively compressed fog    |
| Q4       | 264 B                  | Preview and low-detail volumes |
| Q8       | 520 B                  | General production caching     |
| Q12      | 776 B                  | Higher fidelity                |
| Q16      | 1,032 B                | Precision-sensitive volumes    |
| Raw32    | 2,048 B                | Lossless fallback              |

Payload sizes include two float32 range values for quantized modes, but exclude other headers.

### **6.4 Adaptive precision selection**

Rather than letting the user select a global bit depth, allow them to specify a maximum acceptable error.

For a block with range \\(r\\) and error tolerance \\(\epsilon\\), the minimum bit depth is approximately:

\\[ b=\left\lceil \log_2\left(1+\frac{r}{2\epsilon}\right) \right\rceil \\]

Select the smallest supported bit depth that satisfies the tolerance.

For fog volumes, experiment with a combined absolute and relative error criterion:

```
float allowedError = std::max(
    absoluteTolerance,
    relativeTolerance * blockMaxAbsValue
);
```

This avoids unnecessarily allocating precision to blocks with small dynamic ranges. For low-density wisps, a separate relative-error or perceptual mode may be needed.

Do not select precision based purely on how visually detailed a block looks. Quantization error depends on its numerical range as well.

## **7. Compression backend B — ZFP**

ZFP should serve as the first transform-based compression backend.

It already handles floating-point arrays by dividing them into independent 4 × 4 × 4 blocks and applying a compact transform-based representation.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://zfp.readthedocs.io\&sz=32)

zfp 1.0.1 documentation



### **Implementation requirements**

- Integrate the ZFP C/C++ library.
- Expose fixed-rate and fixed-accuracy modes.
- Avoid allocating a new compression context for every leaf.
- Process large batches of leaves.
- Keep the compressed layout predictable.
- Verify axis ordering between OpenVDB and ZFP.

Suggested initial rates:

| Rate         | Raw value compression |
| ------------ | --------------------- |
| 1 bit/voxel  | 32×                   |
| 2 bits/voxel | 16×                   |
| 4 bits/voxel | 8×                    |
| 8 bits/voxel | 4×                    |

These are theoretical payload ratios. A given rate does not guarantee acceptable visual quality.

### **GPU considerations**

ZFP provides a CUDA backend, but its CUDA support is more restricted than its CPU implementation, particularly around supported compression modes. Fixed-rate compression is the appropriate starting point.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://zfp.readthedocs.io\&sz=32)

zfp 1.0.1 documentation+1



The CPU and GPU implementations must produce compatible files, so GPU acceleration should not require a different container format.

## **8. Compression backend C — Wavelets**

Implement this only after benchmarking quantization and ZFP.

The purpose of this backend is to explore a lightweight, custom transform optimized specifically for smoke and fog.

### **8.1 Three-dimensional Haar transform**

A Haar transform replaces neighboring samples with their average and difference.

\\[ a=\frac{x_0+x_1}{2} \\]

\\[ d=\frac{x_0-x_1}{2} \\]

The inverse is:

\\[ x_0=a+d,\qquad x_1=a-d \\]

Apply this transform along X, Y and Z, then recursively transform the low-frequency region.

2D illustration of the hierarchical transform. The actual codec operates in three dimensions.

### **8.2 Coefficient compression**

After transforming a leaf:

1. Preserve the DC coefficient.
2. Quantize low-frequency coefficients conservatively.
3. Quantize high-frequency coefficients more aggressively.
4. Replace insignificant coefficients with zero.
5. Bit-pack or losslessly compress the coefficient stream.

A simple initial weighting system:

| Wavelet component   | Quantization multiplier |
| ------------------- | ----------------------- |
| DC / global average | 1×                      |
| Coarse detail       | 2×                      |
| Medium detail       | 4×                      |
| Fine detail         | 8×                      |

These multipliers are experimental defaults, not established optimal values.

### **8.3 Future improvements**

- Lifting-based 5/3 wavelets.
- Cross-leaf transforms to reduce block artifacts.
- Progressive-resolution decoding.
- Adaptive coefficient thresholds.
- Perceptual density weighting.
- GPU-accelerated inverse transforms.

A custom wavelet codec should only become the default if it offers a measurable advantage over ZFP or quantization.

## **9. Lossless compression layer**

After lossy encoding, optionally compress the resulting byte streams using Blosc2.

Blosc2 already provides LZ4, Zstandard, shuffle and bitshuffle filters, along with multithreaded compression contexts.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://blosc.org\&sz=32)

C-Blosc2 documentation+1



### **Recommended configurations to benchmark**

| Configuration            | Purpose                             |
| ------------------------ | ----------------------------------- |
| No secondary compression | Measure codec-only performance      |
| LZ4                      | Fastest practical baseline          |
| LZ4 + byte shuffle       | Integer streams                     |
| LZ4 + bitshuffle         | Numerical data with repetitive bits |
| Zstandard level 1        | Higher compression                  |
| Zstandard level 3        | Compact storage                     |

Do not run bitshuffle indiscriminately on already bit-packed data or ZFP bitstreams. It may provide no improvement and consume unnecessary CPU time.

### **Separate streams**

Instead of interleaving all block information:

```
[Origin][Mask][Range][Values]
[Origin][Mask][Range][Values]
...
```

Store similar information together:

```
[All origins]
[All active masks]
[All block modes]
[All minimums]
[All maximums]
[All quantized values]
```

This structure-of-arrays approach generally provides better opportunities for compression, vectorization and parallel processing.

Group leaves with the same encoding mode where practical.

### **Compression chunk size**

Start by benchmarking:

- 256 KB
- 1 MB
- 4 MB
- 16 MB

Compress batches of leaves, not individual leaves. Individual compression calls on 512-byte payloads would introduce disproportionate overhead.

If compressed data becomes larger than its input, store that chunk uncompressed instead.

## **10. File format specification**

Proposed extension: `.fvdb`

Version 1 should store multiple scalar volume grids in a single file, with one file per simulation frame.

#### **FVDB binary container**

File header

Magic · version · offsets

Grid directory

Names · types · transforms · metadata

Sparse topology

Leaves · masks · tiles · background

Chunk index

Offsets · sizes · codecs · checksums

Compressed chunk 0

Block headers + encoded values

Compressed chunk 1

Block headers + encoded values

Compressed chunk N

Block headers + encoded values

### **10.1 File header**

```
struct FileHeader
{
    char magic[4];          // FVDB
    uint16_t versionMajor;
    uint16_t versionMinor;

    uint32_t flags;
    uint32_t gridCount;

    uint64_t gridDirectoryOffset;
    uint64_t chunkDirectoryOffset;
    uint64_t fileSize;
};
```

### **10.2 Chunk directory**

```
struct ChunkEntry
{
    uint64_t fileOffset;

    uint32_t compressedSize;
    uint32_t uncompressedSize;

    uint32_t firstBlock;
    uint32_t blockCount;

    uint16_t codec;
    uint16_t flags;

    uint32_t checksum;
};
```

### **10.3 Format requirements**

- Explicit little-endian serialization.
- 64-bit file offsets.
- Versioned codec identifiers.
- Independently decodable chunks.
- Selective grid loading.
- Optional checksums.
- Forward-compatible metadata.
- Deterministic encoding where practical.
- Bounds checking before allocation or decompression.
- Atomic file replacement after successful writing.

Do not directly serialize C++ structures using `sizeof(struct)`. Compiler alignment and padding can make the file format platform-dependent. Serialize each field explicitly.

## **11. High-performance execution architecture**

The most important optimization is likely not the mathematical compression itself, but minimizing data movement and memory allocation.

### **11.1 Encoding pipeline**

Illustrative pipelining: process successive chunks concurrently instead of finishing an entire stage before starting the next.

Use a bounded producer-consumer pipeline:

- Producer enumerates OpenVDB leaf data.
- Worker threads encode block batches.
- Compression workers process chunk buffers.
- Writer streams finished chunks to disk.
- Buffer pool reuses allocated memory.

The queue must be bounded so that extremely large volumes cannot cause uncontrolled RAM usage.

### **11.2 Decoding pipeline**

1. Read the file header and directories.
2. Select the requested grids.
3. Allocate required buffers.
4. Schedule independent chunks.
5. Read compressed payloads.
6. Decompress and reconstruct leaf values.
7. Rebuild the OpenVDB tree.
8. Return the completed volume.

### **11.3 CPU optimizations**

- Use oneTBB task scheduling.
- Align value buffers for SIMD.
- Reuse compression contexts.
- Avoid per-leaf heap allocations.
- Vectorize min/max reduction.
- Vectorize integer quantization and reconstruction.
- Use contiguous memory buffers.
- Benchmark AVX2 implementations.
- Avoid nested thread pools.
- Minimize intermediate copies.

Initially, use either outer chunk-level parallelism or Blosc's internal multithreading, rather than allowing both to create unrestricted worker pools.

### **11.4 GPU optimizations**

GPU acceleration should be optional and introduced after profiling.

The ideal GPU path is:

```
GPU-resident simulation
          ↓
GPU quantization / ZFP
          ↓
Compressed GPU buffer
          ↓
Transfer compressed data to CPU
          ↓
Disk
```

This avoids downloading the entire uncompressed simulation to the CPU.

For your Axiom workflow, this could be particularly valuable. However, accessing Axiom's GPU-resident simulation buffers directly may require integration with Axiom itself. An ordinary Houdini HDK node should not assume that those buffers are accessible.

For CPU-resident OpenVDB grids, GPU acceleration might actually reduce performance for smaller volumes because of PCIe transfer and kernel-launch overhead. Implement automatic CPU/GPU selection only after benchmarking.

## **12. Public library API**

The core library should provide a small, predictable interface.

```
namespace fastvdb
{
    enum class Codec
    {
        Raw,
        Quantization,
        ZFP,
        Wavelet
    };

    enum class LosslessCodec
    {
        None,
        LZ4,
        Zstd
    };

    struct EncodeSettings
    {
        Codec codec = Codec::Quantization;

        LosslessCodec lossless =
            LosslessCodec::LZ4;

        float absoluteError = 0.001f;
        float relativeError = 0.01f;

        float zfpRate = 4.0f;

        int compressionLevel = 1;
        int threadCount = 0;

        bool adaptivePrecision = true;
        bool useGPU = false;
        bool checksum = true;
    };
}
```

Provide separate high-level interfaces for OpenVDB:

```
void writeVDB(
    const std::filesystem::path& path,
    const openvdb::GridPtrVec& grids,
    const EncodeSettings& settings
);

openvdb::GridPtrVec readVDB(
    const std::filesystem::path& path
);
```

The production interface should also expose cancellation, progress reporting, error diagnostics and selective grid loading.

## **13. Houdini integration**

### **Phase A — Standalone command-line tool**

Start outside Houdini to simplify debugging and benchmarking.

Example proposed commands:

```
fvdb encode smoke.vdb smoke.fvdb \
    --codec quantization \
    --bits 8
```

```
fvdb encode smoke.vdb smoke.fvdb \
    --codec zfp \
    --rate 4
```

```
fvdb decode smoke.fvdb reconstructed.vdb
```

```
fvdb info smoke.fvdb
```

```
fvdb benchmark smoke.vdb \
    --all-codecs
```

These are proposed CLI commands, not existing executable functionality.

### **Phase B — HDK SOP nodes**

Develop two native SOP nodes.

**FastVDB Write**

Compress and save incoming VDB primitives.

**FastVDB Read**

Load compressed grids as ordinary VDB primitives.

### **Proposed Write SOP interface**

### **FastVDB Write**

Interface concept

File path

$HIP/cache/smoke.$F4.fvdb

Grid pattern

density temperature flame vel\*

Compression preset

FastBalancedCompact

Quality

80%

Advanced settings

Codec

ZFP

Secondary compression

LZ4

Enable GPU acceleration

Asynchronous file writing

Proposed parameter layout. Quality mapping would be calibrated using benchmarks.

### **Phase C — Native Houdini file format**

Eventually, register `.fvdb` as a native geometry file format through `GEO_IOTranslator`.

This would allow existing Houdini File SOPs and geometry-writing workflows to use the format, reducing the need for specialized nodes.

SideFX documents this mechanism explicitly and provides a voxel translator example in the HDK.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://www.sidefx.com\&sz=32)

SideFX+1



This should be the long-term integration goal.

### **Phase D — Asynchronous caching**

Implement asynchronous writing with:

- Immutable ownership of pending grid data.
- Configurable memory budget.
- Queue backpressure.
- Error propagation to Houdini.
- Explicit flush at simulation completion.
- Cancellation support.

Houdini must not modify or destroy a grid while a background encoder is still reading it.

## **14. Quality evaluation**

Traditional numerical error metrics alone are insufficient for volumetric VFX.

### **Numerical metrics**

- Mean absolute error.
- Root mean square error.
- Maximum absolute error.
- Relative error.
- Total density difference.
- Gradient error.
- Active topology preservation.
- Peak memory consumption.

### **Visual metrics**

Render the original and compressed volumes using identical:

- Camera positions.
- Volume shaders.
- Lighting.
- Exposure.
- Density multipliers.
- Sampling settings.

Compare:

- Silhouette preservation.
- Fine wisps.
- Self-shadowing.
- Block boundaries.
- Density banding.
- Temporal flickering.
- Low-density detail.

### **Test dataset**

| Volume                    | Purpose                               |
| ------------------------- | ------------------------------------- |
| Smooth atmospheric fog    | Low-frequency compression             |
| Turbulent pyro simulation | High-frequency detail                 |
| Thin smoke wisps          | Low-density precision                 |
| Dense cloud               | Self-shadowing and opacity            |
| Fire                      | Multiple fields and sharp transitions |
| Animated smoke            | Temporal stability                    |
| Synthetic gradients       | Quantization artifacts                |
| Sparse isolated voxels    | Topology correctness                  |

For temporal quality testing, compare sequences rather than just isolated frames. Adaptive quantization ranges that change between frames can introduce visible flickering.

## **15. Benchmarking framework**

Every codec should be tested with identical inputs and comparable reconstruction quality.

Record the following statistics for every test:

```
Grid name
Active voxel count
Allocated leaf voxel count
Leaf count

Raw value size
Original VDB file size
FVDB file size

Extraction time
Encoding time
Secondary compression time
Disk write time

Disk read time
Decompression time
Tree reconstruction time

Total save time
Total load time
Peak memory usage

Mean absolute error
Maximum absolute error
RMSE
```

### **Required baseline comparisons**

- Standard OpenVDB.
- OpenVDB with half-float storage.
- OpenVDB with available native compression settings.
- Quantization + LZ4.
- Quantization + Blosc2.
- ZFP.
- Wavelets.
- VQVDB, if available.
- ZibraVDB, if available.

Test both cold disk reads and warm filesystem-cache reads so that OS caching does not distort the results.

### **Benchmark visualization**

The following illustrates the kind of output the benchmarking tool should produce. These are hypothetical values, not actual measurements.

### **Example benchmark report**

Illustrative results for a 1 GB raw volume dataset

Complete file size — lower is better

Standard VDB

480 MB

Half-float VDB

260 MB

Q8 + LZ4

160 MB

Q4 + LZ4

95 MB

ZFP 2-bit

80 MB

Wavelet

65 MB

End-to-end load and save time — lower is better

Save

Load

Standard VDB

850 ms

620 ms

Half-float VDB

640 ms

480 ms

Q8 + LZ4

240 ms

170 ms

Q4 + LZ4

270 ms

155 ms

ZFP 2-bit

340 ms

180 ms

Wavelet

420 ms

230 ms

The objective is to identify the **Pareto frontier**: the codecs that offer the best available combination of compression ratio, speed and visual quality.

## **16. Future functionality**

### **Temporal compression**

Introduce optional short groups of independently accessible frames.

Possible features:

- Lossless or lossy frame deltas.
- Velocity-based prediction.
- Periodic keyframes.
- Shared topology between frames.
- Parallel group decoding.
- Configurable maximum random-access latency.

Keep temporal compression optional. Independent frames should remain the default production mode.

### **Progressive resolution**

A wavelet backend could provide:

- 1/8-resolution preview.
- 1/4-resolution preview.
- Half-resolution preview.
- Full-resolution reconstruction.

This could allow Houdini to display inexpensive preview volumes during playback and load full-resolution data for rendering.

### **Direct compressed rendering**

A long-term objective would be to sample the compressed volume without constructing a full float32 OpenVDB grid.

Potential routes include:

- Quantized NanoVDB representations.
- GPU block decoding.
- On-demand decompression.
- Custom ray-marching kernels.
- Compressed GPU volume textures.

This would address GPU memory consumption in addition to disk storage.

It would also require substantially deeper renderer integration. Simply building an HDK loader will not automatically allow Cycles, Karma or Octane to render directly from compressed data.

## **17. Implementation roadmap**

Estimated effort for an experienced developer working with AI-assisted coding, assuming existing dependencies compile successfully.

**1**

**Compression proof of concept**

1–2 days

Load and extract FloatGrid leaves

Implement Q4, Q8 and raw encoding

Integrate LZ4

Reconstruct and compare grids

**2**

**Standalone file format**

2–4 days

Implement FVDB reader and writer

Preserve topology and metadata

Add CLI commands

Implement round-trip tests

**3**

**Compression comparison**

2–4 days

Integrate ZFP

Integrate Blosc2

Implement quality metrics

Benchmark actual smoke caches

**4**

**Performance optimization**

3–7 days

Multithreaded chunk processing

Buffer pooling and SIMD

Profile disk I/O and reconstruction

Tune memory layout

**5**

**Houdini integration**

3–7 days

H22 HDK build

Read and Write SOPs

Compression presets

Native file translator

**6**

**Advanced compression**

1–3 weeks

Wavelet backend

Per-field quality controls

Asynchronous cache writing

Optional CUDA acceleration

A useful prototype could reasonably be a one-week project. A reliable Houdini caching tool would likely take several weeks, with production hardening requiring additional work.

## **18. Initial development checklist**

This is the scope I would give a coding agent for the first implementation milestone.

### **Minimum viable implementation**

0/15

Create C++20 CMake project

Integrate OpenVDB and LZ4

Implement FloatGrid leaf extraction

Implement topology and tile preservation

Implement raw block backend

Implement constant block backend

Implement Q4, Q8 and Q16 quantization

Implement independent compression chunks

Implement versioned FVDB binary format

Implement volume reconstruction

Implement CLI encode and decode commands

Add round-trip correctness tests

Add corrupted-file validation tests

Benchmark against float32 and half-float VDB

Export benchmark results as CSV

&#x20;Copy implementation checklist

### **MVP acceptance criteria**

The initial implementation should be considered successful when it can:

- Encode and decode real Houdini fog and smoke VDBs without topology or metadata corruption.
- Achieve a meaningful file-size reduction compared with native VDB storage at acceptable visual quality.
- Load and save at least as quickly as standard VDB under comparable test conditions.
- Operate on volumes larger than available scratch memory through bounded chunk processing.
- Decode any frame independently.
- Run entirely on the CPU.

## **19. Recommended development strategy**

I would **not** implement all three compression algorithms immediately.

Start with this pipeline:

OpenVDB FloatGrid

Parallel leaf extraction

Adaptive 4/8/16-bit quantization

Chunked LZ4 compression

FVDB file

Then introduce ZFP as a competing backend and determine which approach performs better on actual production volumes.

The interesting possibility is that a relatively uncomplicated quantization algorithm, combined with an efficient memory layout and parallel I/O, might already provide most of the benefits we are looking for.

**The project's competitive advantage should be speed and simplicity, not necessarily achieving the highest compression ratio possible.** A codec that compresses a cache by 5× while saving and loading significantly faster than ordinary VDB files could be more useful in daily Houdini work than a neural codec achieving 50× compression with greater processing overhead.

None of these performance targets have been validated against actual Axiom caches yet. That benchmark should be the first major decision point before investing in custom wavelet algorithms, GPU kernels or temporal compression.