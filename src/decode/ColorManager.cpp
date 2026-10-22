#include "decode/ColorManager.h"

#include <lcms2.h>

#include <cstring>

namespace {

struct ProfileCloser {
    void operator()(void* p) const { cmsCloseProfile(p); }
};
using Profile = std::unique_ptr<void, ProfileCloser>;

bool IsSrgb(cmsHPROFILE profile) {
    char description[256] = {};
    cmsGetProfileInfoASCII(profile, cmsInfoDescription, "en", "US", description, sizeof(description));
    return std::strstr(description, "sRGB") != nullptr;
}

}  // namespace

std::unique_ptr<ColorTransform> ColorTransform::Create(std::span<const uint8_t> icc, ColorInput input) {
    if (icc.empty())
        return nullptr;
    const Profile source(cmsOpenProfileFromMem(icc.data(), cmsUInt32Number(icc.size())));
    if (!source)
        return nullptr;

    const bool cmyk = input == ColorInput::Cmyk8 || input == ColorInput::Cmyk8Inverted;
    const cmsColorSpaceSignature space = cmsGetColorSpace(source.get());
    if (cmyk ? space != cmsSigCmykData : space != cmsSigRgbData)
        return nullptr;
    if (!cmyk && IsSrgb(source.get()))
        return nullptr;

    cmsUInt32Number format = TYPE_BGRA_8;
    switch (input) {
    case ColorInput::Rgba8: format = TYPE_RGBA_8; break;
    case ColorInput::Bgra8: format = TYPE_BGRA_8; break;
    case ColorInput::Cmyk8: format = TYPE_CMYK_8; break;
    case ColorInput::Cmyk8Inverted: format = TYPE_CMYK_8_REV; break;
    }
    const Profile srgb(cmsCreate_sRGBProfile());
    const cmsUInt32Number flags = cmyk ? 0 : cmsFLAGS_COPY_ALPHA;
    cmsHTRANSFORM transform =
        cmsCreateTransform(source.get(), format, srgb.get(), TYPE_BGRA_8, INTENT_PERCEPTUAL, flags);
    if (!transform)
        return nullptr;
    return std::unique_ptr<ColorTransform>(new ColorTransform(transform));
}

ColorTransform::~ColorTransform() {
    cmsDeleteTransform(handle_);
}

void ColorTransform::apply(const uint8_t* src, uint32_t srcStride, uint8_t* dst, uint32_t dstStride,
                           uint32_t width, uint32_t height) const {
    cmsDoTransformLineStride(handle_, src, dst, width, height, srcStride, dstStride, 0, 0);
}

void NaiveCmykToBgra(const uint8_t* src, uint8_t* dst, uint32_t width, bool inverted) {
    for (uint32_t x = 0; x < width; ++x, src += 4, dst += 4) {
        // Con datos invertidos (Adobe) el valor almacenado ya es 255 - tinta.
        const uint32_t c = inverted ? src[0] : 255 - src[0];
        const uint32_t m = inverted ? src[1] : 255 - src[1];
        const uint32_t y = inverted ? src[2] : 255 - src[2];
        const uint32_t k = inverted ? src[3] : 255 - src[3];
        dst[0] = uint8_t((y * k + 127) / 255);
        dst[1] = uint8_t((m * k + 127) / 255);
        dst[2] = uint8_t((c * k + 127) / 255);
        dst[3] = 255;
    }
}

void PremultiplyBgra(uint8_t* p, uint32_t width) {
    for (uint32_t x = 0; x < width; ++x, p += 4) {
        const uint32_t a = p[3];
        if (a == 255)
            continue;
        p[0] = uint8_t((p[0] * a + 127) / 255);
        p[1] = uint8_t((p[1] * a + 127) / 255);
        p[2] = uint8_t((p[2] * a + 127) / 255);
    }
}
