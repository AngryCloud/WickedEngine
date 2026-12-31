#include "globals.hlsli"
#include "oceanSurfaceHF.hlsli"

Texture2D<float4> texture_displacementmap : register(t0);
Texture2D<float4> texture_perlin : register(t2);
Texture2D<float4> texture_shore : register(t3);
Texture2D<float4> texture_surf : register(t4);

struct OceanShadowPush
{
	uint camera_index;
};
PUSHCONSTANT(push, OceanShadowPush);

PSIn main(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID, out uint RTIndex : SV_RenderTargetArrayIndex, out uint VPIndex : SV_ViewportArrayIndex)
{
	VPIndex = push.camera_index;
	const uint camera_index = push.camera_index + instanceID;

	PSIn Out;
	Out.cameraIndex = camera_index;

	ShaderCamera camera = GetCameraIndexed(camera_index);
	RTIndex = camera_index;
	
	float2 dim = xOceanScreenSpaceParams.xy;
	float2 invdim = xOceanScreenSpaceParams.zw;
	uint2 grid_coord = unflatten2D(vertexID, dim.xy);
	
	// Assemble screen space grid:
	Out.pos = float4(grid_coord / float2(dim - 1), 1, 1);
	Out.pos.xy = uv_to_clipspace(Out.pos.xy);
	float4 originalpos = Out.pos;
	Out.pos.xy *= max(1, xOceanSurfaceDisplacementTolerance); // extrude screen space grid to tolerate displacement

	// Perform ray tracing of screen grid and plane surface to unproject to world space:
	float4 unprojNEAR = mul(camera.inverse_view_projection, float4(Out.pos.xy, 1, 1));
	unprojNEAR.xyz /= unprojNEAR.w;
	float4 unprojFAR = mul(camera.inverse_view_projection, float4(Out.pos.xy, 0, 1));
	unprojFAR.xyz /= unprojFAR.w;
	const float3 d = normalize(unprojFAR.xyz - unprojNEAR.xyz);
	const float3 o = unprojNEAR.xyz;

	float3 worldPos = intersectPlaneClampInfinite(o, d, float3(0, 1, 0), xOceanWaterHeight);
	
	float2 uv = worldPos.xz * xOceanPatchSizeRecip;
	if (grid_coord.x > 0 && grid_coord.x < dim.x - 1 && grid_coord.y > 0 && grid_coord.y < dim.y - 1) // don't displace the side edges, to avoid holes
	{
		// Displace surface:
		float3 displacement = texture_displacementmap.SampleLevel(sampler_linear_wrap, uv, 0).xzy;

		const float dist = length(worldPos - unprojNEAR.xyz);
		const half gradient_fade = smoothstep(0.08, 0.8, saturate(dist * 0.005));
		displacement = lerp(displacement, 0, gradient_fade);

		// DMO: towards the shore the open sea's waves sink, and the breaking waves rise.
		[branch]
		if (ocean_has_shore())
		{
			const OceanShore shore = ocean_shore(texture_shore, worldPos.xz);
			displacement *= shore.waves;
			[branch]
			if (xOceanSurfHeight > 0)
			{
				// This grid is drawn from the eye, so far off, and seen low over the water, its
				// points stand metres apart along the view. A breaking wave is given its shape
				// only where they are close enough to hold it; beyond, its shading and foam say it.
				const float apart = dist * dist * 0.0035 / max(abs(camera.position.y - xOceanWaterHeight), 1.0);
				const float held = saturate(1.5 - apart * xOceanSurfLengthRcp * 3);
				[branch]
				if (held > 0)
				{
					const OceanSurf surf = ocean_surf(texture_perlin, worldPos.xz, shore);
					const float4 wave = texture_surf.SampleLevel(sampler_linear_clamp, surf.uv, max(0.0, log2(apart * xOceanSurfLengthRcp * 512.0)));
					const float much = surf.strength * held;
					displacement.y += wave.b * xOceanSurfHeight * much;
					displacement.xz += shore.dir * (wave.r * xOceanSurfPush * much);
				}
			}
		}

		worldPos += displacement;
	}

	// Reproject displaced surface and output:
	Out.pos = mul(camera.view_projection, float4(worldPos, 1));
	Out.uv = uv;

	return Out;
}
