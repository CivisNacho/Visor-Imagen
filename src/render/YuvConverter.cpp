#include "render/YuvConverter.h"

#include "shaders/YuvPs.h"
#include "shaders/YuvVs.h"

#include <wil/result.h>

#include <algorithm>

namespace {

// Debe coincidir con el cbuffer de Yuv.hlsl (144 bytes).
struct Params {
    float toRgb[3][4];
    float gamut[3][4];
    float lumaScale[2];
    float chromaScale[2];
    float alphaScale;
    uint32_t transfer;
    float peakWhite;
    uint32_t alphaPremultiplied;
    uint32_t hdrOutput;
    uint32_t padding[3];
};
static_assert(sizeof(Params) == 144);

constexpr float kSdrWhiteNits = 203.0f;  // BT.2408

Params BuildParams(const YuvLayout& l, uint32_t width, uint32_t height) {
    Params p{};
    const float texMax = l.sixteenBit ? 65535.0f : 255.0f;
    const float maxCode = float((1u << l.bitDepth) - 1);

    // Valor muestreado s → Y normalizado = s·ay + by;  Cb/Cr centrados = s·ac + bc.
    float ay, by, ac, bc;
    if (l.fullRange) {
        ay = texMax / maxCode;
        by = 0;
        ac = texMax / maxCode;
        bc = -float(1u << (l.bitDepth - 1)) / maxCode;
    } else {
        const float unit = float(1u << (l.bitDepth - 8));
        ay = texMax / (219 * unit);
        by = -16.0f / 219.0f;
        ac = texMax / (224 * unit);
        bc = -128.0f / 224.0f;
    }
    if (l.planeWidth[1] == 0)  // monocromo: sin croma
        ac = bc = 0;

    const auto setRow = [&](int row, float y, float u, float v, float offset) {
        p.toRgb[row][0] = y;
        p.toRgb[row][1] = u;
        p.toRgb[row][2] = v;
        p.toRgb[row][3] = offset;
    };
    if (l.identity) {  // GBR: G = Y, B = U, R = V
        setRow(0, 0, 0, ay, by);
        setRow(1, ay, 0, 0, by);
        setRow(2, 0, ay, 0, by);
    } else {
        const float kg = 1 - l.kr - l.kb;
        const float rv = 2 * (1 - l.kr);
        const float bu = 2 * (1 - l.kb);
        const float gu = 2 * l.kb * (1 - l.kb) / kg;
        const float gv = 2 * l.kr * (1 - l.kr) / kg;
        setRow(0, ay, 0, rv * ac, by + rv * bc);
        setRow(1, ay, -gu * ac, -gv * ac, by - (gu + gv) * bc);
        setRow(2, ay, bu * ac, 0, by + bu * bc);
    }

    // Gama → BT.709 en luz lineal.
    static const float identity[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    static const float bt2020[3][3] = {{1.6605f, -0.5876f, -0.0728f}, {-0.1246f, 1.1329f, -0.0083f}, {-0.0182f, -0.1006f, 1.1187f}};
    static const float p3[3][3] = {{1.2249f, -0.2247f, 0.0f}, {-0.0420f, 1.0419f, 0.0f}, {-0.0197f, -0.0786f, 1.0979f}};
    const auto& gamut = l.primaries == Primaries::Bt2020 ? bt2020 : l.primaries == Primaries::DisplayP3 ? p3 : identity;
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            p.gamut[r][c] = gamut[r][c];

    p.transfer = l.transfer == Transfer::Pq    ? 2
                 : l.transfer == Transfer::Hlg ? 3
                 : l.primaries != Primaries::Bt709 ? 1
                                                  : 0;
    p.peakWhite = std::max(1.0f, (l.transfer == Transfer::Hlg ? 1000.0f : l.peakNits) / kSdrWhiteNits);

    p.lumaScale[0] = float(width) / float(l.planeWidth[0]);
    p.lumaScale[1] = float(height) / float(l.planeHeight[0]);
    p.chromaScale[0] = p.chromaScale[1] = 1;
    if (l.planeWidth[1]) {
        p.chromaScale[0] = float(width) / float(1u << l.chromaShiftX) / float(l.planeWidth[1]);
        p.chromaScale[1] = float(height) / float(1u << l.chromaShiftY) / float(l.planeHeight[1]);
    }
    p.alphaScale = l.planeWidth[3] ? texMax / maxCode : 0;
    p.alphaPremultiplied = l.alphaPremultiplied;
    p.hdrOutput = l.hdrOutput;
    return p;
}

}  // namespace

YuvConverter::YuvConverter(ID3D11Device* device) : device_(device) {
    THROW_IF_FAILED(device->CreateVertexShader(kYuvVs, sizeof(kYuvVs), nullptr, vertexShader_.put()));
    THROW_IF_FAILED(device->CreatePixelShader(kYuvPs, sizeof(kYuvPs), nullptr, pixelShader_.put()));

    D3D11_SAMPLER_DESC sampler{};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    THROW_IF_FAILED(device->CreateSamplerState(&sampler, sampler_.put()));

    D3D11_BUFFER_DESC buffer{};
    buffer.ByteWidth = sizeof(Params);
    buffer.Usage = D3D11_USAGE_DEFAULT;
    buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    THROW_IF_FAILED(device->CreateBuffer(&buffer, nullptr, constants_.put()));
}

wil::com_ptr<ID3D11Texture2D> YuvConverter::warmUp(ID3D11DeviceContext* context) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 2;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    wil::com_ptr<ID3D11Texture2D> texture;
    wil::com_ptr<ID3D11ShaderResourceView> view;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, texture.put())) ||
        FAILED(device_->CreateShaderResourceView(texture.get(), nullptr, view.put())))
        return nullptr;
    ID3D11ShaderResourceView* planes[4] = {view.get(), view.get(), view.get(), nullptr};
    YuvLayout layout;
    for (int i = 0; i < 3; ++i)
        layout.planeWidth[i] = layout.planeHeight[i] = 2;
    return convert(context, planes, layout, 2, 2);
}

wil::com_ptr<ID3D11Texture2D> YuvConverter::convert(ID3D11DeviceContext* context,
                                                    ID3D11ShaderResourceView* const planes[4],
                                                    const YuvLayout& layout, uint32_t width, uint32_t height) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = layout.hdrOutput ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    wil::com_ptr<ID3D11Texture2D> output;
    THROW_IF_FAILED(device_->CreateTexture2D(&desc, nullptr, output.put()));
    wil::com_ptr<ID3D11RenderTargetView> target;
    THROW_IF_FAILED(device_->CreateRenderTargetView(output.get(), nullptr, target.put()));

    const Params params = BuildParams(layout, width, height);
    context->ClearState();
    context->UpdateSubresource(constants_.get(), 0, nullptr, &params, 0, 0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vertexShader_.get(), nullptr, 0);
    context->PSSetShader(pixelShader_.get(), nullptr, 0);
    context->PSSetShaderResources(0, 4, planes);
    ID3D11SamplerState* sampler = sampler_.get();
    context->PSSetSamplers(0, 1, &sampler);
    ID3D11Buffer* constants = constants_.get();
    context->PSSetConstantBuffers(0, 1, &constants);
    const D3D11_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    context->RSSetViewports(1, &viewport);
    ID3D11RenderTargetView* rtv = target.get();
    context->OMSetRenderTargets(1, &rtv, nullptr);
    context->Draw(3, 0);
    context->ClearState();
    return output;
}
