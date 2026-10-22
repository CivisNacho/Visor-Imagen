#pragma once

#include "decode/Decoder.h"

#include <d3d11.h>
#include <wil/com.h>

// Pase D3D11 que convierte planos YUV (8–16 bits) en una textura BGRA8 premultiplicada,
// con tone-mapping HDR → SDR y conversión de gama (o RGBA float 16 sin tone-mapping, layout.hdrOutput). Usa el estado propio del contexto
// inmediato: Direct2D guarda y restaura el suyo por separado.
class YuvConverter {
public:
    explicit YuvConverter(ID3D11Device* device);

    // `planes`: Y, U, V, A (los ausentes, nullptr). Llamar con el lock de GPU tomado.
    wil::com_ptr<ID3D11Texture2D> convert(ID3D11DeviceContext* context, ID3D11ShaderResourceView* const planes[4],
                                          const YuvLayout& layout, uint32_t width, uint32_t height) const;
    // Una conversión diminuta para que el driver compile el pipeline antes de la primera imagen.
    // Devuelve su textura para calentar también el dibujo con D2D desde una salida del pase.
    wil::com_ptr<ID3D11Texture2D> warmUp(ID3D11DeviceContext* context) const;

private:
    ID3D11Device* device_;
    wil::com_ptr<ID3D11VertexShader> vertexShader_;
    wil::com_ptr<ID3D11PixelShader> pixelShader_;
    wil::com_ptr<ID3D11SamplerState> sampler_;
    wil::com_ptr<ID3D11Buffer> constants_;
};
