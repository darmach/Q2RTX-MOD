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

#include "ffx_rr.h"

namespace {

HMODULE         loader;
ffxFunctions    fn;
ID3D12Device    *device;
bool            available;
char            status[160] = "not loaded";

ffxContext      context;
uint32_t        context_width, context_height;
bool            context_failed;     // creation failed at this size: do not retry every frame

// the SDK's messages, handed to the game's console by d3d12_ffx_rr_take_messages
char            messages[2048];
size_t          messages_len;
char            messages_out[2048];
CRITICAL_SECTION messages_lock;
bool            messages_lock_made;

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

bool make_context(uint32_t width, uint32_t height)
{
    ffxCreateBackendDX12Desc backend = {};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    backend.device = device;

    ffxCreateContextDescDenoiser desc = {};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_DENOISER;
    desc.header.pNext = &backend.header;
    desc.version = FFX_DENOISER_VERSION;
    desc.maxRenderSize.width = width;
    desc.maxRenderSize.height = height;
    // The path tracer keeps diffuse and specular apart but direct and indirect together
    // (indirect_lighting.rgen adds its bounce onto direct_lighting.rgen's), so both go in
    // as the "indirect" signals: those carry a hit distance, which the tracer has.
    desc.signalFlags = FFX_DENOISER_SIGNAL_INDIRECT_DIFFUSE | FFX_DENOISER_SIGNAL_INDIRECT_SPECULAR;
    desc.checkerboardSignalFlags = FFX_DENOISER_SIGNAL_NONE;
    desc.flags = 0;

    const ffxReturnCode_t r = fn.CreateContext(&context, &desc.header, NULL);
    if (r != FFX_API_RETURN_OK) {
        context = NULL;
        snprintf(status, sizeof(status), "context creation failed (%u) at %ux%u", (unsigned)r, width, height);
        return false;
    }
    context_width = width;
    context_height = height;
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
        return false;
    }
    uint64_t ids[8] = {};
    const char *names[8] = {};
    if (count > 8)
        count = 8;
    q.versionIds = ids;
    q.versionNames = names;
    fn.Query(NULL, &q.header);

    snprintf(status, sizeof(status), "FSR Ray Regeneration %s", names[0] ? names[0] : "(unnamed)");
    available = true;
    return true;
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

    if (context && (context_width != in->max_width || context_height != in->max_height)) {
        if (wait_idle)
            wait_idle();
        d3d12_ffx_rr_destroy_context();
    }
    if (!context) {
        if (context_failed && context_width == in->max_width && context_height == in->max_height)
            return false;
        if (!make_context(in->max_width, in->max_height)) {
            context_failed = true;
            context_width = in->max_width;
            context_height = in->max_height;
            return false;
        }
        context_failed = false;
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

    ffxDispatchDescDenoiser d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_DENOISER;
    d.header.pNext = &diffuse.header;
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

    const ffxReturnCode_t r = fn.Dispatch(&context, &d.header);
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
    if (context) {
        fn.DestroyContext(&context, NULL);
        context = NULL;
    }
    context_width = context_height = 0;
    context_failed = false;
}

extern "C" void d3d12_ffx_rr_unload(void)
{
    d3d12_ffx_rr_destroy_context();
    if (loader) {
        FreeLibrary(loader);
        loader = NULL;
    }
    memset(&fn, 0, sizeof(fn));
    device = NULL;
    available = false;
    snprintf(status, sizeof(status), "not loaded");
}
