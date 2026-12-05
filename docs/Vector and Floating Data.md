Absolutely. In fact, **the adaptive quantization approach already supports values outside the 0–1 range by design.** Supporting vector fields is also relatively straightforward, and I would make both part of the initial implementation rather than adding them later.

## **1. Arbitrary floating-point ranges**

Because we store the minimum and maximum values of each leaf block, the quantization operates in a local value range rather than assuming normalized data.

For example, all of these are valid:

| Field           | Example value range |
| --------------- | ------------------- |
| Density         | 0 to 15.5           |
| Temperature     | 300 to 2,500        |
| Velocity        | −35 to 42           |
| Pressure        | −120 to 800         |
| Signed distance | −0.5 to 0.5         |
| Subtle fog      | 0.00001 to 0.0005   |

### **Floating-point quantization calculator**

Block minimum

Block maximum

Precision

4 bit8 bit12 bit16 bit

Maximum quantization error

# **0.1176**

Raw value compression

# **4.0×**

Ideal numerical error bound, excluding floating-point rounding and storage overhead.

The important part is that the range is defined **per leaf block**, not per entire volume. A volume can contain extremely large values in one region and extremely small values in another without necessarily sacrificing precision in either.

## **2. Vector volume support**

For vector fields such as velocity, color or force, the simplest approach is to separate the three components and compress them independently.

Each component gets its own minimum, maximum and precision level.

For example, in a rising smoke simulation:

| Component  | Local range  | Selected precision |
| ---------- | ------------ | ------------------ |
| Velocity X | −0.2 to 0.3  | 4 bit              |
| Velocity Y | 12.0 to 18.0 | 8 bit              |
| Velocity Z | −0.1 to 0.2  | 4 bit              |

This is potentially more efficient than assigning the same precision to all three components.

### **Vector leaf storage cost**

| Encoding       | Bytes per 512-voxel leaf | Value compression |
| -------------- | ------------------------ | ----------------- |
| Float32 vector | 6,144 B                  | 1×                |
| Float16 vector | 3,072 B                  | 2×                |
| Q16 vector     | 3,096 B                  | 1.98×             |
| Q8 vector      | 1,560 B                  | 3.94×             |
| Q4 vector      | 792 B                    | 7.76×             |
| Q2 vector      | 408 B                    | 15.06×            |

This includes quantization ranges but excludes topology and additional lossless compression.

An advantage of native vector grids is that the three components share the same sparse tree topology.

## **3. Generalize the codec architecture**

Rather than building separate compression algorithms for floats and vectors, I would make the compression backend component-agnostic.

```
enum class ValueType : uint8_t
{
    Float32,
    Float64,
    Vec2f,
    Vec3f,
    Vec4f,
    Int32,
    Int64,
    Bool
};
```

The internal block interface could use templates:

```
template<typename T, size_t Components>
struct VolumeBlock
{
    int32_t origin[3];
    uint64_t activeMask[8];

    alignas(64) T values[Components][512];
};
```

This creates a structure-of-arrays representation, which is favorable for SIMD, ZFP and GPU compression.

```
using ScalarBlock = VolumeBlock<float, 1>;
using VectorBlock = VolumeBlock<float, 3>;
```

The same scalar compression function can then be reused for every component.

The file format would record the value type, component count and encoding parameters for each component. Float64 and integer data should have dedicated lossless paths to avoid silently reducing their precision.

## **4. Additional compression techniques for vectors**

Once the basic component-wise compression works, we could explore vector-specific algorithms.

| Technique                      | Complexity | Potential benefit                |
| ------------------------------ | ---------- | -------------------------------- |
| Independent XYZ quantization   | Low        | Excellent speed                  |
| Independent XYZ ZFP            | Low        | Better spatial compression       |
| Magnitude + direction encoding | Medium     | Useful for directional fields    |
| Local mean vector + residual   | Low–medium | Useful for coherent fluid motion |
| PCA component decorrelation    | Medium     | Exploits correlated components   |
| Octahedral direction encoding  | Medium     | Efficient unit vectors           |

### **Local mean vector and residual**

This is particularly interesting for velocity fields. Instead of encoding absolute velocity, encode a representative velocity for the block and the differences from it.

Component-wise min/max quantization already exploits local ranges in a similar way, so explicitly storing a mean would primarily be worth exploring with transform or predictive compression.

## **5. Different quality controls per field**

I would expose field-specific compression settings in the Houdini node.

### **Per-grid compression settings**

Proposed Houdini interface

**density**

Float

8 bit

**temperature**

Float

8 bit

**flame**

Float

12 bit

**vel**

Vector3

8 bit

**Cd**

Vector3

8 bit

**pressure**

Float

16 bit

This matters because different fields have very different accuracy requirements.

For example, velocity used for render motion blur can potentially tolerate more error than velocity used to restart a fluid simulation.

## **6. Special handling for SDFs**

Signed distance fields deserve their own quality mode.

Even a small compression error around the zero crossing can change the actual surface geometry.

For SDFs, we should:

- Preserve the zero crossing accurately.
- Preserve positive and negative signs where necessary.
- Allocate more precision near the surface.
- Preserve inactive interior and exterior values.
- Offer a lossless fallback.

Similarly, density fields should preserve exact zero values where possible. Otherwise, compression can introduce subtle unwanted fog into previously empty regions.

## **7. Revised supported data types**

I would update the implementation guide to include the following scope.

| Data type                 | Compression support                | Priority |
| ------------------------- | ---------------------------------- | -------- |
| Float32 scalar            | Full                               | MVP      |
| Float32 vector3           | Full                               | MVP      |
| Negative values           | Full                               | MVP      |
| HDR / unbounded values    | Full, within floating-point limits | MVP      |
| Multiple grids            | Full                               | MVP      |
| Separate XYZ scalar grids | Full                               | MVP      |
| Signed distance fields    | Specialized mode                   | Phase 2  |
| Float64                   | Lossless initially                 | Phase 2  |
| Integer grids             | Lossless initially                 | Phase 2  |
| Boolean and mask grids    | Lossless bit packing               | Phase 2  |
| Point data grids          | Separate implementation            | Future   |

We should also preserve OpenVDB's vector type metadata, staggered-grid classification, transforms and grid backgrounds.

## **8. An important existing reference**

NanoVDB's quantized floating-point representations are worth studying when implementing this. In particular:

- `Fp4` — 4-bit quantization.
- `Fp8` — 8-bit quantization.
- `Fp16` — 16-bit quantization.
- `FpN` — adaptive variable-bit quantization.

[Explore the NanoVDB source code](https://github.com/AcademySoftwareFoundation/openvdb/tree/master/nanovdb?utm_source=chatgpt.com)

We could use these as a reference for efficient quantization and memory layout, while developing our own container with additional compression backends.

**I would design FastVDB as a general-purpose sparse numerical volume codec from the outset**, with VFX-specific compression presets layered on top. The underlying codec shouldn't need to know whether it's compressing smoke, temperature, velocity, color, pressure or some entirely different numerical field.

That would make the project considerably more versatile without adding much complexity to the core compression implementation.