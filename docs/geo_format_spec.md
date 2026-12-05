# SmallCache Geo binary format 1.0

A `.fcache` file stores one independently decodable geometry frame. Integers and Float32 bit patterns in the container are little-endian. The payload uses a native Houdini binary geometry stream and zero or more numeric attribute streams. Reading the container and decoding its numeric blocks requires no Houdini APIs. Reconstructing the complete geometry requires a compatible Houdini geometry reader.

Writers emit version 1.0, and readers reject any other version.

## Header and directory

The 32-byte header contains the four-byte magic `SCGE`, major and minor versions as two 16-bit values, a reserved zero 32-bit field, a 32-bit directory entry count, a 64-bit directory offset, and the total 64-bit file size.

Each directory record contains the 64-bit inclusive start and exclusive end offsets of the stream, an 8-bit stream ID, a 16-bit name length, and the name bytes. Streams are consecutive in directory order just after the header. IDs 1 through 4 represent point, vertex, primitive, and detail attributes. The final stream has ID 0 and an empty name and contains the native payload. An optional empty-name stream with ID 5 immediately precedes it and stores vertex order. Load the native payload and apply vertex ordering before attaching the numeric streams.

An optional empty-name stream with ID 6 follows the attribute streams and precedes the optional vertex order and native payload. When present, apply this experimental layout after restoring native vertex order and before writing numeric attribute streams.

## Chunks

Each stream contains consecutive chunks. The 20-byte chunk header contains an 8-bit kind, an 8-bit secondary compression ID, 16 reserved zero bits, a 32-bit element count, 32-bit uncompressed and stored lengths, and a 32-bit IEEE CRC-32 of the preceding 16 header bytes followed by the stored payload. Chunks decode independently. The writer uses a temporary sibling file and publishes the completed frame with an atomic replacement.

