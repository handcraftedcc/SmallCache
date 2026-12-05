# **FastCache — Geometry Compression Development Guide**

**Technical specification for a high-performance, general-purpose geometry and attribute cache format, initially targeting Houdini 22.**

## **1. Project objective**

Develop a compressed geometry cache format that can serve as an alternative to `.bgeo.sc` for everyday production workflows.

Unlike compression tools designed specifically for game assets, point clouds or fluid simulations, FastCache should support arbitrary geometry and attributes, automatically selecting appropriate compression techniques based on the underlying data.

The primary objectives are:

- Significantly reduce disk storage requirements.
- Achieve fast encoding and decoding.
- Preserve arbitrary geometry attributes and their semantics.
- Support both lossless and configurable lossy compression.
- Support static geometry, particles, meshes, curves and animated geometry.
- Allow independent frame loading and timeline scrubbing.
- Avoid dependencies on neural networks or specific GPU hardware.
- Provide a unified interface regardless of geometry type.
- Remain extensible to volumes and other data types.

The user should not need to understand the underlying compression algorithms. In most cases, choosing a quality preset should be sufficient.

### **Initial performance targets**

| Metric                              | Initial target | Stretch target |
| ----------------------------------- | -------------- | -------------- |
| Compression vs. `.bgeo.sc`          | 2×             | 5–10×          |
| Lossless compression vs. `.bgeo.sc` | Comparable     | 1.5–2×         |
| Encoding throughput                 | 1 GB/s         | 5+ GB/s        |
| Decoding throughput                 | 2 GB/s         | 10+ GB/s       |
| Load time vs. `.bgeo.sc`            | Comparable     | 2–5× faster    |
| Frame independence                  | Full           | Full           |
| GPU dependency                      | None           | Optional       |

These are development targets, not established benchmarks. High-entropy geometry and already efficiently compressed caches may offer substantially less improvement.

## **2. Architectural philosophy**

The central design decision is to separate **geometry representation from compression algorithms**.

A point cloud and a polygonal mesh may require different topology encoders, but their floating-point attributes can use the same compression infrastructure.

### **FastCache architecture**

**Host application**

Houdini · Standalone CLI · Future DCC integrations

**Geometry abstraction layer**

Attributes · Topology · Groups · Metadata · Primitive types

Point clouds

Spatial blocks

Meshes

Connectivity

Curves

Ordered points

Instances

Shared geometry

Volumes

Sparse leaves

Generic

Lossless fallback

#### **Shared compression engine**

Adaptive quantization

Predictive encoding

Specialized attribute codecs

Lossless compression

Parallel processing

Chunk management

**FastCache binary container**

Versioned · Indexed · Independently decodable chunks

The geometry adapter decides how to organize the data. The compression engine decides how to encode it.

Neither should depend directly on Houdini.

## **3. Technology stack**

| Component                   | Technology                     |
| --------------------------- | ------------------------------ |
| Core language               | C++20                          |
| Build system                | CMake                          |
| Houdini integration         | HDK                            |
| Multithreading              | oneTBB                         |
| Geometry compression        | meshoptimizer                  |
| General compression         | Blosc2                         |
| Fast entropy compression    | LZ4                            |
| Compact entropy compression | Zstandard                      |
| Volumetric compression      | ZFP, optional                  |
| Spatial partitioning        | Morton sorting / meshoptimizer |
| CPU acceleration            | SIMD / AVX2                    |
| GPU acceleration            | CUDA, future                   |
| Unit tests                  | Catch2                         |
| Benchmarks                  | Google Benchmark               |

### **Primary existing libraries**

