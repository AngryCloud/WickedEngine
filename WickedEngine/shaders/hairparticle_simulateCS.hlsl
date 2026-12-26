#include "globals.hlsli"
#include "hairparticleHF.hlsli"
#include "ShaderInterop_HairParticle.h"

static const half3 HAIRPATCH[] = {
	// root (for every strand):
	half3(-1, -1, 0),
	half3(1, -1, 0),

	// cap (for every segment of every strand):
	half3(-1, 1, 0),
	half3(1, 1, 0),
};

// The strands are simulated with a fixed time step, independent of the frame rate:
static const float HAIR_SIMULATION_FREQUENCY = 60;
static const float HAIR_SIMULATION_MAX_STEPS = 4;

Buffer<uint> meshIndexBuffer : register(t0);
Buffer<float4> meshVertexBuffer_POS : register(t1);
Buffer<half4> meshVertexBuffer_NOR : register(t2);
Buffer<half> meshVertexBuffer_length : register(t3);

RWStructuredBuffer<PatchSimulationData> simulationBuffer : register(u0);
RWBuffer<float4> vertexBuffer_POS : register(u1);
RWBuffer<float2> vertexBuffer_UVS : register(u2);
RWBuffer<uint> culledIndexBuffer : register(u3);
RWStructuredBuffer<IndirectDrawArgsIndexedInstanced> indirectBuffer : register(u4);
RWBuffer<float4> vertexBuffer_POS_RT : register(u5);
RWBuffer<float4> vertexBuffer_NOR : register(u6);
RWBuffer<uint> primitiveBuffer : register(u7);

// Trodden ground: where the ground has been walked on lately and which way, so that grass
// lies down along a trail and rises again. A raw buffer of a world-space grid that repeats
// (its writer empties what it leaves behind), as 32-bit words:
//	0: the clock, in ticks (16 bits)
//	1: cells along a side, a power of two
//	2: cells per metre (float)
//	3: ticks the ground stays trodden (float)
//	4: ticks until nothing is left of it (float)
//	8: the cells, row by row (X across, Z down): the push along X and Z as two signed bytes
//	   (their length is how far down), then the clock when it was made (16 bits)
static const uint HAIR_TRODDEN_HEADER = 8;

float2 HairTrodden(int bufferIndex, float2 position)
{
	ByteAddressBuffer field = bindless_buffers[descriptor_index(bufferIndex)];
	const uint clock = field.Load(0);
	const uint side = field.Load(4);
	const float cells_per_metre = asfloat(field.Load(8));
	const float hold = asfloat(field.Load(12));
	const float recover = asfloat(field.Load(16));

	const float2 at = position * cells_per_metre - 0.5;
	const int2 corner = int2(floor(at));
	const float2 t = at - floor(at);
	float2 push = 0;
	for (uint i = 0; i < 4; ++i)
	{
		const uint2 offset = uint2(i & 1, i >> 1);
		const uint2 cell = uint2(corner + int2(offset)) & (side - 1);
		const uint word = field.Load((HAIR_TRODDEN_HEADER + cell.y * side + cell.x) * 4);
		if ((word & 0xFFFF) == 0)
			continue;
		const float age = float((clock - (word >> 16)) & 0xFFFF);
		const float2 lay = float2(int2(word << 24, (word << 16) & 0xFF000000) >> 24) / 127.0;
		const float2 weight = lerp(1 - t, t, float2(offset));
		push += lay * weight.x * weight.y * (1 - smoothstep(hold, recover, age));
	}
	return push;
}

