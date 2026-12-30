#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>
#include <stop_token>
#include <string_view>

struct ImageInfo {
    uint32_t width = 0;   // tamaño almacenado, antes de aplicar la orientación
    uint32_t height = 0;
    bool hasAlpha = false;
    bool animated = false;
    bool truncatedAnimation = false;  // lo marca el scheduler al alcanzar el límite de memoria
    uint8_t orientation = 1;  // EXIF 1–8; se aplica en la vista, nunca a los píxeles
    bool hdr = false;         // PQ/HLG: tone-mapping a SDR, o en FP16 en una pantalla HDR
    float peakNits = 0;       // HDR: luminancia máxima del contenido (CLLI o supuesta)
    // SVG: width×height es su tamaño natural, y se dibuja a cualquier escala (decodeRegion). Si además es animada, no
    // tiene fotogramas: se dibuja en el momento que haga falta.
    bool vector = false;
    // Dibujo sobre transparente que no se vería en el fondo del visor: lo oscuro en el tema oscuro (va sobre una hoja
    // blanca) y lo claro en el tema claro (va sobre una oscura).
    bool paperOnDark = false, paperOnLight = false;
    bool themed = false;  // SVG con otros colores para quien usa el modo oscuro
    const wchar_t* format = L"";
};

enum class FrameResult { Frame, End, Error };

enum class Transfer : uint8_t { Srgb, Pq, Hlg };
enum class Primaries : uint8_t { Bt709, Bt2020, DisplayP3 };

// Formato de los píxeles en el destino.
enum class PixelFormat : uint8_t {
    Bgra8,    // BGRA8 premultiplicado, sRGB
    // RGBA float de 16 bits premultiplicado, para HDR en pantallas HDR: curva sRGB extendida
    // (simétrica y sin tope) sobre luz lineal BT.709 en la que 1.0 es el blanco SDR de referencia.
    Rgba16F,
};

inline uint32_t BytesPerPixel(PixelFormat format) {
    return format == PixelFormat::Rgba16F ? 8 : 4;
}

// Planos YUV que un decodificador entrega tal cual para convertirlos en la GPU
// (la mitad de bytes que BGRA en 4:2:0 y sin conversión de color en la CPU).
struct YuvLayout {
    uint32_t planeWidth[4] = {};  // Y, U, V, A; 0 = plano ausente
    uint32_t planeHeight[4] = {};
    uint32_t chromaShiftX = 0, chromaShiftY = 0;  // 4:2:0 = 1,1; 4:2:2 = 1,0
    bool sixteenBit = false;  // muestras de 16 bits (10/12 bits útiles) en vez de 8
    uint8_t bitDepth = 8;
    bool fullRange = true;
    bool identity = false;  // GBR, sin matriz
    float kr = 0.299f, kb = 0.114f;  // BT.601
    Transfer transfer = Transfer::Srgb;
    Primaries primaries = Primaries::Bt709;
    float peakNits = 1000;  // PQ: luminancia máxima para el tone-mapping
    bool alphaPremultiplied = false;
    bool hdrOutput = false;  // lo decide el scheduler: salida Rgba16F sin tone-mapping
};

// Destino de la decodificación, normalmente las texturas staging mapeadas: BGRA8 premultiplicado,
// o los planos que el decodificador declaró en yuvLayout(). Es memoria write-combined:
// los decodificadores solo deben escribir en ella, de forma secuencial.
struct DecodeTarget {
    uint8_t* data;  // BGRA8, o plano Y
    uint32_t pitch;
    uint8_t* planes[3] = {};  // U, V, A
    uint32_t planePitch[3] = {};
    // Si `data` vive en una sección de memoria (imágenes teseladas), su handle: el proceso aislado
    // puede escribir en ella directamente, sin copia intermedia.
    void* section = nullptr;
    PixelFormat format = PixelFormat::Bgra8;  // Rgba16F solo si el decodificador lo admite (supportsHdrOutput)
};

// Tamaño de un lado decodificado a escala 1/denominator (redondeo hacia arriba, como libjpeg).
inline uint32_t ScaledSize(uint32_t size, uint32_t denominator) {
    return (size + denominator - 1) / denominator;
}

