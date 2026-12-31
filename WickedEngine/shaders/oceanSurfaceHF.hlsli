#ifndef WI_OCEAN_SURFACE_HF
#define WI_OCEAN_SURFACE_HF
#include "globals.hlsli"
#include "ShaderInterop_Ocean.h"

//static const float OCEAN_NEARPLANE_CUTOFF = 0.1;
#define OCEAN_NEARPLANE_CUTOFF compute_inverse_lineardepth(max(GetCamera().z_near + 1, 1.0))

struct PSIn
{
	float4 pos : SV_POSITION;
	float2 uv : TEXCOORD0;
	min16uint cameraIndex : CAMERAINDEX;
	
	inline float3 GetPos3D()
	{
		return GetCameraIndexed(cameraIndex).screen_to_world(pos);
	}

	inline float3 GetViewVector()
	{
		return GetCameraIndexed(cameraIndex).screen_to_view(pos);
	}
};

float intersectPlaneClampInfiniteDist(in float3 rayOrigin, in float3 rayDirection, in float3 planeNormal, float planeHeight)
{
	return (planeHeight - dot(planeNormal, rayOrigin)) / dot(planeNormal, rayDirection);
}
float3 intersectPlaneClampInfinite(in float3 rayOrigin, in float3 rayDirection, in float3 planeNormal, float planeHeight)
{
	float dist = intersectPlaneClampInfiniteDist(rayOrigin, rayDirection, planeNormal, planeHeight);
	if (dist > 0.0)
		return rayOrigin + rayDirection * dist;
	else
		return float3(rayOrigin.x, planeHeight, rayOrigin.z) + normalize(float3(rayDirection.x, 0, rayDirection.z)) * GetCamera().z_far;
}

// DMO: the shore (ShaderInterop_Ocean.h; wiOcean.h, OceanParameters::shore).
struct OceanShore
{
	float ground;	// the ground's height above the still water in metres (below zero under it)
	float dist;		// metres to the waterline (above zero at sea, below on land)
	float2 dir;		// the way to the nearest shore along x and z; shorter than one where two shores are as near
	float waves;	// 0 to 1: how much of the open sea's waves stands here
};

inline bool ocean_has_shore()
{
	return xOceanShoreRect.z > 0;
}

inline OceanShore ocean_shore(in Texture2D<float4> shore_map, in float2 xz)
{
	const float4 texel = shore_map.SampleLevel(sampler_linear_clamp, (xz - xOceanShoreRect.xy) * xOceanShoreRect.zw, 0);
	OceanShore shore;
	shore.ground = texel.r;
	shore.dist = texel.g;
	shore.dir = texel.ba;
	shore.waves = xOceanShoreWaveDepthRcp > 0 ? smoothstep(0, 1, saturate(-texel.r * xOceanShoreWaveDepthRcp)) : 1;
	return shore;
}

// A wave that breaks on the shore, at one spot of the sea as it lay before any wave moved it.
struct OceanSurf
{
	float2 uv;		// where the wave's picture is read: x across it, towards the shore; y through its life
	float strength;	// 0 to 1: how much of a wave stands at this stretch of shore
};

// Where the waterline lies in a breaking wave's life. What is left of it runs up the beach.
static const float OCEAN_SURF_SHORELINE = 0.8;

inline OceanSurf ocean_surf(in Texture2D<float4> perlin_map, in float2 xz, in OceanShore shore)
{
	// Along a shore the waves come in unevenly, and no two are as strong.
	const float2 uneven = perlin_map.SampleLevel(sampler_linear_wrap, xz * (1.0 / 173.0), 0).xy;
	// One wave to a whole number: it counts up out to sea, and down as time passes.
	const float phase = shore.dist * xOceanSurfSpacingRcp + GetTime() * xOceanSurfPace + uneven.x * 0.9;
	const float which = floor(phase);
	OceanSurf surf;
	// The picture's u runs towards the shore; between two waves it is read past its rim, which is zero.
	surf.uv.x = 0.5 - (phase - which - 0.5) * (xOceanSurfLengthRcp / xOceanSurfSpacingRcp);
	surf.uv.y = OCEAN_SURF_SHORELINE * (1 - shore.dist * xOceanSurfReachRcp);
	// No breaker over deep water (a cliff's foot), and each wave of its own size.
	const float deep = xOceanSurfHeight * 6 + 2;
	surf.strength = (1 - smoothstep(deep * 0.6, deep, -shore.ground))
		* (0.65 + 0.35 * frac(sin(which * 12.9898) * 43758.5453))
		* saturate(0.8 + uneven.y * 0.9);
	return surf;
}

#endif // WI_OCEAN_SURFACE_HF