[**meshoptimizer**](https://github.com/zeux/meshoptimizer?utm_source=chatgpt.com)

Use for attribute stream compression, spatial sorting, quantization utilities, index compression and specialized geometry filters. It already supports several operations that would otherwise require substantial development.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://github.com\&sz=32)

GitHub+1



[**Blosc2**](https://github.com/Blosc/c-blosc2?utm_source=chatgpt.com)

Use for general-purpose numerical attribute compression, byte shuffling, bit shuffling and fast chunk compression.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://github.com\&sz=32)

GitHub



[**LZ4**](https://github.com/lz4/lz4?utm_source=chatgpt.com)

Use for low-overhead, high-throughput compression.

[**Zstandard**](https://github.com/facebook/zstd?utm_source=chatgpt.com)

Use for higher-compression presets.

[**ZFP**](https://github.com/LLNL/zfp?utm_source=chatgpt.com)

Optional backend for regularly structured numerical data and eventual integration with FastVDB.

Avoid implementing entropy coding or existing mesh compression algorithms from scratch.

## **4. Repository structure**

```
FastCache/
├── CMakeLists.txt
├── README.md
├── LICENSE
│
├── include/fastcache/
│   ├── geometry.hpp
│   ├── attribute.hpp
│   ├── topology.hpp
│   ├── container.hpp
│   ├── codec.hpp
│   └── settings.hpp
│
├── src/
│   ├── core/
│   │   ├── encoder.cpp
│   │   ├── decoder.cpp
│   │   ├── analyzer.cpp
│   │   └── scheduler.cpp
│   │
│   ├── geometry/
│   │   ├── pointcloud.cpp
│   │   ├── polygon.cpp
│   │   ├── curve.cpp
│   │   ├── instance.cpp
│   │   ├── volume.cpp
│   │   └── generic.cpp
│   │
│   ├── codecs/
│   │   ├── raw.cpp
│   │   ├── constant.cpp
│   │   ├── quantization.cpp
│   │   ├── delta.cpp
│   │   ├── dictionary.cpp
│   │   ├── octahedral.cpp
│   │   ├── quaternion.cpp
│   │   ├── meshopt.cpp
│   │   ├── bitpacking.cpp
│   │   └── blosc.cpp
│   │
│   ├── spatial/
│   │   ├── morton.cpp
│   │   ├── clustering.cpp
│   │   └── permutation.cpp
│   │
│   ├── temporal/
│   │   ├── prediction.cpp
│   │   ├── correspondence.cpp
│   │   └── keyframe.cpp
│   │
│   └── io/
│       ├── reader.cpp
│       ├── writer.cpp
│       └── serialization.cpp
│
├── adapters/
│   ├── houdini/
│   └── openvdb/
│
├── cli/
├── tests/
├── benchmarks/
└── docs/
    ├── format_spec.md
    └── codec_spec.md
```

Temporal compression and specialized volume support should be deferred until the independent-frame implementation is stable.

# **Part I — Universal geometry representation**

## **5. Internal geometry model**

Do not design the format around vertices and triangles alone.

Houdini has four primary attribute ownership classes: point, vertex, primitive and detail. These must remain separate throughout encoding and decoding.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://www.sidefx.com\&sz=32)

sidefx.com



Shared points can have distinct per-vertex attributes. Flattening everything into a conventional GPU vertex buffer would lose important Houdini geometry semantics.

### **Geometry representation**

```
struct GeometryData
{
    uint64_t pointCount;
    uint64_t vertexCount;
    uint64_t primitiveCount;

    std::vector<AttributeStream> attributes;
    std::vector<PrimitiveStream> primitives;
    std::vector<GroupStream> groups;

    Metadata metadata;
};
```

Attributes should be represented independently of geometry type.

```
enum class AttributeOwner : uint8_t
{
    Point,
    Vertex,
    Primitive,
    Detail
};

enum class StorageType : uint8_t
{
    Bool,
    Int8,
    Int16,
    Int32,
    Int64,
    Float16,
    Float32,
    Float64,
    String,
    Array,
    Dictionary,
    Opaque
};
```

### **Attribute descriptor**

```
struct AttributeDescriptor
{
    std::string name;

    AttributeOwner owner;
    StorageType storage;

    uint32_t tupleSize;
    uint64_t elementCount;

    AttributeSemantic semantic;
    Metadata metadata;
};
```

The attribute descriptor must preserve:

- Attribute ownership.
- Original storage type.
- Tuple size.
- Default value.
- Type information.
- Public/private scope where accessible.
- Transformation semantics.
- Array and string representation.
- Custom options and metadata.

The core should support arbitrary tuple sizes, not only scalar, vector3 and quaternion attributes.

## **6. Geometry semantics and preservation guarantees**

This is one of the most important differences between FastCache and a typical game-oriented geometry compressor.

By default, compression must not:

- Remove geometry.
- Weld points.
- Triangulate polygons.
- Change polygon winding.
- Change primitive order.
- Change point or vertex numbering.
- Delete attributes.
- Convert vertex attributes to point attributes.
- Normalize arbitrary vectors.
- Change packed primitive semantics.
- Change integer identifiers.

Internal spatial reordering is allowed, but the decoder must restore the original ordering unless the user explicitly permits otherwise.

Lossless mode must preserve the original numerical values, including floating-point bit patterns where supported.

Lossy modes must preserve geometry structure and attribute definitions. Only explicitly permitted numerical values may change.

Unsupported primitive types or custom attributes should use native serialization fallback where possible. If they cannot be safely preserved, the encoder must report an error rather than silently discarding data.

# **Part II — Compression engine**

## **7. Universal attribute compression**

The core compression system should operate on numerical streams.

Every attribute is processed using the following pipeline.

**Attribute stream**

Any owner, any tuple size

**Data analysis**

Range · Variation · Type · Repetition

**Block partitioning**

Spatial or sequential

**Encoding selection**

Constant · Quantized · Predictive · Raw

**Byte representation**

Bit packing · Shuffle · Delta

**Lossless compression**

LZ4 · Blosc2 · Zstandard

### **Compression methods**

| Encoding                    | Applicable data                        |
| --------------------------- | -------------------------------------- |
| Raw                         | Any data                               |
| Constant                    | Identical values                       |
| Run-length                  | Repeated values                        |
| Dictionary                  | Strings, repeated tuples               |
| Adaptive quantization       | Floating-point data                    |
| Bit packing                 | Small-range integers                   |
| Delta encoding              | Correlated values                      |
| XOR encoding                | Correlated floating-point bit patterns |
| Octahedral                  | Unit direction vectors                 |
| Quaternion compression      | Unit rotations                         |
| Meshoptimizer               | Compatible numerical streams           |
| Native opaque serialization | Unsupported host data                  |

A single attribute may contain blocks using different compression algorithms.

## **8. Adaptive block quantization**

Reuse the quantization infrastructure proposed for FastVDB.

Each block contains a configurable number of elements, initially 256–1,024.

For every component:

\\[ q=\operatorname{round} \left( \frac{x-x\_{\min}}{x\_{\max}-x\_{\min}} (2^b-1) \right) \\]

Decode using:

\\[ x'=x\_{\min}+ \frac{q}{2^b-1}(x\_{\max}-x\_{\min}) \\]

The method supports arbitrary finite floating-point ranges, including negative numbers and values above one.

### **Supported precision levels**

| Encoding | Bits per component | Raw float32 reduction |
| -------- | ------------------ | --------------------- |
| Q4       | 4                  | 8×                    |
| Q8       | 8                  | 4×                    |
| Q10      | 10                 | 3.2×                  |
| Q12      | 12                 | 2.67×                 |
| Q16      | 16                 | 2×                    |
| Q24      | 24                 | 1.33×                 |
| Raw32    | 32                 | 1×                    |

Actual compression includes block metadata and any additional lossless compression.

### **Error-controlled precision**

Instead of requiring a user to choose a specific bit depth, allow an error tolerance.

\\[ b\_{\min}= \left\lceil \log_2\left( 1+\frac{x\_{\max}-x\_{\min}}{2\epsilon} \right) \right\rceil \\]

Select the smallest supported bit depth satisfying the error threshold.

### **Adaptive precision selection**

Local attribute range

**1.00**

Maximum absolute error

**0.000100**

0.000001

0.0001

0.01

Selected encoding

# **Q16**

Raw payload reduction

# **2.00×**

Ideal scalar quantization calculation. The production encoder must verify reconstructed error, including floating-point rounding.

Production code must handle constant ranges, extreme floating-point values, NaNs, infinities and signed zero.

For blocks that cannot be safely quantized, fall back to raw encoding.

Float64 should retain full precision by default rather than being silently converted to Float32.

## **9. Attribute-specific encoding**

The engine should support optional semantic information that allows it to apply more appropriate compression algorithms.

```
enum class AttributeSemantic : uint8_t
{
    Generic,
    Position,
    Direction,
    Normal,
    Velocity,
    Color,
    Quaternion,
    Matrix,
    Identifier,
    Index,
    TextureCoordinate,
    Weight,
    Scale
};
```

### **Recommended strategies**

| Semantic       | Encoding strategy                    |
| -------------- | ------------------------------------ |
| Position       | Spatially localized XYZ quantization |
| Velocity       | Component-wise adaptive quantization |
| Normal         | Octahedral encoding                  |
| Unit direction | Octahedral encoding                  |
| Quaternion     | Smallest-three representation        |
| Color          | Adaptive RGB / RGBA quantization     |
| UV             | Adaptive component quantization      |
| Identifier     | Lossless integer compression         |
| Matrix         | Generic tuple compression            |
| Scale          | Adaptive scalar/vector quantization  |
| Generic        | Automatic numerical analysis         |

Semantic detection should primarily use attribute type metadata and explicit user settings.

Attribute names can be used as hints, but should not automatically trigger transformations that alter the mathematical meaning of the data.

For example, an attribute named `N` is not guaranteed to contain normalized vectors.

### **9.1 Normal compression**

A normalized three-dimensional vector can be mapped onto a two-dimensional octahedral representation.

Original normal

# **96 bits**

Octahedral normal

# **16–32 bits**

Only use this for confirmed unit vectors and when lossy compression is allowed.

If magnitude matters, store the magnitude separately or use generic vector compression.

### **9.2 Quaternion compression**

For normalized quaternions, encode the index of the largest component and store the remaining three components.

The omitted component can be reconstructed from the unit-length constraint.

| Representation                    | Storage               |
| --------------------------------- | --------------------- |
| Float32 quaternion                | 128 bits              |
| Smallest-three, 16-bit components | Approximately 50 bits |
| Smallest-three, 10-bit components | Approximately 32 bits |

Quaternion sign canonicalization is appropriate when the attribute represents a rotation, but not necessarily when downstream code treats its four numerical components independently.

### **9.3 Matrix compression**

Initially treat matrices as generic numerical tuples.

Do not automatically decompose matrices into translation, rotation and scale. Arbitrary matrices may contain shear, perspective or other information that decomposition could alter.

TRS encoding can be offered as an explicit specialized mode later.

## **10. Lossless integer compression**

Integer attributes often contain substantial redundancy.

For example:

Original particle IDs

12004

12005

12006

12009

12010

Delta representation

12004

1

1

3

1

Small differences can be bit-packed or compressed efficiently without losing any information.

Supported approaches should include frame-of-reference encoding, delta encoding, ZigZag encoding for signed integers, variable-width bit packing, run-length encoding and dictionary compression.

Use per-block integer range analysis to choose a suitable representation.

IDs must always remain exact unless the user explicitly requests their removal.

## **11. Constant and repeated attributes**

Before performing expensive encoding, detect whether attributes contain repeated values.

For example, an attribute containing 10 million identical Float32 values requires 40 MB uncompressed.

A constant representation needs only the value, count and a small header.

Expanded attribute

# **40 MB**

10 million identical floats

Constant value payload

# **4 B**

Plus count and metadata

Houdini and general-purpose compression already exploit some forms of repetition, so this does not translate directly into the same savings over `.bgeo.sc`.

Nevertheless, constant detection is inexpensive and should be performed for every supported attribute type.

### **String attributes**

Use a dictionary representation.

```
Dictionary:
    0 = "water"
    1 = "foam"
    2 = "spray"

Attribute stream:
    0, 0, 0, 1, 1, 2, 0, 0
```

Compress the integer dictionary references independently.

The same approach can be applied to repeated numerical tuples, material assignments and repeated arrays.

# **Part III — Geometry-specific optimization**

## **12. Geometry classification**

The encoder should automatically identify which structural representation applies.

| Geometry classification | Detection                              |
| ----------------------- | -------------------------------------- |
| Point cloud             | Points without connected primitives    |
| Polygon mesh            | Polygon primitives                     |
| Triangle mesh           | Exclusively triangular polygons        |
| Curves                  | Polyline or supported curve primitives |
| Packed instances        | Packed geometry primitives             |
| Volumes                 | VDB or native volume primitives        |
| Mixed geometry          | Multiple primitive types               |
| Generic                 | Unsupported or custom primitives       |

This classification determines topology organization and compression opportunities, not the entire file format.

A single FastCache file should be able to contain several geometry types simultaneously.

A mixed scene containing particles, polygons and curves should not require separate cache files.

## **13. Point cloud compression**

Point clouds benefit from spatial coherence even when their original point ordering is random.

### **13.1 Spatial sorting**

Use Morton ordering or meshoptimizer's spatial sorting functionality to arrange nearby points close together in memory.

Nearby points are grouped together so local position and attribute ranges become smaller.

### **13.2 Block formation**

Initially benchmark blocks containing:

- 128 points.
- 256 points.
- 512 points.
- 1,024 points.
- 4,096 points.

Smaller blocks generally improve local quantization precision, while larger blocks reduce metadata overhead and may improve throughput.

### **13.3 Preserve original ordering**

Spatial sorting generates a permutation.

The encoder must either store the inverse permutation or operate in a mode where original ordering does not need to be preserved.

This can be a significant overhead: an uncompressed 32-bit permutation for 10 million points requires another 40 MB.

For that reason, benchmark three approaches:

| Mode                                | Advantage            | Disadvantage             |
| ----------------------------------- | -------------------- | ------------------------ |
| Original-order blocks               | Fast, no permutation | Weaker spatial coherence |
| Spatial sorting with restoration    | Improved coherence   | Permutation overhead     |
| Spatial sorting without restoration | Maximum compression  | Changes point numbering  |

The encoder should only enable spatial sorting automatically when its compression benefit outweighs the cost of storing and restoring the permutation.

### **13.4 Future improvements**

Spatial octrees, progressive point-cloud loading, bounding-box-based partial loading and predictive attribute encoding could be added later.

## **14. Connected polygonal geometry**

Polygonal geometry consists of point data, topology and several classes of attributes.

The topology should be represented as a variable-length connectivity stream rather than a triangle-only representation.

```
struct PolygonTopology
{
    std::vector<uint64_t> polygonOffsets;
    std::vector<uint64_t> pointIndices;

    std::vector<uint8_t> primitiveFlags;
};
```

For example:

Polygon connectivity

Polygon 0: 0, 1, 2, 3\
\
Polygon 1: 1, 4, 5, 2\
\
Polygon 2: 5, 4, 6, 7, 8

Encoded streams

Counts: 4, 4, 5

Indices: 0, 1, 2, 3, 1, 4, 5, 2, 5, 4, 6, 7, 8

The actual format should also retain primitive order, open/closed flags, vertex order and the mapping required for vertex attributes.

### **14.1 Generic polygon connectivity**

Use lossless compression on polygon sizes and point index streams.

Potential techniques include:

- Delta-encoded point references.
- ZigZag encoding.
- Variable-width integer encoding.
- Repeated polygon-size detection.
- meshoptimizer index sequence compression.
- LZ4 or Zstandard.

This representation supports triangles, quads, n-gons and degenerate polygons without changing topology.

### **14.2 Specialized triangle compression**

For triangle-only geometry, optionally use meshoptimizer's triangle index codec.

**Important implementation caveat:** meshoptimizer's triangle codec can cyclically rotate the vertices within triangles. That is acceptable in many rendering workflows, but it may change Houdini vertex numbering and corner-to-attribute correspondence.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://github.com\&sz=32)

GitHub



The implementation must either record and reverse these rotations, consistently remap vertex attributes and restore original order, or use the order-preserving index sequence codec instead.

For the initial implementation, prioritize exact topology reconstruction over maximum triangle compression.

### **14.3 Shared points and mesh blocks**

Do not independently quantize duplicated points across neighboring mesh chunks.

**Independent positions**

Potential cracks between chunks

**Shared point buffer**

Consistent boundary positions

The first version should encode a shared point array and independent topology streams. Meshlets and independently decodable spatial mesh clusters can be explored later.

## **15. Curve compression**

Curves are particularly suitable for predictive compression because their point ordering often follows a smooth path.

Instead of storing every point directly, predict the next point from previous points.

\\[ \hat P_i=2P\_{i-1}-P\_{i-2} \\]

\\[ R_i=P_i-\hat P_i \\]

Smooth curves tend to produce small second-order prediction residuals.

This could be useful for hair, fur, cables, trails, procedural vegetation and streamline visualization.

Curve counts, control-point connectivity, basis, knots and weights must remain intact where applicable.

Initially support polygonal curves. Bezier and NURBS curves can use native fallback until dedicated serializers are implemented.

## **16. Packed and instanced geometry**

Packed geometry offers a different optimization opportunity: repeated geometry should not need to be stored repeatedly.

Represent packed instances using prototype references, transforms and per-instance attributes.

```
struct InstanceRecord
{
    uint64_t prototypeID;
    uint64_t transformIndex;
    uint64_t attributeIndex;
};
```

Deduplication must preserve packed primitive properties, pivot information, transform semantics and external file references.

Houdini already has efficient packed geometry representations. FastCache should preserve and build upon them instead of unpacking and recompressing everything.

Cross-frame prototype sharing can become especially useful for RBD simulations and repeated animated assets.

## **17. Volume support**

The previously proposed FastVDB architecture can become another geometry adapter.

It would reuse the same:

- Attribute descriptors.
- Component quantization.
- Bit-packing system.
- Chunk container.
- Parallel execution.
- Error handling.
- Quality controls.

The specialized volume adapter would handle sparse tree topology, leaf values, transforms and grid metadata.

For the first geometry-focused release, unsupported volume primitives should use native fallback where possible. A dedicated compressed VDB implementation can be added without modifying the container's fundamental architecture.

# **Part IV — Automatic compression decisions**

## **18. Adaptive codec selection**

The user should not have to manually select a compression algorithm for every attribute.

The encoder should examine each block and choose an encoding based on its characteristics and the user's error budget.

**Analyze attribute block**

Are all values identical?

Constant encoding

No ↓

Is the attribute an integer?

Lossless bit packing / delta

No ↓

Is lossless mode required?

Raw / predictive lossless

No ↓

Is a specialized semantic available?

Normal / quaternion codec

No ↓

Are values locally correlated?

Quantization / prediction

No ↓

Generic quantization or raw fallback

Optional lossless compression

The encoder should not exhaustively test every possible codec on every block. Doing so would undermine the encoding-speed objective.

### **Suggested selection procedure**

Sample a limited number of representative blocks from each attribute and collect basic statistics:

```
struct StreamStatistics
{
    double minimum;
    double maximum;
    double mean;
    double variance;

    double adjacentDifference;
    double zeroFraction;
    double repeatedValueFraction;

    bool isConstant;
    bool containsNonFinite;
};
```

Use these statistics to shortlist one or two likely encoders.

Benchmark the shortlisted encoders on the sample and select an attribute-level strategy. Individual blocks can still use constant or raw fallbacks.

### **Optimization objective**

Codec selection should balance compressed size and computational cost.

\\[ C=\frac{S}{B\_{\text{disk}}} +w_eT\_{\text{encode}} +w_dT\_{\text{decode}} \\]

Where \\(S\\) is compressed size, \\(B\_{\text{disk}}\\) is storage throughput and the weights define the importance of encoding and decoding speed.

A production caching preset might prioritize encoding and decoding equally. A playback-focused preset could prioritize decoding, while an archival preset could prioritize file size.

## **19. Compression presets**

Provide meaningful high-level presets instead of overwhelming users with technical options.

| Preset     | Compression behavior                                 |
| ---------- | ---------------------------------------------------- |
| Lossless   | No numerical changes                                 |
| Fast       | Lightweight quantization and LZ4                     |
| Production | Error-controlled quantization, fast attribute codecs |
| Balanced   | More aggressive quantization and prediction          |
| Compact    | More expensive compression, Zstandard                |
| Preview    | Reduced precision with relaxed tolerances            |
| Temporal   | Optional inter-frame prediction                      |

All presets except explicitly destructive modes should preserve topology and attribute definitions.

### **Quality parameter**

A global quality slider can map to sensible default tolerances, but position accuracy should also have a meaningful absolute or relative spatial control.

For example:

- Maximum position error as a fraction of average point spacing.
- Maximum position error in Houdini units.
- Maximum normal angular error.
- Maximum relative scalar error.
- Maximum quaternion angular error.

Do not map the quality slider to the same fixed bit depth for every attribute.

# **Part V — File format**

## **20. Binary container specification**

Proposed extension: `.fcache`

The format should support multiple geometry types and attribute ownership classes in one independently readable container.

### **FastCache binary layout**

File header

Magic · Version · Flags · File size

Geometry directory

Element counts · Primitive types · Geometry sections

Attribute schema

Names · Owners · Storage types · Semantics

Topology directory

Connectivity · Primitive definitions · Groups

Chunk directory

Offsets · Sizes · Encoders · Dependencies

Attribute chunks

Independently compressed numerical streams

Topology chunks

Lossless structural data

Optional native payloads

Unsupported or opaque geometry types

### **File header**

```
struct FileHeader
{
    char magic[8];

    uint16_t majorVersion;
    uint16_t minorVersion;

    uint32_t flags;

    uint64_t fileSize;
    uint64_t geometryDirectoryOffset;
    uint64_t attributeDirectoryOffset;
    uint64_t chunkDirectoryOffset;

    uint64_t chunkCount;
};
```

### **Chunk descriptor**

```
struct ChunkDescriptor
{
    uint64_t fileOffset;
    uint64_t compressedSize;
    uint64_t decodedSize;

    uint64_t elementOffset;
    uint64_t elementCount;

    uint32_t streamID;

    uint16_t encoding;
    uint16_t compression;

    uint32_t flags;
    uint32_t checksum;
};
```

### **Codec identifiers**

Maintain stable identifiers for every released encoding.

```
enum class CodecID : uint16_t
{
    Raw             = 0,
    Constant        = 1,
    Quantized       = 2,
    IntegerDelta    = 3,
    Dictionary      = 4,
    Octahedral      = 5,
    Quaternion      = 6,
    MeshoptVertex   = 7,
    MeshoptIndex    = 8,
    MeshoptSequence = 9,
    FloatXOR        = 10,
    NativePayload   = 11
};
```

Secondary compression should have a separate identifier.

### **Format requirements**

- Explicit little-endian serialization.
- No direct serialization of padded C++ structures.
- 64-bit element counts and file offsets.
- Versioned encoding algorithms.
- Independent chunk decompression.
- Selective attribute loading.
- Optional checksums.
- Corruption and allocation bounds checking.
- Atomic replacement of completed cache files.
- Decoder limits for malformed or malicious files.
- Documentation of each released bitstream.

External codec versions should be pinned and compatibility tested before upgrading.

## **21. Attribute-based selective loading**

This could become a major advantage over conventional cache formats.

Suppose a particle simulation contains 20 attributes, but the user only needs positions and velocities for a particular operation.

FastCache should be able to load just those streams.

### **Example selective cache loading**

P

60 MB

v

60 MB

Cd

60 MB

id

20 MB

pressure

20 MB

Other attributes

140 MB

Full decoded payload

# **360 MB**

Requested attributes

# **120 MB**

Illustrative uncompressed attribute sizes. Necessary topology, metadata and other dependencies must also be loaded.

To support this, attributes must not be indiscriminately interleaved into one compressed stream.

Attribute grouping may improve compression in some cases, but independently compressed streams provide greater flexibility.

Possible read options include attribute patterns, owner filters, primitive types, bounding boxes and preview resolution.

Bounding-box partial loading is more complex for connected geometry and should not be part of the initial implementation.

# **Part VI — Performance**

## **22. High-throughput execution**

The architecture should minimize memory traffic rather than focusing exclusively on the compression kernel.

Chunked parallel pipeline. Extraction, encoding and disk I/O operate concurrently on successive chunks.

### **Encoding pipeline**

1. Inspect geometry schema and primitive types.
2. Build any necessary topology or spatial mappings.
3. Extract attribute blocks.
4. Analyze and encode blocks in parallel.
5. Apply secondary compression.
6. Stream completed chunks to disk.
7. Finalize directory and header.

### **Decoding pipeline**

1. Read header and directories.
2. Determine required streams.
3. Allocate output geometry storage.
4. Read and decompress chunks in parallel.
5. Decode values directly into output buffers where possible.
6. Restore ordering.
7. Reconstruct topology and primitive data.
8. Finalize attributes and groups.

### **Important optimization principles**

Use bounded queues, reusable memory pools, aligned buffers, contiguous arrays, per-thread codec contexts and SIMD-friendly loops.

Avoid allocating memory for every small block, oversubscribing CPU threads or making multiple full copies of the geometry.

For Houdini, investigate direct bulk access to GA attribute storage instead of iterating through every attribute value using high-level APIs.

The cost of rebuilding a `GU_Detail` may be more important than the actual decoding speed.

## **23. Chunk sizing**

Distinguish between small quantization blocks and larger I/O chunks.

| Unit               | Proposed size      | Purpose                          |
| ------------------ | ------------------ | -------------------------------- |
| Quantization block | 256–1,024 elements | Local precision                  |
| Codec batch        | 16–256 KB          | Efficient processing             |
| I/O chunk          | 1–8 MB             | Parallel disk and entropy coding |
| Frame              | Variable           | Independent cache access         |

Benchmark chunk sizes rather than hardcoding one configuration.

Very small chunks introduce excessive compression headers and allocation overhead. Very large chunks reduce parallelism and selective loading efficiency.

### **Secondary compression**

Test the following configurations:

| Configuration       | Intended use                      |
| ------------------- | --------------------------------- |
| None                | Already compressed or random data |
| LZ4                 | Fast caching                      |
| Blosc2 + shuffle    | Typed numerical data              |
| Blosc2 + bitshuffle | Low-entropy numerical bits        |
| Zstd level 1        | Balanced compression              |
| Zstd level 3        | Compact caching                   |

Blosc2 provides these filter and compression combinations through an existing library.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://blosc.org\&sz=32)

C-Blosc2 documentation+1



Avoid blindly applying secondary compression to every stream. If it produces insignificant savings, store the original encoded payload.

## **24. Compression speed versus disk speed**

The actual goal is not just fast codec throughput. It is fast total cache loading and saving.

### **Cache performance model**

Raw geometry size

**1000 MB**

Native compression ratio

**2.0×**

FastCache raw compression ratio

**8.0×**

Storage bandwidth

**2.0 GB/s**

Encoding throughput

**5 GB/s**

Decoding throughput

**10 GB/s**

Native disk I/O alone

**250 ms**

FastCache encode + write

**263 ms**

FastCache read + decode

**163 ms**

Native file size

# **500.0 MB**

FastCache file size

# **125.0 MB**

Theoretical serial execution model. Native codec processing, geometry extraction, reconstruction and parallel I/O overlap are excluded. This is not a benchmark.

On fast NVMe drives, compression overhead becomes more significant. On network storage, slower SSDs or hard drives, reduced file size may provide even greater performance improvements.

# **Part VII — Temporal compression**

## **25. Optional sequence compression**

Temporal compression should be an extension, not a requirement of the underlying format.

The default FastCache file must remain independently decodable.

Once the spatial codec is complete, introduce a sequence container that supports short groups of frames.

Keyframe

Predicted frame

Temporal compression should support different strategies depending on geometry structure.

| Geometry             | Prediction strategy                         |
| -------------------- | ------------------------------------------- |
| Stable topology      | Reuse connectivity                          |
| Deforming geometry   | Position and attribute residuals            |
| Persistent particles | ID-based correspondence                     |
| Packed instances     | Shared prototypes and transform deltas      |
| Curves               | Shared structure or control-point residuals |
| Changing topology    | Independent frame fallback                  |
| Volumes              | Spatial or velocity-based prediction        |

### **25.1 Shared stream detection**

The simplest temporal optimization is detecting streams that do not change between frames.

For example, a deforming mesh may retain identical UVs, topology, groups and materials throughout an animation.

#### **Static versus animated geometry streams**

Topology

UVs

Material assignments

Point positions

Velocity

Normals

Store static streams once and reference them from subsequent frames. Animated streams remain independently encoded or predicted.

This provides substantial benefits without requiring complex motion estimation.

Use stream hashing followed by equality verification to identify identical data. Maintain explicit references in the sequence directory.

### **25.2 Numerical temporal prediction**

For deforming geometry:

\\[ R_t=P_t-\tilde P\_{t-1} \\]

With velocity:

\\[ R_t=P_t-(\tilde P\_{t-1}+\tilde v\_{t-1}\Delta t) \\]

Encode residuals using the same adaptive compression infrastructure.

Always predict from previously reconstructed values, not the original uncompressed frame, to prevent encoder/decoder divergence.

### **25.3 Changing particle counts**

When stable, unique particle IDs exist, represent births, deaths and updates.

If IDs are missing, duplicated or unstable, disable ID-based prediction and fall back to independently encoded frames.

### **25.4 Changing mesh topology**

Do not attempt general inter-frame surface correspondence in the initial implementation.

It is a substantial research problem and could introduce expensive encoding, unstable correspondence and limited random access.

Instead, benefit from spatial compression and shared attributes where possible.

# **Part VIII — Houdini integration**

## **26. Integration strategy**

Initially target Houdini 22 through the HDK.

The core library should remain usable outside Houdini, while the adapter handles conversion between `GU_Detail` and the FastCache representation.

### **Phase A — Standalone development tool**

Proposed CLI commands:

```
fcache encode input.bgeo.sc output.fcache \
    --preset production

fcache decode output.fcache reconstructed.bgeo

fcache info output.fcache

fcache benchmark input.bgeo.sc \
    --presets all

fcache verify input.bgeo.sc output.fcache
```

A Houdini-linked CLI can be used initially for native `.bgeo` access. The core codec itself does not need to link against Houdini.

### **Phase B — Read and Write SOPs**

Create dedicated nodes for early testing.

**FastCache Write**

Cache arbitrary incoming geometry.

**FastCache Read**

Reconstruct ordinary Houdini geometry.

### **Proposed Write SOP interface**

### **FastCache Write**

UI concept

File path

$HIP/cache/geometry.$F4.fcache

Compression presetProduction

Quality

**90%**

Maximum position error (Houdini units)

Geometry optimizationAutomatic

Preserve original element ordering

Asynchronous writing

#### **Attribute overrides**

**P**

Position tolerance

Automatic

**v**

Adaptive vector

Automatic

**N**

Normal encoding

Automatic

**id**

Lossless integer

Lossless

**\***

Remaining attributes

Automatic

Save to DiskLoad from Disk

Interactive parameter mock-up only. Actual caching would be performed by the Houdini plugin.

### **Phase C — Native format integration**

The eventual goal is to register `.fcache` as a native Houdini geometry format using a `GEO_IOTranslator`.

SideFX supports direct geometry translators through HDK DSOs, allowing a custom decoder to construct Houdini geometry without requiring an intermediate `.bgeo` file.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://www.sidefx.com\&sz=32)

sidefx.com+1



This should enable compatibility with standard File SOP and File Cache workflows, subject to testing the relevant Houdini integration behavior.

The FastCache SOP can still provide more advanced controls and compression statistics.

# **Part IX — Benchmarking and correctness**

## **27. Benchmark dataset**

A universal geometry codec must be evaluated against many different geometry categories.

| Dataset              | Tests                                 |
| -------------------- | ------------------------------------- |
| Random point cloud   | High-entropy data                     |
| FLIP particles       | Spatial coherence, changing counts    |
| POP particles        | Persistent IDs and attributes         |
| Whitewater           | Sparse moving clusters                |
| MPM                  | Numerous numerical attributes         |
| Fluid surface mesh   | Changing topology                     |
| High-resolution scan | Dense irregular connectivity          |
| CAD-derived mesh     | Large polygonal assets                |
| Character mesh       | Vertex attributes and stable topology |
| Vellum cloth         | Temporal position coherence           |
| Hair and fur         | Curve compression                     |
| RBD pieces           | Packed geometry                       |
| Vegetation           | Instancing and repeated geometry      |
| Mixed geometry scene | General compatibility                 |
| Synthetic geometry   | Controlled correctness testing        |

Also include Float64 positions, extreme numerical ranges, arrays, dictionaries, strings, non-finite values, empty geometry, isolated points, degenerate polygons and unsupported primitive types.

## **28. Benchmark metrics**

Each benchmark should produce a machine-readable report.

```
Geometry type
Point count
Vertex count
Primitive count
Attribute count

Raw payload size
Native .bgeo.sc size
FastCache size

Geometry extraction time
Spatial sorting time
Encoding time
Secondary compression time
File writing time

File reading time
Decompression time
Ordering restoration time
Geometry reconstruction time

Total encoding time
Total decoding time
Peak memory usage

Position maximum error
Position RMS error
Normal angular error
Attribute maximum error
Topology equality
Ordering equality
```

Benchmark against:

- Uncompressed `.bgeo`.
- Standard `.bgeo.sc`.
- Reduced-precision `.bgeo.sc`.
- Houdini Fluid Compress where applicable.
- Draco on supported geometry.
- meshoptimizer directly.
- Generic Blosc2 compression.

Houdini already uses compressed `.bgeo.sc` as its standard general-purpose cache format, and Fluid Compress provides specialized particle optimizations. Both are important baselines.&#x20;

[image](https://www.google.com/s2/favicons?domain=https://www.sidefx.com\&sz=32)

sidefx.com+1



### **Hypothetical benchmark visualization**

The following illustrates the type of report the benchmark system should produce. All values are hypothetical.

### **Relative cache size by geometry type**

.bgeo.sc

FastCache production

FastCache compact

Particle simulation

100%

40%

22%

Fluid mesh

100%

47%

30%

Character mesh

100%

38%

25%

Curves / hair

100%

33%

18%

Packed geometry

100%

70%

55%

Random point cloud

100%

65%

48%

Example reporting format only. Native cache size is normalized to 100%. No actual compression measurements have been performed.

Compare codecs at equivalent error tolerances wherever possible. Comparing an aggressively lossy codec with a lossless one without documenting the error budget would be misleading.

## **29. Correctness requirements**

Lossless round-trip tests should verify geometry semantics, not just compare bounding boxes or rendered appearances.

Required tests include point counts, vertex counts, primitive counts, connectivity, polygon winding, primitive ordering, attribute values, attribute ownership, attribute type information, group membership and packed geometry properties.

Lossy tests must additionally verify that the requested error tolerances are respected.

### **Special cases**

| Case                  | Required behavior                            |
| --------------------- | -------------------------------------------- |
| Empty geometry        | Valid round trip                             |
| Constant attributes   | Constant encoding                            |
| Negative values       | Supported                                    |
| Values outside 0–1    | Supported                                    |
| Float64               | Preserve original precision in lossless mode |
| NaN / infinity        | Preserve or explicitly reject                |
| Duplicate IDs         | Disable temporal ID matching                 |
| Non-unit normals      | Generic encoding                             |
| Non-unit quaternions  | Generic encoding                             |
| Large point counts    | 64-bit indexing or partitioning              |
| Unsupported primitive | Native fallback or clear error               |
| Corrupted file        | Safe rejection                               |
| Mixed geometry        | Preserve global relationships                |

Implement fuzz testing for the file decoder. Cache files should be treated as untrusted input.

# **Part X — Development roadmap**

## **30. Implementation phases**

**1**

**Core numerical compression**

2–4 days

Implement lossless streams, adaptive quantization, constant detection, bit packing and LZ4.

**2**

**Universal geometry representation**

3–7 days

Implement attribute descriptors, ownership classes, groups, topology streams and generic geometry structures.

**3**

**Container and CLI**

3–5 days

Implement the binary format, independent chunks, reader, writer, diagnostics and benchmark commands.

**4**

**Houdini integration**

5–10 days

Extract and reconstruct GU_Detail geometry, add SOP nodes and support native fallbacks.

**5**

**Specialized geometry codecs**

1–2 weeks

Integrate meshoptimizer, spatial point ordering, normal encoding, quaternions and connectivity compression.

**6**

**Performance optimization**

1–2 weeks

Profile allocations, memory traffic, multithreading, SIMD, disk throughput and HDK reconstruction.

**7**

**Extended geometry support**

2–4 weeks

Packed primitives, advanced curves, native translator, VDB integration and complex attributes.

**8**

**Temporal compression**

2–6 weeks

Shared stream detection, keyframes, stable topology prediction and persistent particle IDs.

These estimates assume an experienced developer, AI-assisted coding and successful dependency integration. The largest uncertainty is the breadth of Houdini geometry semantics, especially custom attributes and primitive types.

A focused prototype could be developed in a couple of weeks. A genuinely universal, production-ready `.bgeo.sc` alternative would be a substantially larger project.

## **31. Minimum viable product checklist**

The initial implementation should be useful across different geometry types without attempting to support every specialized compression algorithm.

### **Development checklist**

0/23

Create C++20 CMake project

Implement generic attribute stream abstraction

Support point, vertex, primitive and detail attributes

Support arbitrary numerical tuple sizes

Implement lossless numerical encoding

Implement constant and dictionary encoders

Implement adaptive Q4/Q8/Q12/Q16 quantization

Integrate LZ4 and Blosc2

Implement generic polygon connectivity

Support point clouds and polygonal curves

Preserve point and primitive ordering

Preserve groups and attribute metadata

Implement versioned binary container

Implement unsupported-data fallback policy

Implement independent compression chunks

Implement parallel encoding and decoding

Create Houdini 22 geometry adapter

Create Read and Write SOPs

Implement round-trip correctness tests

Implement numerical error verification

Implement benchmark CLI

Benchmark against .bgeo.sc

Test mixed geometry and edge cases

&#x20;Copy development checklist

## **32. MVP acceptance criteria**

The first release should be considered successful when it:

- Reliably round-trips supported geometry without structural data loss.
- Supports both point clouds and connected polygonal geometry.
- Preserves arbitrary supported attributes.
- Provides lossless and error-controlled lossy compression.
- Handles signed and high-dynamic-range values.
- Provides meaningful file-size reduction over native caches.
- Achieves competitive end-to-end save and load times.
- Supports independent frame access.
- Requires no GPU, neural network or external model.
- Clearly identifies unsupported data instead of silently losing it.

## **33. Expected compression potential**

A useful way to estimate the potential is to model how much of a geometry cache consists of compressible numerical attributes.

### **Geometry attribute storage estimator**

Point count

**10 million**

Additional scalar attributes

**6**

Additional vector3 attributes

**2**

Position precision

8 bit12 bit16 bit24 bit

Attribute precision

4 bit8 bit12 bit16 bit

Additional compression (assumed)

**1.5×**

Native cache compression (assumed)

**1.8×**

Include 32-bit point permutation overhead

Raw attributes

**640.0 MB**

Native compressed attributes

**355.6 MB**

FastCache attributes

**136.7 MB**

Reduction vs. native cache

# **2.60×**

Storage saved vs. native

# **61.6%**

Includes positions, one lossless 32-bit ID and the selected attributes. Excludes topology, container headers and quantization ranges. Additional compression ratios are assumptions rather than benchmark results.

## **34. Recommended development priorities**

I would prioritize the following implementation path rather than immediately developing every specialized mode.

**Universal geometry abstraction**

**Generic numerical attribute compression**

Lossless · Adaptive quantization · Constants

**Lossless topology compression**

Preserve all geometry relationships

**Parallel chunked container**

Fast saving · Fast loading · Selective streams

**Benchmark against native Houdini caching**

Spatial points

Meshoptimizer

Temporal streams

The biggest mistake would be building an extremely sophisticated particle compressor and then trying to retrofit arbitrary geometry support into it.

Instead, the foundational product should be a **universal, error-controlled attribute and geometry serialization library**, with specialized compression strategies implemented as optional optimizations.

That way, even if a particular geometry type has no specialized encoder, the user still benefits from adaptive numerical compression, constant detection, lossless stream compression and high-speed I/O.

Ultimately, I think the strongest product would be one where an artist can replace a File Cache SOP with FastCache, choose a quality setting and continue working without caring whether the incoming geometry is a fluid simulation, a character, a procedural environment, a collection of curves or a mixture of all of them.