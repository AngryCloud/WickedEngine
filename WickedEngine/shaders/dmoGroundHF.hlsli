#ifndef WI_DMO_GROUND_HF
#define WI_DMO_GROUND_HF
// DMO fork: layered ground.
//
// A ground material opts in with userdata.w == 'DMOG'. It carries up to four ground layers, and the vertex
// colour carries how much of each is there: r, g and b are layers 1, 2 and 3, layer 0 is what is left over.
// One draw therefore shows every layer, and a border between two layers does not follow the mesh's triangles.
//
//	layer	colour			normal
//	0		BASECOLORMAP	NORMALMAP
//	1		SHEENCOLORMAP	CLEARCOATNORMALMAP
//	2		EMISSIVEMAP		TRANSMISSIONMAP
//	3		SPECULARMAP		ANISOTROPYMAP
// (The colour slots are the four the engine reads as sRGB. A plain PBR material uses none of these for anything else.)
//
//	userdata.x	tile size of layers 0 and 1 in metres, as two halves
//	userdata.y	tile size of layers 2 and 3
//	userdata.z	one byte for each layer: low four bits = roughness * 15, high four bits = normal strength * 5
//
// Textures are placed in world space, so neighbouring meshes agree without sharing UVs. The mesh's UV set 0 is
// only used to tell texture streaming how fine a picture the ground needs.
//
// Three things are done so that a tiled picture does not look tiled:
//	- each layer is read at a shifted and turned place that changes from patch to patch (dmo_ground_fetch);
//	- steep ground is read from the side instead of from above, so rock is not smeared down a cliff;
//	- large, slow brightness changes run over all of it.

static const uint DMO_GROUND_TAG = 0x474F4D44u;

static const uint DMO_GROUND_COLORMAPS[4] = { BASECOLORMAP, SHEENCOLORMAP, EMISSIVEMAP, SPECULARMAP };
static const uint DMO_GROUND_NORMALMAPS[4] = { NORMALMAP, CLEARCOATNORMALMAP, TRANSMISSIONMAP, ANISOTROPYMAP };

// How far apart in weight two layers may be and still mix, and how much the pictures' own light and dark decide it.
static const float DMO_GROUND_BLEND_SOFTNESS = 0.16;
static const float DMO_GROUND_BLEND_DETAIL = 0.14;

inline float dmo_ground_hash(int2 p, uint seed)
{
	uint h = (uint(p.x) * 0x9E3779B1u) ^ (uint(p.y) * 0x85EBCA77u) ^ (seed * 0xC2B2AE3Du);
	h ^= h >> 15u;
	h *= 0x2C1B3C6Du;
	h ^= h >> 12u;
	h *= 0x297A2D39u;
	h ^= h >> 15u;
	return float(h & 0xFFFFFFu) / 16777216.0;
}

// Smooth noise, 0..1, one random value for each whole number of p.
inline float dmo_ground_noise(float2 p, uint seed)
{
	const float2 cell = floor(p);
	float2 f = p - cell;
	f = f * f * (3 - 2 * f);
	const int2 i = int2(cell);
	return lerp(
		lerp(dmo_ground_hash(i, seed), dmo_ground_hash(i + int2(1, 0), seed), f.x),
		lerp(dmo_ground_hash(i + int2(0, 1), seed), dmo_ground_hash(i + int2(1, 1), seed), f.x),
		f.y);
}

struct DmoGroundTexel
{
	half3 color;
	half2 tilt; // how far the normal leans along the projection's two axes
};

// Reads one layer at one of its random placements. `turn` limits how far the picture may be rotated.
inline DmoGroundTexel dmo_ground_fetch(ShaderTextureSlot colormap, ShaderTextureSlot normalmap, SamplerState sam,
	float2 uv, float2 uv_dx, float2 uv_dy, int variation, uint seed, float turn, half strength)
{
	const float angle = (dmo_ground_hash(int2(variation, 0), seed) - 0.5) * turn;
	const float2 offset = float2(dmo_ground_hash(int2(variation, 1), seed), dmo_ground_hash(int2(variation, 2), seed));
	float s, c;
	sincos(angle, s, c);
	const float2x2 rotation = float2x2(c, -s, s, c);
	uv = mul(rotation, uv) + offset;
	uv_dx = mul(rotation, uv_dx);
	uv_dy = mul(rotation, uv_dy);

	DmoGroundTexel texel;
	texel.color = colormap.GetTexture().SampleGrad(sam, uv, uv_dx, uv_dy).rgb;
	texel.tilt = 0;
	[branch]
	if (normalmap.IsValid())
	{
		half2 n = normalmap.GetTexture().SampleGrad(sam, uv, uv_dx, uv_dy).rg * 2 - 1;
		n *= strength / max((half)0.2, (half)sqrt(saturate(1 - dot(n, n))));
		texel.tilt = half2(mul(float2(n), rotation)); // turn it back
	}
	return texel;
}

