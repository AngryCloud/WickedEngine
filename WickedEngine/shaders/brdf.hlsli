#ifndef WI_BRDF_HF
#define WI_BRDF_HF
#include "globals.hlsli"
#include "surfaceHF.hlsli"

// BRDF functions source: https://github.com/google/filament/blob/main/shaders/src/brdf.fs

half D_GGX(half roughness, highp float NoH, const float3 h)
{
	// Walter et al. 2007, "Microfacet Models for Refraction through Rough Surfaces"
	half oneMinusNoHSquared = 1.0 - NoH * NoH;

	half a = NoH * roughness;
	half k = roughness / (oneMinusNoHSquared + a * a);
	half d = k * k * (1.0 / PI);
	return saturateMediump(d);
}

half D_GGX_Anisotropic(float at, float ab, float ToH, float BoH, float NoH)
{
	// Burley 2012, "Physically-Based Shading at Disney"

	// The values at and ab are perceptualRoughness^2, a2 is therefore perceptualRoughness^4
	// The dot product below computes perceptualRoughness^8. We cannot fit in fp16 without clamping
	// the roughness to too high values so we perform the dot product and the division in fp32
	float a2 = at * ab;
	highp float3 d = float3(ab * ToH, at * BoH, a2 * NoH);
	highp float d2 = dot(d, d);
	half b2 = a2 / d2;
	return saturateMediump(a2 * b2 * b2 * (1.0 / PI));
}

half D_Charlie(half roughness, half NoH)
{
	// Estevez and Kulla 2017, "Production Friendly Microfacet Sheen BRDF"
	half invAlpha = 1.0 / roughness;
	half cos2h = NoH * NoH;
	half sin2h = max(1.0 - cos2h, 0.0078125); // 2^(-14/2), so sin2h^2 > 0 in fp16
	return saturateMediump((2.0 + invAlpha) * pow(sin2h, invAlpha * 0.5) / (2.0 * PI));
}

half V_SmithGGXCorrelated(half roughness, half NoV, half NoL)
{
	// Heitz 2014, "Understanding the Masking-Shadowing Function in Microfacet-Based BRDFs"
	half a2 = roughness * roughness;
	// TODO: lambdaV can be pre-computed for all the lights, it should be moved out of this function
	half lambdaV = NoL * sqrt((NoV - a2 * NoV) * NoV + a2);
	half lambdaL = NoV * sqrt((NoL - a2 * NoL) * NoL + a2);
	half v = 0.5 / (lambdaV + lambdaL);
	// a2=0 => v = 1 / 4*NoL*NoV   => min=1/4, max=+inf
	// a2=1 => v = 1 / 2*(NoL+NoV) => min=1/4, max=+inf
	// clamp to the maximum value representable in mediump
	return saturateMediump(v);
}

half V_SmithGGXCorrelated_Anisotropic(half at, half ab, half ToV, half BoV,
	half ToL, half BoL, half NoV, half NoL)
{
	// Heitz 2014, "Understanding the Masking-Shadowing Function in Microfacet-Based BRDFs"
	// TODO: lambdaV can be pre-computed for all the lights, it should be moved out of this function
	half lambdaV = NoL * length(half3(at * ToV, ab * BoV, NoV));
	half lambdaL = NoV * length(half3(at * ToL, ab * BoL, NoL));
	half v = 0.5 / (lambdaV + lambdaL);
	return saturateMediump(v);
}

half V_Kelemen(half LoH)
{
	// Kelemen 2001, "A Microfacet Based Coupled Specular-Matte BRDF Model with Importance Sampling"
	return saturateMediump(0.25 / (LoH * LoH));
}

half V_Neubelt(half NoV, half NoL)
{
	// Neubelt and Pettineo 2013, "Crafting a Next-gen Material Pipeline for The Order: 1886"
	return saturateMediump(1.0 / (4.0 * (NoL + NoV - NoL * NoV)));
}

half iorToF0(half transmittedIor, half incidentIor)
{
	return sqr((transmittedIor - incidentIor) / (transmittedIor + incidentIor));
}

half f0ToIor(half f0)
{
	half r = sqrt(f0);
	return (1.0 + r) / (1.0 - r);
}

