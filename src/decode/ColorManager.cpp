#include "decode/ColorManager.h"

#include <DirectXPackedVector.h>
#include <lcms2.h>
#if defined(_M_X64) || defined(_M_IX86)
#include <emmintrin.h>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

namespace {

// Sin la caché de un píxel de lcms, una misma transformación puede usarse desde varios hilos a la vez.
constexpr cmsUInt32Number kThreadSafe = cmsFLAGS_NOCACHE;

struct ProfileCloser {
    void operator()(void* p) const { cmsCloseProfile(p); }
};
using Profile = std::unique_ptr<void, ProfileCloser>;

// Matriz RGB lineal → XYZ (D50) de un perfil de matriz y curvas: sus colorantes, por columnas.
bool ColorantMatrix(cmsHPROFILE profile, double m[9]) {
    const cmsTagSignature tags[3] = {cmsSigRedColorantTag, cmsSigGreenColorantTag, cmsSigBlueColorantTag};
    for (int c = 0; c < 3; ++c) {
        const auto* xyz = static_cast<const cmsCIEXYZ*>(cmsReadTag(profile, tags[c]));
        if (!xyz)
            return false;
        m[c] = xyz->X, m[3 + c] = xyz->Y, m[6 + c] = xyz->Z;
    }
    return true;
}

bool Invert3x3(const double a[9], double out[9]) {
    const double det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) +
                       a[2] * (a[3] * a[7] - a[4] * a[6]);
    if (std::abs(det) < 1e-12)
        return false;
    out[0] = (a[4] * a[8] - a[5] * a[7]) / det, out[1] = (a[2] * a[7] - a[1] * a[8]) / det, out[2] = (a[1] * a[5] - a[2] * a[4]) / det;
    out[3] = (a[5] * a[6] - a[3] * a[8]) / det, out[4] = (a[0] * a[8] - a[2] * a[6]) / det, out[5] = (a[2] * a[3] - a[0] * a[5]) / det;
    out[6] = (a[3] * a[7] - a[4] * a[6]) / det, out[7] = (a[1] * a[6] - a[0] * a[7]) / det, out[8] = (a[0] * a[4] - a[1] * a[3]) / det;
    return true;
}

const std::array<uint8_t, 4096>& SrgbEncodeTable() {
    static const auto table = [] {
        std::array<uint8_t, 4096> t{};
        for (size_t i = 0; i < t.size(); ++i) {
            const float c = float(i) / float(t.size() - 1);
            const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1 / 2.4f) - 0.055f;
            t[i] = uint8_t(std::lround(s * 255));
        }
        return t;
    }();
    return table;
}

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
        cmsCreateTransform(source.get(), format, srgb.get(), TYPE_BGRA_8, INTENT_PERCEPTUAL, flags | kThreadSafe);
    if (!transform)
        return nullptr;
    auto result = std::unique_ptr<ColorTransform>(new ColorTransform(transform));
    // Con una tabla A2B0 lcms usaría esa tabla (intento perceptual), no la matriz: entonces decide lcms.
    double toXyz[9], srgbToXyz[9], fromXyz[9];
    if (!cmyk && cmsIsMatrixShaper(source.get()) && !cmsIsTag(source.get(), cmsSigAToB0Tag) &&
        ColorantMatrix(source.get(), toXyz) && ColorantMatrix(srgb.get(), srgbToXyz) && Invert3x3(srgbToXyz, fromXyz)) {
        auto shaper = std::make_unique<MatrixShaper>();
        const cmsTagSignature curves[3] = {cmsSigRedTRCTag, cmsSigGreenTRCTag, cmsSigBlueTRCTag};
        bool ok = true;
        for (int c = 0; c < 3 && ok; ++c) {
            const auto* curve = static_cast<const cmsToneCurve*>(cmsReadTag(source.get(), curves[c]));
            ok = curve != nullptr;
            for (int v = 0; ok && v < 256; ++v) {
                const float value = cmsEvalToneCurveFloat(curve, float(v) / 255.0f);
                shaper->curve[c][v] = std::isfinite(value) ? value : 0.0f;  // el bucle no admite NaN
            }
        }
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c)
                shaper->matrix[r * 3 + c] = float(fromXyz[r * 3] * toXyz[c] + fromXyz[r * 3 + 1] * toXyz[3 + c] +
                                                  fromXyz[r * 3 + 2] * toXyz[6 + c]);
        }
        shaper->rgba = input == ColorInput::Rgba8;
        if (ok)
            result->shaper_ = std::move(shaper);
    }
    return result;
}

