// Conversión YUV → BGRA8 premultiplicado en GPU, con linealización, conversión de gama
// y tone-mapping HDR → SDR. Perfil 4_0 para funcionar también en feature level 10.

Texture2D<float> planeY : register(t0);
Texture2D<float> planeU : register(t1);
Texture2D<float> planeV : register(t2);
Texture2D<float> planeA : register(t3);
SamplerState linearClamp : register(s0);

cbuffer Params : register(b0) {
    // Matriz afín: rgb = M · (Y, U, V, 1) con los valores muestreados. Incluye rango, bits y coeficientes.
    float4 toRgb[3];
    // Gama de colores en luz lineal hacia BT.709 (filas).
    float4 gamut[3];
    float2 lumaScale;    // coordenadas de la imagen → del plano Y (planos con relleno)
    float2 chromaScale;  // ídem para U/V
    float alphaScale;    // 0 = sin alfa
    uint transfer;       // 0 sRGB sin conversión, 1 sRGB con gama, 2 PQ, 3 HLG
    float peakWhite;     // blanco máximo en múltiplos del blanco SDR (203 nits)
    uint alphaPremultiplied;
    uint hdrOutput;      // salida float 16 para una pantalla HDR: sin tone-mapping ni recorte
};

struct VsOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

// Triángulo que cubre todo el destino, sin vertex buffer.
VsOut VsMain(uint id : SV_VertexID) {
    VsOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.position = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float3 SrgbToLinear(float3 c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

float3 LinearToSrgb(float3 c) {
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

// Curva sRGB simétrica y sin tope (PixelFormat::Rgba16F): conserva los valores > 1 y la gama amplia.
float3 LinearToSrgbExtended(float3 c) {
    return sign(c) * LinearToSrgb(abs(c));
}

// SMPTE ST 2084 → nits / 203 (blanco SDR de referencia, BT.2408).
float3 PqToLinear(float3 e) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    float3 p = pow(saturate(e), 1.0 / m2);
    float3 l = pow(max(p - c1, 0) / (c2 - c3 * p), 1.0 / m1);
    return l * (10000.0 / 203.0);
}

// ARIB STD-B67 (HLG) para una pantalla de 1000 nits (OOTF con gamma 1.2), en múltiplos de 203 nits.
float3 HlgToLinear(float3 e) {
    const float a = 0.17883277, b = 0.28466892, c = 0.55991073;
    float3 scene = e <= 0.5 ? e * e / 3.0 : (exp((e - c) / a) + b) / 12.0;
    float ys = dot(scene, float3(0.2627, 0.6780, 0.0593));
    return scene * pow(max(ys, 1e-6), 0.2) * (1000.0 / 203.0);
}

// Sobre el canal máximo (conserva el tono): intacto hasta la rodilla y, por encima, Reinhard
// extendido que lleva peakWhite a 1, con la misma pendiente en la rodilla (sin escalón visible).
float3 ToneMap(float3 c) {
    const float knee = 0.75;
    float m = max(max(c.r, c.g), c.b);
    if (m <= knee)
        return c;
    float w = (peakWhite - knee) / (1 - knee);
    float t = (m - knee) / (1 - knee);
    float mapped = knee + (1 - knee) * t * (1 + t / (w * w)) / (1 + t);
    return c * (mapped / m);
}

float4 PsMain(VsOut i) : SV_Target {
    float y = planeY.Sample(linearClamp, i.uv * lumaScale);
    float u = planeU.Sample(linearClamp, i.uv * chromaScale);
    float v = planeV.Sample(linearClamp, i.uv * chromaScale);
    float4 yuv = float4(y, u, v, 1);
    float3 rgb = float3(dot(toRgb[0], yuv), dot(toRgb[1], yuv), dot(toRgb[2], yuv));

    if (transfer != 0) {
        float3 lin = transfer == 2 ? PqToLinear(rgb) : transfer == 3 ? HlgToLinear(rgb) : SrgbToLinear(saturate(rgb));
        lin = float3(dot(gamut[0].xyz, lin), dot(gamut[1].xyz, lin), dot(gamut[2].xyz, lin));
        if (hdrOutput) {
            rgb = LinearToSrgbExtended(lin);
        } else {
            if (transfer >= 2)
                lin = ToneMap(max(lin, 0));
            rgb = LinearToSrgb(saturate(lin));
        }
    }
    if (!hdrOutput)
        rgb = saturate(rgb);

    float alpha = alphaScale > 0 ? saturate(planeA.Sample(linearClamp, i.uv * lumaScale) * alphaScale) : 1;
    return float4(alphaPremultiplied ? rgb : rgb * alpha, alpha);
}
