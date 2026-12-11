/*
AMD FSR Ray Regeneration (the FidelityFX SDK's ML denoiser) for the D3D12 path tracer.

The SDK's loader, amd_fidelityfx_loader_dx12.dll, is opened at run time from next to
q2rtx.exe; it finds amd_fidelityfx_denoiser_dx12.dll beside it (or the driver's copy).
Nothing links against the SDK, so a build without the DLLs runs exactly as before: the
denoiser just reports itself unavailable. Headers: extern/fidelityfx (MIT).

The C side (frontend.c, passes.c) sees only this interface; ffx_rr.cpp is C++ because
the SDK's D3D12 resource helper is.
*/

#ifndef D3D12_FFX_RR_H
#define D3D12_FFX_RR_H

#include <stdbool.h>
#include <stdint.h>
#include <d3d12.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct d3d12_ffx_rr_inputs_s {
    // guides, all at least width x height, top-left aligned
    ID3D12Resource  *linear_depth;      // R: view-space z (camera looks along +z)
    ID3D12Resource  *motion;            // RG: prevUV - curUV, B: prev z - cur z
    ID3D12Resource  *normals;           // RG: octahedral normal in [0,1], B: linear roughness, A: material type
    ID3D12Resource  *diffuse_albedo;    // RGB: sqrt(diffuse albedo)
    ID3D12Resource  *specular_albedo;   // RGB: sqrt(specular albedo)
    // signals, denoised in place: RGB demodulated radiance, A hit distance. Under split
    // diffuse / specular are the INDIRECT signals and direct_* the direct ones (A unused)
    ID3D12Resource  *diffuse;
    ID3D12Resource  *specular;
    ID3D12Resource  *direct_diffuse;
    ID3D12Resource  *direct_specular;
    bool            split;              // pt_ffx_split: the four signals, not two (the context is remade on a change)

    float           jitter[2];          // camera jitter in pixels
    float           camera_delta[3];    // previous - current camera position, world space
    float           view[16];           // world -> view, column-major, column vectors (GL layout)
    float           projection[16];     // view -> clip, unjittered, same layout
    float           depth_min, depth_max;   // |linear depth| outside this passes through
    uint32_t        width, height;      // render size this frame
    uint32_t        max_width, max_height;  // the images' size: the context is made for this
    // FfxApiConfigureDenoiserKey 1..6 (normal strength, stability bias, max radiance, clip k,
    // kernel relaxation, disocclusion threshold): below 0 = the SDK's default
    float           tune[6];
    int             field;              // 0 the reflection layer, 1 the refraction layer: a context each
    uint32_t        frame_index;
    bool            reset;              // history invalid (map load, teleport, camera cut)
} d3d12_ffx_rr_inputs_t;

// LoadLibrary the loader and ask the device for a Ray Regeneration provider. False (and
// a reason in d3d12_ffx_rr_status) when either is missing. Safe to call again.
bool d3d12_ffx_rr_load(ID3D12Device *device);
bool d3d12_ffx_rr_available(void);
// "1.2.1" etc., or why it is unavailable
const char *d3d12_ffx_rr_status(void);

// Records the denoiser on cmd. The context is made (or remade, after waiting for the
// GPU through wait_idle) when max size changes. False: nothing was recorded.
bool d3d12_ffx_rr_dispatch(ID3D12GraphicsCommandList *cmd, const d3d12_ffx_rr_inputs_t *in,
                           void (*wait_idle)(void));

// The SDK's messages since the last call, one per line, or NULL. For Com_Printf.
const char *d3d12_ffx_rr_take_messages(void);

// The GPU must be idle.
void d3d12_ffx_rr_destroy_context(void);
void d3d12_ffx_rr_unload(void);

/* FSR UPSCALING through the same loader (amd_fidelityfx_upscaler_dx12.dll next to
   q2rtx.exe, or the driver's FSR 4): DLSS Super Resolution's place in the frame where
   NGX is not there (DLSS.c's FSRUpscalerActive). Its calls go through the FFX API the
   way a game's own FSR 3.1/4 does - what AMDLSS5 and OptiScaler hook. */
typedef struct d3d12_ffx_upscale_inputs_s {
    ID3D12Resource  *color;             // render size, HDR linear (TAA_OUTPUT)
    ID3D12Resource  *depth;             // render size, R32: near / view z (inverted, infinite far)
    ID3D12Resource  *motion;            // render size, RG: prevUV - curUV (PT_DLSS_MOTION)
    ID3D12Resource  *output;            // output size (DLSS_OUTPUT)
    float           jitter[2];          // pixels, DLSS's convention (DLSSDescribeEvaluation's)
    uint32_t        render_width, render_height;
    uint32_t        max_render_width, max_render_height;    // the context is made for these
    uint32_t        output_width, output_height;
    float           sharpness;          // 0 = no sharpening pass
    float           frame_time_ms;
    float           camera_near, fov_y; // view units; radians
    float           meters_per_unit;
    bool            reset;
} d3d12_ffx_upscale_inputs_t;

bool d3d12_ffx_upscale_available(void);
// "FSR 4.1.2 (default), 3.1.5" etc., or why it is unavailable
const char *d3d12_ffx_upscale_status(void);
bool d3d12_ffx_upscale_dispatch(ID3D12GraphicsCommandList *cmd, const d3d12_ffx_upscale_inputs_t *in,
                                void (*wait_idle)(void));
// The GPU must be idle.
void d3d12_ffx_upscale_destroy_context(void);

#ifdef __cplusplus
}
#endif

#endif