std::unique_ptr<ColorTransform> ColorTransform::CreateFromPrimaries(Primaries primaries) {
    if (primaries == Primaries::Bt709)
        return nullptr;
    static const cmsCIExyYTRIPLE p3{{0.680, 0.320, 1}, {0.265, 0.690, 1}, {0.150, 0.060, 1}};
    static const cmsCIExyYTRIPLE bt2020{{0.708, 0.292, 1}, {0.170, 0.797, 1}, {0.131, 0.046, 1}};
    const cmsCIExyY d65{0.3127, 0.3290, 1};
    const cmsFloat64Number srgbCurve[5] = {2.4, 1 / 1.055, 0.055 / 1.055, 1 / 12.92, 0.04045};
    cmsToneCurve* curve = cmsBuildParametricToneCurve(nullptr, 4, srgbCurve);
    if (!curve)
        return nullptr;
    cmsToneCurve* curves[3] = {curve, curve, curve};
    const Profile source(cmsCreateRGBProfile(&d65, primaries == Primaries::DisplayP3 ? &p3 : &bt2020, curves));
    cmsFreeToneCurve(curve);
    const Profile srgb(cmsCreate_sRGBProfile());
    if (!source || !srgb)
        return nullptr;
    cmsHTRANSFORM transform = cmsCreateTransform(source.get(), TYPE_RGBA_8, srgb.get(), TYPE_BGRA_8,
                                                 INTENT_PERCEPTUAL, cmsFLAGS_COPY_ALPHA | kThreadSafe);
    return transform ? std::unique_ptr<ColorTransform>(new ColorTransform(transform)) : nullptr;
}

std::unique_ptr<ColorTransform> ColorTransform::CreateLab() {
    const Profile lab(cmsCreateLab4Profile(nullptr));
    const Profile srgb(cmsCreate_sRGBProfile());
    if (!lab || !srgb)
        return nullptr;
    cmsHTRANSFORM transform = cmsCreateTransform(lab.get(), TYPE_Lab_8, srgb.get(), TYPE_BGRA_8, INTENT_PERCEPTUAL, kThreadSafe);
    return transform ? std::unique_ptr<ColorTransform>(new ColorTransform(transform)) : nullptr;
}

ColorTransform::~ColorTransform() {
    cmsDeleteTransform(handle_);
}

void ColorTransform::apply(const uint8_t* src, uint32_t srcStride, uint8_t* dst, uint32_t dstStride,
                           uint32_t width, uint32_t height) const {
    // lcms tarda ~15 ns por píxel en un hilo: en una foto grande, más que decodificarla. Por franjas en
    // paralelo (la transformación no tiene caché y admite varios hilos a la vez).
    constexpr uint64_t kPixelsPerThread = 256 * 1024;
    const uint32_t count = uint32_t(std::clamp<uint64_t>(uint64_t(width) * height / kPixelsPerThread, 1,
                                                         std::max(1u, std::thread::hardware_concurrency())));
    const auto band = [&](uint32_t k) {
        const uint32_t y0 = uint32_t(uint64_t(height) * k / count), y1 = uint32_t(uint64_t(height) * (k + 1) / count);
        if (!shaper_) {
            cmsDoTransformLineStride(handle_, src + size_t(y0) * srcStride, dst + size_t(y0) * dstStride, width,
                                     y1 - y0, srcStride, dstStride, 0, 0);
            return;
        }
        for (uint32_t y = y0; y < y1; ++y)
            applyShaper(src + size_t(y) * srcStride, dst + size_t(y) * dstStride, width);
    };
    std::vector<std::jthread> threads;
    for (uint32_t k = 1; k < count; ++k)
        threads.emplace_back(band, k);
    band(0);
}

