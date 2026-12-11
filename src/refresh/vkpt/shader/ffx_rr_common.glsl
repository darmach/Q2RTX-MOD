/*
AMD FSR Ray Regeneration: what ffx_rr_prepare.comp and ffx_rr_resolve.comp must agree
on, so a pixel the denoiser passes through comes back exactly as it went in.

ffx_specular_albedo: the factor the specular is demodulated by (prepare divides, resolve
multiplies) and the denoiser's specular albedo guide. The SDK guide (denoising.md 5.5)
asks for the specular BRDF's directional albedo - F0 * scale + bias of the split-sum
lookup at the pixel's roughness and N.V - which direct_lighting.rgen already writes as
the DLSS-RR guide PT_SPECULAR_ALBEDO (EnvBRDFApprox2). pt_ffx_spec_brdf 0 gives
max(0.01, F0) instead, as until 2026-12-11: at grazing angles and on rough surfaces that
is far below the real albedo, so the denoiser saw the specular as many times too bright.
*/

/*
ffx_input_scale: what the signals are multiplied by on the way in and divided by on the
way out. The denoiser is not scale-invariant (2026-12-11, save1: the same frame scaled by
0.0001 / 0.01 / 1 / 1000 came back four different brightnesses) - it wants radiance in
some working range, and the path tracer's is wherever the scene's lights put it. So, as
the FSR upscaler's pre-exposure: pt_ffx_preexpose > 0 scales by it over the auto-exposure's
adapted luminance, which keeps a mid-grey surface at the same input level in a dark room
and a bright one; times pt_ffx_scale, a fixed factor for experiments.
*/
float ffx_input_scale()
{
	float s = max(global_ubo.pt_ffx_scale, 1e-6);
	if (global_ubo.pt_ffx_preexpose > 0.0)
		s *= global_ubo.pt_ffx_preexpose / max(global_ubo.prev_adapted_luminance, 1e-9);
	return s;
}

// pt_ffx_spec_boost: the specular signals' own gain on top of ffx_input_scale
float ffx_spec_gain()
{
	return max(global_ubo.pt_ffx_spec_boost, 1e-6);
}

vec3 ffx_specular_albedo(ivec2 ipos, vec3 base_reflectivity)
{
	vec3 f0 = max(vec3(0.01), base_reflectivity);
	if (global_ubo.pt_ffx_spec_brdf == 0)
		return f0;
	vec3 a = texelFetch(TEX_PT_SPECULAR_ALBEDO, ipos, 0).rgb;
	// not finite, or never written (the sky keeps primary_rays.rgen's 0.5): F0
	if (any(isnan(a)) || any(isinf(a)) || !(max(a.r, max(a.g, a.b)) > 0.0))
		return f0;
	return clamp(a, vec3(0.01), vec3(1.0));
}
