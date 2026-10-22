// Paso final de presentación: la escena (dibujada por Direct2D en una textura intermedia) → swap chain.
//   HDR: curva sRGB extendida → luz lineal scRGB, con el blanco SDR al nivel que fija Windows y las
//        luces que superan el pico de la pantalla comprimidas con la misma curva que el tone-mapping SDR.
//   SDR con perfil ICC del monitor: sRGB → espacio del monitor con una LUT 3D (Little CMS).

Texture2D<float4> scene : register(t0);
Texture3D<float4> lut : register(t1);
SamplerState linearClamp : register(s0);

cbuffer Params : register(b0) {
    uint mode;          // 1 = HDR (scRGB), 2 = SDR con LUT
    float sdrScale;     // blanco SDR en unidades scRGB (nits / 80)
    float displayPeak;  // pico de la pantalla, en múltiplos del blanco SDR
    float contentPeak;  // pico del contenido en pantalla, en múltiplos del blanco SDR (0 = solo SDR)
    float lutScale;     // coordenada [0,1] → centro de las celdas extremas de la LUT
    float lutOffset;
    float2 padding;
};

struct VsOut {
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

float3 SrgbToLinear(float3 c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

// La de Yuv.hlsl (rodilla al 75 % y Reinhard extendido), pero relativa al pico de la pantalla:
// no toca nada por debajo de 0,75 · pico ni contenido que ya cabe.
float3 FitToDisplay(float3 c) {
    float m = max(max(c.r, c.g), c.b);
    if (m <= 0.75 * displayPeak)
        return c;
    // El contenido dice caber (o no es HDR): lo que aun así supere el pico se recorta conservando el tono.
    if (contentPeak <= displayPeak)
        return c * min(1.0, displayPeak / m);
    const float knee = 0.75;
    float x = m / displayPeak;
    float w = (contentPeak / displayPeak - knee) / (1 - knee);
    float t = (x - knee) / (1 - knee);
    float mapped = knee + (1 - knee) * t * (1 + t / (w * w)) / (1 + t);
    return c * (min(mapped, 1.0) * displayPeak / m);
}

float4 PsMain(VsOut i) : SV_Target {
    float4 c = scene.Load(int3(i.position.xy, 0));
    if (c.a <= 0)
        return float4(0, 0, 0, 0);
    // Premultiplicado: las curvas se aplican al color y se vuelve a multiplicar por el alfa.
    float3 rgb = c.rgb / c.a;
    if (mode == 1) {
        float3 lin = sign(rgb) * SrgbToLinear(abs(rgb));
        rgb = FitToDisplay(lin) * sdrScale;
    } else {
        rgb = lut.SampleLevel(linearClamp, saturate(rgb) * lutScale + lutOffset, 0).rgb;
    }
    return float4(rgb * c.a, c.a);
}