Secondary compression IDs: 0 raw, 1 C-Blosc LZ4, 2 C-Blosc Zstandard, 3 rANS entropy coding (see [rANS secondary codec](#rans-secondary-codec)). A writer asked for rANS keeps, per chunk, the smallest of rANS, C-Blosc Zstandard and raw, so a single file may mix IDs 0, 2 and 3. Stored lengths must be smaller than uncompressed lengths unless the ID is 0.

- **Metadata (kind 1)** starts each numeric stream. The payload contains the 8-bit owner ID, a 32-bit tuple width, a 64-bit total element count, an 8-bit storage code (0 Float32, 1 Float16, 2 Int8, 3 Int16, 4 Int32, 5 Int64, 6 UInt8) and a Float64 grid step (0 when absent), then the name bytes. A numeric stream must match an attribute of the same owner, name, storage, tuple width, and element count in the native payload.
- **Native (kind 4)** stores up to 2 MiB of native Houdini binary geometry per chunk. The chunk element count equals the decoded byte length. Concatenate the native chunks before reading the payload. The payload carries topology, groups, attribute definitions, data streams outside the numeric codec, and zeroed placeholders for numeric attributes encoded separately. Houdini defines the representation of packed geometry and external references.
- **FloatTuples (kind 5)** stores Float32 and Float16 attributes. A chunk contains up to 16 consecutive blocks of 512 tuples, with a shorter final block if required. For a tuple width `w`, a full chunk contains `512 * clamp(floor(1048576 / (512 * 4 * w)), 1, 16)` tuples. Supported widths are 1 to 4096. The chunk begins with the first block's 32-bit byte length followed by its data, then repeats this structure for each subsequent block. Tuples are stored in element index order.
- **VertexOrder (kind 6)** stores up to 65,536 unsigned 64-bit indices per chunk. Each original vertex index appears once, in primitive traversal order. The decoder restores global vertex numbering while keeping the original corner order, winding, groups, and vertex attribute assignments.
- **IntTuples (kind 20)** stores Int8, UInt8, Int16, Int32 and Int64 attributes losslessly, with the same chunk and block structure as FloatTuples.

### Float blocks

Each block encodes the components in tuple order. Each component starts with an 8-bit mode.

| Mode | Payload |
| --- | --- |
| 0 | One exact Float32 bit pattern repeated for every tuple in the block |
| 1–24 | Float32 minimum and maximum, followed by unsigned codes of `mode` bits packed least-significant bit first. Unused bits in the last byte are zero. |
| 32 | Original Float32 bits grouped by byte plane, from least to most significant byte |
| 33 | Predictive grid, byte planes: 8-bit plane count `P` (0–4), varint `zigzag(q₀)`, then `P` byte planes of `zigzag(qᵢ − qᵢ₋₁)` for `i = 1..n−1`. Plane `k` holds byte `k` of every residual. |
| 34 | Predictive grid, bit-packed: 8-bit width `W` (1–32), varint `zigzag(q₀)`, then `n−1` residuals `zigzag(qᵢ − qᵢ₋₁)` of `W` bits packed least-significant bit first with zero padding |
| 35 | Raw Float16: the low bytes of all half-precision bit patterns, then their high bytes |
| 36 | Float16 ordered delta: 8-bit plane count `P` (1–3), then `P` byte planes of `zigzag(oᵢ − oᵢ₋₁)` for `i = 0..n−1` with `o₋₁ = 0`, where `o` is the ordered value of each half-precision bit pattern |
| 37 | Float32 ordered delta: as mode 36 with Float32 bit patterns and `P` from 1 to 5 |

Quantized values are reconstructed as `float(double(min) + (double(code) / levels) * (double(max) - min))`, where `levels = 2^mode - 1`.

Grid modes reconstruct `float(double(q) * step)`, where `step` is the stream's grid step from its metadata chunk, shared by every block of the stream so that residuals stay small across blocks. The writer uses `step = 2 × absolute limit × 0.99` when the attribute has an absolute limit. Grid modes are invalid when the step is zero, and `|q| ≤ 2³⁰`.

The ordered value of a bit pattern is its magnitude bits for a positive sign and `−magnitude − 1` for a negative sign, so it increases with the encoded value, keeps `−0` and `+0` distinct, and maps every pattern including NaN payloads one-to-one. Ordered-delta modes are lossless.

`zigzag(x) = (x << 1) ^ (x >> 63)` over 64-bit integers. Varints are unsigned LEB128.

The encoder verifies each reconstructed value against the selected limit. An absolute limit uses a fixed distance, and a relative limit scales with the magnitude of the original value. For each block component the writer picks the smallest estimated encoding among the valid modes. The file stores the selected block encoding, so the decoder can reconstruct values without the original tolerances. A component containing a non-finite value, negative zero, or a subnormal uses an exact mode.

Float16 attributes are carried as Float32 values that are exactly representable in Float16. The decoder rounds every reconstructed value to Float16 (round to nearest even) before writing the attribute, and the encoder verifies error limits after that rounding.

### Integer blocks

Each IntTuples block encodes the components in tuple order. Each component starts with an 8-bit mode:

- **0, constant:** varint `zigzag(value)`.
- **1–8, delta:** varint `zigzag(v₀)`, then `mode` byte planes of `zigzag(vᵢ − vᵢ₋₁)` modulo 2⁶⁴ for `i = 1..n−1`.
- **9–16, offset:** varint `zigzag(minimum)`, then `mode − 8` byte planes of `(vᵢ − minimum)` modulo 2⁶⁴ for all `n` values.

The decoder rejects values outside the range of the declared storage.

## Experimental layout stream

### Metadata

The metadata chunk (kind 1) contains a 32-bit connectivity column count (polygon width), a Float64 position step, a 32-bit UV tuple width, and a Float64 UV step. Zero steps indicate absent quantized streams. These are followed by a 32-bit connectivity mode (0 absent, 1 delta, 2 topology), a 32-bit position mode and a 32-bit UV mode (0 delta, 1 parallelogram), a 32-bit polygon count and a 64-bit corner count, for 48 bytes in total.

The polygon count is zero when the decoder has no polygon structure. It must be non-zero for topology connectivity and for parallelogram positions or UVs, which also require connectivity mode 1 or 2. The corner count is zero when connectivity is absent and otherwise equals the connectivity length.

### Chunks

The remaining chunk kinds appear in strictly increasing order. Chunk count is the number of integer components, and the payload contains one plane per column. The decoded byte length divided by the component count gives the stored integer width of 1, 2, or 4 bytes. Chunks have at most 262,144 components. Delta-coded streams start each column, and each chunk, with a predictor of zero and store ZigZag-coded differences modulo 2³². Secondary compression may bit-shuffle the integer words.

| Kind | Data |
| --- | --- |
| 8 | Optional original point indices in stored spatial order, using one delta-coded column |
| 9 | Quantized point positions with three columns: delta-coded in position mode 0, parallelogram residuals in position mode 1 |
| 10 | Quantized per-point UV values using the declared UV width: delta-coded in UV mode 0, parallelogram residuals in UV mode 1 |
| 11 | Ascending corner indices of UV exceptions using one delta-coded column |
| 12 | UV values for those exceptions using the declared UV width and delta coding |
| 13 | Delta connectivity: `zigzag(corner[i] − corner[i−1])` in one column, in global corner order |
| 14 | Polygon sizes, one exact column. Present only when sizes differ from the polygon width. |
| 15–18 | Topology connectivity streams: start ranks, packed corner symbols, explicit point ranks and new point numbers |

The Houdini payload contains polygon sizes, open or closed flags, groups, and attribute definitions. Layout streams replace selected payload values including point references, positions, and UVs. Other data follows the numeric stream representation.

### Polygon structure

Polygon sizes come from kind 14, or every polygon has `polygonWidth` corners. The sizes must add up to the corner count. Corners are numbered consecutively across polygons in order.

### Position and UV order

In mode 0 with connectivity, positions are stored in order of the first occurrence of each point in the connectivity, followed by unreferenced points in original index order. The point-order stream applies to position-only layouts and supplies a permutation to restore original numbering. Positions and UVs are reconstructed by multiplying their signed integers by the corresponding step and rounding to Float32.

### Parallelogram prediction (mode 1)

Visit polygons in order and corners in stored order within each polygon. A point is decoded at its first occurrence. Unreferenced points are decoded afterwards in ascending index order. For polygon size `N`, corner `k` and point `v = q[k]`, let `a = q[(k+N−1) mod N]`, `b = q[(k+N−2) mod N]` and `c = q[(k+N−3) mod N]`. A point counts as decoded only if it was decoded before `v`. The prediction of each integer component is:

1. `P[a] + P[c] − P[b]` modulo 2³² when `a`, `b` and `c` are decoded,
2. otherwise `(int64(P[a]) + int64(P[c])) >> 1` with an arithmetic shift when `a` and `c` are decoded,
3. otherwise `P[a]` when `a` is decoded,
4. otherwise the previously decoded point, or zero for the first point.

The stored code is `zigzag(uint32(value) − uint32(prediction))`, and the decoder computes `prediction + unzigzag(code)` modulo 2³². The point count is the number of residuals divided by the tuple width, and every corner must reference a point below it.

### Topology connectivity (connectivity mode 2)

The coder tracks open directed edges. Points are numbered in order of first use. `base` starts at zero and is one more than the largest original point number seen so far. A point's last use is the latest corner that referenced it. Its MRU rank is the number of distinct points used more recently. An open edge's rank is the number of open edges created after it.

Each point keeps an incoming list of the open edges that end at it, newest first. For corner `k > 0`, with `prev` the previous corner's point, the candidates are the sources of the first eight entries of `prev`'s incoming list. For the last corner of a polygon, the candidates whose own incoming lists (first eight entries) hold an open edge from the polygon's first corner move to the front in a stable partition. Keep the first three.

Each corner has a symbol: 0 NEW, 1 EXPLICIT, 2 START (corner 0 only), or `2 + j` for candidate `j` (corners after the first). Kind 16 packs the symbols of each polygon in groups of three as `s₀ + 5·s₁ + 25·s₂`, padding the last group with zeros, for `ceil(N/3)` values per polygon.

- **NEW** reads the next kind-18 value `c` and decodes the never-seen point `(uint32(base) + unzigzag(c)) mod 2³²`, then sets `base = max(base, id + 1)`.
- **EXPLICIT** reads the next kind-17 value as the MRU rank of an already-seen point. It must be below the number of distinct points seen.
- **START** reads the next kind-15 value as an open-edge rank and decodes the target point of that edge. It must be below the open-edge count.

After each corner, update its point's last use. After each polygon, for each edge `a = p[j] → b = p[(j+1) mod N]`: search the first 32 entries of `a`'s incoming list for an open edge from `b`, and remove it if found. Otherwise add `a → b` as an open edge at the head of `b`'s incoming list. All four topology streams must be fully consumed.

The writer encodes delta and topology connectivity, and mode 0 and mode 1 positions and UVs, and keeps the smaller of each.

## rANS secondary codec

Codec 3 is valid only in Geo containers, with a stored length of at least 2 bytes and less than the uncompressed length. The decoder never reads out of bounds and rejects any violation below.

The payload starts with a width byte `W` from 0 to 3. Words are `w = 1 << W` bytes, `count = rawSize / w` words, and `tail = rawSize % w` bytes, with `rawSize ≥ w`. For each byte plane `p = 0..w−1` (plane 0 is the least significant byte of each word) the payload holds a mode byte from 0 to 8:

- **0, constant:** one value byte for every word.
- **1, raw:** `count` literal bytes.
- **2–8, context coded:** one frequency table per context, a varint `L` (at most five bytes, even, at least 4, within the remaining input), and a plane stream of `L` bytes holding a 4-byte initial state followed by 16-bit words.

The `tail` bytes follow the last plane, and the payload must end there.

Contexts use `prev1` and `prev2`, the previous two complete words as unsigned 64-bit integers (zero before the start). `lowerByte` is plane `p − 1` of the current word. `bw(x)` is the bit width of `x` (0 for zero), and `W8 = 8w`. Modes 6 and 7 are invalid for plane 0.

| Mode | Context | Contexts |
| --- | --- | --- |
| 2 | 0 | 1 |
| 3 | `bw(prev1)` | `W8 + 1` |
| 4 | `min(bw(prev1 + prev2), W8 + 1)` with a wrapping sum | `W8 + 2` |
| 5 | byte `p` of `prev1` | 256 |
| 6 | `lowerByte` | 256 |
| 7 | `min(bw(prev1 + prev2), W8 + 1) * 2 + (lowerByte != 0)` | `(W8 + 2) * 2` |
| 8 | `min(bw(prev1), 15) * 16 + min(bw(prev2), 15)` | 256 |

A frequency table starting with `0xFF` marks an unused context, and decoding a symbol in it is an error. Otherwise entries are read until the frequencies add up to exactly 4096, starting at symbol 0. `0x00 n` skips `n` (1–255) symbols with zero frequency. A byte from 1 to 127 is the frequency of the current symbol. `0x80 | hi, lo` is the frequency `(hi << 8) | lo`, which must be at least 128. Every entry after the skip advances the symbol, which must stay below 256. Remaining symbols have zero frequency. Cumulative frequencies sum the lower symbols, and slots 0–4095 map to the symbol whose interval contains them.

Bytes are decoded word by word and plane by plane. A context-coded plane computes its context `c`, then `slot = x & 4095`, `sym = slotTable[c][slot]` and `x = f[c][sym] * (x >> 12) + slot − cum[c][sym]`. When `x < 65536` it reads the next 16-bit word `v` of its stream and sets `x = (x << 16) | v`. The initial state must be at least 65536. After the last word every context-coded plane must end with `x = 65536` and a fully consumed stream.