// Zona de una imagen vectorial y la escala a la que se dibuja: `width`×`height` píxeles desde el punto (x, y) de la
// imagen, con `scaleX`×`scaleY` píxeles por cada píxel lógico, a los `time` segundos de su animación.
struct VectorRegion {
    struct Click {
        double time = 0, x = 0, y = 0;  // en píxeles lógicos
        bool operator==(const Click&) const = default;
    };
    double x = 0, y = 0;
    double scaleX = 1, scaleY = 1;
    uint32_t width = 0, height = 0;
    double time = 0;
    std::vector<Click> clicks;  // los que se han hecho en la imagen hasta ahora: algunas animaciones los esperan
    bool operator==(const VectorRegion&) const = default;
};

class IDecoder {
public:
    virtual ~IDecoder() = default;
    virtual bool readInfo(ImageInfo& info) = 0;
    // Mayor denominador de escala que el formato decodifica sin coste extra (1 = solo tamaño completo).
    virtual uint32_t maxScaleDenominator() const { return 1; }
    // true si a esa escala entregará planos YUV (vale para todos los fotogramas) en vez de BGRA8.
    virtual bool yuvLayout(uint32_t /*denominator*/, YuvLayout& /*layout*/) { return false; }
    // Versión reducida que trae el propio archivo (la vista previa MPF de cámaras y móviles), mucho más
    // barata que decodificar la imagen: mismo encuadre y orientación. false si no hay (tras readInfo).
    virtual bool embeddedPreview(uint32_t& /*width*/, uint32_t& /*height*/) { return false; }
    // Decodifica esa vista previa en BGRA8 premultiplicado, al tamaño que dio embeddedPreview().
    virtual bool decodeEmbeddedPreview(const DecodeTarget& /*target*/, const std::stop_token& /*stop*/) { return false; }
    // Imagen HDR que puede entregarse en PixelFormat::Rgba16F (tras readInfo y yuvLayout).
    virtual bool supportsHdrOutput() const { return false; }
    // `denominator` es una potencia de 2 <= maxScaleDenominator(). En animaciones, el primer fotograma.
    virtual bool decode(const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop) = 0;
    // Solo si info.vector: dibuja esa zona a esa escala, en BGRA8 premultiplicado.
    virtual bool decodeRegion(const DecodeTarget&, const VectorRegion&, const std::stop_token&) { return false; }
    // Tras decodeRegion(): la animación sigue después de ese momento.
    virtual bool keepsMoving() const { return false; }
    // Solo si info.animated: el siguiente fotograma (empezando por el primero), ya compuesto
    // sobre el lienzo completo. Las animaciones se decodifican solo por esta vía.
    virtual FrameResult decodeNextFrame(const DecodeTarget&, uint32_t& /*delayMs*/, const std::stop_token&) {
        return FrameResult::End;
    }
};

// Retardo de fotograma como lo tratan los navegadores: valores <= 10 ms se reproducen a 100 ms.
inline uint32_t NormalizeFrameDelay(uint32_t ms) {
    return ms <= 10 ? 100 : ms;
}

// Elige el decodificador por la firma del archivo. nullptr si el formato no está soportado.
// `file` es el handle del archivo proyectado, para entregárselo al proceso aislado; con nullptr, los formatos que
// lo necesitan tampoco se abren (la interfaz nunca espera a otro proceso). `stop` cancela esa espera.
// `dark`: para verla en el modo oscuro (ImageInfo::themed).
std::unique_ptr<IDecoder> CreateDecoder(std::span<const uint8_t> bytes, void* file, const std::stop_token& stop = {}, bool dark = false);

// Extensiones que se listan al navegar por una carpeta (en minúsculas, sin punto).
bool IsSupportedExtension(std::wstring_view extension);

// Envoltorios que convierten un fallo de lectura del archivo proyectado
// (p. ej. truncado o en una unidad desconectada) en un error normal.
bool SafeReadInfo(IDecoder& decoder, ImageInfo& info);
bool SafeDecode(IDecoder& decoder, const DecodeTarget& target, uint32_t denominator, const std::stop_token& stop);
FrameResult SafeDecodeNextFrame(IDecoder& decoder, const DecodeTarget& target, uint32_t& delayMs,
                                const std::stop_token& stop);
bool SafeDecodeRegion(IDecoder& decoder, const DecodeTarget& target, const VectorRegion& region, const std::stop_token& stop);
bool SafeDecodeEmbeddedPreview(IDecoder& decoder, const DecodeTarget& target, const std::stop_token& stop);