struct SurfaceToLight
{
	highp float3 L;		// surface to light vector (normalized)
	highp float3 H;		// half-vector between view vector and light vector
	half NdotL;		// cos angle between normal and light direction
	half3 NdotL_sss;// NdotL with subsurface parameters applied
	highp float NdotH;		// cos angle between normal and half vector
	half LdotH;		// cos angle between light direction and half vector
	half VdotH;		// cos angle between view direction and half vector
	half3 F;		// fresnel term computed from VdotH

#ifdef ANISOTROPIC
	float TdotL;
	float BdotL;
	float TdotH;
	float BdotH;
#endif // ANISOTROPIC

	inline void create(in Surface surface, in highp float3 Lnormalized)
	{
		L = Lnormalized;
		H = normalize(L + surface.V);

		NdotL = dot(L, surface.N);

#ifdef BRDF_NDOTL_BIAS
		NdotL += BRDF_NDOTL_BIAS;
#endif // BRDF_NDOTL_BIAS

		NdotH = saturate(dot(surface.N, H));
		LdotH = saturate(dot(L, H));
		VdotH = saturate(dot(surface.V, H));

		F = F_Schlick(surface.f0, VdotH);

#ifdef ANISOTROPIC
		TdotL = dot(surface.aniso.T.xyz, L);
		BdotL = dot(surface.aniso.B, L);
		TdotH = dot(surface.aniso.T.xyz, H);
		BdotH = dot(surface.aniso.B, H);
#endif // ANISOTROPIC

		const half NdotL_raw = NdotL;
		const half wrap = saturate(surface.sss.a);
		const half3 sss_color = surface.sss.rgb;

		// View-dependent backlit translucency (Barre-Brisebois / Frostbite):
		const half3 H_back = normalize(L + surface.N * 0.35);
		const half VdotH_back = saturate(dot(surface.V, -H_back));

#ifdef CARTOON
		NdotH = smoothstep(0.98, 0.99, NdotH);
		const half edge_low = 0.005 - wrap * 0.35;
		const half edge_high = lerp(0.05, 0.35, wrap);
		NdotL = smoothstep(edge_low, edge_high, NdotL_raw);
		const half NdotL_wrap = smoothstep(0.005 - surface.sss.a, edge_high, NdotL_raw);
		const half scatter_band = saturate(NdotL_wrap - NdotL);
		const half backlit = smoothstep(0.05, 0.5, pow4(VdotH_back)) * wrap * 0.5;
		NdotL_sss = saturate(NdotL + sss_color * (scatter_band + backlit));
#else
		NdotL = saturate(NdotL_raw);

		const half3 w = sss_color * surface.sss.a;
		const half3 u = saturate((NdotL_raw + w) / (1 + w));
		const half3 wrap_diffuse = lerp(u, u * u, saturate(w));
		const half backlit = pow4(VdotH_back) * wrap;
		NdotL_sss = wrap_diffuse + sss_color * backlit;

		[branch]
		if (surface.dmo_paint.x > 0)
		{
			// DMO fork: painted skin in the Renaissance / 1980s fantasy-painting manner (Frazetta, Elmore), not a cel
			// or anime ramp. Two or three massed value steps, blended rather than banded: a wrapped terminator with
			// a short soft transition, a compressed gradation inside the light family (planes turning away darken
			// only a little), and a deep crimson / burnt-sienna glow where the form turns into shadow. The cool
			// shadow family is composed in DmoPaintedApplyLighting.
			const half paint_wrap = 0.04;
			const half paint_edge = 0.12;
			const half n = (NdotL_raw + paint_wrap) / (1 + paint_wrap);
			const half lit = smoothstep(-paint_edge, paint_edge, n);
			const half turn = lerp((half)0.62, (half)1, saturate(n * 1.3));
			const half band = saturate(lit * (1 - lit) * 4);
			NdotL = saturate(lit * turn);
			NdotL_sss = saturate(NdotL + band * surface.dmo_paint.z * half3(1.0, 0.26, 0.14));
		}
#endif // CARTOON
	}
};


// These are the functions that will be used by shaders:

