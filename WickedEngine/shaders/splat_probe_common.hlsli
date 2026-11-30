#ifndef WICKED_SPLAT_PROBE_COMMON_HLSLI
#define WICKED_SPLAT_PROBE_COMMON_HLSLI

// GPU twin of DMO's WickedSplatProbeShaderContract.h. The native pixel
// test verifies the record stride and evaluation through the real renderer.

// Hard ceiling on probes accumulated per pixel. Mirrors
// kSplatProbeMaxPerPixel in the C++ contract.
#define SPLAT_PROBE_MAX_PER_PIXEL 8

// The C++ row is 144 bytes. Use Wicked's existing raw bindless SRV
// so the object shader root signature and its other users stay compatible.
static const uint SPLAT_PROBE_STRIDE = 144;
static const uint SPLAT_PROBE_SH_OFFSET = 32;

float3 SplatProbeEvaluateShL2(ByteAddressBuffer probes, uint address, float degree, float3 normal)
{
    float lenSq = dot(normal, normal);
    float3 n = (lenSq <= 1e-12f) ? float3(0.0f, 1.0f, 0.0f) : normal * rsqrt(lenSq);

    float basis[9];
    basis[0] = 0.282095f;
    basis[1] = 0.488603f * n.y;
    basis[2] = 0.488603f * n.z;
    basis[3] = 0.488603f * n.x;
    basis[4] = 1.092548f * n.x * n.y;
    basis[5] = 1.092548f * n.y * n.z;
    basis[6] = 0.315392f * (3.0f * n.z * n.z - 1.0f);
    basis[7] = 1.092548f * n.x * n.z;
    basis[8] = 0.546274f * (n.x * n.x - n.y * n.y);

    float3 result = float3(0.0f, 0.0f, 0.0f);
    const int coefficientCount = degree < 1.0f ? 1 : (degree < 2.0f ? 4 : 9);
    [loop] for (int c = 0; c < coefficientCount; ++c)
    {
        result += asfloat(probes.Load3(address + SPLAT_PROBE_SH_OFFSET + c * 12)) * basis[c];
    }
    return max(result, 0.0f);
}

// Blend into Wicked's existing diffuse input. BRDF, surface occlusion and
// albedo are applied once by ApplyLighting. Lightmaps and higher-priority GI
// may still replace this initial ambient in the normal shading path.
half3 SplatProbeAmbient(float3 worldPos, float3 normal, half3 fallback)
{
    const ShaderSplatProbeGrid grid = GetFrame().splat_probe_grid;
    [branch]
    if (grid.probe_count == 0 || grid.probe_buffer < 0 || grid.cell_buffer < 0)
        return fallback;

    const float3 relative = (worldPos - grid.origin) * grid.inverse_cell_size;
    [branch]
    if (!all(relative >= 0.0f) || !all(relative < float3(grid.dimensions)))
        return fallback;

    const uint3 cell = uint3(relative);
    const uint offset = (cell.x + grid.dimensions.x * (cell.y + grid.dimensions.y * cell.z)) *
        SPLAT_PROBE_MAX_PER_PIXEL;
    StructuredBuffer<uint> cells = bindless_structured_uint[descriptor_index(grid.cell_buffer)];
    ByteAddressBuffer probes = bindless_buffers[descriptor_index(grid.probe_buffer)];
    float3 weighted = 0;
    float totalWeight = 0;
    [loop]
    for (uint i = 0; i < SPLAT_PROBE_MAX_PER_PIXEL; ++i)
    {
        const uint index = cells[offset + i];
        if (index >= grid.probe_count) break; // Empty entries are sorted last.
        const uint address = index * SPLAT_PROBE_STRIDE;
        const float4 sphere = asfloat(probes.Load4(address));
        const float2 properties = asfloat(probes.Load2(address + 16));
        const float weight = saturate(1.0f - distance(worldPos, sphere.xyz) / max(sphere.w, 0.001f)) * properties.x;
        if (weight <= 0.0f) continue;
        weighted += SplatProbeEvaluateShL2(probes, address, properties.y, normal) * weight;
        totalWeight += weight;
    }
    return lerp(fallback, half3(weighted / max(totalWeight, 1e-8f)), saturate(totalWeight) * grid.blend);
}

#endif // WICKED_SPLAT_PROBE_COMMON_HLSLI