struct DmoGround
{
	half3 color;
	half3 normal;
	half roughness;
};

inline DmoGround dmo_ground(in ShaderMaterial material, SamplerState sam, float3 P, float3 P_dx, float3 P_dy, half3 N, half3 vertex_weights, float dist)
{
	const float tiles[4] = {
		f16tof32(material.userdata.x), f16tof32(material.userdata.x >> 16u),
		f16tof32(material.userdata.y), f16tof32(material.userdata.y >> 16u)
	};
	const float footprint = max(length(P_dx), length(P_dy)); // metres for each pixel

	float weights[4];
	weights[1] = vertex_weights.r;
	weights[2] = vertex_weights.g;
	weights[3] = vertex_weights.b;
	weights[0] = saturate(1 - weights[1] - weights[2] - weights[3]);

	// Break up the borders: without this they are the soft, straight-sided shapes of the 4 m ground mesh.
	// Most ground is nowhere near a border and skips it.
	const bool border = max(max(weights[0], weights[1]), max(weights[2], weights[3])) < 0.96;
	float wander0 = 0;
	float wander1 = 0;
	[branch]
	if (border)
	{
		const float2 Q = P.xz + P.y * float2(0.73, 0.41);
		const float fine = (dmo_ground_noise(Q / 0.9, 11u) - 0.5) * saturate(2 - footprint / 0.4);
		wander0 = (dmo_ground_noise(Q / 5.3, 12u) - 0.5) * 0.62 + fine * 0.3;
		wander1 = (dmo_ground_noise(Q / 3.9, 13u) - 0.5) * 0.62 - fine * 0.3;
	}
	const float wander[4] = { wander0, -wander0, wander1, -wander1 };
	float most = 0;
	uint layer;
	[unroll]
	for (layer = 0; layer < 4; ++layer)
	{
		weights[layer] += wander[layer] * saturate(weights[layer] * 5); // a layer that is not here stays away
		most = max(most, weights[layer]);
	}

	// Which sides the ground is seen from: from above, along z, along x. The smoothed normal is level at the foot
	// of a cliff, where the cliff already is not, so the triangle's own normal has the larger say.
	const float3 face = abs(cross(P_dx, P_dy));
	float3 facing = lerp(abs(float3(N)), face / max(length(face), 1e-9), 0.7);
	facing *= facing;
	facing *= facing * facing;
	facing /= max(facing.x + facing.y + facing.z, 1e-5);
	facing = max(facing - 0.14, 0);
	facing /= max(facing.x + facing.y + facing.z, 1e-5);
	const float share[3] = { facing.y, facing.z, facing.x };

	const float reach = border ? most - DMO_GROUND_BLEND_SOFTNESS - 2 * DMO_GROUND_BLEND_DETAIL : 0.5;
	half3 colors[4];
	half3 tilts[4];
	float top = -1;
	[unroll]
	for (layer = 0; layer < 4; ++layer)
	{
		colors[layer] = 0;
		tilts[layer] = 0;
		[branch]
		if (weights[layer] > max(reach, 0.0))
		{
			const ShaderTextureSlot colormap = material.textures[DMO_GROUND_COLORMAPS[layer]];
			const ShaderTextureSlot normalmap = material.textures[DMO_GROUND_NORMALMAPS[layer]];
			const uint packed = material.userdata.z >> (layer * 8u);
			const half strength = half((packed >> 4u) & 15u) / 5;
			const float scale = rcp(max(tiles[layer], 0.01));
			const bool distant = footprint * scale > 0.5; // less than two pixels for a whole picture: nothing to repeat
			[loop]
			for (uint side = 0; side < 3; ++side)
			{
				[branch]
				if (share[side] > 0)
				{
					// v runs down the picture: south on the flat, down on a wall.
					const float2 uv = (side == 0 ? P.xz : side == 1 ? float2(P.x, -P.y) : float2(P.z, -P.y)) * scale;
					const float2 uv_dx = (side == 0 ? P_dx.xz : side == 1 ? float2(P_dx.x, -P_dx.y) : float2(P_dx.z, -P_dx.y)) * scale;
					const float2 uv_dy = (side == 0 ? P_dy.xz : side == 1 ? float2(P_dy.x, -P_dy.y) : float2(P_dy.z, -P_dy.y)) * scale;
					const uint seed = 31u + layer * 3u + side;
					const float turn = side == 0 ? 6.2831853 : 0.5; // a wall keeps its layers roughly level

					// Patches of ground each read the picture at their own place. Where two patches meet, both are
					// read and the darker and lighter details decide who wins, so there is no visible line.
					const float pattern = distant ? 0 : dmo_ground_noise(uv / 2.6, seed) * 8;
					const int variation = int(floor(pattern));
					const float between = pattern - floor(pattern);
					DmoGroundTexel texel = (DmoGroundTexel)0;
					[branch]
					if (between < 0.7)
					{
						texel = dmo_ground_fetch(colormap, normalmap, sam, uv, uv_dx, uv_dy, variation, seed, turn, strength);
					}
					[branch]
					if (between > 0.3)
					{
						const DmoGroundTexel next = dmo_ground_fetch(colormap, normalmap, sam, uv, uv_dx, uv_dy, variation + 1, seed, turn, strength);
						const float detail = clamp(dot(float3(texel.color - next.color), 0.4), -0.1, 0.1);
						const half t = between >= 0.7 ? (half)1 : (half)smoothstep(0.4, 0.6, between - detail);
						texel.color = lerp(texel.color, next.color, t);
						texel.tilt = lerp(texel.tilt, next.tilt, t);
					}

					const half amount = (half)share[side];
					colors[layer] += texel.color * amount;
					tilts[layer] += (side == 0 ? half3(texel.tilt.x, 0, texel.tilt.y) : side == 1 ? half3(texel.tilt.x, -texel.tilt.y, 0) : half3(0, -texel.tilt.y, texel.tilt.x)) * amount;
				}
			}
			[branch]
			if (border)
			{
				// The lighter parts of a picture stand out of a border first.
				const float average = dot(float3(colormap.GetTexture().SampleLevel(sam, float2(0.5, 0.5), 16).rgb), 0.3333);
				const float relief = dot(float3(colors[layer]), 0.3333) / max(average, 0.01) - 1;
				weights[layer] += clamp(relief, -1.0, 1.0) * DMO_GROUND_BLEND_DETAIL;
			}
			top = max(top, weights[layer]);
		}
		else
		{
			weights[layer] = -1;
		}
	}

	DmoGround ground;
	ground.color = 0;
	ground.roughness = 0;
	half3 tilt = 0;
	float total = 0;
	[unroll]
	for (layer = 0; layer < 4; ++layer)
	{
		const float amount = max(weights[layer] - (top - DMO_GROUND_BLEND_SOFTNESS), 0);
		ground.color += colors[layer] * (half)amount;
		tilt += tilts[layer] * (half)amount;
		ground.roughness += (half)amount * half((material.userdata.z >> (layer * 8u)) & 15u) / 15;
		total += amount;
	}
	const half total_rcp = (half)rcp(max(total, 1e-4));
	ground.color *= total_rcp;
	ground.roughness *= total_rcp;
	tilt *= total_rcp;

	// Slow light and dark over the whole country, stronger far away, where a tiled picture shows its grid most.
	const float slow = dmo_ground_noise(P.xz / 67.0, 21u) * 0.55 + dmo_ground_noise(P.xz / 19.0, 22u) * 0.45 - 0.5;
	ground.color *= half(1 + slow * lerp(0.35, 0.7, saturate(dist / 300)));

	tilt -= N * dot(N, tilt);
	ground.normal = normalize(N + tilt);
	return ground;
}

#endif // WI_DMO_GROUND_HF
