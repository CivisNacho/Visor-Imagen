#include "decode/HeifDecoder.h"

#include "decode/ColorManager.h"
#include "decode/Parallel.h"

#include <libheif/heif.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

HeifDecoder::HeifDecoder(std::span<const uint8_t> bytes) : bytes_(bytes) {}

HeifDecoder::~HeifDecoder() {
    if (handle_)
        heif_image_handle_release(handle_);
    if (context_)
        heif_context_free(context_);
}

bool HeifDecoder::readInfo(ImageInfo& info) {
    context_ = heif_context_alloc();
    if (!context_)
        return false;
    heif_context_set_max_decoding_threads(context_, int(AvailableProcessors()));
    if (heif_context_read_from_memory_without_copy(context_, bytes_.data(), bytes_.size(), nullptr).code != heif_error_Ok ||
        heif_context_get_primary_image_handle(context_, &handle_).code != heif_error_Ok)
        return false;
    const int width = heif_image_handle_get_width(handle_);  // ya con irot aplicado
    const int height = heif_image_handle_get_height(handle_);
    if (width <= 0 || height <= 0)
        return false;
    alpha_ = heif_image_handle_has_alpha_channel(handle_);
    premultiplied_ = alpha_ && heif_image_handle_is_premultiplied_alpha(handle_);

    // Color: perfil ICC embebido o, en su defecto, nclx (primarios y función de transferencia).
    const heif_color_profile_type profile = heif_image_handle_get_color_profile_type(handle_);
    if (profile == heif_color_profile_type_prof || profile == heif_color_profile_type_rICC) {
        icc_.resize(heif_image_handle_get_raw_color_profile_size(handle_));
        if (icc_.empty() || heif_image_handle_get_raw_color_profile(handle_, icc_.data()).code != heif_error_Ok)
            icc_.clear();
    } else if (profile == heif_color_profile_type_nclx) {
        heif_color_profile_nclx* nclx = nullptr;
        if (heif_image_handle_get_nclx_color_profile(handle_, &nclx).code == heif_error_Ok && nclx) {
            primaries_ = nclx->color_primaries == heif_color_primaries_SMPTE_EG_432_1           ? Primaries::DisplayP3
                         : nclx->color_primaries == heif_color_primaries_ITU_R_BT_2020_2_and_2100_0 ? Primaries::Bt2020
                                                                                                    : Primaries::Bt709;
            transfer_ = nclx->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_PQ    ? Transfer::Pq
                        : nclx->transfer_characteristics == heif_transfer_characteristic_ITU_R_BT_2100_0_HLG ? Transfer::Hlg
                                                                                                             : Transfer::Srgb;
            heif_nclx_color_profile_free(nclx);
        }
    }

    info.width = uint32_t(width);
    info.height = uint32_t(height);
    info.hasAlpha = alpha_;
    info.hdr = transfer_ != Transfer::Srgb;
    if (info.hdr)
        info.peakNits = kDefaultPeakNits;  // el CLLI solo se conoce al decodificar
    info.format = L"HEIC";
    return true;
}

