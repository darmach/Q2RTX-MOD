/*
AMD FSR Ray Regeneration through the FidelityFX API - see ffx_rr.h.
*/

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// ffx_api_loader.h compiles its GetProcAddress calls only for _WINDOWS (which MSBuild
// defines and CMake's Ninja builds do not)
#ifndef _WINDOWS
#define _WINDOWS
#endif
#include <d3d12.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "ffx_api.h"
#include "ffx_api_loader.h"
#include "dx12/ffx_api_dx12.h"
#include "ffx_denoiser.h"
#include "ffx_upscale.h"

#include "ffx_rr.h"

namespace {

HMODULE         loader;
ffxFunctions    fn;
ID3D12Device    *device;
bool            available;
char            status[160] = "not loaded";

// one context per path-tracer field, each with its own history: 0 the reflection layer
// (the whole frame), 1 the refraction layer behind glass and water
// FSR upscaling (ffx_upscale.h): one context, remade when its sizes or flags change
bool            upscale_available;
char            upscale_status[200] = "not loaded";
ffxContext      upscale_context;
uint32_t        upscale_made[5];    // max render w/h, output w/h, flags
bool            upscale_failed;
uint64_t        upscale_version;    // 0 = the SDK's default (pt_fsr_version)

struct field_context {
    ffxContext  context;
    uint32_t    width, height;
    bool        split;              // made with the direct signals too (pt_ffx_split)
    bool        failed;             // creation failed at this size: do not retry every frame
    float       defaults[6];        // the SDK's values for FfxApiConfigureDenoiserKey 1..6
    float       applied[6];         // what this context was last configured with
} fields[2];

// the SDK's messages, handed to the game's console by d3d12_ffx_rr_take_messages
char            messages[2048];
size_t          messages_len;
char            messages_out[2048];
CRITICAL_SECTION messages_lock;
bool            messages_lock_made;

void note(const char *line)
{
    if (!messages_lock_made)
        return;
    EnterCriticalSection(&messages_lock);
    const size_t n = strlen(line);
    if (messages_len + n < sizeof(messages)) {
        memcpy(messages + messages_len, line, n + 1);
        messages_len += n;
    }
    LeaveCriticalSection(&messages_lock);
}

void on_message(uint32_t type, const wchar_t *message)
{
    if (!messages_lock_made)
        return;
    char line[512];
    snprintf(line, sizeof(line), "FFX %s: %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
    EnterCriticalSection(&messages_lock);
    const size_t n = strlen(line);
    if (messages_len + n < sizeof(messages)) {
        memcpy(messages + messages_len, line, n + 1);
        messages_len += n;
    }
    LeaveCriticalSection(&messages_lock);
}

FfxApiResource resource(ID3D12Resource *r)
{
    // Every input was last written by a compute pass in this command list: the world's
    // images are simultaneous-access, so that write promoted them to UNORDERED_ACCESS,
    // which is the state the SDK transitions from and back to.
    return ffxApiGetResourceDX12(r, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
}

void copy_matrix(FfxApiMatrix4x4 *out, const float m[16])
{
    // GL layout (column-major storage, column vectors) is the SDK's row-major storage
    // with row vectors element for element: "direct copy (memcpy) - no transpose needed"
    memcpy(out, m, sizeof(*out));
}

// The path tracer keeps diffuse and specular apart, and direct from indirect: direct
// diffuse is PT_COLOR_HF, indirect diffuse LF, and under pt_ffx_split indirect_lighting.rgen
// keeps the bounce's specular apart from direct_lighting.rgen's. The SDK filters each kind
// as it should be (denoising.md 1.2): indirect light widely, guided by its hit distance;
// direct light - the highlights, and the N.L shading that shows a bump map - tightly.
// Without split (as until 2026-12-11) everything went in as the two indirect signals, and
// the wide filtering smeared the highlights and the bumps flat.
uint32_t signal_flags(bool split)
{
    uint32_t s = FFX_DENOISER_SIGNAL_INDIRECT_DIFFUSE | FFX_DENOISER_SIGNAL_INDIRECT_SPECULAR;
    if (split)
        s |= FFX_DENOISER_SIGNAL_DIRECT_DIFFUSE | FFX_DENOISER_SIGNAL_DIRECT_SPECULAR;
    return s;
}

bool make_context(field_context &f, int field, uint32_t width, uint32_t height, bool split)
{
    ffxContext &context = f.context;
    ffxCreateBackendDX12Desc backend = {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;

    ffxCreateContextDescDenoiser desc = {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_DENOISER;
    desc.header.pNext = &backend.header;
    desc.version = FFX_DENOISER_VERSION;
    desc.maxRenderSize.width = width;
    desc.maxRenderSize.height = height;
    desc.signalFlags = signal_flags(split);
    desc.checkerboardSignalFlags = FFX_DENOISER_SIGNAL_NONE;
    desc.flags = 0;

    const ffxReturnCode_t r = fn.CreateContext(&context, &desc.header, NULL);
    if (r != FFX_API_RETURN_OK) {
        context = NULL;
        snprintf(status, sizeof(status), "context creation failed (%u) at %ux%u, field %d", (unsigned)r, width, height, field);
        return false;
    }
    f.width = width;
    f.height = height;
    f.split = split;

    // the tunables' defaults, into the console once per context (FfxApiConfigureDenoiserKey)
    static const struct { uint64_t key; const char *name; } keys[] = {
        { FFX_API_CONFIGURE_DENOISER_KEY_CROSS_BILATERAL_NORMAL_STRENGTH, "normal strength" },
        { FFX_API_CONFIGURE_DENOISER_KEY_STABILITY_BIAS, "stability bias" },
        { FFX_API_CONFIGURE_DENOISER_KEY_MAX_RADIANCE, "max radiance" },
        { FFX_API_CONFIGURE_DENOISER_KEY_RADIANCE_CLIP_STD_K, "radiance clip k" },
        { FFX_API_CONFIGURE_DENOISER_KEY_GAUSSIAN_KERNEL_RELAXATION, "kernel relaxation" },
        { FFX_API_CONFIGURE_DENOISER_KEY_DISOCCLUSION_THRESHOLD, "disocclusion threshold" },
    };
    char line[512];
    int len = snprintf(line, sizeof(line), "FSR Ray Regeneration: field %d context %ux%u, %s; defaults:", field, width, height,
                       split ? "direct + indirect signals" : "indirect signals only (pt_ffx_split 0)");
    for (const auto &k : keys) {
        float value = 0.f;
        ffxQueryDescDenoiserGetDefaultKeyValue q = {};
        q.header.type = FFX_API_QUERY_DESC_TYPE_DENOISER_GET_DEFAULT_KEYVALUE;
        q.key = k.key;
        q.count = 1;
        q.data = &value;
        const bool got = fn.Query(&context, &q.header) == FFX_API_RETURN_OK;
        f.defaults[k.key - 1] = got ? value : -1.f;
        f.applied[k.key - 1] = got ? value : -1.f;
        if (len > 0 && len < (int)sizeof(line))
            len += got
                ? snprintf(line + len, sizeof(line) - len, " %s %g,", k.name, value)
                : snprintf(line + len, sizeof(line) - len, " %s ?,", k.name);
    }
    // and what the context holds on the card
    FfxApiEffectMemoryUsage usage = {};
    ffxQueryDescDenoiserGetGPUMemoryUsage mq = {};
    mq.header.type = FFX_API_QUERY_DESC_TYPE_DENOISER_GPU_MEMORY_USAGE;
    mq.device = device;
    mq.maxRenderSize.width = width;
    mq.maxRenderSize.height = height;
    mq.signalFlags = signal_flags(split);
    mq.gpuMemoryUsage = &usage;
    if (len > 0 && len < (int)sizeof(line) && fn.Query(&context, &mq.header) == FFX_API_RETURN_OK)
        len += snprintf(line + len, sizeof(line) - len, " video memory %.0f MB", usage.totalUsageInBytes / 1048576.0);
    if (len > 0 && len < (int)sizeof(line) - 1)
        snprintf(line + len, sizeof(line) - len, "\n");
    note(line);
    return true;
}

} // namespace

extern "C" bool d3d12_ffx_rr_load(ID3D12Device *dev)
{
    if (loader) {
        device = dev;
        return available;
    }
    if (!messages_lock_made) {
        InitializeCriticalSection(&messages_lock);
        messages_lock_made = true;
    }

    device = dev;
    available = false;

    // next to the executable only - never the search path
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH);
    wchar_t *slash = n ? wcsrchr(path, L'\\') : NULL;
    if (!slash || (size_t)(slash - path) + 40 >= MAX_PATH) {
        snprintf(status, sizeof(status), "no executable path");
        return false;
    }
    wcscpy(slash + 1, L"amd_fidelityfx_loader_dx12.dll");
    loader = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!loader) {
        snprintf(status, sizeof(status), "amd_fidelityfx_loader_dx12.dll not found next to q2rtx.exe");
        return false;
    }
    ffxLoadFunctions(&fn, loader);
    if (!fn.CreateContext || !fn.DestroyContext || !fn.Configure || !fn.Query || !fn.Dispatch) {
        snprintf(status, sizeof(status), "amd_fidelityfx_loader_dx12.dll lacks the FFX API");
        FreeLibrary(loader);
        loader = NULL;
        return false;
    }

    ffxConfigureDescGlobalDebug debug = {};
    debug.header.type = FFX_API_CONFIGURE_DESC_TYPE_GLOBALDEBUG;
    debug.effectId = FFX_API_EFFECT_ID_DENOISER;
    debug.fpMessage = on_message;
    debug.debugLevel = FFX_API_CONFIGURE_GLOBALDEBUG_LEVEL_WARNINGS;
    fn.Configure(NULL, &debug.header);

    uint64_t count = 0;
    ffxQueryDescGetVersions q = {};
    q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_DENOISER;
    q.device = device;
    q.outputCount = &count;
    if (fn.Query(NULL, &q.header) != FFX_API_RETURN_OK || count == 0) {
        snprintf(status, sizeof(status), "no Ray Regeneration provider for this GPU/driver "
                 "(amd_fidelityfx_denoiser_dx12.dll missing, or not an RDNA 4 GPU)");
    } else {
        uint64_t ids[8] = {};
        const char *names[8] = {};
        if (count > 8)
            count = 8;
        q.versionIds = ids;
        q.versionNames = names;
        fn.Query(NULL, &q.header);
        snprintf(status, sizeof(status), "FSR Ray Regeneration %s", names[0] ? names[0] : "(unnamed)");
        available = true;
    }

    // the upscaler, through the same loader (amd_fidelityfx_upscaler_dx12.dll, or the
    // driver's FSR 4 override): every version it offers, the first being the default
    debug.effectId = FFX_API_EFFECT_ID_UPSCALE;
    fn.Configure(NULL, &debug.header);
    uint64_t ucount = 0;
    ffxQueryDescGetVersions uq = {};
    uq.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
    uq.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    uq.device = device;
    uq.outputCount = &ucount;
    if (fn.Query(NULL, &uq.header) != FFX_API_RETURN_OK || ucount == 0) {
        snprintf(upscale_status, sizeof(upscale_status), "no provider (amd_fidelityfx_upscaler_dx12.dll missing)");
    } else {
        uint64_t ids[8] = {};
        const char *names[8] = {};
        if (ucount > 8)
            ucount = 8;
        uq.versionIds = ids;
        uq.versionNames = names;
        fn.Query(NULL, &uq.header);
        int len = snprintf(upscale_status, sizeof(upscale_status), "FSR");
        for (uint64_t i = 0; i < ucount && len > 0 && len < (int)sizeof(upscale_status); i++)
            len += snprintf(upscale_status + len, sizeof(upscale_status) - len, "%s %s%s", i ? "," : "",
                            names[i] ? names[i] : "?", i ? "" : " (default)");
        upscale_available = true;
    }
    return available || upscale_available;
}

extern "C" bool d3d12_ffx_rr_available(void)
{
    return available;
}

extern "C" const char *d3d12_ffx_rr_status(void)
{
    return status;
}

extern "C" bool d3d12_ffx_rr_dispatch(ID3D12GraphicsCommandList *cmd, const d3d12_ffx_rr_inputs_t *in,
                                      void (*wait_idle)(void))
{
    if (!available || !in->width || !in->height)
        return false;

    if (in->field < 0 || in->field > 1)
        return false;
    const bool split = in->split && in->direct_diffuse && in->direct_specular;
    field_context &f = fields[in->field];
    if (f.context && (f.width != in->max_width || f.height != in->max_height || f.split != split)) {
        if (wait_idle)
            wait_idle();
        d3d12_ffx_rr_destroy_context();
    }
    if (!f.context) {
        if (f.failed && f.width == in->max_width && f.height == in->max_height && f.split == split)
            return false;
        if (!make_context(f, in->field, in->max_width, in->max_height, split)) {
            f.failed = true;
            f.width = in->max_width;
            f.height = in->max_height;
            f.split = split;
            return false;
        }
        f.failed = false;
    }

    // the tunables (pt_ffx_* in frontend.c), set when they change
    for (int k = 0; k < 6; k++) {
        const float want = in->tune[k] >= 0.f ? in->tune[k] : f.defaults[k];
        if (want < 0.f || want == f.applied[k])
            continue;
        ffxConfigureDescDenoiserKeyValue c = {};
        c.header.type = FFX_API_CONFIGURE_DESC_TYPE_DENOISER_KEYVALUE;
        c.key = (uint64_t)(k + 1);
        c.count = 1;
        c.data = &want;
        const ffxReturnCode_t cr = fn.Configure(&f.context, &c.header);
        char msg[160];
        snprintf(msg, sizeof(msg), "FSR Ray Regeneration: field %d key %d = %g%s\n", in->field, k + 1, want,
                 cr == FFX_API_RETURN_OK ? "" : " (refused)");
        note(msg);
        f.applied[k] = want;
    }

    ffxDispatchDescDenoiserIndirectSpecular specular = {};
    specular.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_SPECULAR;
    specular.signal.input = resource(in->specular);
    specular.signal.output = specular.signal.input;     // in place: "output may alias input"

    ffxDispatchDescDenoiserIndirectDiffuse diffuse = {};
    diffuse.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_INDIRECT_DIFFUSE;
    diffuse.header.pNext = &specular.header;
    diffuse.signal.input = resource(in->diffuse);
    diffuse.signal.output = diffuse.signal.input;

    // the direct signals, under split: chained in front, in place as the others
    ffxDispatchDescDenoiserDirectSpecular direct_specular = {};
    direct_specular.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_DIRECT_SPECULAR;
    direct_specular.header.pNext = &diffuse.header;
    ffxDispatchDescDenoiserDirectDiffuse direct_diffuse = {};
    direct_diffuse.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER_DIRECT_DIFFUSE;
    direct_diffuse.header.pNext = &direct_specular.header;
    if (split) {
        direct_specular.signal.input = resource(in->direct_specular);
        direct_specular.signal.output = direct_specular.signal.input;
        direct_diffuse.signal.input = resource(in->direct_diffuse);
        direct_diffuse.signal.output = direct_diffuse.signal.input;
    }

    ffxDispatchDescDenoiser d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER;
    d.header.pNext = split ? &direct_diffuse.header : &diffuse.header;
    d.commandList = cmd;
    d.linearDepth = resource(in->linear_depth);
    d.motionVectors = resource(in->motion);
    d.normals = resource(in->normals);
    d.specularAlbedo = resource(in->specular_albedo);
    d.diffuseAlbedo = resource(in->diffuse_albedo);
    // ffx_rr_prepare.comp writes UV and linear-depth deltas already
    d.motionVectorScale.x = 1.f;
    d.motionVectorScale.y = 1.f;
    d.motionVectorScale.z = 1.f;
    d.jitterOffsets.x = in->jitter[0];
    d.jitterOffsets.y = in->jitter[1];
    d.cameraPositionDelta.x = in->camera_delta[0];
    d.cameraPositionDelta.y = in->camera_delta[1];
    d.cameraPositionDelta.z = in->camera_delta[2];
    copy_matrix(&d.view, in->view);
    copy_matrix(&d.projection, in->projection);
    d.linearDepthBounds.min = in->depth_min;
    d.linearDepthBounds.max = in->depth_max;
    d.renderSize.width = in->width;
    d.renderSize.height = in->height;
    d.frameIndex = in->frame_index;
    d.flags = in->reset ? FFX_DENOISER_DISPATCH_RESET : 0;

    const ffxReturnCode_t r = fn.Dispatch(&f.context, &d.header);
    if (r != FFX_API_RETURN_OK) {
        snprintf(status, sizeof(status), "dispatch failed (%u)", (unsigned)r);
        return false;
    }
    return true;
}

extern "C" const char *d3d12_ffx_rr_take_messages(void)
{
    if (!messages_lock_made)
        return NULL;
    EnterCriticalSection(&messages_lock);
    const char *out = NULL;
    if (messages_len) {
        memcpy(messages_out, messages, messages_len + 1);
        messages_len = 0;
        messages[0] = 0;
        out = messages_out;
    }
    LeaveCriticalSection(&messages_lock);
    return out;
}

extern "C" void d3d12_ffx_rr_destroy_context(void)
{
    for (field_context &f : fields) {
        if (f.context) {
            fn.DestroyContext(&f.context, NULL);
            f.context = NULL;
        }
        f.width = f.height = 0;
        f.failed = false;
    }
}

extern "C" bool d3d12_ffx_upscale_available(void)
{
    return upscale_available;
}

extern "C" const char *d3d12_ffx_upscale_status(void)
{
    return upscale_status;
}

extern "C" void d3d12_ffx_upscale_destroy_context(void)
{
    if (upscale_context) {
        fn.DestroyContext(&upscale_context, NULL);
        upscale_context = NULL;
    }
    memset(upscale_made, 0, sizeof(upscale_made));
    upscale_failed = false;
}

extern "C" bool d3d12_ffx_upscale_dispatch(ID3D12GraphicsCommandList *cmd, const d3d12_ffx_upscale_inputs_t *in,
                                           void (*wait_idle)(void))
{
    if (!upscale_available || !in->render_width || !in->output_width)
        return false;

    const uint32_t flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE
                         | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE
                         | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    const uint32_t want[5] = { in->max_render_width, in->max_render_height, in->output_width, in->output_height, flags };
    if (upscale_context && memcmp(want, upscale_made, sizeof(want))) {
        if (wait_idle)
            wait_idle();
        d3d12_ffx_upscale_destroy_context();
    }
    if (!upscale_context) {
        if (upscale_failed)
            return false;
        ffxCreateBackendDX12Desc backend = {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device;
        // the API version built against: without it the runtime keeps to the old API
        ffxCreateContextDescUpscaleVersion version = {};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
        version.header.pNext = &backend.header;
        version.version = FFX_UPSCALER_VERSION;
        ffxCreateContextDescUpscale desc = {};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        desc.header.pNext = &version.header;
        desc.flags = flags;
        desc.maxRenderSize.width = in->max_render_width;
        desc.maxRenderSize.height = in->max_render_height;
        desc.maxUpscaleSize.width = in->output_width;
        desc.maxUpscaleSize.height = in->output_height;
        const ffxReturnCode_t r = fn.CreateContext(&upscale_context, &desc.header, NULL);
        if (r != FFX_API_RETURN_OK) {
            upscale_context = NULL;
            upscale_failed = true;
            snprintf(upscale_status, sizeof(upscale_status), "context creation failed (%u) at %ux%u -> %ux%u",
                     (unsigned)r, in->max_render_width, in->max_render_height, in->output_width, in->output_height);
            return false;
        }
        memcpy(upscale_made, want, sizeof(want));

        // which version the loader picked, into the console
        ffxQueryGetProviderVersion pv = {};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        const bool named = fn.Query(&upscale_context, &pv.header) == FFX_API_RETURN_OK && pv.versionName;
        char line[256];
        snprintf(line, sizeof(line), "FSR upscaler: FSR %s, context %ux%u -> %ux%u\n", named ? pv.versionName : "?",
                 in->max_render_width, in->max_render_height, in->output_width, in->output_height);
        note(line);
    }

    ffxDispatchDescUpscale d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = cmd;
    d.color = resource(in->color);
    d.depth = resource(in->depth);
    d.motionVectors = resource(in->motion);
    d.output = resource(in->output);
    d.jitterOffset.x = in->jitter[0];
    d.jitterOffset.y = in->jitter[1];
    // UV-space vectors (prevUV - curUV) to pixels
    d.motionVectorScale.x = (float)in->render_width;
    d.motionVectorScale.y = (float)in->render_height;
    d.renderSize.width = in->render_width;
    d.renderSize.height = in->render_height;
    d.upscaleSize.width = in->output_width;
    d.upscaleSize.height = in->output_height;
    d.enableSharpening = in->sharpness > 0.f;
    d.sharpness = in->sharpness;
    d.frameTimeDelta = in->frame_time_ms;
    d.preExposure = 1.f;
    d.reset = in->reset;
    d.cameraNear = in->camera_near;
    d.cameraFar = 3.402823466e+38f;     // infinite: FFX_UPSCALE_ENABLE_DEPTH_INFINITE
    d.cameraFovAngleVertical = in->fov_y;
    d.viewSpaceToMetersFactor = in->meters_per_unit;
    const ffxReturnCode_t r = fn.Dispatch(&upscale_context, &d.header);
    if (r != FFX_API_RETURN_OK) {
        snprintf(upscale_status, sizeof(upscale_status), "dispatch failed (%u)", (unsigned)r);
        return false;
    }
    return true;
}

extern "C" void d3d12_ffx_rr_unload(void)
{
    d3d12_ffx_rr_destroy_context();
    d3d12_ffx_upscale_destroy_context();
    upscale_available = false;
    snprintf(upscale_status, sizeof(upscale_status), "not loaded");
    if (loader) {
        FreeLibrary(loader);
        loader = NULL;
    }
    memset(&fn, 0, sizeof(fn));
    device = NULL;
    available = false;
    snprintf(status, sizeof(status), "not loaded");
}
