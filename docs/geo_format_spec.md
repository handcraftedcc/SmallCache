# SmallCache Geo binary format 1.0

A `.fcache` file stores one independently decodable geometry frame. Integers and Float32 bit patterns in the container are little-endian. The payload uses a native Houdini binary geometry stream and zero or more numeric attribute streams. Reading the container and decoding its Float32 blocks requires no Houdini APIs. Reconstructing the complete geometry requires a compatible Houdini geometry reader.

## Header and directory

The 32-byte header contains the four-byte magic `SCGE`, major and minor versions as two 16-bit values, a reserved zero 32-bit field, a 32-bit directory entry count, a 64-bit directory offset, and the total 64-bit file size.

Each directory record contains the 64-bit inclusive start and exclusive end offsets of the stream, an 8-bit stream ID, a 16-bit name length, and the name bytes. Streams are consecutive in directory order just after the header. IDs 1 through 4 represent point, vertex, primitive, and detail attributes. The final stream has ID 0 and an empty name and contains the native payload. An optional empty-name stream with ID 5 immediately precedes it and stores vertex order. Load the native payload and apply vertex ordering before attaching the numeric streams.

## Chunks

Each stream contains consecutive chunks. The 20-byte chunk header contains an 8-bit kind, an 8-bit secondary compression ID (0 raw, 1 C-Blosc LZ4, 2 C-Blosc Zstandard), 16 reserved zero bits, a 32-bit element count, 32-bit uncompressed and stored lengths, and a 32-bit IEEE CRC-32 of the preceding 16 header bytes followed by the stored payload. Chunks decode independently. The writer uses a temporary sibling file and publishes the completed frame with an atomic replacement.

- **Metadata (kind 1)** starts each numeric stream. The payload contains the 8-bit owner ID, a 32-bit tuple width, a 64-bit total element count, and the stream name bytes. A numeric stream must match an attribute of the same owner, name, storage, tuple width, and element count in the native payload.
- **Native (kind 4)** stores up to 2 MiB of native Houdini binary geometry per chunk. The chunk element count equals the decoded byte length. Concatenate the native chunks before reading the payload. The payload carries topology, groups, attribute definitions, data streams outside the numeric codec, and placeholders for numeric attributes encoded separately. Houdini defines the representation of packed geometry and external references.
- **FloatTuples (kind 5)** contains up to 16 consecutive blocks of 512 tuples, with a shorter final block if required. For a tuple width `w`, a full chunk contains `512 * clamp(floor(1048576 / (512 * 4 * w)), 1, 16)` tuples. Supported widths are 1 to 4096. The chunk begins with the first block's 32-bit byte length followed by its data, then repeats this structure for each subsequent block. Tuples are stored in element index order.
- **VertexOrder (kind 6)** stores up to 65,536 unsigned 64-bit indices per chunk. Each original vertex index appears once, in primitive traversal order. The decoder restores global vertex numbering while keeping the original corner order, winding, groups, and vertex attribute assignments.

Each block encodes the components in tuple order. Each component starts with an 8-bit mode.

| Mode | Payload |
| --- | --- |
| 0 | One exact Float32 bit pattern repeated for every tuple in the block |
| 4, 8, 12, 16, 24 | Float32 minimum and maximum, followed by unsigned fixed-width codes packed least-significant bit first. Unused bits in the last byte are zero. |
| 32 | Original Float32 bits grouped by byte plane, from least to most significant byte |

Quantized values are reconstructed as `float(double(min) + (double(code) / levels) * (double(max) - min))`, where `levels = 2^mode - 1`. The encoder verifies each reconstructed value against the selected limit. An absolute limit uses a fixed distance, and a relative limit scales with the magnitude of the original value. The file stores the selected block encoding, so the decoder can reconstruct values without the original tolerances. A component containing a non-finite value, negative zero, or a subnormal uses an exact mode.