[numthreads(THREADCOUNT_SIMULATEHAIR, 1, 1)]
void main(uint3 DTid : SV_DispatchThreadID, uint3 Gid : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
	if (DTid.x >= xHairStrandCount)
		return;

	const bool regenerate_frame = xHairFlags & HAIR_FLAG_REGENERATE_FRAME;
	const uint gfx_vertexcount_per_strand = (xHairSegmentCount * 2 + 2) * xHairBillboardCount;
	const uint gfx_indexcount_per_strand = 6 * xHairBillboardCount * xHairSegmentCount;
	const uint index0 = DTid.x * gfx_indexcount_per_strand;
	const uint vertexID0 = DTid.x * gfx_vertexcount_per_strand;
	uint v0 = vertexID0;
		
	ShaderGeometry geometry = HairGetGeometry();
	
	RNG rng;
	rng.init(uint2(xHairRandomSeed, DTid.x), 0);
	
	// random triangle on emitter surface:
	const uint triangleCount = xHairBaseMeshIndexCount / 3;
	const uint tri = rng.next_uint(triangleCount);

	// load indices of triangle from index buffer
	uint i0 = meshIndexBuffer[tri * 3 + 0];
	uint i1 = meshIndexBuffer[tri * 3 + 1];
	uint i2 = meshIndexBuffer[tri * 3 + 2];

	// load vertices of triangle from vertex buffer:
	float3 pos0 = meshVertexBuffer_POS[i0].xyz;
	float3 pos1 = meshVertexBuffer_POS[i1].xyz;
	float3 pos2 = meshVertexBuffer_POS[i2].xyz;
	half3 nor0 = meshVertexBuffer_NOR[i0].xyz;
	half3 nor1 = meshVertexBuffer_NOR[i1].xyz;
	half3 nor2 = meshVertexBuffer_NOR[i2].xyz;
	half length0 = meshVertexBuffer_length[i0];
	half length1 = meshVertexBuffer_length[i1];
	half length2 = meshVertexBuffer_length[i2];

	// random barycentric coords:
	float f = rng.next_float();
	float g = rng.next_float();
	[flatten]
	if (f + g > 1)
	{
		f = 1 - f;
		g = 1 - g;
	}
	float2 bary = float2(f, g);

	// compute final surface position on triangle from barycentric coords:
	float3 base = attribute_at_bary(pos0, pos1, pos2, bary);
	base = mul(xHairBaseMeshUnormRemap.GetMatrix(), float4(base, 1)).xyz; // position UNORM -> FLOAT
	half3 target = normalize(attribute_at_bary(nor0, nor1, nor2, bary));
	target = normalize(mul(xHairTransform.GetMatrixAdjoint(), target));
	half3 tangent = normalize(mul(half3(hemispherepoint_cos(rng.next_float(), rng.next_float()).xy, 0), get_tangentspace(target)));
	half3 binormal = cross(target, tangent);
	half strand_length = attribute_at_bary(length0, length1, length2, bary);
	
	// Pick an atlas frame from gradient noise so neighbouring strands vary.
	// With a single rect the modulo is always 0, so skip the noise entirely.
	uint currentFrame = 0;
	if (xHairAtlasRectCount > 1)
	{
		currentFrame = uint(noise_gradient_3D(base * xHairUniformity) * 1000) % xHairAtlasRectCount;
	}
	const HairParticleAtlasRect atlas_rect = xHairAtlasRects[currentFrame];
	
	// Transform particle by the emitter object matrix:
	base = mul(xHairTransform.GetMatrix(), float4(base.xyz, 1)).xyz;

	float3 collapsed_base = base;
	if (xHairFlags & HAIR_FLAG_UNORM_POS)
	{
		collapsed_base = inverse_lerp(geometry.aabb_min, geometry.aabb_max, collapsed_base); // remap to UNORM
	}
	
	float3 diff = GetCamera().position - base;
	const float distsq = dot(diff, diff);
	const bool distance_culled = distsq > sqr(xHairViewDistance);

	// Frustum culling the whole strand at once:
	//	intentionally overestimated, to not disappear as soon in different views (shadow map, etc)
	ShaderSphere sphere;
	sphere.center = base;
	sphere.radius = xHairLength;
	//draw_sphere(sphere.center, sphere.radius);
	const bool visible = !distance_culled && GetCamera().frustum.intersects(sphere);
		
	// Optimization: reduce to 1 atomic operation per wave
	const uint waveAppendCount = WaveActiveCountBits(visible);
	uint waveOffset;
	if (WaveIsFirstLane() && waveAppendCount > 0)
	{
		InterlockedAdd(indirectBuffer[0].IndexCountPerInstance, waveAppendCount * gfx_indexcount_per_strand, waveOffset);
	}
	waveOffset = WaveReadLaneFirst(waveOffset);

	// Append visible indices:
	if (visible)
	{
		uint prevCount = waveOffset + WavePrefixSum(gfx_indexcount_per_strand);
		uint i0 = index0;
		uint ii0 = prevCount;
		for (uint segmentID = 0; segmentID < xHairSegmentCount; ++segmentID)
		{
			for (uint billboardID = 0; billboardID < xHairBillboardCount; ++billboardID)
			{
				culledIndexBuffer[ii0++] = i0++;
				culledIndexBuffer[ii0++] = i0++;
				culledIndexBuffer[ii0++] = i0++;
				culledIndexBuffer[ii0++] = i0++;
				culledIndexBuffer[ii0++] = i0++;
				culledIndexBuffer[ii0++] = i0++;
			}
		}
	}
	
	half len = lerp(1, rng.next_float(), saturate(xHairRandomness)) * strand_length;
	len *= xHairLength;
	len *= atlas_rect.size;
	len /= (half)xHairSegmentCount;
	const float2 frame = float2(atlas_rect.aspect * xHairAspect * xHairSegmentCount, 1) * len * 0.5;
	const float segment_radius = max(frame.x, frame.y);

	//draw_line(base, base + tangent, float4(1, 0, 0, 1));
	//draw_line(base, base + target, float4(0, 1, 0, 1));
	//draw_line(base, base + binormal, float4(0, 0, 1, 1));

	// Lay the strand down where the ground is trodden: along the push, just above the
	//	ground's own slope, each strand a little differently so that they fan out.
	half trodden = 0;
	half3 trodden_normal = target;	// a strand is lit as facing the way it grows: lying down, as the ground does
	[branch]
	if (xHairTroddenBuffer >= 0 && !distance_culled)
	{
		// A wide card goes down when any part of it is trodden, or it would hide the trail beside it:
		//	(the flattest part says how far, and all parts by their weight which way, so neither jumps)
		float2 push = 0;
		float most = 0;
		for (int side = -1; side <= 1; ++side)
		{
			const float2 part = HairTrodden(xHairTroddenBuffer, base.xz + tangent.xz * frame.x * 0.6 * side);
			const float down = length(part);
			push += part * down;
			most = max(most, down);
		}
		trodden = dot(push, push) > 1e-8 ? saturate(most) * xHairTrodden : 0;
		if (trodden > 0.01)
		{
			half2 fan;
			sincos((half)(rng.next_float() - 0.5) * 0.6, fan.x, fan.y);
			const half2 along = normalize(push);
			const half3 dir = half3(along.x * fan.y - along.y * fan.x, 0, along.x * fan.x + along.y * fan.y);
			half3 ground = normalize(mul(xHairTransform.GetMatrixAdjoint(), cross(
				mul(xHairBaseMeshUnormRemap.GetMatrix(), float4(pos1, 1)).xyz - mul(xHairBaseMeshUnormRemap.GetMatrix(), float4(pos0, 1)).xyz,
				mul(xHairBaseMeshUnormRemap.GetMatrix(), float4(pos2, 1)).xyz - mul(xHairBaseMeshUnormRemap.GetMatrix(), float4(pos0, 1)).xyz
			)));
			ground *= dot(ground, target) < 0 ? -1 : 1;
			trodden_normal = ground;
			const half3 flat_dir = normalize(dir - ground * dot(dir, ground));
			const half3 laid = normalize(flat_dir + ground * lerp(0.04, 0.3, (half)rng.next_float()));
			target = normalize(lerp(target, laid, trodden));
			// Turn its flat side up, so a trail seen from above is lying blades, not edges.
			half3 across = cross(ground, flat_dir);
			across *= dot(across, tangent) < 0 ? -1 : 1;
			tangent = normalize(lerp(tangent, across, trodden));
			binormal = normalize(cross(target, tangent));
			tangent = cross(binormal, target);
		}
		else
		{
			trodden = 0;
		}
	}

	half3 bend = 0;
	if (xHairFlags & HAIR_FLAG_CAMERA_BEND)
	{
		// Bend down to camera up vector to avoid seeing flat planes from above
		bend = GetCamera().up * (1 - saturate(dot(target, GetCamera().up))) * 0.8;
	}

	// Compute the actual billboard normal direction (matching geometry
	// orientation)
	half3 billboard_normal = normalize(target + bend);

	// Bottom vertices:
	half3x3 TBN = half3x3(tangent, billboard_normal, binormal);
	if (distance_culled)
	{
		// Strand is beyond the view distance, so it is never rendered: no
		// indices are appended for it and its render vertex buffers are never
		// read. Only the raytracing positions need to stay valid, and only when
		// an acceleration structure consumes them. Collapse the strand to its
		// own emitter position (not a shared point): the triangles stay
		// zero-area (so far grass still does not contribute to ray traced
		// lighting), but spreading them across the terrain keeps the raytracing
		// BVH well distributed. Crucially it also means a strand crossing the
		// cull boundary moves only within its own small neighbourhood instead of
		// teleporting to/from a far shared point, so per-frame refits barely
		// disturb the BVH and it does not degrade between rebuilds.
		const uint root_vertexcount = 2 * xHairBillboardCount;
		if (xHairFlags & HAIR_FLAG_RAYTRACED)
		{
			for (uint i = 0; i < root_vertexcount; ++i)
			{
				vertexBuffer_POS_RT[v0 + i] = float4(collapsed_base, 0);
			}
		}
		v0 += root_vertexcount;
	}
	else
	{
		rng.init(uint2(xHairRandomSeed, DTid.x), 1); // reinit random for consistent billboard variation!
		for (uint billboardID = 0; billboardID < xHairBillboardCount; ++billboardID)
		{
			half siz = billboardID == 0 ? 1 : lerp(0.2, 1, rng.next_float());
			half rot = billboardID == 0 ? 0 : (rng.next_float() * PI);
			half3x3 variationMatrix;
			if (billboardID == 0)
			{
				// No size/rotation variation: the variation matrix is the
				// identity, so mul(variation, TBN) reduces to TBN.
				variationMatrix = TBN;
			}
			else
			{
				half2 rot_sincos;
				sincos(rot, rot_sincos.x, rot_sincos.y);
				variationMatrix = mul(half3x3(
					rot_sincos.y * siz, 0, -rot_sincos.x,
					0, siz, 0,
					rot_sincos.x, 0, rot_sincos.y * siz
				), TBN);
			}

			for (uint vertexID = 0; vertexID < 2; ++vertexID)
			{
				half3 patchPos = HAIRPATCH[vertexID];
				float2 uv = patchPos.xy;
				uv = uv * float2(0.5, 0.5) + 0.5;
				uv.y = 1 - uv.y;
				patchPos.y += 1;

				// Sprite sheet UV transform:
				uv.xy = mad(uv.xy, atlas_rect.texMulAdd.xy, atlas_rect.texMulAdd.zw);

				// scale the billboard by the texture aspect:
				patchPos.xyz *= frame.xyx;

				// variation based on billboardID:
				patchPos = mul(patchPos, variationMatrix);

				float3 position = base + patchPos;
				if (xHairFlags & HAIR_FLAG_UNORM_POS)
				{
					position = inverse_lerp(geometry.aabb_min, geometry.aabb_max, position); // remap to UNORM
				}

				vertexBuffer_POS[v0] = float4(position, 0);
				vertexBuffer_NOR[v0] = half4(normalize(lerp(billboard_normal, trodden_normal, trodden)), 0);
				vertexBuffer_UVS[v0] = uv;
				if (xHairFlags & HAIR_FLAG_RAYTRACED)
				{
					vertexBuffer_POS_RT[v0] = float4(position, 0);
				}

				v0++;
			}
		}
	}
	
	// Fixed time step: a frame takes as many steps as the scene time crossed step boundaries since the
	//	previous frame (none while the scene time stands still, one per frame at 60 FPS), and the strands
	//	are drawn interpolated between the last two steps.
	const float step_time = GetFrame().time * HAIR_SIMULATION_FREQUENCY;
	const float step_time_prev = GetFrame().time_previous * HAIR_SIMULATION_FREQUENCY;
	const uint step_count = distance_culled ? 0 : (uint)clamp(floor(step_time) - floor(step_time_prev), 0, HAIR_SIMULATION_MAX_STEPS);
	const half step_alpha = (half)frac(step_time);
	const half dt = 1.0 / HAIR_SIMULATION_FREQUENCY;

	const half gravityPower = xHairGravityPower;
	const half stiffnessForce = xHairStiffness;
	const half dragForce = xHairDrag;
	const half3 boneAxis = target;
	const half boneLength = len;
	const float3 root = base;

	// Rest pose at regeneration. Strands beyond the view distance are held at rest pose so the wind
	//	sample, integration and collider loop below are skipped. The rest pose
	//	is still stored, so the tails stay valid and the strand resumes
	//	without a pop when it re-enters the view distance (it is fully
	//	dither-faded out before reaching the cull distance, so the transition
	//	between simulated and rest pose is never visible).
	if (regenerate_frame || distance_culled)
	{
		float3 tail = root;
		for (uint segmentID = 0; segmentID < xHairSegmentCount; ++segmentID)
		{
			const uint particleID = DTid.x * xHairSegmentCount + segmentID;
			tail += boneAxis * boneLength;
			simulationBuffer[particleID].prevTail = tail;
			simulationBuffer[particleID].currentTail = tail;
		}
	}

	for (uint stepID = 0; stepID < step_count; ++stepID)
	{
		// The wind at this step's time, between the frame's previous and current wind:
		const float step_end_time = (floor(step_time_prev) + stepID + 1) / HAIR_SIMULATION_FREQUENCY;
		const half wind_lerp = (half)saturate((step_end_time - GetFrame().time_previous) / max(GetFrame().time - GetFrame().time_previous, 1e-6));
		base = root;
		for (uint segmentID = 0; segmentID < xHairSegmentCount; ++segmentID)
		{
			// Identifies the hair strand segment particle:
			const uint particleID = DTid.x * xHairSegmentCount + segmentID;

			float3 tail_current = simulationBuffer[particleID].currentTail;
			float3 tail_prev = simulationBuffer[particleID].prevTail;
			// What lies on the ground lies still: no swing, no wind.
			const half upright = 1 - trodden;
			half3 inertia = (tail_current - tail_prev) * (1 - dragForce) * upright;
			half3 stiffness = boneAxis * stiffnessForce;
			half3 external = gravityPower * float3(0, -1, 0) * upright;
			const float wind_weight = ((float)segmentID + 1) / (float)xHairSegmentCount;
			half3 wind = lerp(sample_wind_prev(tail_current, wind_weight), sample_wind(tail_current, wind_weight), wind_lerp);
			external += wind * upright;

			float3 tail_next = tail_current + inertia + dt * (stiffness + external);
			half3 to_tail = normalize(tail_next - base);
			// Feet press a strand down faster than its stiffness would take it there:
			to_tail = normalize(lerp(to_tail, boneAxis, saturate(trodden * dt * 14)));
			tail_next = base + to_tail * boneLength;

			//draw_sphere(tail_next, len);

			// Apply every force and collider:
			for (uint i = forces().first_item(); i < forces().end_item(); ++i)
			{
				ShaderEntity entity = load_entity(i);

				[branch]
				if (entity.layerMask & xHairLayerMask)
				{
					const float range = entity.GetRange();
					const uint type = entity.GetType();

					if (type == ENTITY_TYPE_COLLIDER_CAPSULE)
					{
						float3 A = entity.position;
						float3 B = entity.GetColliderTip();
						half3 N = normalize(A - B);
						A -= N * range;
						B += N * range;
						//if (DTid.x == 0)
						//{
						//	draw_sphere(A, range);
						//	draw_sphere(B, range);
						//}
						float3 C = closest_point_on_segment(A, B, tail_next);
						float3 dir = C - tail_next;
						float dist = length(dir);
						dir /= dist;
						dist = dist - range - segment_radius;
						if (dist < 0)
						{
							tail_next += dir * dist;
							to_tail = normalize(tail_next - base);
							tail_next = base + to_tail * boneLength;
						}
					}
					else
					{
						float3 closest_point = closest_point_on_segment(base, tail_next, entity.position);
						float3 dir = entity.position - closest_point;
						float dist = length(dir);
						dir /= dist;

						switch (type)
						{
							case ENTITY_TYPE_FORCEFIELD_POINT:
								tail_next += dt * dir * entity.GetGravity() * (1 - saturate(dist / range));
								to_tail = normalize(tail_next - base);
								tail_next = base + to_tail * boneLength;
								break;
							case ENTITY_TYPE_FORCEFIELD_PLANE:
								tail_next += dt * entity.GetDirection() * entity.GetGravity() * (1 - saturate(dist / range));
								to_tail = normalize(tail_next - base);
								tail_next = base + to_tail * boneLength;
								break;
							case ENTITY_TYPE_COLLIDER_SPHERE:
								dist = dist - range - segment_radius;
								if (dist < 0)
								{
									tail_next += dir * dist;
									to_tail = normalize(tail_next - base);
									tail_next = base + to_tail * boneLength;
								}
								break;
							case ENTITY_TYPE_COLLIDER_PLANE:
								dir = normalize(entity.GetDirection());
								dist = plane_point_distance(entity.position, dir, closest_point);
								if (dist < 0)
								{
									dir *= -1;
									dist = abs(dist);
								}
								dist = dist - segment_radius;
								if (dist < 0)
								{
									float4x4 planeProjection = load_entitymatrix(entity.GetMatrixIndex());
									const float3 clipSpacePos = mul(planeProjection, float4(closest_point, 1)).xyz;
									const float3 uvw = clipspace_to_uvw(clipSpacePos.xyz);
									[branch]
									if (is_saturated(uvw))
									{
										tail_next -= dir * dist;
										to_tail = normalize(tail_next - base);
										tail_next = base + to_tail * boneLength;
									}
								}
								break;
							default:
								break;
						}
					}
				}
			}

			// Don't allow tail to go below the axis plane:
			float below_plane = plane_point_distance(base, boneAxis, tail_next);
			if (below_plane < 0)
			{
				tail_next -= boneAxis * below_plane;
			}

			// Store simulation:
			simulationBuffer[particleID].prevTail = tail_current;
			simulationBuffer[particleID].currentTail = tail_next;

			// Offset next segment root to current tip:
			base = tail_next;
		}
	}

	// Drawing, interpolated between the last two steps:
	base = root;
	for (uint segmentID = 0; segmentID < xHairSegmentCount; ++segmentID)
	{
		const uint particleID = DTid.x * xHairSegmentCount + segmentID;
		const float3 tail_next = lerp(simulationBuffer[particleID].prevTail, simulationBuffer[particleID].currentTail, step_alpha);
		const half3 to_tail = normalize(tail_next - base);

		//draw_point(tail_next, 0.1, float4(0,1,0,1));
		//draw_line(base, tail_next, float4(1,0,0,1));
		
		half3 normal = to_tail;
		
		half3 normal_bend = normalize(normal + bend);
		const half3 lit_normal = normalize(lerp(normal_bend, trodden_normal, trodden));
		binormal = cross(normal_bend, tangent);
		tangent = cross(binormal, normal_bend);
		TBN = half3x3(tangent, normal_bend, binormal);
		
		//draw_line(base, base + tangent, float4(1, 0, 0, 1));
		//draw_line(base, base + normal, float4(0, 1, 0, 1));
		//draw_line(base, base + binormal, float4(0, 0, 1, 1));
	
		// Write out render buffers:
		//	These must be persistent, not culled (raytracing, surfels...)
		if (distance_culled)
		{
			// See the root vertices above: collapse these cap vertices to this
			// segment's rest position (spread along the strand), not a shared
			// point, so the raytracing BVH stays well distributed and stable
			// across cull-boundary crossings.
			const uint cap_vertexcount = 2 * xHairBillboardCount;
			for (uint i = 0; i < cap_vertexcount; ++i)
			{
				vertexBuffer_POS[v0] = float4(collapsed_base, 0); // pos must be written always for wetmap
				vertexBuffer_NOR[v0] = half4(normal, 0); // nor must be written always for wetmap

				if (xHairFlags & HAIR_FLAG_RAYTRACED)
				{
					vertexBuffer_POS_RT[v0] = float4(collapsed_base, 0);
				}
				v0++;
			}
		}
		else
		{
			rng.init(uint2(xHairRandomSeed, DTid.x), 1); // reinit random for consistent billboard variation!
			for(uint billboardID = 0; billboardID < xHairBillboardCount; ++billboardID)
			{
				half siz = billboardID == 0 ? 1 : lerp(0.2, 1, rng.next_float());
				half rot = billboardID == 0 ? 0 : (rng.next_float() * PI);
				half3x3 variationMatrix;
				if (billboardID == 0)
				{
					// No size/rotation variation: the variation matrix is the
					// identity, so mul(variation, TBN) reduces to TBN.
					variationMatrix = TBN;
				}
				else
				{
					half2 rot_sincos;
					sincos(rot, rot_sincos.x, rot_sincos.y);
					variationMatrix = mul(half3x3(
						rot_sincos.y * siz, 0, -rot_sincos.x,
						0, siz, 0,
						rot_sincos.x, 0, rot_sincos.y * siz
					), TBN);
				}

				for (uint vertexID = 2; vertexID < 4; ++vertexID)
				{
					half3 patchPos = HAIRPATCH[vertexID];
					float2 uv = patchPos.xy;
					uv = uv * float2(0.5, 0.5) + 0.5;
					uv.y = lerp((float)segmentID / (float)xHairSegmentCount, ((float)segmentID + 1) / (float)xHairSegmentCount, uv.y);
					uv.y = 1 - uv.y;
					patchPos.y += 1;

					// Sprite sheet UV transform:
					uv.xy = mad(uv.xy, atlas_rect.texMulAdd.xy, atlas_rect.texMulAdd.zw);

					// scale the billboard by the texture aspect:
					patchPos.xyz *= frame.xyx;

					// variation based on billboardID:
					patchPos = mul(patchPos, variationMatrix);

					float3 position = base + patchPos;
					if (xHairFlags & HAIR_FLAG_UNORM_POS)
					{
						position = inverse_lerp(geometry.aabb_min, geometry.aabb_max, position); // remap to UNORM
					}

					vertexBuffer_POS[v0] = float4(position, 0);
					// Store the bent normal (matching the billboard's actual
					// orientation, TBN above), not the raw strand direction.
					// Otherwise a wind/gravity-bent card is shaded as if it
					// still pointed along the strand, which reads as a dark,
					// pulsating patch when viewed from above (normal facing
					// away from both the view and the light). Kept consistent
					// with the root vertices, which also store the bent normal.
					// DMO fork: a strand on trodden ground is lit as the ground is.
					vertexBuffer_NOR[v0] = half4(lit_normal, 0);
					vertexBuffer_UVS[v0] = uv;
					if (xHairFlags & HAIR_FLAG_RAYTRACED)
					{
						vertexBuffer_POS_RT[v0] = float4(position, 0);
					}

					v0++;
				}
			}
		}

		// Offset next segment root to current tip:
		base = tail_next;
		target = normal;
	}

	// Primitive buffer creation is done here instead of CPU to reduce CPU time spent in buffer creations:
	if (regenerate_frame)
	{
		uint i = index0;
		v0 = vertexID0;
		uint rootOffset = v0;
		uint capOffset = rootOffset + 2 * xHairBillboardCount;
		for (uint billboardID = 0; billboardID < xHairBillboardCount; ++billboardID)
		{
			for (uint segmentID = 0; segmentID < xHairSegmentCount; ++segmentID)
			{
				primitiveBuffer[i++] = rootOffset + 0;
				primitiveBuffer[i++] = rootOffset + 1;
				primitiveBuffer[i++] = capOffset + 0;
				primitiveBuffer[i++] = capOffset + 0;
				primitiveBuffer[i++] = rootOffset + 1;
				primitiveBuffer[i++] = capOffset + 1;
				rootOffset += 2;
				capOffset += 2;
				v0 += 2;
			}
			v0 += 2;
		}
	}
}