void ColorTransform::applyShaper(const uint8_t* src, uint8_t* dst, uint32_t width) const {
    const MatrixShaper& s = *shaper_;
    const float* m = s.matrix;
    const int ri = s.rgba ? 0 : 2, bi = s.rgba ? 2 : 0;
    // Índice int (float → size_t es una llamada lenta en MSVC); curvas y matriz son finitas, así que no hay NaN.
    const uint8_t* table = SrgbEncodeTable().data();
    const auto encode = [table](float v) { return uint32_t(table[int(std::clamp(v, 0.0f, 1.0f) * 4095.0f + 0.5f)]); };
    for (uint32_t x = 0; x < width; ++x, src += 4, dst += 4) {
        const float r = s.curve[0][src[ri]], g = s.curve[1][src[1]], b = s.curve[2][src[bi]];
        // Una escritura de 32 bits por píxel: el destino puede ser write-combined.
        const uint32_t out = encode(m[6] * r + m[7] * g + m[8] * b) | encode(m[3] * r + m[4] * g + m[5] * b) << 8 |
                             encode(m[0] * r + m[1] * g + m[2] * b) << 16 | uint32_t(src[3]) << 24;
        std::memcpy(dst, &out, 4);
    }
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

uint8_t LinearToSrgb8(float value) {
    const auto& table = SrgbEncodeTable();
    if (!(value > 0))  // también NaN
        return 0;
    return table[size_t(std::min(value, 1.0f) * float(table.size() - 1) + 0.5f)];
}

float EncodeExtendedSrgb(float linear) {
    const float a = std::abs(linear);
    const float e = a <= 0.0031308f ? a * 12.92f : 1.055f * std::pow(a, 1 / 2.4f) - 0.055f;
    return linear < 0 ? -e : e;
}

uint16_t FloatToHalf(float value) {
    return DirectX::PackedVector::XMConvertFloatToHalf(value);
}

float ToneMapHdr(float m, float peakWhite) {
    constexpr float knee = 0.75f;
    if (m <= knee)
        return m;
    const float w = (peakWhite - knee) / (1 - knee);
    const float t = (m - knee) / (1 - knee);
    return knee + (1 - knee) * t * (1 + t / (w * w)) / (1 + t);
}

HdrToSdr::HdrToSdr(Transfer transfer, Primaries primaries, float peakNits)
    : transfer_(transfer), eotf_(4096) {
    peakWhite_ = std::max(1.0f, (transfer == Transfer::Hlg ? 1000.0f : peakNits) / kSdrWhiteNits);
    // Las mismas matrices (luz lineal → BT.709) que YuvConverter.
    static const float identity[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    static const float bt2020[3][3] = {{1.6605f, -0.5876f, -0.0728f}, {-0.1246f, 1.1329f, -0.0083f}, {-0.0182f, -0.1006f, 1.1187f}};
    static const float p3[3][3] = {{1.2249f, -0.2247f, 0.0f}, {-0.0420f, 1.0419f, 0.0f}, {-0.0197f, -0.0786f, 1.0979f}};
    const auto& gamut = primaries == Primaries::Bt2020 ? bt2020 : primaries == Primaries::DisplayP3 ? p3 : identity;
    std::memcpy(gamut_, gamut, sizeof(gamut_));

    for (size_t i = 0; i < eotf_.size(); ++i) {
        const double e = double(i) / double(eotf_.size() - 1);
        double linear;
        if (transfer == Transfer::Pq) {  // SMPTE ST 2084 → nits / 203
            const double m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
            const double p = std::pow(e, 1 / m2);
            linear = std::pow(std::max(p - c1, 0.0) / (c2 - c3 * p), 1 / m1) * 10000.0 / kSdrWhiteNits;
        } else if (transfer == Transfer::Hlg) {  // OETF inversa: luz de escena; la OOTF va por píxel
            const double a = 0.17883277, b = 0.28466892, c = 0.55991073;
            linear = e <= 0.5 ? e * e / 3 : (std::exp((e - c) / a) + b) / 12;
        } else {
            linear = e <= 0.04045 ? e / 12.92 : std::pow((e + 0.055) / 1.055, 2.4);
        }
        eotf_[i] = float(linear);
    }
}

void HdrToSdr::convert(float r, float g, float b, uint8_t* bgr) const {
    float lin[3];
    linear(r, g, b, lin);
    if (const float m = std::max({lin[0], lin[1], lin[2]}); m > 0 && transfer_ != Transfer::Srgb) {
        const float k = ToneMapHdr(m, peakWhite_) / m;
        lin[0] *= k, lin[1] *= k, lin[2] *= k;
    }
    bgr[0] = LinearToSrgb8(lin[2]);
    bgr[1] = LinearToSrgb8(lin[1]);
    bgr[2] = LinearToSrgb8(lin[0]);
}

void HdrToSdr::linear(float r, float g, float b, float* lin) const {
    const auto lookup = [&](float v) { return eotf_[size_t(std::clamp(v, 0.0f, 1.0f) * 4095.0f + 0.5f)]; };
    float c[3] = {lookup(r), lookup(g), lookup(b)};
    if (transfer_ == Transfer::Hlg) {
        // OOTF de BT.2100 para una pantalla de 1000 nits (gamma 1.2), en múltiplos de 203 nits.
        const float ys = 0.2627f * c[0] + 0.6780f * c[1] + 0.0593f * c[2];
        const float k = std::pow(std::max(ys, 1e-6f), 0.2f) * (1000.0f / kSdrWhiteNits);
        c[0] *= k, c[1] *= k, c[2] *= k;
    }
    for (int row = 0; row < 3; ++row)
        lin[row] = std::max(0.0f, gamut_[row][0] * c[0] + gamut_[row][1] * c[1] + gamut_[row][2] * c[2]);
}

// Premultiplica (y con `swap` intercambia R y B) de 4 en 4 píxeles con SSE2. (x + 128 + ((x + 128) >> 8)) >> 8
// es exactamente (x + 127) / 255 para x ≤ 255·255, así que el resultado es idéntico al del bucle escalar.
// En ARM64, solo el bucle escalar.
void PremultiplyPixels(const uint8_t* src, uint8_t* dst, uint32_t width, bool swap) {
    uint32_t x = 0;
#if defined(_M_X64) || defined(_M_IX86)
    const __m128i zero = _mm_setzero_si128();
    const __m128i half = _mm_set1_epi16(128);
    const __m128i rgbMask = _mm_set_epi16(0, -1, -1, -1, 0, -1, -1, -1);
    const __m128i alphaOne = _mm_set_epi16(255, 0, 0, 0, 255, 0, 0, 0);  // el alfa se multiplica por 255/255
    const auto premultiply = [&](__m128i c) {
        __m128i a = _mm_shufflehi_epi16(_mm_shufflelo_epi16(c, _MM_SHUFFLE(3, 3, 3, 3)), _MM_SHUFFLE(3, 3, 3, 3));
        a = _mm_or_si128(_mm_and_si128(a, rgbMask), alphaOne);
        __m128i x = _mm_add_epi16(_mm_mullo_epi16(c, a), half);
        x = _mm_srli_epi16(_mm_add_epi16(x, _mm_srli_epi16(x, 8)), 8);
        if (swap)
            x = _mm_shufflehi_epi16(_mm_shufflelo_epi16(x, _MM_SHUFFLE(3, 0, 1, 2)), _MM_SHUFFLE(3, 0, 1, 2));
        return x;
    };
    for (; x + 4 <= width; x += 4) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + size_t(x) * 4));
        const __m128i out = _mm_packus_epi16(premultiply(_mm_unpacklo_epi8(v, zero)), premultiply(_mm_unpackhi_epi8(v, zero)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + size_t(x) * 4), out);
    }
