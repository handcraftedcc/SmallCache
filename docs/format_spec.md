# SmallCache VDB binary format 1.2

A file holds the grids for one frame. All numeric fields use explicit little-endian encoding. Floats use IEEE-754 binary32 except within OpenVDB's metadata and transform encoding.

## Header and directory

The 32-byte header contains the four-byte magic `FVDB`, a `u16` major version, a `u16` minor version, a reserved `u32` (zero), the grid count as `u32`, the grid-directory offset as `u64`, and the total file size as `u64`.

Readers accept minor versions 0, 1 and 2. A frame configured for Zstandard uses 1.2 and can contain any value mode. With LZ4 or stored chunks, a frame with a spatial codec uses 1.1 and can mix spatial records with the 1.0 value modes. Other LZ4 or stored-only frames use 1.0.

The grid directory ends at EOF. Each record contains the grid's start and exclusive end offsets as two `u64` values, a component count as `u8` (1 for float or 3 for Vec3f), a `u16` name length, and that many UTF-8 name bytes. Grid byte ranges are contiguous and stored in directory order. The directory supports seeking directly to selected grids.

## Chunks

Each grid starts with one metadata chunk, followed by its tile chunks and leaf chunks. Every chunk is independently stored or compressed. The 20-byte chunk header contains two `u8` values for kind (1 metadata, 2 tiles, 3 leaves) and codec (0 stored, 1 C-Blosc frame using LZ4, 2 C-Blosc frame using Zstandard), a reserved `u16` (zero), and four `u32` values for record count, uncompressed size, stored size, and CRC-32. Codec 2 requires format 1.2. The CRC covers the first 16 header bytes and the stored payload. Chunks are written in order and have a 16 MiB uncompressed size limit. Writers store a chunk directly when compression would fail to reduce its size.

- **Metadata** has one record. It includes the OpenVDB file-format version and library major/minor versions as `u32` values, the float background components, and the OpenVDB grid metadata and transform byte streams.
- **Tiles** have a level/state byte, three `i32` origin components, and one or three float values. Bits 0–1 store the OpenVDB tree level (1–3). Bit 2 is the active flag. Omitted internal tiles are inactive at the grid background.
- **Leaves** contain three `i32` origin components, eight `u64` active-mask words in OpenVDB leaf order, and a `u8` inactive-exception flag. If the flag is one, a second mask and raw inactive values follow. All other inactive voxels use the exact grid background. Each active component then has its own value record.

## Value records

There is no active value record for a leaf with no active voxels. Otherwise, each component starts with a `u8` mode.

| Mode | Payload |
| --- | --- |
| 1 | One exact float for a constant component |
| 4, 8, 16 | A `u8` flags field, two float endpoints, and the packed integer codes |
| 32 | One exact float per active voxel |
| 33 | ZFP fixed-rate spatial record |
| 34 | ZFP fixed-accuracy spatial record |
| 35 | Haar wavelet spatial record |

The quantized codes are packed least-significant bits first, in active-mask order. The top regular index is `2^mode − 1 − popcount(flags)`. Regular codes reconstruct linearly from the low to high endpoint. Flag bit 0 reserves the first code after the regular range for exact positive zero. Flag bit 1 reserves the last code for the exact background component.

Spatial records start with a `u16` codec payload size, a `u16` exact sample count, the exact samples, and the codec payload. Each exact sample is a `u16`. Bits 0–8 store an active OpenVDB leaf offset. Bits 9–10 identify positive zero (0), negative zero (1), or the exact grid background (2). Entries are ordered by leaf offset. The transform sees the 8 × 8 × 8 lattice with inactive samples filled with zero. On reconstruction, only active samples are copied from the lattice. Exact samples override reconstructed values.

- **ZFP** stores a `u8` ZFP codec version, the requested bits per voxel or absolute error as a binary32 value, and a headerless ZFP 3D stream padded to 64-bit words. The stream uses eight 4 × 4 × 4 blocks. Its first and fastest-varying axis is OpenVDB leaf Z.
- **Haar** stores the base coefficient step as binary32, the DC term as binary64, a 64-byte coefficient mask, and zigzag-encoded, unsigned base-128 coefficient integers in ascending leaf offset order. Mask bit 0 is zero because the DC term has its own field. The separable Haar transform averages and differences along X, Y, and Z, then repeats on the low-frequency cube. Detail bands for the 2-, 4-, and 8-voxel cubes use base step multipliers 1, 2, and 4.

Writers finish the directory and header in a sibling temporary location and replace the destination as a final operation. Each range save commits one frame at a time.
