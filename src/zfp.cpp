#include "spatial.hpp"
#include "binary.hpp"

#include <zfp.h>
#include <zfp/bitstream.h>
#include <algorithm>
#include <cstring>
#include <memory>

namespace smallcache {
namespace {

struct ZfpContext {
    std::array<std::uint64_t, 1024> storage;
    std::unique_ptr<bitstream, decltype(&stream_close)> bits{
        stream_open(storage.data(), sizeof(storage)), stream_close};
    std::unique_ptr<zfp_stream, decltype(&zfp_stream_close)> stream{
        bits ? zfp_stream_open(bits.get()) : nullptr, zfp_stream_close};
    std::unique_ptr<zfp_field, decltype(&zfp_field_free)> field{
        zfp_field_3d(nullptr, zfp_type_float, 8, 8, 8), zfp_field_free};

    ZfpContext()
    {
        if (!bits || !stream || !field) throw std::bad_alloc();
        if (stream_word_bits != 64 || zfp_codec_version != ZFP_CODEC) {
            throw std::runtime_error("Incompatible SmallCache ZFP library");
        }
    }

    std::size_t configure(SpatialBlock& block, Codec codec, float parameter)
    {
        // ZFP's first axis is fastest, as is OpenVDB's leaf Z coordinate.
        zfp_field_set_pointer(field.get(), block.data());
        if (codec == Codec::ZfpRate) {
            zfp_stream_set_rate(stream.get(), parameter, zfp_type_float, 3, zfp_false);
        } else {
            zfp_stream_set_accuracy(stream.get(), parameter);
        }
        zfp_stream_rewind(stream.get());
        const auto maximum = zfp_stream_maximum_size(stream.get(), field.get());
        if (maximum > sizeof(storage) - sizeof(std::uint64_t)) {
            throw std::runtime_error("SmallCache ZFP buffer limit exceeded");
        }
        return maximum;
    }
};

ZfpContext& context()
{
    thread_local ZfpContext ctx;
    return ctx;
}

} // namespace

bool encodeZfp(Bytes& out, SpatialBlock& block, Codec codec, float parameter)
{
    auto& ctx = context();
    ctx.configure(block, codec, parameter);
    const auto bytes = zfp_compress(ctx.stream.get(), ctx.field.get());
    if (!bytes) return false;
    put(out, std::uint8_t{ZFP_CODEC});
    put(out, parameter);
    const auto* data = reinterpret_cast<const std::uint8_t*>(ctx.storage.data());
    out.insert(out.end(), data, data + bytes);
    return true;
}

void decodeZfp(std::span<const std::uint8_t> in, SpatialBlock& block, Codec codec)
{
    if (get<std::uint8_t>(in) != ZFP_CODEC) throw std::runtime_error("Unsupported ZFP bitstream version");
    const auto parameter = get<float>(in);
    Quality quality;
    quality.codec = codec;
    if (codec == Codec::ZfpRate) quality.zfpRate = parameter;
    else quality.zfpAccuracy = parameter;
    validateQuality(quality);
    auto& ctx = context();
    const auto maximum = ctx.configure(block, codec, parameter);
    if (in.empty() || in.size() > maximum || in.size() % sizeof(std::uint64_t) != 0) {
        throw std::runtime_error("Invalid ZFP payload size");
    }
    // A damaged stream can read past its declared end. The maximum size for a
    // fixed 8-cubed field bounds those reads inside this zero-padded scratch buffer.
    std::memset(ctx.storage.data(), 0, maximum + sizeof(std::uint64_t));
    std::memcpy(ctx.storage.data(), in.data(), in.size());
    if (zfp_decompress(ctx.stream.get(), ctx.field.get()) != in.size()) {
        throw std::runtime_error("Invalid ZFP payload");
    }
}

} // namespace smallcache