half3 BRDF_GetSpecular(in Surface surface, in SurfaceToLight surface_to_light)
{
#ifndef CARTOON
	[branch]
	if (surface.dmo_paint.x > 0)
	{
		// DMO fork: painted skin highlight, a small warm-white / pale-yellow touch reserved for the peaks of the
		// forms facing the light (brow, nose bridge, shoulder tops), no microfacet tail. The caller multiplies by
		// the light colour.
		const half dab = smoothstep((half)0.972, (half)0.997, (half)surface_to_light.NdotH);
		half3 highlight = dab * half3(1.0, 0.96, 0.82);
		[branch]
		if (surface.dmo_metal > 0)
		{
			// Painted metal, as on Elmore's armour: a broad sheen in the metal's own colour that follows the form, and
			// a hot core inside it.
			const half sheen = smoothstep((half)0.60, (half)0.98, (half)surface_to_light.NdotH);
			const half core = smoothstep((half)0.93, (half)0.99, (half)surface_to_light.NdotH);
			highlight += surface.dmo_metal * (surface.baseColor.rgb * sheen * sheen * (half)7.0 +
				lerp(surface.baseColor.rgb, half3(1.0, 0.96, 0.82), (half)0.45) * core * (half)9.0);
		}
		return highlight * surface.dmo_paint.y * surface_to_light.NdotL;
	}
#endif // CARTOON
#ifdef ANISOTROPIC
	half D = D_GGX_Anisotropic(surface.aniso.at, surface.aniso.ab, surface_to_light.TdotH, surface_to_light.BdotH, surface_to_light.NdotH);
	half Vis = V_SmithGGXCorrelated_Anisotropic(surface.aniso.at, surface.aniso.ab, surface.aniso.TdotV, surface.aniso.BdotV,
		surface_to_light.TdotL, surface_to_light.BdotL, surface.NdotV, surface_to_light.NdotL);
#else
	half roughnessBRDF = sqr(clamp(surface.roughness, min_roughness, 1));
	half D = D_GGX(roughnessBRDF, surface_to_light.NdotH, surface_to_light.H);
	half Vis = V_SmithGGXCorrelated(roughnessBRDF, surface.NdotV, surface_to_light.NdotL);
#endif // ANISOTROPIC

	half3 specular = D * Vis * surface_to_light.F * (1 + surface.f0 * surface.multiscatter);

#ifdef SHEEN
	specular *= surface.sheen.albedoScaling;
	half sheen_roughnessBRDF = sqr(clamp(surface.sheen.roughness, min_roughness, 1));
	D = D_Charlie(sheen_roughnessBRDF, surface_to_light.NdotH);
	Vis = V_Neubelt(surface.NdotV, surface_to_light.NdotL);
	specular += D * Vis * surface.sheen.color;
#endif // SHEEN

#ifdef CLEARCOAT
	specular *= 1 - surface.clearcoat.F;
	half NdotH = saturate(dot(surface.clearcoat.N, surface_to_light.H));
	half clearcoat_roughnessBRDF = sqr(clamp(surface.clearcoat.roughness, min_roughness, 1));
	D = D_GGX(clearcoat_roughnessBRDF, NdotH, surface_to_light.H);
	Vis = V_Kelemen(surface_to_light.LdotH);
	specular += D * Vis * surface.clearcoat.F;
#endif // CLEARCOAT

	return specular * surface_to_light.NdotL;
}
half3 BRDF_GetDiffuse(in Surface surface, in SurfaceToLight surface_to_light)
{
	half3 diffuse = max(0, surface_to_light.NdotL_sss - surface_to_light.F * surface_to_light.NdotL);
	// DMO fork: the painted ramp is already the whole diffuse light, crimson turn included, so the highlight is
	// taken from all of it.
	[flatten]
	if (surface.dmo_paint.x > 0)
	{
		diffuse = (1 - lerp(surface_to_light.F, 0, saturate(surface.sss.a))) * surface_to_light.NdotL_sss;
	}

#ifdef SHEEN
	diffuse *= surface.sheen.albedoScaling;
#endif // SHEEN

#ifdef CLEARCOAT
	diffuse *= 1 - surface.clearcoat.F;
#endif // CLEARCOAT

	return diffuse;
}

#endif // WI_BRDF_HF