#endif
    for (; x < width; ++x) {
        const uint8_t* p = src + size_t(x) * 4;
        uint8_t* q = dst + size_t(x) * 4;
        const uint32_t a = p[3];
        const uint8_t c0 = uint8_t((p[0] * a + 127) / 255), c1 = uint8_t((p[1] * a + 127) / 255),
                      c2 = uint8_t((p[2] * a + 127) / 255);
        q[0] = swap ? c2 : c0, q[1] = c1, q[2] = swap ? c0 : c2, q[3] = uint8_t(a);
    }
}

void PremultiplyBgra(uint8_t* p, uint32_t width) {
    PremultiplyPixels(p, p, width, false);
}

void RgbaToPremultipliedBgra(const uint8_t* src, uint8_t* dst, uint32_t width) {
    PremultiplyPixels(src, dst, width, true);
}

std::vector<uint16_t> BuildDisplayLut(std::span<const uint8_t> icc, uint32_t size) {
    std::vector<uint16_t> lut;
    if (icc.empty() || size < 2)
        return lut;
    const Profile display(cmsOpenProfileFromMem(icc.data(), cmsUInt32Number(icc.size())));
    if (!display || cmsGetColorSpace(display.get()) != cmsSigRgbData || IsSrgb(display.get()))
        return lut;
    const Profile srgb(cmsCreate_sRGBProfile());
    // Colorimétrico relativo: el blanco de la pantalla es el blanco; los colores dentro de su gama, exactos.
    cmsHTRANSFORM transform =
        cmsCreateTransform(srgb.get(), TYPE_RGB_16, display.get(), TYPE_RGB_16, INTENT_RELATIVE_COLORIMETRIC, 0);
    if (!transform)
        return lut;
    const size_t count = size_t(size) * size * size;
    std::vector<uint16_t> grid(count * 3);
    for (uint32_t b = 0, i = 0; b < size; ++b)
        for (uint32_t g = 0; g < size; ++g)
            for (uint32_t r = 0; r < size; ++r, ++i) {
                grid[i * 3 + 0] = uint16_t(r * 65535 / (size - 1));
                grid[i * 3 + 1] = uint16_t(g * 65535 / (size - 1));
                grid[i * 3 + 2] = uint16_t(b * 65535 / (size - 1));
            }
    std::vector<uint16_t> mapped(count * 3);
    cmsDoTransform(transform, grid.data(), mapped.data(), cmsUInt32Number(count));
    cmsDeleteTransform(transform);
    lut.resize(count * 4);
    for (size_t i = 0; i < count; ++i) {
        lut[i * 4 + 0] = mapped[i * 3 + 0];
        lut[i * 4 + 1] = mapped[i * 3 + 1];
        lut[i * 4 + 2] = mapped[i * 3 + 2];
        lut[i * 4 + 3] = 65535;
    }
    return lut;
}