bool HeifDecoder::decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) {
    if (denominator != 1 || stop.stop_requested())
        return false;
    const bool hdr = transfer_ != Transfer::Srgb && icc_.empty();

    heif_decoding_options* options = heif_decoding_options_alloc();
    if (!options)
        return false;
    // HDR: 10/12 bits sin recortar a 8, para hacer el tone-mapping con toda la precisión.
    options->convert_hdr_to_8bit = hdr ? 0 : 1;
    heif_image* image = nullptr;
    const heif_chroma chroma = hdr ? heif_chroma_interleaved_RRGGBBAA_LE : heif_chroma_interleaved_RGBA;
    const heif_error error = heif_decode_image(handle_, &image, heif_colorspace_RGB, chroma, options);
    heif_decoding_options_free(options);
    if (error.code != heif_error_Ok || !image)
        return false;
    const auto release = std::unique_ptr<heif_image, decltype(&heif_image_release)>(image, heif_image_release);

    size_t stride = 0;
    const uint8_t* pixels = heif_image_get_plane_readonly2(image, heif_channel_interleaved, &stride);
    const int width = heif_image_get_width(image, heif_channel_interleaved);
    const int height = heif_image_get_height(image, heif_channel_interleaved);
    if (!pixels || width <= 0 || height <= 0 || width != heif_image_handle_get_width(handle_) ||
        height != heif_image_handle_get_height(handle_))
        return false;

    std::unique_ptr<ColorTransform> transform;
    std::unique_ptr<HdrToSdr> toSdr;
    float maxCode = 255;
    if (hdr) {
        float peakNits = kDefaultPeakNits;
        if (heif_image_has_content_light_level(image)) {
            heif_content_light_level clli{};
            heif_image_get_content_light_level(image, &clli);
            if (clli.max_content_light_level > 0)
                peakNits = float(clli.max_content_light_level);
        }
        toSdr = std::make_unique<HdrToSdr>(transfer_, primaries_, peakNits);
        maxCode = float((1 << std::clamp(heif_image_get_bits_per_pixel_range(image, heif_channel_interleaved), 8, 16)) - 1);
    } else if (!icc_.empty()) {
        transform = ColorTransform::Create(icc_, ColorInput::Rgba8);
    } else {
        // SDR con gama amplia (los iPhone etiquetan Display P3 en nclx).
        transform = ColorTransform::CreateFromPrimaries(primaries_);
    }

    if (toSdr && target.format == PixelFormat::Rgba16F) {
        // Pantalla HDR: luz lineal sin tone-mapping, en la curva sRGB extendida y float de 16 bits.
        ParallelRows(uint32_t(width), uint32_t(height), [&](uint32_t y0, uint32_t y1) {
            std::vector<uint64_t> wide(static_cast<size_t>(width));
            for (uint32_t y = y0; y < y1; ++y) {
                const auto* p = reinterpret_cast<const uint16_t*>(pixels + size_t(y) * stride);
                for (int x = 0; x < width; ++x, p += 4) {
                    float lin[3];
                    toSdr->linear(p[0] / maxCode, p[1] / maxCode, p[2] / maxCode, lin);
                    const float a = std::min(1.0f, p[3] / maxCode);
                    const float k = premultiplied_ ? 1.0f : a;
                    wide[x] = uint64_t(FloatToHalf(EncodeExtendedSrgb(lin[0]) * k)) |
                              uint64_t(FloatToHalf(EncodeExtendedSrgb(lin[1]) * k)) << 16 |
                              uint64_t(FloatToHalf(EncodeExtendedSrgb(lin[2]) * k)) << 32 | uint64_t(FloatToHalf(a)) << 48;
                }
                std::memcpy(target.data + size_t(y) * target.pitch, wide.data(), wide.size() * 8);
            }
        });
        return true;
    }

    ParallelRows(uint32_t(width), uint32_t(height), [&](uint32_t y0, uint32_t y1) {
        std::vector<uint8_t> row(size_t(width) * 4);
        for (uint32_t y = y0; y < y1; ++y) {
            const uint8_t* src = pixels + size_t(y) * stride;
            if (toSdr) {
                const auto* p = reinterpret_cast<const uint16_t*>(src);
                for (int x = 0; x < width; ++x, p += 4) {
                    toSdr->convert(p[0] / maxCode, p[1] / maxCode, p[2] / maxCode, &row[x * 4]);
                    row[x * 4 + 3] = uint8_t(std::min(255.0f, p[3] / maxCode * 255.0f + 0.5f));
                }
            } else if (transform) {
                transform->apply(src, uint32_t(row.size()), row.data(), uint32_t(row.size()), uint32_t(width), 1);
            } else {
                for (int x = 0; x < width; ++x) {
                    row[x * 4 + 0] = src[x * 4 + 2];
                    row[x * 4 + 1] = src[x * 4 + 1];
                    row[x * 4 + 2] = src[x * 4 + 0];
                    row[x * 4 + 3] = src[x * 4 + 3];
                }
            }
            if (!premultiplied_)
                PremultiplyBgra(row.data(), uint32_t(width));
            std::memcpy(target.data + size_t(y) * target.pitch, row.data(), row.size());
        }
    });
    return true;
}
