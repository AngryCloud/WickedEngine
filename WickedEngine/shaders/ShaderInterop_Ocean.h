#ifndef WI_SHADERINTEROP_OCEAN_H
#define WI_SHADERINTEROP_OCEAN_H
#include "ShaderInterop.h"

static const uint OCEAN_COMPUTE_TILESIZE = 8;

CBUFFER(OceanCB, CBSLOT_OTHER_OCEAN)
{
	float4 xOceanWaterColor;
	float4 xOceanExtinctionColor;
	float4 xOceanScreenSpaceParams;

	float xOceanTexelLength;
	float xOceanPatchSizeRecip;
	float xOceanMapHalfTexel;
	float xOceanWaterHeight;

	float xOceanSurfaceDisplacementTolerance;
	uint xOceanActualDim;
	uint xOceanInWidth;
	uint xOceanOutWidth;

	uint xOceanOutHeight;
	// Element offset to the second packed FFT field (Dy). The first field packs
	// height (real output) + Dx (imaginary output) via the two-for-one real FFT.
	uint xOceanSecondFieldOffset;
	uint xOcean_padding2;
	float xOceanTimeScale;

	float xOceanChoppyScale;
	float xOceanGridLen;
	float xOceanWaveAmplitude;
	// DMO: how strongly the far sea ripples, where the waves have faded into it.
	float xOceanFarRipple;

	// DMO: the shore (wi::Ocean::OceanParameters::shore). All zero without one,
	// and the ocean is then drawn as it always was.
	// xy: world x, z at the shore map's uv 0; zw: uv per metre (0 = no shore map).
	float4 xOceanShoreRect;

	// 1 / the depth (metres) from which the waves stand whole (0 = whole everywhere).
	float xOceanShoreWaveDepthRcp;
	// Repeats of the foam picture per metre (0 = no foam picture: foam from noise).
	float xOceanFoamTileRcp;
	// A wave that breaks on the shore: its height in metres (0 = none), and how
	// far it throws its water forward, in metres.
	float xOceanSurfHeight;
	float xOceanSurfPush;

	// 1 / metres of one breaking wave from back to front, 1 / metres from one wave
	// to the next, waves a second, and 1 / metres from the shore where one rises.
	float xOceanSurfLengthRcp;
	float xOceanSurfSpacingRcp;
	float xOceanSurfPace;
	float xOceanSurfReachRcp;
};

#endif // WI_SHADERINTEROP_OCEAN_H
