#pragma once
#include "CommonInclude.h"
#include "wiGraphicsDevice.h"
#include "wiFFTGenerator.h"
#include "wiScene_Decl.h"
#include "wiMath.h"
#include "wiPrimitive.h"

namespace wi
{
	class Ocean
	{
	public:
		struct OceanParameters
		{
			// Must be power of 2.
			int dmap_dim = 512;
			// Typical value is 1000 ~ 2000
			float patch_length = 50.0f;

			// Adjust the time interval for simulation.
			float time_scale = 0.3f;
			// Amplitude for transverse wave. Around 1.0
			float wave_amplitude = 1000.0f;
			// Wind direction. Normalization not required.
			XMFLOAT2 wind_dir = XMFLOAT2(0.8f, 0.6f);
			// Around 100 ~ 1000
			float wind_speed = 600.0f;
			// This value damps out the waves against the wind direction.
			// Smaller value means higher wind dependency.
			float wind_dependency = 0.07f;
			// The amplitude for longitudinal wave. Must be positive.
			float choppy_scale = 1.3f;


			XMFLOAT4 waterColor = XMFLOAT4(0.0f, 2.0f / 255.0f, 6.0f / 255.0f, 0.6f);
			XMFLOAT4 extinctionColor = XMFLOAT4(0, 0.9f, 1, 1);
			float waterHeight = 0.0f;
			uint32_t surfaceDetail = 4;
			float surfaceDisplacementTolerance = 2;

			// DMO additions. None is serialized or bound to Lua: a game sets them
			// as it draws. With none set the ocean is drawn as it always was.

			// How strongly the far sea ripples, where the waves have faded into it:
			// the spread of its ripples' slope (0.08 is a light wind's sea). Below
			// zero it goes with wave_amplitude as it did, whatever the waves' size.
			float far_ripple = -1.0f;

			// A foam picture that repeats (its red is read), and the metres one
			// repeat spans. Without one the foam is drawn from noise.
			wi::graphics::Texture foam;
			float foam_tile = 4.0f;

			// The shore: where the sea's bed rises to the land.
			struct Shore
			{
				// The ground under and around the sea. R: its height above the still
				// water in metres (below zero under it). G: metres to the waterline
				// (above zero at sea, below on land). BA: the way to the nearest
				// shore, a unit x and z. Read with linear filtering and clamped, so
				// its rim's values hold beyond it.
				wi::graphics::Texture map;
				// World x and z at the map's uv (0, 0), and the metres it spans.
				XMFLOAT2 origin = XMFLOAT2(0, 0);
				XMFLOAT2 size = XMFLOAT2(0, 0);
				// The depth of water, in metres, from which the waves stand whole.
				// Shallower they sink, to a flat sea at the waterline. 0 = whole.
				float wave_depth = 0.0f;

				// Waves that break on the shore. `surf` is one wave: u across it,
				// towards the shore, v through its life, from where it rises (0)
				// to where it has run up the beach (1); the waterline lies at 0.8.
				// B is its height as a share of surf_height, R its throw towards
				// the shore as a share of surf_push, G its foam (0 to 1). Its rim
				// is zero all round. It wants mips: far off it is read small.
				wi::graphics::Texture surf;
				float surf_height = 0.0f;   // metres where B is 1; 0 = none
				float surf_push = 0.0f;     // metres of forward throw where R is 1
				float surf_length = 8.0f;   // metres of one wave from back to front
				float surf_spacing = 16.0f; // metres from one wave to the next
				float surf_period = 6.0f;   // seconds from one wave to the next
				float surf_reach = 24.0f;   // metres from the shore where a wave rises
			} shore;
		};
		void Create(const OceanParameters& params);

		void UpdateDisplacementMap(wi::graphics::CommandList cmd) const;
		void RenderForOcclusionTest(const wi::scene::CameraComponent& camera, wi::graphics::CommandList cmd) const;
		void RenderForCubemap(wi::graphics::CommandList cmd) const;
		void RenderForShadowmap(wi::graphics::CommandList cmd, uint16_t camera_mask = 1) const;
		void Render(const wi::scene::CameraComponent& camera, wi::graphics::CommandList cmd) const;

		void CopyDisplacementMapReadback(wi::graphics::CommandList cmd) const;

		const wi::graphics::Texture* getDisplacementMap() const;
		const wi::graphics::Texture* getGradientMap() const;

		const wi::primitive::AABB GetAABB(const XMFLOAT3& camera_pos) const;

		static void Initialize();

		bool IsValid() const { return displacementMap.IsValid(); }

		// occlusion result history bitfield (32 bit->32 frame history)
		mutable uint32_t occlusionHistory = ~0u;
		mutable int occlusionQueries[wi::graphics::GraphicsDevice::GetBufferCount()];
		inline bool IsOccluded() const
		{
			// Perform a conservative occlusion test:
			// If it is visible in any frames in the history, it is determined visible in this frame
			// But if all queries failed in the history, it is occluded.
			// If it pops up for a frame after occluded, it is visible again for some frames
			return occlusionHistory == 0;
		}

		// Return the position at world space modified by the ocean displacement map
		XMFLOAT3 GetDisplacedPosition(const XMFLOAT3& worldPosition) const;

		OceanParameters params;

	protected:
		wi::graphics::Texture displacementMap;		// (RGBA32F)
		wi::graphics::Texture gradientMap;			// (RGBA16F)

		wi::graphics::Texture displacementMap_readback[wi::graphics::GraphicsDevice::GetBufferCount()];		// (RGBA32F)
		mutable bool displacement_readback_valid[arraysize(displacementMap_readback)] = {};
		mutable uint32_t displacement_readback_index = 0;
		// Number of frames the displacement map readback is still kept alive for.
		// Each GetDisplacedPosition() query refreshes this; CopyDisplacementMapReadback()
		// decrements it and skips the (expensive) GPU->CPU copy once it reaches zero, so
		// the full-texture readback is only paid for while something queries ocean height.
		mutable uint32_t displacement_readback_request = 0;

		void initHeightMap(XMFLOAT2* out_h0, float* out_omega);


		// Initial height field H(0) generated by Phillips spectrum & Gauss distribution.
		wi::graphics::GPUBuffer buffer_Float2_H0;

		// Angular frequency
		wi::graphics::GPUBuffer buffer_Float_Omega;

		// Height field H(t), choppy field Dx(t) and Dy(t) in frequency domain, updated each frame.
		wi::graphics::GPUBuffer buffer_Float2_Ht;

		// Height & choppy buffer in the space domain, corresponding to H(t), Dx(t) and Dy(t)
		wi::graphics::GPUBuffer buffer_Float_Dxyz;


		mutable wi::graphics::GPUBuffer indexBuffer;
		mutable wi::graphics::GPUBuffer indexBuffer_occlusionTest;
		mutable wi::graphics::GPUBuffer indexBuffer_cubemap;
		mutable wi::graphics::GPUBuffer indexBuffer_shadowmap;
	};
}
