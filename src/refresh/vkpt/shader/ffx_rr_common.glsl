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
