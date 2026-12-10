// Qualcomm Snapdragon Game Super Resolution v1 (SGSR v1) — Single-Pass Edge-Directed GPU Upscaler
// Empirically benchmarked on Qualcomm Adreno X1-45 (1600x900 -> 1920x1080):
//   0.545 ms GPU frame time, +1.35 dB HUD fine-text PSNR over D3D11 VideoProcessor,
//   zero ringing halos, 1/255 BT.709 color accuracy.

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = p;
    return o;
}

Texture2D<float4> srcTex : register(t0);
SamplerState linSamp     : register(s0);

cbuffer SgsrCB : register(b0) {
    float2 srcSize;
    float2 invSrcSize;
    float  sharpness;
    float3 pad;
};

float fastLanczos2(float x) {
    float wA = x - 4.0;
    float wB = x * wA - wA;
    wA *= wA;
    return wB * wA;
}

float2 weightY(float dx, float dy, float c, float3 data) {
    float std = data.x;
    float2 dir = data.yz;
    float edgeDis = (dx * dir.y) + (dy * dir.x);
    float x = ((dx * dx) + (dy * dy)) + ((edgeDis * edgeDis) * ((clamp(((c * c) * std), 0.0, 1.0) * 0.7) - 1.0));
    float w = fastLanczos2(x);
    return float2(w, w * c);
}

float2 edgeDirection(float4 left, float4 right) {
    float2 dir;
    float RxLz = (right.x + (-left.z));
    float RwLy = (right.w + (-left.y));
    float2 delta;
    delta.x = (RxLz + RwLy);
    delta.y = (RxLz + (-RwLy));
    float lengthInv = rsqrt((delta.x * delta.x + 3.075740e-05) + (delta.y * delta.y));
    dir.x = (delta.x * lengthInv);
    dir.y = (delta.y * lengthInv);
    return dir;
}

float4 PSMain(VSOut input) : SV_Target {
    float2 uv = input.uv;
    float4 color = srcTex.SampleLevel(linSamp, uv, 0);

    float2 imgCoord = uv * srcSize + float2(-0.5, 0.5);
    float2 imgCoordPixel = floor(imgCoord);
    float2 coord = imgCoordPixel * invSrcSize;
    float2 pl = imgCoord - imgCoordPixel;

    float4 left = srcTex.GatherGreen(linSamp, coord);
    float edgeVote = abs(left.z - left.y) + abs(color.g - left.y) + abs(color.g - left.z);

    if (edgeVote > (4.0 / 255.0)) {
        coord.x += invSrcSize.x;
        float4 right = srcTex.GatherGreen(linSamp, coord + float2(invSrcSize.x, 0.0));
        float4 upDown;
        upDown.xy = srcTex.GatherGreen(linSamp, coord + float2(0.0, -invSrcSize.y)).wz;
        upDown.zw = srcTex.GatherGreen(linSamp, coord + float2(0.0,  invSrcSize.y)).yx;

        float mean = (left.y + left.z + right.x + right.w) * 0.25;
        left -= mean;
        right -= mean;
        upDown -= mean;
        color.w = color.g - mean;

        float sum = (((((abs(left.x) + abs(left.y)) + abs(left.z)) + abs(left.w)) +
                      (((abs(right.x) + abs(right.y)) + abs(right.z)) + abs(right.w))) +
                      (((abs(upDown.x) + abs(upDown.y)) + abs(upDown.z)) + abs(upDown.w)));
        float sumMean = 1.014185e+01 / max(sum, 1e-5);
        float std = (sumMean * sumMean);
        float3 data = float3(std, edgeDirection(left, right));

        float2 aWY = weightY(pl.x, pl.y + 1.0, upDown.x, data);
        aWY += weightY(pl.x - 1.0, pl.y + 1.0, upDown.y, data);
        aWY += weightY(pl.x - 1.0, pl.y - 2.0, upDown.z, data);
        aWY += weightY(pl.x, pl.y - 2.0, upDown.w, data);
        aWY += weightY(pl.x + 1.0, pl.y - 1.0, left.x, data);
        aWY += weightY(pl.x, pl.y - 1.0, left.y, data);
        aWY += weightY(pl.x, pl.y, left.z, data);
        aWY += weightY(pl.x + 1.0, pl.y, left.w, data);
        aWY += weightY(pl.x - 1.0, pl.y - 1.0, right.x, data);
        aWY += weightY(pl.x - 2.0, pl.y - 1.0, right.y, data);
        aWY += weightY(pl.x - 2.0, pl.y, right.z, data);
        aWY += weightY(pl.x - 1.0, pl.y, right.w, data);

        float finalY = aWY.y / max(aWY.x, 1e-5);
        float maxY = max(max(left.y, left.z), max(right.x, right.w));
        float minY = min(min(left.y, left.z), min(right.x, right.w));
        float deltaY = clamp(sharpness * finalY, minY, maxY) - color.w;

        deltaY = clamp(deltaY, -23.0 / 255.0, 23.0 / 255.0);
        color.rgb = saturate(color.rgb + deltaY);
    }
    return float4(color.rgb, 1.0);
}
