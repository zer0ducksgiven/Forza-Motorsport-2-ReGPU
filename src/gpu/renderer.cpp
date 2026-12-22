// Native D3D12 renderer driven by the command stream (phase 2, first cut).
//
// Runs on the command processor thread. For each draw it translates the
// active Xenos shaders to HLSL (cached), uploads the referenced vertex data
// and an expanded index list into a per-frame upload ring, decodes the
// bound textures (cached by content), and draws into one 1280x720 colour
// target with depth. Resolves and other non-colour EDRAM passes are
// skipped; render-target configuration (EDRAM surfaces, MSAA, tiles) comes
// next.

#include <algorithm>
#include <bit>
#include <immintrin.h>
#include <intrin.h> // __rdtsc (clang-cl declares it here)
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <chrono>
#include <cmath>
#include <map>
#include <set>
#include <shared_mutex>
#include <regex>
#include <unordered_set>
#include <condition_variable>
#include <deque>
#include "../../thirdparty/meshoptimizer/src/meshoptimizer.h"
#include <unordered_map>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <windows.h>
#include <wrl/client.h>

#include "gpu/hlsl.h"
#include "gpu/fps_meter.h"
#include "gpu/hyper.h"
#include "hooks/autodrive.h"
#include "gpu/dlss.h"
#include "gpu/fsr3.h"
#include "gpu/fsrfg.h"
#include "gpu/recorded_list.h"
#include "fsr1_cs.h"
#include "smaa_cs.h"
#include "AreaTex.h"
#include "SearchTex.h"
#include <DirectXPackedVector.h>
#include "live_switch.h"
#include "input/wheel.h"
#include "gpu/ps_glyphs.h"
#include "gpu/pipeline_seed.h"
#include "gpu/shader_seed.h"
// XXH3 (xxHash, BSD 2-Clause, in ReXenon's thirdparty), inlined: the index buffers' full hash.
#define XXH_INLINE_ALL
#include "../../thirdparty/ReXenon/thirdparty/xxHash/xxhash.h"
#include "settings.h"
#include "gpu/regs.h"
#include "gpu/texture.h"
#include "gpu/ucode.h"
#include "kernel/runtime.h"
#include "kernel/thread.h"
#include "debug.h"
#include "log.h"
#include "png.h"
#include "render/presenter.h"
#if defined(FM2_VULKAN)
// FM2_RENDERER=vulkan: the same seam, implemented in gpu/vk/renderer_vk.cpp.
bool VulkanRendererEnabled();
void RendererVkSavePipelineCache();
void RendererVkOnShaderLoad(uint32_t type, const uint32_t* microcodeBE, uint32_t dwords);
void RendererVkSetShader(uint32_t type, const uint32_t* microcodeBE, uint32_t usedDwords, uint64_t hash);
void RendererVkOnDraw(uint32_t initiator, uint32_t dmaBase, uint32_t dmaSize);
void RendererVkOnSwap(uint64_t frame, uint32_t frontBuffer);
#define FM2_VK_IF_ENABLED(call)                                                                                           \
    if (VulkanRendererEnabled())                                                                                          \
    {                                                                                                                     \
        call;                                                                                                             \
        return;                                                                                                           \
    }
#else
#define FM2_VK_IF_ENABLED(call)
// RendererRequestCapture() asks the Vulkan seam whether it owns the capture. Without FM2_VULKAN the
// seam does not exist at all, so answer for it: a D3D12-only build must still compile. (It did not:
// `use of undeclared identifier 'VulkanRendererEnabled'` in a fresh D3D12 tree.)
inline bool VulkanRendererEnabled()
{
    return false;
}
#endif

// getenv is a linear, case-insensitive search of the environment, and debugging switches are read with it on
// every draw: on an RTX 5090 a 1080p race went from 70 to 162 fps with the lookups cached (fast_env.h).
#include "fast_env.h"
#define getenv(name) FastEnv(name)
#include "gpu/constants.h"
#include "gpu/indices.h"
#include "gpu/renderer.h"
#include "gpu/shader_scan.h"
#include "gpu/boot_screen.h"
#include "gpu/static_shaders.h"

using Microsoft::WRL::ComPtr;


void LogAllHostThreadStacks(const char* why); // hang.cpp
bool CameraAspectWidened(); // hooks/camera_aspect.cpp: the game is setting its race camera
// A race is on screen (ultrawide): the game sets its race camera, and the last frame drew depth-tested scenery
// in a full-screen pass. The camera alone starts before a race's loading screen ends and runs on a moment
// after it, which squeezed those screens.
bool g_depthThisFrame = false, g_depthLastFrame = false;
bool RaceView() { return g_depthLastFrame && CameraAspectWidened(); }
void DealerCarDraw(uint64_t vs, const float c[256][4], float squash[4][4], bool body, int originRow); // hooks/dealer.cpp: the easter egg, per car draw
bool DealerActive(); // hooks/dealer.cpp: the egg is on (only then does DealerCarDraw read the constants)

bool MusicToast(std::wstring& title, std::wstring& artist, float& age); // audio/music.cpp
bool LiveNotice(std::wstring& title, std::wstring& line, float& age);   // kernel/net.cpp

namespace
{
constexpr UINT kWidth = 1280, kHeight = 720;
// Output size (RenderSize: FM2_RESOLUTION or FM2_RENDER_SCALE). Everything else
// (registers, scissors, resolve and clear rectangles, shader constants) stays in the game's
// own pixels; only the D3D calls scale. Vertically that is output height / 720. A pass at
// the game's full 1280-pixel width (surface pitch 1280: the main view and its full-screen
// post-processing) scales horizontally to the full output width, wider than 16:9 on an
// ultrawide; every other pass (reflection faces, shadow maps, reduced-size post passes)
// scales uniformly, so square targets stay square. Draws, clears and resolves of a pass
// all read the same pitch, so they agree.
// (Changed while the game runs by the graphics options, at a frame start: ApplySettingsChange.)
std::atomic<uint32_t> g_outputWidth{ 0 }, g_outputHeight{ 0 };
void LoadOutputSize()
{
    uint32_t w, h;
    RenderSize(w, h);
    g_outputWidth = w;
    g_outputHeight = h;
}
uint32_t OutputWidth()
{
    if (!g_outputWidth.load(std::memory_order_relaxed))
        LoadOutputSize();
    return g_outputWidth.load(std::memory_order_relaxed);
}
uint32_t OutputHeight()
{
    if (!g_outputHeight.load(std::memory_order_relaxed))
        LoadOutputSize();
    return g_outputHeight.load(std::memory_order_relaxed);
}
// Upscaling: the 3D scene of a frame renders at this fraction of the output (1 otherwise);
// after the scene is upscaled (UpscaleScene), the rest of the frame renders at full size.
float g_sceneScale = 1.0f;
// The scene of this frame is still being drawn and is upscaled when it is done (any
// upscaler; with a temporal one, also at native scale for anti-aliasing).
bool g_scenePhase = false;
// A temporal upscaler this frame: the scene's main view draws with motion vectors and jitter.
bool g_temporal = false;
// What reaches the temporal upscaler's motion and depth paths, summed and logged once a second
// (BeginTemporalFrame): which of the conditions for a draw's motion vectors and for the scene's depth
// copy holds, and how often (from Aiden's FM4 port).
struct TemporalStats
{
    std::atomic<uint32_t> frames{ 0 }, draws{ 0 }, edram4{ 0 }, widePass{ 0 }, wantMotion{ 0 }, shaderMissing{ 0 }, shaderNotReady{ 0 }, noPipeline{ 0 },
        motion{ 0 }, known{ 0 }, resolves{ 0 }, resolveFullWidth{ 0 }, sceneDone{ 0 }, evaluated{ 0 }, depthCopies{ 0 }, depthNoTarget{ 0 }, depthEmpty{ 0 }, cuts{ 0 },
        cutSamples{ 0 }, cutHits{ 0 }, generated{ 0 }, hudSnaps{ 0 }, hudless{ 0 };
} g_tstat;
// FM2_MOTION_STATS=1 (live): every 5 s, the vertex shaders whose main-view draws wrote no real motion (their
// draw was not found in last frame, so the upscaler sees them as still), with the pixel shader last seen with
// each (fm2ctl.py "ps HASH tint 1,0,1" paints its draws). After Aiden's per-shader motion stats in the FM4 port.
struct MotionUnknownStat
{
    uint32_t draws = 0, unknown = 0, vfetch = 0, dma = 0;
    uint64_t psHash = 0;
};
std::unordered_map<uint64_t, MotionUnknownStat> g_motionUnknown;
uint32_t g_motionUnknownFrames = 0;
bool TemporalUpscalerSet()
{
    const Settings& st = GetSettings();
    return st.upscaler == Settings::Upscaler::Dlss || st.upscaler == Settings::Upscaler::Fsr3 || st.upscaler == Settings::Upscaler::Fsr4;
}
struct Upscale
{
    bool tried = false, ready = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> easu, rcas, depthCopy, gamma, enhance, pillar, view, turn, hyperUpscale;
    bool gammaFused = false; // the present image already went through the gamma curve (Hyper cheap upscale)
    // Frame generation: the scene's depth and motion turned the way up the picture is shown (render size).
    ComPtr<ID3D12Resource> turnedDepth, turnedMotion;
    // This frame's motion and depth were handed to the upscaler, at this render size (ViewFrontBuffer).
    bool viewValid = false;
    uint32_t viewWidth = 0, viewHeight = 0;
    ComPtr<ID3D12Resource> dlaaOut; // DLAA output (scene size), copied back into the scene image
    ComPtr<ID3D12Resource> depth; // temporal: the scene's depth as R32 (render size, top left)
    ComPtr<ID3D12Resource> temp; // EASU output (RGBA16F)
    ComPtr<ID3D12Resource> presentOut; // FSR 1 on the whole frame: what is shown (the title's image stays as it is)
    uint32_t tempWidth = 0, tempHeight = 0;
    bool switchedThisFrame = false;
    // The scene image whose last tile was resolved: upscaled at the next draw. FM2 resolves each
    // tile twice (the HDR image, then a copy for bloom); upscaling at the first resolve switched
    // to full size before the second, which then read the small scene at full-size coordinates
    // (the box of wrong picture over the car).
    uint32_t pendingBase = 0;
    bool pending = false;
    uint64_t retryFrame = 0; // after a frame with no scene to upscale (menus): native until then
    // Temporal upscalers only run on frames with a 3D scene of its own: one whose first full-screen colour
    // resolve is not the front buffer (a race, a replay). The showroom and the menus draw straight into the
    // front buffer, HUD and all, and stay at full size. fullResolveBase: this frame's first full-screen colour
    // resolve; sceneOk: last frame had such a scene, so this one may use the scene phase (decided at each swap,
    // so the first frame of a race is still drawn at full size and the first of a menu after one is not).
    uint32_t fullResolveBase = ~0u;
    bool sceneOk = false;
    bool temporalRan = false; // the temporal upscaler ran this frame (SMAA is skipped on it)
    // Temporal upscalers: the motion target (RG16F, output size; UV offsets to last frame),
    // this frame's jitter (pixels and NDC) and the scene's render size.
    ComPtr<ID3D12Resource> motion;
    ComPtr<ID3D12DescriptorHeap> motionRtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE motionRtv{};
    // The reactive mask for FSR 3/4 (R8, output size, the motion pipelines' third target): blended draws that
    // were not found in last frame (dynamic geometry: smoke, dust, sparks, the braking line) write how much
    // they cover; opaque draws leave it alone. The upscaler then trusts the new frame there instead of
    // smearing its history: those draws have no motion of their own.
    ComPtr<ID3D12Resource> reactive;
    D3D12_CPU_DESCRIPTOR_HANDLE reactiveRtv{};
    float jitterPx[2] = {}, jitterNdc[2] = {};
    uint32_t renderWidth = 0, renderHeight = 0;
    bool reset = true; // no usable history (first frame, after menus)
    // Each draw's vertex constants, kept for the same draw in the next frame (keyed by
    // shaders, vertex and index data and occurrence).
    struct DrawConstants
    {
        uint32_t frame = 0;                    // the temporal frame that last drew it
        D3D12_GPU_VIRTUAL_ADDRESS address[2]{}; // its vertex constants in that frame's ring, by frame parity
        float first[16]{};                      // its c0-c3 that frame (camera cut detection; set for sampled draws)
        uint32_t firstFrame = 0;
    };
    // Camera cuts: the frame's first draws with motion compare their c0-c3 (a transform, in most scene
    // shaders) with last frame's; when most of them turned a long way at once the view was cut, and the
    // upscaler drops its history (EvaluateTemporal). cutSamples/cutHits count this frame's comparisons.
    uint32_t cutSamples = 0, cutHits = 0;
    bool cut = false;
    std::unordered_map<uint64_t, DrawConstants> constants;
    std::unordered_map<uint64_t, uint32_t> occurrences;
    uint32_t constantsFrame = 0;
} g_upscale;

// Locked ops on the draw path: each also drains the write-combined ring writes before it, so they are skipped
// where they can't matter: counters and the dynamic-buffer lock off the draw pieces (the renderer thread is
// alone there), the shader-edit lock until an edit is made, the MSAA exchange when nothing changes. =1: the old way (A/B).
LiveSwitch g_sw_FM2_PS_EDIT_LOCK("FM2_PS_EDIT_LOCK");
LiveSwitch g_sw_FM2_LOCKED_COUNTERS("FM2_LOCKED_COUNTERS");
LiveSwitch g_sw_FM2_MSAA_EXCHANGE_ALWAYS("FM2_MSAA_EXCHANGE_ALWAYS");
LiveSwitch g_sw_FM2_DYNAMIC_LOCK("FM2_DYNAMIC_LOCK");

// A pass taller than the screen (the paint editor's 1024x1024 livery target) is scaled as a whole
// by kHeight / its height so it fits the surface, and the vertex shader divides by its height.
// It is found by its window scissor (WindowScissor) and recognised by its surface info.
uint32_t g_tallInfo = 0, g_tallHeight = 0, g_tallKey = ~0u;
std::atomic<bool> g_tallSeen{ false }; // FM2_CAPTURE_TALL: a tall pass was drawn
// A surface wider than the screen (the paint editor's 2048x2048 livery composite, drawn in 256-row
// tiles) is a square pass of its pitch less the tile padding (2080 -> 2048, 1040 -> 1024).
// The MSAA layout each EDRAM surface is drawn in (its last draw that is not a texture-less
// rectangle), by colour base and row width in samples: views of the same EDRAM with another
// MSAA mode (clears) are mapped onto it. Samples per pixel: 1x 1x1, 2x 1x2, 4x 2x2.
std::atomic<uint32_t> g_nativeMsaa[0x1000]; // key << 2 | MSAA mode
uint32_t MsaaAcross(uint32_t msaa) { return msaa == 2 ? 2u : 1u; }
uint32_t MsaaDown(uint32_t msaa) { return msaa ? 2u : 1u; }
uint32_t LayoutKey(uint32_t surface)
{
    return (gpureg::Get(0x2001 /* RB_COLOR_INFO */) & 0xFFF) | (surface & 0x3FFF) * MsaaAcross((surface >> 16) & 3) << 12;
}
std::atomic<uint32_t>& NativeSlot(uint32_t key) { return g_nativeMsaa[(key ^ key >> 12) & 0xFFF]; }
std::atomic<uint32_t> g_nativeMsaaGeneration{ 0 }; // bumped when an entry changes (BigPassSize's memo)
// A livery surface's layout: 2080 samples wide (the composite), or 1040 (the 1024x1024 target).
bool LiveryLayoutKey(uint32_t key) { return key >> 12 == 2080 || key >> 12 == 1040; }
void SetNativeMsaa(uint32_t key, uint32_t msaa)
{
    const uint32_t want = key << 2 | msaa, old = NativeSlot(key).load(std::memory_order_relaxed);
    // Nearly every draw stores what is already there: no exchange (a locked op) then.
    if (old == want && !g_sw_FM2_MSAA_EXCHANGE_ALWAYS)
        return;
    if (old && old >> 2 != key && LiveryLayoutKey(old >> 2))
    {
        static std::atomic<int> logged{ 0 };
        if (logged.fetch_add(1, std::memory_order_relaxed) < 20)
            Log("livery: layout %08X mode %u overwritten by %08X mode %u", old >> 2, old & 3, key, msaa);
    }
    if (NativeSlot(key).exchange(want, std::memory_order_relaxed) != want)
        g_nativeMsaaGeneration.fetch_add(1, std::memory_order_relaxed);
}
// The surface's MSAA layout when the current view is another one of an MSAA surface, else -1.
int ForeignNativeMsaa();
bool TallView();
// A livery stencil clear (a texture-less rectangle through a 4x view) that isn't mapped onto its surface: the
// stencil stays set and layers land in the wrong places, parts of a car's texture map (report #50). Logged, as
// it comes and goes and is rare: which of the layout table, or the tall pass, was missing.
void NoteLiveryClear()
{
    const uint32_t surface = gpureg::Get(0x2000 /* RB_SURFACE_INFO */), msaa = (surface >> 16) & 3, key = LayoutKey(surface);
    if (msaa != 2 || !LiveryLayoutKey(key) || (key >> 12 == 2080 ? ForeignNativeMsaa() >= 0 : TallView() || !g_tallHeight))
        return;
    // (A surface really drawn at 4x, with this layout, is no view: the menus have one.)
    if (NativeSlot(key).load(std::memory_order_relaxed) == (key << 2 | 2))
        return;
    static int logged = 0;
    if (logged++ < 20)
        Log("livery: clear not mapped: surface %08X, table slot %08X, tall %08X height %u key %08X", surface,
            NativeSlot(key).load(std::memory_order_relaxed), g_tallInfo, g_tallHeight, g_tallKey);
}
int ForeignNativeMsaa()
{
    static LiveSwitch off("FM2_NO_FOREIGN_MSAA"); // A/B
    if (off)
        return -1;
    const uint32_t surface = gpureg::Get(0x2000 /* RB_SURFACE_INFO */), key = LayoutKey(surface);
    const uint32_t native = NativeSlot(key).load(std::memory_order_relaxed);
    return native >> 2 == key && (native & 3) != ((surface >> 16) & 3) && (native & 3) != 0 ? int(native & 3) : -1;
}

uint32_t BigPassSizeUncached()
{
    uint32_t pitch = gpureg::Get(0x2000 /* RB_SURFACE_INFO */) & 0x3FFF;
    // A view of a big MSAA surface in another MSAA mode belongs to the same pass.
    if (const int native = ForeignNativeMsaa(); native >= 0)
        pitch = pitch * MsaaAcross((gpureg::Get(0x2000) >> 16) & 3) / MsaaAcross(uint32_t(native));
    static LiveSwitch off("FM2_NO_BIG_PASS");
    return !off && pitch > kWidth ? std::min<uint32_t>(2048, pitch * 64 / 65) : 0;
}
// Asked several times per draw (PassWidth, PassHeight, ScaleX, ScaleY): the answer only changes
// with the surface registers or the layout table.
uint32_t BigPassSize()
{
    struct Memo { uint32_t surface = ~0u, color = ~0u, generation = ~0u, result = 0; };
    thread_local Memo memo;
    const uint32_t surface = gpureg::Get(0x2000), color = gpureg::Get(0x2001) & 0xFFF, generation = g_nativeMsaaGeneration.load(std::memory_order_relaxed);
    if (surface != memo.surface || color != memo.color || generation != memo.generation)
        memo = { surface, color, generation, BigPassSizeUncached() };
    return memo.result;
}
uint32_t PassWidth() { const uint32_t big = BigPassSize(); return big ? big : kWidth; }
// Another MSAA view of the tall pass's EDRAM: the livery editor clears the stencil of its 1x
// 1024x1024 target through a 4x view (480x512, pitch 520) while a layer is being moved.
bool TallView()
{
    static LiveSwitch off("FM2_NO_TALL_VIEW"); // A/B
    const uint32_t surface = gpureg::Get(0x2000 /* RB_SURFACE_INFO */);
    return !off && g_tallHeight && surface != g_tallInfo && ((surface ^ g_tallInfo) >> 16 & 3) && LayoutKey(surface) == g_tallKey;
}
uint32_t PassHeight()
{
    if (const uint32_t big = BigPassSize())
        return big;
    const uint32_t surface = gpureg::Get(0x2000 /* RB_SURFACE_INFO */);
    return g_tallHeight && (surface == g_tallInfo || TallView()) ? g_tallHeight : kHeight;
}
float PassScale()
{
    // (Asked for every scaled coordinate: memoised on what it depends on.)
    struct Memo { uint32_t surface = ~0u, color = ~0u, generation = ~0u, tallInfo = ~0u, tallHeight = ~0u; float result = 1; };
    thread_local Memo memo;
    const uint32_t surface = gpureg::Get(0x2000), color = gpureg::Get(0x2001) & 0xFFF, generation = g_nativeMsaaGeneration.load(std::memory_order_relaxed);
    if (surface != memo.surface || color != memo.color || generation != memo.generation || g_tallInfo != memo.tallInfo || g_tallHeight != memo.tallHeight)
    {
        float scale = std::min(float(kWidth) / float(PassWidth()), float(kHeight) / float(PassHeight()));
        // Hyper (gpu/hyper.h, helper scale): a surface narrower than half the screen is an offscreen helper
        // (reflection views, blur and bloom levels), never the view itself: drawn smaller. Not the big or tall passes.
        const uint32_t pitch = surface & 0x3FFF;
        if (HyperHelperScalePercent() < 100 && pitch && pitch < kWidth / 2 && !BigPassSize() &&
            !(g_tallHeight && (surface == g_tallInfo || TallView())))
            scale *= float(HyperHelperScalePercent()) / 100.0f;
        memo = { surface, color, generation, g_tallInfo, g_tallHeight, scale };
    }
    return memo.result;
}
float ScaleY() { return float(OutputHeight()) / float(kHeight) * g_sceneScale * PassScale(); }
float ScaleWide() { return float(OutputWidth()) / float(kWidth) * g_sceneScale * PassScale(); }
bool WidePass() { return (gpureg::Get(0x2000 /* RB_SURFACE_INFO */) & 0x3FFF) == kWidth; }
float ScaleX() { return WidePass() ? ScaleWide() : ScaleY(); }
LONG HostX(LONG v) { return LONG(std::lround(double(v) * ScaleX())); }
LONG HostY(LONG v) { return LONG(std::lround(double(v) * ScaleY())); }
D3D12_RECT ToHost(const D3D12_RECT& r)
{
    return { HostX(r.left), HostY(r.top), HostX(r.right), HostY(r.bottom) };
}

// Wider than 16:9: the output is `wide` times as wide as 16:9 for its height. The view
// extends horizontally by `extent` (1 + (wide - 1) x FM2_WIDE_FOV%): 100 is full Hor+ (the
// most side view, but rectilinear stretch at the edges grows with FM2's wide camera); 0
// keeps the 16:9 horizontal view and zooms in vertically instead.
float OutputWide() { return float(OutputWidth()) * kHeight / (float(OutputHeight()) * kWidth); }
float ViewExtent()
{
    static const float widePercent = [] {
        const char* v = getenv("FM2_WIDE_FOV");
        return v ? std::clamp(float(atof(v)), 0.0f, 100.0f) : 100.0f;
    }();
    return 1.0f + (std::max(OutputWide(), 1.0f) - 1.0f) * widePercent / 100.0f;
}
constexpr UINT kFrames = 3;
// The per-frame upload ring. Without guest memory mapped for the GPU (drivers without
// ID3D12Device13, e.g. older Windows 10 builds) every vertex buffer is copied into it: the
// menus alone then need well over 64 MB a frame, and draws past the end were dropped (black
// bands and missing letters). FM2_RING_MB overrides. A frame that runs out asks for a bigger
// ring (twice the size, up to kRingMax) and the next frame of that slot gets it, as ReGPU does:
// one frame drops a few draws instead of every busy frame dropping them. With guest memory mapped it
// starts at 128 MB, not 64: the frame that grew it still dropped textures and draws (wrong textures on a car
// in the car list, report #36), and 64 kept running out (three frames, 384 MB of upload heap).
UINT64 kRingSize = 128ull << 20;
constexpr UINT64 kRingMax = 2048ull << 20;
std::atomic<UINT64> g_ringWant{ 0 };
UINT64 g_ringPeak = 0;
UINT64 UploadStickyReserve(UINT64 ringSize); // the ring's extra space for repeated uploads (see UploadSticky)
constexpr UINT kDescriptorsPerFrame = 8192; // per frame: ring + guest memory views, then resolve-blit views
constexpr UINT kBindless = 1u << 16;      // permanent texture descriptors (0 null 2D, 1 null cube)
constexpr UINT kBindlessBase = kDescriptorsPerFrame * 3;
// The EDRAM colour target: half floats hold the title's HDR (7e3) range.
constexpr DXGI_FORMAT kColorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr UINT kMaxSurfaces = 64; // EDRAM bases with host surfaces
// Samples per pixel of the scene surfaces (anti-aliasing, Settings::msaa). The blits that
// read them use multisampled shaders when this is above 1.
uint32_t g_msaa = 1;
std::atomic<uint32_t> g_pipelineGen{ 0 }; // bumped when every pipeline is replaced (a new MSAA level): GetPipeline's caches start over
D3D12_SAMPLER_DESC g_filteredSampler{};   // the anisotropic surface sampler's description, as made
D3D12_CPU_DESCRIPTOR_HANDLE g_filteredSamplerHandle{};
constexpr uint32_t RB_SURFACE_INFO = 0x2000, RB_COLOR_INFO = 0x2001, RB_DEPTH_INFO = 0x2002;
constexpr uint32_t kDirectFetchBytes = 16 * 1024; // buffers that change (UI quads, particles) are all under 3 KB (FM2_TRACE_MIDSIZE); FM2_DIRECT_FETCH_KB overrides

// Registers.
constexpr uint32_t RB_STENCILREFMASK = 0x210D;
constexpr uint32_t RB_COLOR_MASK = 0x2104, RB_ALPHA_REF = 0x210E, RB_DEPTHCONTROL = 0x2200, RB_BLENDCONTROL0 = 0x2201;
constexpr uint32_t RB_COLORCONTROL = 0x2202, PA_CL_VTE_CNTL = 0x2206, RB_MODECONTROL = 0x2208;
constexpr uint32_t VGT_INDX_OFFSET = gpureg::VGT_INDX_OFFSET, VGT_MULTI_PRIM_IB_RESET_INDX = gpureg::VGT_MULTI_PRIM_IB_RESET_INDX;
constexpr uint32_t PA_CL_VPORT_XSCALE = 0x210F, PA_CL_VPORT_XOFFSET = 0x2110, PA_CL_VPORT_YSCALE = 0x2111, PA_CL_VPORT_YOFFSET = 0x2112;
constexpr uint32_t PA_CL_VPORT_ZSCALE = 0x2113, PA_CL_VPORT_ZOFFSET = 0x2114;
constexpr uint32_t PA_SC_WINDOW_OFFSET = 0x2080, PA_SC_WINDOW_SCISSOR_TL = 0x2081, PA_SC_WINDOW_SCISSOR_BR = 0x2082;
constexpr uint32_t PA_SU_SC_MODE_CNTL = gpureg::PA_SU_SC_MODE_CNTL;
constexpr uint32_t RB_COPY_CONTROL = 0x2318, RB_COPY_DEST_BASE = 0x2319, RB_COPY_DEST_PITCH = 0x231A, RB_COPY_DEST_INFO = 0x231B;
constexpr uint32_t SQ_PROGRAM_CNTL = 0x2180, SQ_CONTEXT_MISC = 0x2181, PA_SU_POINT_SIZE = 0x2280, PA_SU_POINT_MINMAX = 0x2281;
constexpr uint32_t RB_DEPTH_CLEAR = 0x231D, RB_COLOR_CLEAR = 0x231E;

void LogDebugMessages();

void Check(HRESULT hr, const char* what)
{
    if (FAILED(hr))
    {
        LogDebugMessages();
        Fatal("renderer: %s failed (%08lX)", what, hr);
    }
}

float RegFloat(uint32_t index)
{
    const uint32_t v = gpureg::Get(index);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

struct CompiledShader
{
    enum State { Pending, Ready, Failed };
    std::atomic<int> state{ Pending }; // set by the compile worker
    uint64_t hash = 0, cacheKey = 0;
    bool pixel = false;
    std::vector<uint32_t> ucodeBE; // saved to the shader cache once a pipeline uses it
    ComPtr<ID3DBlob> code;
    TranslatedShader info;
    const CompiledShader* hlslSource = nullptr; // canonical variants: the shader whose code (and HLSL) this reuses
    mutable const CompiledShader* motion = nullptr; // its motion-vector variant, once looked up
    mutable const CompiledShader* noKill = nullptr; // pixel shaders: the variant without the alpha test (NoKillVariantOf)
    bool carBody = false; // a car-body vertex shader (ApplyDirtSeamFix): takes the easter egg's squash
    bool carPart = false; // another car-mesh vertex shader (tyres, brakes, the driver): moves with its car in the egg
    uint8_t carOriginRow = 3; // the constant holding a car part's origin on screen (31 for the driver)
    bool IsReady() const { return state.load(std::memory_order_acquire) == Ready; }
};

struct CachedTexture
{
    ComPtr<ID3D12Resource> resource;
    uint64_t contentHash = 0;
    uint64_t checkedFrame = ~0ull; // content already validated in this frame
    uint32_t unchanged = 0;        // checks in a row that found the same content
    uint32_t changes = 0;          // times the content changed after the first upload
    uint64_t lastUsed = 0;         // renderer frame of the last draw that asked for it (EvictTextures)
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM; // cubes: matches their faces
    bool native = false; // block-compressed on the GPU: the shader applies the fetch swizzle
};

// A resolve destination backed by a host texture: fetches of this guest
// address read the copy of the render target instead of guest memory.
struct ResolvedTexture
{
    ComPtr<ID3D12Resource> resource;
    uint32_t width = 0, height = 0;          // game pixels
    uint32_t hostWidth = 0, hostHeight = 0;  // the texture (see ScaleX/ScaleY)
    uint64_t frame = ~0ull;                  // renderer frame of the last resolve into it
    uint64_t serial = 0;                     // stamp of the last resolve into it (g_resolveSerial)
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM; // R32_FLOAT for depth resolves
    // Depth resolves: the same image as the guest's D24S8 words read as 8888 (R stencil, G B A the depth's bytes,
    // low to high), for fetches of it as 8888. The replay cameras' motion blur reads the stencil that way to leave
    // the car out (report #37: given the depth, it smeared the car).
    ComPtr<ID3D12Resource> bytes;
    bool swapped = false; // resolved with the copy swap bit: guest memory has red and blue exchanged
    // Guest memory under the image when it was resolved (our resolves don't write it): if the title
    // later puts something else there (a CPU-made texture), the resolve is stale (see ResolvedFor).
    uint64_t memHash = 0, memChecked = 0;
    bool stale = false;
    uint32_t guestBpp = 4; // bytes per pixel of the guest image: the hash covers only its memory
    // The title resolves differently sized images (bloom chain) to one address within a
    // frame: keep earlier sizes here and swap them in rather than recreating them.
    std::vector<ResolvedTexture> spares;
};

// FM2_DUMP_RESOLVES readback of one resolved texture.
struct ResolveDump
{
    ComPtr<ID3D12Resource> buffer;
    uint32_t base = 0;
    int variant = 0;
    UINT width = 0, height = 0, pitch = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    float minDepth = 0, maxDepth = 0;
    uint64_t midCount = 0;
};

struct FrameResources
{
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> ring;
    uint8_t* ringCpu = nullptr;
    std::atomic<UINT64> ringUsed{ 0 }; // draw workers allocate concurrently
    UINT64 ringSize = 0; // this slot's ring (grows, see RingAlloc)
    UINT64 ringTail = 0; // `ring` is ringSize + ringTail: the tail above ringSize is UploadSticky's, RingAlloc stops at ringSize
    uint32_t ringGen = 0; // bumped when `ring` is replaced (made, grown or swapped): the tail starts over
    uint64_t ringEpoch = 0; // bumped when the ring is reset: ring offsets remembered from before it are stale
    // FM2_GPU_UPLOAD_RING (live, from FM3-ReGPU): the same ring in a GPU upload heap (VRAM the CPU writes through
    // resizable BAR), swapped with `ring` at the frame start; made only when the device reports GPU upload heaps.
    ComPtr<ID3D12Resource> ringAlt;
    uint8_t* ringAltCpu = nullptr;
    UINT64 ringAltSize = 0, ringAltTail = 0;
    bool ringInVram = false;
    // Guest ranges already uploaded this frame: (address << 32 | bytes) -> (offset, sample hash).
    std::unordered_map<uint64_t, std::pair<UINT64, uint64_t>> uploads;
    UINT descriptorBase = 0;
    UINT descriptorsUsed = 0;
    UINT64 fence = 0;
    std::vector<ComPtr<ID3D12Resource>> garbage; // released once this frame's work completes
    bool timed = false; // FM2_PERF: GPU timestamps were written for this frame
    // FM2_FLASH_WATCH: the picture shown, copied for FlashWatchRead.
    ComPtr<ID3D12Resource> watch;
    UINT watchW = 0, watchH = 0;
    uint64_t watchFrame = 0;
    bool watchPending = false;
    // FM2_HDR_PROBE: the temporal upscaler's input and output (half float), copied for HdrProbeRead.
    ComPtr<ID3D12Resource> probe[2];
    UINT probeW[2]{}, probeH[2]{};
    uint64_t probeFrame = 0;
    bool probePending = false;
    // Extra command lists of this frame (parallel draw pieces, main list continuations).
    std::vector<std::pair<ComPtr<ID3D12CommandAllocator>, ComPtr<ID3D12GraphicsCommandList>>> pool;
    size_t poolUsed = 0;
};

struct PipelineKey
{
    uint64_t vs, ps;
    uint32_t blend, depth, stencilMaskMode, flags;
    uint32_t fetchMask = 0; // FM2_FETCH_VARIANTS: the pixel shader's plain-fetch variant for these slots (FetchVariantOf)
    bool operator==(const PipelineKey&) const = default;
};
struct PipelineKeyHash
{
    size_t operator()(const PipelineKey& k) const
    {
        uint64_t h = k.vs * 0x9E3779B97F4A7C15ull ^ k.ps;
        h ^= (uint64_t(k.blend) << 32 | k.depth) * 0xC2B2AE3D27D4EB4Full;
        h ^= (uint64_t(k.stencilMaskMode) << 32 | k.flags) * 0x165667B19E3779F9ull;
        h ^= uint64_t(k.fetchMask) * 0xD6E8FEB86659FD93ull;
        return size_t(h ^ (h >> 29));
    }
};

struct BoundTexture
{
    ID3D12Resource* texture;
    DXGI_FORMAT format;
    bool cube;
};

// A pipeline state being (or already) built. The driver compiles the translated
// shaders to GPU code inside CreateGraphicsPipelineState, which takes 40-700 ms for
// the larger ones: that is done on worker threads and draws wait until it is ready.
struct PipelineEntry
{
    ComPtr<ID3D12PipelineState> pso;
    std::atomic<int> state{ 0 }; // 0 building, 1 ready, 2 failed
};

struct Renderer
{
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ComPtr<ID3D12GraphicsCommandList> realList;
    RecordedList recorder; // the main thread's command list (see recorded_list.h)
    ComPtr<ID3D12Heap> physicalHeap;     // the guest's physical memory section, mapped for the GPU
    ComPtr<ID3D12Resource> physical;     // 512 MB raw buffer over it (null if unsupported)
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 nextFence = 1;
    FrameResources frames[kFrames];
    UINT frameIndex = 0;
    bool listOpen = false;

    ComPtr<ID3D12RootSignature> rootSignature;
    ComPtr<ID3D12DescriptorHeap> srvHeap;     // shader visible
    ComPtr<ID3D12DescriptorHeap> samplerHeap; // shader visible: the four guest samplers (root table 4)
    ComPtr<ID3D12DescriptorHeap> stagingHeap; // CPU: null texture SRV
    UINT srvStride = 0;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap;
    ComPtr<ID3D12DescriptorHeap> blitRtvHeap;             // one RTV, rewritten per depth resolve
    ComPtr<ID3D12RootSignature> blitRootSignature;
    ComPtr<ID3D12RootSignature> motionRootSignature; // root signature + b2 (motion-vector pipelines)
    ComPtr<ID3D12PipelineState> depthBlit;                // depth buffer -> R32_FLOAT
    ComPtr<ID3D12PipelineState> colorBlit8, colorBlit16, colorBlit1010;  // colour -> 8888 / RGBA16F, scaled
    ComPtr<ID3D12PipelineState> boxBlit8, boxBlit16;      // a texture averaged down (SceneAtGameSize)
    ComPtr<ID3D12PipelineState> depthBlitMs[9], colorBlitMs8[9], colorBlitMs16[9]; // the same from multisampled surfaces, by sample count
    ComPtr<ID3D12RootSignature> bytesRootSignature;        // depth and stencil SRVs + the blit constants
    ComPtr<ID3D12PipelineState> depthBytesBlit, depthBytesBlitMs[9]; // depth + stencil -> the D24S8 words as 8888
    // EDRAM surfaces: one host colour and one host depth target per EDRAM base
    // (RB_COLOR_INFO / RB_DEPTH_INFO bits 0-11), so passes that the title
    // places at different EDRAM offsets do not overwrite each other.
    struct Surface
    {
        ComPtr<ID3D12Resource> resource;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        D3D12_CPU_DESCRIPTOR_HANDLE view{};
    };
    std::unordered_map<uint32_t, Surface> colorSurfaces, depthSurfaces;
    ComPtr<ID3D12Resource> readback;

    std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> shaders;
    std::unordered_map<PipelineKey, std::shared_ptr<PipelineEntry>, PipelineKeyHash> pipelines;
    // Keyed by address, format, width and height (TextureKey): looked up for every bound
    // texture of every draw.
    std::unordered_map<uint64_t, CachedTexture> textures;
    std::unordered_map<uint64_t, CachedTexture> cubes;
    std::unordered_map<uint32_t, CachedTexture> mipChains; // resolved textures with their mips, by base
    std::unordered_map<uint64_t, CachedTexture> gameSize;  // resolved textures averaged to game size, by base, size and format
    // Bindless texture descriptors.
    struct BindlessEntry
    {
        UINT index;
        ComPtr<ID3D12Resource> resource; // kept alive while the descriptor may be used
        uint64_t lastFrame;
    };
    std::unordered_map<uint64_t, BindlessEntry> bindless; // by resource pointer, format, cube
    std::vector<UINT> bindlessFree;
    UINT bindlessNext = 2;
    std::unordered_map<uint32_t, ResolvedTexture> resolved; // by physical address

    uint64_t frame = 0;
    std::atomic<uint32_t> drawsThisFrame{ 0 }, skippedThisFrame{ 0 };
    bool ok = false;
};

Renderer g_r;

// Shared caches used by draws on several threads (see DrawContext).
std::recursive_mutex g_shaderMutex;  // shaders, pipelines, the compiler's maps
std::recursive_mutex g_textureMutex; // textures, cubes, mip chains, bindless, texture memory, index arena
std::mutex g_surfaceMutex;           // EDRAM surfaces
// Parallel segments: texture uploads and copies a worker makes go to this list, executed
// before the segment's draws (another worker's earlier draws may use the same texture).
RecordedList* g_prepList = nullptr;

// The microcode of shaders a context loaded lately, per stage, by hash (direct-mapped). The title switches
// between a few shaders from draw to draw: going back to one is a pointer change, not a copy.
struct ShaderCodeCache
{
    struct Slot
    {
        uint64_t hash = 0;
        std::vector<uint32_t> code;
    } slots[2][128];
};
const std::vector<uint32_t> g_noShaderCode;

// What a thread recording draws keeps for itself: its command list, the bound surfaces and
// shaders. The command processor thread uses the main context (the frame's list); draw
// workers each have their own (see the parallel draw segments in gpu.cpp).
struct DrawContext
{
    RecordedList* list = nullptr;
    uint32_t colorBase = ~0u, depthBase = ~0u;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{}, dsv{};
    // The bound surfaces.
    ComPtr<ID3D12Resource> color, depth;
    D3D12_RESOURCE_STATES colorState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    // Active shaders: the last microcode loaded per stage (a slot of codeCache once one is loaded).
    const std::vector<uint32_t>* vsCode = &g_noShaderCode;
    const std::vector<uint32_t>* psCode = &g_noShaderCode;
    std::unique_ptr<ShaderCodeCache> codeCache;
    uint64_t vsHash = 0, psHash = 0;
    bool worker = false; // a draw worker: frame-level work (begin, resolves, swaps) is not its job
};
DrawContext g_mainContext;
thread_local DrawContext* t_context = nullptr;
inline DrawContext& C() { return t_context ? *t_context : g_mainContext; }
// A per-frame counter: only piece workers add to one at once (pieces finish before the renderer thread
// goes on), so elsewhere a plain add does.
template <class T> inline void Bump(std::atomic<T>& v)
{
    if (C().worker || g_sw_FM2_LOCKED_COUNTERS)
        v.fetch_add(1, std::memory_order_relaxed);
    else
        v.store(v.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

// Holds the texture lock and, on a draw worker, records into the segment's prep list.
struct TextureScope
{
    std::lock_guard<std::recursive_mutex> lock{ g_textureMutex };
    RecordedList* saved = nullptr;
    TextureScope()
    {
        if (C().worker && g_prepList)
        {
            saved = C().list;
            C().list = g_prepList;
        }
    }
    ~TextureScope()
    {
        if (saved)
            C().list = saved;
    }
};

// With FM2_DRED: where the GPU was when the device went away. Each command list still in flight
// logs its breadcrumb count and the last operation it completed, with the operations around it; a
// page fault logs its address and the allocations at or recently freed from it. From the FM4 port.
void LogDeviceRemovedData()
{
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (!g_r.device || FAILED(g_r.device->QueryInterface(IID_PPV_ARGS(&dred))))
        return;
    static const char* kOps[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced", "ExecuteIndirect",
        "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource", "ClearRenderTargetView",
        "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData",
        "BeginSubmission", "EndSubmission" };
    const auto op = [&](D3D12_AUTO_BREADCRUMB_OP o) { return UINT(o) < std::size(kOps) ? kOps[o] : "other"; };
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
    if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs)))
    {
        int listed = 0;
        for (const D3D12_AUTO_BREADCRUMB_NODE* n = crumbs.pHeadAutoBreadcrumbNode; n && listed < 16; n = n->pNext)
        {
            const UINT done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
            if (done >= n->BreadcrumbCount)
                continue; // finished
            listed++;
            Log("renderer: dred: list %p (%s) on queue %p: %u of %u operations done", static_cast<const void*>(n->pCommandList),
                n->pCommandListDebugNameA ? n->pCommandListDebugNameA : "unnamed", static_cast<const void*>(n->pCommandQueue), done, n->BreadcrumbCount);
            const UINT from = done > 4 ? done - 4 : 0, to = std::min(n->BreadcrumbCount, done + 4);
            for (UINT i = from; i < to; i++)
                Log("renderer: dred:   %s%u %s", i == done ? "> " : "  ", i, op(n->pCommandHistory[i]));
        }
        if (!listed)
            Log("renderer: dred: no command list was in flight");
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault)) && fault.PageFaultVA)
    {
        Log("renderer: dred: page fault at GPU VA %016llX", (unsigned long long)fault.PageFaultVA);
        for (const D3D12_DRED_ALLOCATION_NODE* a = fault.pHeadExistingAllocationNode; a; a = a->pNext)
            Log("renderer: dred:   existing allocation %s (type %d)", a->ObjectNameA ? a->ObjectNameA : "unnamed", int(a->AllocationType));
        for (const D3D12_DRED_ALLOCATION_NODE* a = fault.pHeadRecentFreedAllocationNode; a; a = a->pNext)
            Log("renderer: dred:   recently freed %s (type %d)", a->ObjectNameA ? a->ObjectNameA : "unnamed", int(a->AllocationType));
    }
    else
        Log("renderer: dred: no page fault recorded");
}

void LogDebugMessages()
{
    if (g_r.device)
        Log("renderer: device removed reason %08lX", g_r.device->GetDeviceRemovedReason());
    if (getenv("FM2_DRED"))
        LogDeviceRemovedData();
    ComPtr<ID3D12InfoQueue> queue;
    if (!g_r.device || FAILED(g_r.device->QueryInterface(IID_PPV_ARGS(&queue))))
        return;
    const UINT64 n = queue->GetNumStoredMessages();
    for (UINT64 i = n > 20 ? n - 20 : 0; i < n; i++)
    {
        SIZE_T size = 0;
        queue->GetMessage(i, nullptr, &size);
        std::vector<char> buffer(size);
        auto* message = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
        queue->GetMessage(i, message, &size);
        Log("d3d12: %s", message->pDescription);
    }
    queue->ClearStoredMessages();
}
double g_pipelineMs = 0; // FM2_PERF: time spent creating pipeline states this second
uint32_t g_pipelinesCreated = 0;
uint32_t g_skippedPipeline = 0;
const char* g_waitWhat = "?";
struct CompiledShader;
const CompiledShader* g_waitShaders[2] = {}; // the draw's shaders while g_waitWhat is "shader" (the hang report)
// The current draw samples the full-screen image the title resolved this frame (the
// post-processing composite): its flat geometry is a screen layer, not HUD (see vwide.w).
thread_local bool g_drawSamplesResolve = false;
// FM2_PERF: GPU time per frame from timestamps at the start and end of each frame's list.
ComPtr<ID3D12QueryHeap> g_timestamps;
// FM2_GPU_STATS=1 (REGPU_GPU_STATS=1): D3D12 pipeline statistics over each whole frame (vertices fetched, vertex shader
// runs, triangles, pixel shader runs), logged as per-frame averages: is a frame vertex- or pixel-bound?
const bool g_gpuStats = getenv("FM2_GPU_STATS") != nullptr || getenv("REGPU_GPU_STATS") != nullptr;
ComPtr<ID3D12QueryHeap> g_statsHeap;
ComPtr<ID3D12Resource> g_statsReadback;
bool g_statsPending[3] = {};
D3D12_QUERY_DATA_PIPELINE_STATISTICS g_statsSum{};
uint32_t g_statsFrames = 0;

// FM2_GPU_PASSES=1: GPU time per pass (between render target switches and resolves),
// summed by pass and logged every 2 s, to find where GPU time goes.
// FM2_GPU_SHADERS=1 also marks every draw, labelled by its shaders (approximate: the GPU overlaps draws).
const bool g_gpuShaders = getenv("FM2_GPU_SHADERS") != nullptr;
const bool g_gpuPasses = getenv("FM2_GPU_PASSES") != nullptr || g_gpuShaders;
constexpr UINT kPassMarks = 4096;
ComPtr<ID3D12QueryHeap> g_passQueries;
ComPtr<ID3D12Resource> g_passReadback;
struct PassMarkInfo
{
    char label[64];
    uint32_t draws; // draws in the pass this mark starts (filled at the next mark)
};
std::vector<PassMarkInfo> g_passMarks[3];
uint32_t g_passDraws = 0;

// Occlusion queries (EVENT_WRITE_ZPD: the sun flare's visibility). Each guest query becomes a
// D3D12 one; the guest gets the result of the same query (by order in the frame) from the
// last frame that has completed, so the command processor never waits for the GPU.
constexpr UINT kOcclusionPerFrame = kRendererOcclusionsPerFrame;
ComPtr<ID3D12QueryHeap> g_occlusionHeap;
ComPtr<ID3D12Resource> g_occlusionReadback;
std::vector<std::pair<UINT, UINT>> g_occlusionPending[3]; // per frame slot: (order in the frame, query index)
std::vector<int64_t> g_occlusionResult;                     // by order in the frame: host samples, -1 none yet
// g_occlusionResult is filled by the thread that records frames and, with the draw thread, read by the
// command processor (RendererOcclusionResult).
std::mutex g_occlusionResultLock;
uint64_t g_occlusionFrame = ~0ull;
UINT g_occlusionCount = 0, g_occlusionIndex = 0, g_occlusionOrder = 0;
bool g_occlusionOpen = false;
std::map<std::string, std::pair<double, uint64_t>> g_passTotals; // ms, draws
uint64_t g_passFrames = 0;
ComPtr<ID3D12Resource> g_timestampReadback;
double g_gpuFrameMs = 0, g_gpuFrameMaxMs = 0;
uint32_t g_gpuFrames = 0;
// The every-600-frames log line's GPU time (timestamps are always on: two queries a frame), so
// players' logs tell a GPU-bound PC (iGPUs, APUs) from a CPU-bound one.
double g_logGpuMs = 0;
uint32_t g_logGpuFrames = 0;
uint32_t g_logSceneFrames = 0; // frames with a 3D scene of their own (races, replays) since the last "performance:" line
ID3D12Resource* VertexCacheBeginFrame(); // the vertex arena for t1 this frame, or none (see VertexArena)
ID3D12Resource* StableGeometryArena(); // the arena for the second table when stable geometry is on (stablegeo), or none
uint32_t g_waitBlend = 0;
std::map<std::string, uint64_t> g_created; // FM2_PERF: committed resources created, by kind
// FM2_PERF: what happened during the current frame, for the slow-frame log.
struct FrameEvents
{
    double waitMs = 0;          // CP thread waiting on shader/pipeline builds
    uint32_t waits = 0, pipelines = 0, created = 0;
    double section[8] = {};     // draw path sections (see Section), ms
    double worstDrawMs = 0;     // the single slowest draw
} g_frameEvents;
void CountCreate(const char* what)
{
    g_created[what]++;
    g_frameEvents.created++;
}

const bool g_dumpHlsl = getenv("FM2_DUMP_HLSL") != nullptr;

// Texture memory: textures are placed in large heaps instead of each getting a committed
// resource (its own heap). Creating a committed resource costs the driver milliseconds,
// which showed as hitches whenever new textures streamed in on the road ahead. Blocks are
// 64 KB multiples, reused by size once the GPU is done with the texture that held them.
struct TexturePool
{
    static constexpr uint64_t kHeapBytes = 128ull << 20;
    struct Block
    {
        ID3D12Heap* heap = nullptr;
        uint64_t offset = 0, size = 0;
    };
    std::vector<ComPtr<ID3D12Heap>> heaps;
    uint64_t used = kHeapBytes; // in heaps.back()
    uint64_t liveBytes = 0;
    std::unordered_map<uint64_t, std::vector<Block>> free; // by size
    std::unordered_map<ID3D12Resource*, Block> live;
    std::deque<std::pair<uint64_t, Block>> retired; // frame retired, block
} g_texturePool;

std::unordered_map<uint64_t, std::vector<TexturePool::Block>>::iterator SmallestFreeAbove(uint64_t size)
{
    auto& free = g_texturePool.free;
    auto best = free.end();
    for (auto it = free.begin(); it != free.end(); ++it)
        if (it->first > size && !it->second.empty() && (best == free.end() || it->first < best->first))
            best = it;
    return best;
}

// A texture in the pool (or committed, if it does not fit a heap). Starts in `state`.
ComPtr<ID3D12Resource> CreateTexture(const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state, const char* kind)
{
    static LiveSwitch committed("FM2_COMMITTED_TEXTURES"); // A/B
    TexturePool& pool = g_texturePool;
    const D3D12_RESOURCE_ALLOCATION_INFO info = g_r.device->GetResourceAllocationInfo(0, 1, &desc);
    const uint64_t size = (info.SizeInBytes + 0xFFFF) & ~0xFFFFull;
    ComPtr<ID3D12Resource> r;
    if (!committed && size <= TexturePool::kHeapBytes && info.Alignment <= 0x10000)
    {
        TexturePool::Block block;
        auto& list = pool.free[size];
        if (!list.empty())
        {
            block = list.back();
            list.pop_back();
        }
        else if (auto larger = SmallestFreeAbove(size); larger != pool.free.end())
        {
            // Split a larger free block, so memory freed by one size of texture serves the others.
            const TexturePool::Block whole = larger->second.back();
            larger->second.pop_back();
            block = { whole.heap, whole.offset, size };
            pool.free[whole.size - size].push_back({ whole.heap, whole.offset + size, whole.size - size });
        }
        else
        {
            if (pool.used + size > TexturePool::kHeapBytes)
            {
                D3D12_HEAP_DESC hd{};
                hd.SizeInBytes = TexturePool::kHeapBytes;
                hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
                hd.Alignment = 0x10000;
                hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
                ComPtr<ID3D12Heap> heap;
                Check(g_r.device->CreateHeap(&hd, IID_PPV_ARGS(&heap)), "CreateHeap(textures)");
                CountCreate("texture heap");
                pool.heaps.push_back(heap);
                pool.used = 0;
            }
            block = { pool.heaps.back().Get(), pool.used, size };
            pool.used += size;
        }
        if (SUCCEEDED(g_r.device->CreatePlacedResource(block.heap, block.offset, &desc, state, nullptr, IID_PPV_ARGS(&r))))
        {
            pool.live[r.Get()] = block;
            pool.liveBytes += block.size;
            return r;
        }
        pool.free[size].push_back(block);
    }
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
              IID_PPV_ARGS(&r)),
        kind);
    CountCreate(kind);
    return r;
}

FrameResources& Frame();

// Hands a texture to the frame's garbage; its pool block is reused once no frame in flight
// can still read it.
void RetireTexture(ComPtr<ID3D12Resource>&& r)
{
    if (!r)
        return;
    if (auto it = g_texturePool.live.find(r.Get()); it != g_texturePool.live.end())
    {
        g_texturePool.retired.push_back({ g_r.frame, it->second });
        g_texturePool.liveBytes -= it->second.size;
        g_texturePool.live.erase(it);
    }
    Frame().garbage.push_back(std::move(r));
}

void ReclaimTextureBlocks()
{
    auto& retired = g_texturePool.retired;
    while (!retired.empty() && retired.front().first + kFrames + 2 < g_r.frame)
    {
        g_texturePool.free[retired.front().second.size].push_back(retired.front().second);
        retired.pop_front();
    }
}

// The texture cache only ever grew: every texture the game had loaded stayed in video memory after the game
// had replaced it (report #41: 1 GB to 3 GB over six races). Over the cap, the textures unused longest go; one
// used again is uploaded again. The age keeps this off anything the current track may still need on its next lap.
void EvictTextures()
{
    static const uint64_t cap = uint64_t(getenv("FM2_TEXTURE_CACHE_MB") ? atoi(getenv("FM2_TEXTURE_CACHE_MB")) : 1024) << 20;
    static const uint64_t minAge = getenv("FM2_TEXTURE_MIN_AGE") ? strtoull(getenv("FM2_TEXTURE_MIN_AGE"), nullptr, 10) : 3600; // frames
    constexpr size_t kMaxPerPass = 256; // releases are not free: spread them over frames
    if (g_r.frame % 16 != 8)
        return;
    std::lock_guard textureLock(g_textureMutex);
    if (g_texturePool.liveBytes <= cap)
        return;
    std::vector<std::pair<uint64_t, uint64_t>> old; // last used, key
    for (const auto& [key, cached] : g_r.textures)
        if (cached.lastUsed + minAge < g_r.frame)
            old.push_back({ cached.lastUsed, key });
    std::sort(old.begin(), old.end());
    size_t evicted = 0;
    for (const auto& [lastUsed, key] : old)
    {
        if (evicted == kMaxPerPass || g_texturePool.liveBytes <= cap)
            break;
        RetireTexture(std::move(g_r.textures[key].resource));
        g_r.textures.erase(key);
        evicted++;
    }
    static uint64_t logged = 0;
    if (evicted && logged++ < 20)
        Log("renderer: texture memory over its cap: %zu textures released, %llu MB in use, %zu heaps", evicted,
            (unsigned long long)(g_texturePool.liveBytes >> 20), g_texturePool.heaps.size());
}

// Bumped by every resolve: the per-slot texture bindings below are only reused while no
// resolve has changed what an address maps to.
uint64_t g_resolveEpoch = 0;
uint64_t g_resolveSerial = 0; // counts resolves: what a mip chain was assembled from

// The constants a texture fetch slot produced for the previous draw: draws usually bind
// the same fetch constants as their neighbours, and a repeat within the frame (same fetch,
// no resolve since) gives the same binding.
struct SlotBinding
{
    uint32_t fetch[6] = {};
    uint64_t frame = ~0ull, epoch = ~0ull;
    uint32_t tinfo[4] = {};
    float tbias[4] = {};
    bool samplesResolve = false;
    bool resolveFree = false; // a plain 2D texture, not a resolve: still good after a resolve elsewhere (see the slot loop)
    float lodShift = 0.0f;    // the LOD bias added for the scene scale when it was made (LodShift)
};
// A cache valid for one frame: entries carry the frame they were made in instead of the map
// being cleared each frame (re-inserting freed nodes cost a heap allocation per entry).
template <class V>
struct FrameMap
{
    struct Entry
    {
        uint64_t frame;
        V value;
    };
    // Open addressing, linear probing: a slot is in use only if it holds this frame's entry, so a new frame
    // starts empty with nothing cleared. Within a frame, entries are only added, so a probe can stop at the
    // first slot not in use. (The std::unordered_map this replaced was ~2% of the command processor a lookup
    // site: node hops and a modulo per find.)
    struct Slot
    {
        uint64_t key = 0, frame = ~0ull;
        V value{};
    };
    std::vector<Slot> slots = std::vector<Slot>(4096);
    uint64_t liveFrame = ~0ull;
    size_t live = 0;
    static size_t Home(uint64_t key, size_t mask) { return size_t((key * 0x9E3779B97F4A7C15ull) >> 40) & mask; }
    V* Find(uint64_t key, uint64_t frame)
    {
        const size_t mask = slots.size() - 1;
        for (size_t i = Home(key, mask);; i = (i + 1) & mask)
        {
            Slot& s = slots[i];
            if (s.frame != frame)
                return nullptr;
            if (s.key == key)
                return &s.value;
        }
    }
    void Put(uint64_t key, uint64_t frame, const V& value)
    {
        if (frame != liveFrame)
            liveFrame = frame, live = 0;
        if ((live + 1) * 2 > slots.size()) // keep it at most half full: grow, keeping this frame's entries
        {
            std::vector<Slot> old(slots.size() * 2);
            old.swap(slots);
            live = 0;
            for (const Slot& s : old)
                if (s.frame == frame)
                    Put(s.key, frame, s.value);
        }
        const size_t mask = slots.size() - 1;
        for (size_t i = Home(key, mask);; i = (i + 1) & mask)
        {
            Slot& s = slots[i];
            if (s.frame != frame || s.key == key)
            {
                if (s.frame != frame)
                    live++;
                s = { key, frame, value };
                return;
            }
        }
    }
};

// Bindings by fetch constant: a texture bound by many draws (in any slot) is looked up once
// per frame and resolve epoch (textures are still checked once per frame for changes).
// (A direct-mapped table: an entry holds the fetch words it was made for, so a collision only
// recomputes. The hash map it replaced was 2-3% of the command processor.)
constexpr uint32_t kBindingSlots = 8192;
thread_local std::unique_ptr<SlotBinding[]> g_bindings;
thread_local uint64_t g_bindingsFrame = ~0ull, g_bindingsEpoch = ~0ull;

// The frame to trace (draws and resolves logged, the image and resolves written out):
// FM2_TRACE_DRAWS=<frame>, or the one after F12 is pressed in the game window.
// (These outside the anonymous namespace: RendererTraceArmed in renderer.h reads them inline.)
}
std::atomic<uint64_t> g_hotkeyFrame{ 0 };
const uint64_t& g_rendererFrame = g_r.frame;
// (Read once at startup: a function-local static checks its initialisation guard on every call, and
// RendererTracing asks several times a draw.) External linkage from the declaration in renderer.h.
const uint64_t g_traceDrawsEnv = getenv("FM2_TRACE_DRAWS") ? strtoull(getenv("FM2_TRACE_DRAWS"), nullptr, 10) : 0;
namespace
{
std::atomic<bool> g_captureComplete{ false };
uint64_t TraceFrame()
{
    const uint64_t hot = g_hotkeyFrame.load(std::memory_order_relaxed);
    return hot ? hot : g_traceDrawsEnv;
}

// Why GetTexture last found nothing to bind (the draw then samples the white fallback): shown in
// the F12 capture (out/capture/textures.txt).
thread_local char g_textureFailure[96] = "";
void NoteTextureFailure(const char* why, const TextureFetch& fetch)
{
    snprintf(g_textureFailure, sizeof(g_textureFailure), "%s (type %u dim %u format %u)", why, fetch.Type(), fetch.Dimension(), fetch.Format());
}

// Per-draw timing (several clock reads per draw) only for FM2_PERF.
const bool g_perfTiming = getenv("FM2_PERF") != nullptr;

// The last draw state set on the command list: draws skip setting what has not changed
// (each D3D12 call costs driver time, and most draws share their neighbours' state).
// Invalidated wherever the list is reset or the root signature changes.
struct DrawState
{
    D3D12_VIEWPORT viewport{ -1, -1, -1, -1, -1, -1 };
    D3D12_RECT scissor{ -1, -1, -1, -1 };
    uint32_t stencilRef = ~0u;
    float blendFactor[4] = { -1, -1, -1, -1 };
    ID3D12PipelineState* pso = nullptr;
    D3D12_GPU_DESCRIPTOR_HANDLE table2{}, table3{};
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool motionTargets = false; // the motion target is bound as the second render target
    bool motionRoot = false;    // the motion root signature is set
    D3D12_INDEX_BUFFER_VIEW indexBuffer{};
    void Invalidate() { *this = DrawState{}; }
};
thread_local DrawState g_drawState;

// Texture cache key: address (4 KB aligned), format (6 bits), width and height (13 bits each).
uint64_t TextureKey(uint32_t address, uint32_t format, uint32_t w, uint32_t h)
{
    return uint64_t(address >> 12) << 32 | uint64_t(format & 0x3F) << 26 | uint64_t((w - 1) & 0x1FFF) << 13 | ((h - 1) & 0x1FFF);
}

uint64_t Fnv(const void* data, size_t bytes, uint64_t h = 0xCBF29CE484222325ull)
{
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < bytes; i++)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

// Every byte of the data, four independent 64-bit lanes at a time (the dword-by-dword chain below
// waits on each multiply: hashing every index buffer of every frame was ~6% of the command processor).
uint64_t FullHash(const uint8_t* data, size_t bytes)
{
    uint64_t a = 0xCBF29CE484222325ull ^ bytes, b = 0x9E3779B97F4A7C15ull, c = 0xC2B2AE3D27D4EB4Full, d = 0x165667B19E3779F9ull;
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32)
    {
        uint64_t v[4];
        memcpy(v, data + i, 32);
        a = (a ^ v[0]) * 0xFF51AFD7ED558CCDull;
        b = (b ^ v[1]) * 0xC4CEB9FE1A85EC53ull;
        c = (c ^ v[2]) * 0xFF51AFD7ED558CCDull;
        d = (d ^ v[3]) * 0xC4CEB9FE1A85EC53ull;
        a ^= a >> 29; b ^= b >> 31; c ^= c >> 29; d ^= d >> 31;
    }
    for (; i < bytes; i++)
        a = (a ^ data[i]) * 0x100000001B3ull;
    uint64_t h = a ^ (b * 0x9E3779B97F4A7C15ull) ^ (c * 0xC2B2AE3D27D4EB4Full) ^ (d * 0x165667B19E3779F9ull);
    h = (h ^ (h >> 33)) * 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
}

// Index buffers' full hash, every byte of every buffer each frame: XXH3. Over 240 bytes its SSE2
// loop has no 64-bit multiply; FullHash does one per 8 bytes, and the FX's Piledriver issues one
// every 4 cycles. Buffers of 240 bytes or less use a scalar 128-bit multiply and gain nothing.
// FM2_INDEX_FULLHASH=1: FullHash, the old way (A/B; a flip re-copies each buffer once).
LiveSwitch g_sw_FM2_INDEX_FULLHASH("FM2_INDEX_FULLHASH");
// FM2_INDEX_STATS=1 (diagnostic): every 5 s, index bytes hashed (and how many in small buffers)
// and re-copied a frame, the hash's and the swap's cycles a byte (near memory speed: only fewer
// bytes would help).
LiveSwitch g_sw_FM2_INDEX_STATS("FM2_INDEX_STATS");
// An index buffer is marked checked for the frame before its hash, so in a ring-full frame later draws
// use the old (or never-written) arena copy. FM2_INDEX_CHECKED_LATE=1 (to try): marked only once known
// good (unchanged, or its copy has ring space); a failed copy fails that buffer's later draws that frame.
LiveSwitch g_sw_FM2_INDEX_CHECKED_LATE("FM2_INDEX_CHECKED_LATE");
uint64_t IndexHash(const uint8_t* data, size_t bytes)
{
    if (g_sw_FM2_INDEX_FULLHASH)
        return FullHash(data, bytes);
    return XXH3_64bits(data, bytes);
}

// Sampled hash for large texture sources: every 64th dword plus the ends.
// (Word-wise: it runs for every small buffer of every draw.)
uint64_t ContentHash(const uint8_t* data, size_t bytes, size_t stride = 256)
{
    auto mix = [](uint64_t h, uint64_t v) {
        h = (h ^ v) * 0xFF51AFD7ED558CCDull;
        return h ^ (h >> 32);
    };
    uint64_t h = mix(0xCBF29CE484222325ull, bytes);
    for (size_t i = 0; i + 4 <= bytes; i += stride)
    {
        uint32_t v;
        memcpy(&v, data + i, 4);
        h = mix(h, v);
    }
    if (bytes >= 64)
        for (size_t i = bytes - 64; i < bytes; i += 8)
        {
            uint64_t v;
            memcpy(&v, data + i, 8);
            h = mix(h, v);
        }
    return h;
}

// Texture checks hashed ahead on worker threads: each frame starts by hashing the textures the
// last one checked, and the draw takes that hash when 32 spot reads (taken by the worker before
// its hash) still match memory, else hashes there as before. Hashing every texture in use on the
// command processor took ~5 ms a frame (PGR4; FM2 on an FX-8350: 21-34 ms a frame in textures); the staggered checks that avoided it showed
// streamed textures late. FM2_NO_TEXTURE_PREHASH hashes on the command processor (A/B).
namespace prehash
{
struct Job
{
    uint64_t key = 0;
    const uint8_t* source = nullptr;
    size_t bytes = 0, stride = 0;
    uint64_t spots = 0, hash = 0;
    std::atomic<uint32_t> state{ 0 }; // 0 waiting, 1 being hashed, 2 done
};
std::unique_ptr<Job[]> g_jobs;
uint32_t g_count = 0;
std::unordered_map<uint64_t, uint32_t> g_index; // key -> job, this frame (command processor only)
struct Pending
{
    uint64_t key;
    const uint8_t* source;
    size_t bytes, stride;
};
std::vector<Pending> g_next; // the textures this frame checks (for the next)
std::atomic<uint32_t> g_cursor{ 0 }, g_busy{ 0 };
std::atomic<uint64_t> g_generation{ 0 };
std::mutex g_mutex;
std::condition_variable g_cv;

uint64_t Spots(const uint8_t* data, size_t bytes)
{
    uint64_t h = bytes;
    for (uint32_t i = 0; i < 32 && bytes >= 8; i++)
    {
        uint64_t v;
        memcpy(&v, data + (bytes - 8) * i / 31, 8);
        h = (h ^ v) * 0x100000001B3ull;
    }
    return h;
}

uint64_t ContentHashFwd(const uint8_t* data, size_t bytes, size_t stride) { return ContentHash(data, bytes, stride); }

void Work(Job& job)
{
    uint32_t expected = 0;
    if (!job.state.compare_exchange_strong(expected, 1))
        return;
    job.spots = Spots(job.source, job.bytes);
    job.hash = ContentHashFwd(job.source, job.bytes, job.stride);
    job.state.store(2, std::memory_order_release);
}

void Worker()
{
    uint64_t seen = 0;
    for (;;)
    {
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [&] { return g_generation.load() != seen; });
            seen = g_generation.load();
            g_busy++;
        }
        for (uint32_t i; (i = g_cursor.fetch_add(1)) < g_count;)
            Work(g_jobs[i]);
        g_busy--;
    }
}

bool Enabled()
{
    static LiveSwitch off("FM2_NO_TEXTURE_PREHASH");
    return !off;
}

// At the start of a frame: last frame's textures go to the workers.
void StartFrame()
{
    static std::once_flag started;
    std::call_once(started, [] {
        for (int i = 0; i < 3; i++)
            std::thread(Worker).detach();
    });
    // The workers stop taking jobs and finish the one in hand before the jobs are replaced.
    g_cursor.store(~0u >> 1);
    while (g_busy.load())
        _mm_pause();
    g_index.clear();
    g_count = Enabled() ? uint32_t(g_next.size()) : 0;
    g_jobs.reset(g_count ? new Job[g_count] : nullptr);
    for (uint32_t i = 0; i < g_count; i++)
    {
        Job& j = g_jobs[i];
        j.key = g_next[i].key;
        j.source = g_next[i].source;
        j.bytes = g_next[i].bytes;
        j.stride = g_next[i].stride;
        g_index[j.key] = i;
    }
    g_next.clear();
    {
        std::lock_guard lock(g_mutex);
        g_cursor.store(0);
        g_generation++;
    }
    g_cv.notify_all();
}

// The command processor's thread (draw workers hash for themselves and queue nothing).
bool Owner()
{
    static const std::thread::id owner = std::this_thread::get_id();
    return std::this_thread::get_id() == owner;
}

LiveSwitch g_noAhead("FM2_NO_TEXTURE_AHEAD");

// A texture that skips its check this frame and is due next frame, queued for the workers. Hash
// queues the textures checked this frame, but with staggered checks (every 4th or 16th frame by
// key) those are not next frame's: the command processor was hashing most textures itself (~5% of
// its time in FM2's race). FM2_NO_TEXTURE_AHEAD=1: not queued (A/B).
void Ahead(uint64_t key, const uint8_t* source, size_t bytes, size_t stride)
{
    if (Enabled() && !g_noAhead && Owner())
        g_next.push_back({ key, source, bytes, stride });
}

// The texture's hash, from the workers when they have it and memory still matches.
uint64_t Hash(uint64_t key, const uint8_t* source, size_t bytes, size_t stride)
{
    if (!Enabled())
        return ContentHashFwd(source, bytes, stride);
    g_next.push_back({ key, source, bytes, stride });
    if (const auto it = g_index.find(key); it != g_index.end())
    {
        Job& job = g_jobs[it->second];
        if (job.source == source && job.bytes == bytes && job.stride == stride)
        {
            Work(job); // not reached yet: hashed here (and spot-checked, harmlessly)
            while (job.state.load(std::memory_order_acquire) != 2)
                _mm_pause();
            if (Spots(source, bytes) == job.spots)
                return job.hash;
        }
    }
    return ContentHashFwd(source, bytes, stride);
}
}

D3D12_CPU_DESCRIPTOR_HANDLE Cpu(ID3D12DescriptorHeap* heap, UINT index, UINT stride)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(index) * stride;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE Gpu(ID3D12DescriptorHeap* heap, UINT index, UINT stride)
{
    D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += UINT64(index) * stride;
    return h;
}

bool g_gpuUploadHeap = false; // GPU upload heaps reported and allowed (see the ring set-up)

// An upload ring in a GPU upload heap, mapped (write-combined VRAM: the CPU only writes it); null if refused.
ComPtr<ID3D12Resource> CreateGpuUploadRing(UINT64 size, uint8_t*& cpu)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr) || FAILED(r->Map(0, nullptr, reinterpret_cast<void**>(&cpu))))
    {
        Log("renderer: GPU upload heap ring of %llu MB failed (0x%08X): ring stays in system memory", (unsigned long long)(size >> 20), unsigned(hr));
        cpu = nullptr;
        return nullptr;
    }
    CountCreate("buffer");
    return r;
}

ComPtr<ID3D12Resource> CreateBuffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource(buffer)"); CountCreate("buffer");
    return r;
}

// Whether the GPU sees guest memory through the placed buffer over it. A driver can open the heap
// and still not alias it (vkd3d-proton on RADV: the calls succeed and the GPU reads zeros, so
// in-place vertex fetches draw nothing): a value written by the CPU is copied out by the GPU and
// compared. The block is ours, not memory the game may be using.
bool PhysicalHeapAliasesGuest(ID3D12Device* d, ID3D12Resource* physical)
{
    const uint32_t address = GuestAlloc(Heap::Physical, 4096, 4096);
    if (!address)
        return true; // nothing to test with: trust the mapping, as before
    uint32_t pattern[4];
    for (uint32_t i = 0; i < 4; i++)
        pattern[i] = 0x9E3779B9u * (i + 1) ^ uint32_t(GetTickCount64()) ^ address;
    memcpy(GuestPtr<uint8_t>(address), pattern, sizeof(pattern));

    ComPtr<ID3D12Resource> readback = CreateBuffer(256, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return true;
    list->CopyBufferRegion(readback.Get(), 0, physical, address & 0x1FFFFFFF, sizeof(pattern));
    list->Close();
    ID3D12CommandList* lists[] = { list.Get() };
    g_r.queue->ExecuteCommandLists(1, lists);
    const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_r.queue->Signal(fence.Get(), 1);
    fence->SetEventOnCompletion(1, event);
    WaitForSingleObject(event, 5000);
    CloseHandle(event);
    if (fence->GetCompletedValue() < 1)
        return false; // the copy never finished: don't read through this heap
    uint32_t seen[4] = {};
    void* mapped = nullptr;
    const D3D12_RANGE range{ 0, sizeof(seen) };
    if (SUCCEEDED(readback->Map(0, &range, &mapped)))
    {
        memcpy(seen, mapped, sizeof(seen));
        readback->Unmap(0, nullptr);
    }
    if (memcmp(seen, pattern, sizeof(pattern)) == 0)
        return true;
    Log("renderer: guest memory self-test at %08X wrote %08X %08X, the GPU read %08X %08X", address, pattern[0], pattern[1], seen[0], seen[1]);
    return false;
}

// Depth resolves: a depth-stencil buffer can only be copied whole, so the
// resolve rectangle is drawn into an R32_FLOAT texture by a tiny pass that
// reads the depth buffer at the same pixel.
// The highest sample count up to want that the device supports for both the colour and depth formats (1 when none).
uint32_t SupportedMsaa(uint32_t want)
{
    for (want = std::min(want, 8u); want > 1; want /= 2)
    {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS colour{ kColorFormat, want }, depth{ DXGI_FORMAT_D32_FLOAT_S8X24_UINT, want };
        if (SUCCEEDED(g_r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &colour, sizeof colour)) && colour.NumQualityLevels &&
            SUCCEEDED(g_r.device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &depth, sizeof depth)) && depth.NumQualityLevels)
            return want;
    }
    return 1;
}

void InitDepthBlit()
{
    auto* d = g_r.device;
    // Anti-aliasing: the highest sample count the setting asks for that the device supports.
    g_msaa = SupportedMsaa(GetSettings().msaa);
    Log("renderer: anti-aliasing %ux (setting %u)", g_msaa, GetSettings().msaa);
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 1;
    params[0].DescriptorTable.pDescriptorRanges = &range;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = 5;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2;
    rs.pParameters = params;
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        Fatal("renderer: blit root signature: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
    Check(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_r.blitRootSignature)),
        "CreateRootSignature(blit)");

    static const char kSource[] = R"(
Texture2D<float> depthTex : register(t0);
Texture2D<float4> colorTex : register(t0);
cbuffer Blit : register(b0) { float scale; uint swapRB; uint clampDest; float destMin; float destMax; };
float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float ps(float4 pos : SV_Position) : SV_Target
{
    return depthTex.Load(int3(int2(pos.xy), 0));
}
float4 psColor(float4 pos : SV_Position) : SV_Target
{
    float4 c = colorTex.Load(int3(int2(pos.xy), 0)) * scale;
    if (clampDest) c = clamp(c, destMin, destMax);
    return swapRB ? c.bgra : c;
}
// The average of the scale x scale area of texels under each output pixel, texels the area
// covers partly weighted by how much. (Rounding the scale to whole texels read 2x2 blocks at
// 1080p's 1.5: the copy came out stretched from the top-left, and bloom drew haze beside cars.)
float4 psBox(float4 pos : SV_Position) : SV_Target
{
    const float2 lo = floor(pos.xy) * scale, hi = lo + scale;
    const int2 first = int2(floor(lo)), last = int2(ceil(hi)) - 1;
    float4 c = 0;
    for (int y = first.y; y <= last.y; y++)
        for (int x = first.x; x <= last.x; x++)
        {
            const float2 w = min(float2(x + 1, y + 1), hi) - max(float2(x, y), lo);
            c += colorTex.Load(int3(x, y, 0)) * (w.x * w.y);
        }
    return c / (scale * scale);
}
)";
    ComPtr<ID3DBlob> vs, ps;
    Check(D3DCompile(kSource, sizeof(kSource) - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, &error), "D3DCompile(blit vs)");
    Check(D3DCompile(kSource, sizeof(kSource) - 1, nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, &error), "D3DCompile(blit ps)");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_r.blitRootSignature.Get();
    pd.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    pd.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    static LiveSwitch noCull("FM2_NO_CULL");
    if (noCull)
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
    pd.SampleDesc.Count = 1;
    Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.depthBlit)), "CreateGraphicsPipelineState(depth blit)");
    ComPtr<ID3DBlob> psColor;
    Check(D3DCompile(kSource, sizeof(kSource) - 1, nullptr, nullptr, nullptr, "psColor", "ps_5_0", 0, 0, &psColor, &error), "D3DCompile(blit psColor)");
    pd.PS = { psColor->GetBufferPointer(), psColor->GetBufferSize() };
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.colorBlit8)), "CreateGraphicsPipelineState(colour blit 8)");
    pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.colorBlit16)), "CreateGraphicsPipelineState(colour blit 16)");
    pd.RTVFormats[0] = DXGI_FORMAT_R10G10B10A2_UNORM;
    Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.colorBlit1010)), "CreateGraphicsPipelineState(colour blit 1010)");
    ComPtr<ID3DBlob> psBox;
    Check(D3DCompile(kSource, sizeof(kSource) - 1, nullptr, nullptr, nullptr, "psBox", "ps_5_0", 0, 0, &psBox, &error), "D3DCompile(blit psBox)");
    pd.PS = { psBox->GetBufferPointer(), psBox->GetBufferSize() };
    pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.boxBlit16)), "CreateGraphicsPipelineState(box blit 16)");
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.boxBlit8)), "CreateGraphicsPipelineState(box blit 8)");
    pd.PS = { psColor->GetBufferPointer(), psColor->GetBufferSize() };
    pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    // The same passes reading a multisampled surface, for each supported sample count (the graphics options
    // can change it while the game runs): depth takes sample 0, colour averages all samples.
    for (uint32_t samples = 2; samples <= 8; samples *= 2)
    {
        if (SupportedMsaa(samples) != samples)
            continue;
        const std::string msSource = "#define SAMPLES " + std::to_string(samples) + R"(
Texture2DMS<float, SAMPLES> depthMs : register(t0);
Texture2DMS<float4, SAMPLES> colorMs : register(t0);
cbuffer Blit : register(b0) { float scale; uint swapRB; uint clampDest; float destMin; float destMax; };
float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float ps(float4 pos : SV_Position) : SV_Target
{
    return depthMs.Load(int2(pos.xy), 0);
}
float4 psColor(float4 pos : SV_Position) : SV_Target
{
    float4 c = 0;
    [unroll] for (int i = 0; i < SAMPLES; i++)
        c += colorMs.Load(int2(pos.xy), i);
    c = c / SAMPLES * scale;
    if (clampDest) c = clamp(c, destMin, destMax);
    return swapRB ? c.bgra : c;
}
)";
        ComPtr<ID3DBlob> msVs, msPs, msColor;
        Check(D3DCompile(msSource.data(), msSource.size(), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &msVs, &error), "D3DCompile(blit ms vs)");
        Check(D3DCompile(msSource.data(), msSource.size(), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &msPs, &error), "D3DCompile(blit ms depth)");
        Check(D3DCompile(msSource.data(), msSource.size(), nullptr, nullptr, nullptr, "psColor", "ps_5_0", 0, 0, &msColor, &error), "D3DCompile(blit ms colour)");
        pd.VS = { msVs->GetBufferPointer(), msVs->GetBufferSize() };
        pd.PS = { msPs->GetBufferPointer(), msPs->GetBufferSize() };
        pd.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
        Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.depthBlitMs[samples])), "CreateGraphicsPipelineState(depth blit ms)");
        pd.PS = { msColor->GetBufferPointer(), msColor->GetBufferSize() };
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.colorBlitMs8[samples])), "CreateGraphicsPipelineState(colour blit ms 8)");
        pd.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_r.colorBlitMs16[samples])), "CreateGraphicsPipelineState(colour blit ms 16)");
    }

    // Depth resolves as the guest's D24S8 words read as 8888 (ResolvedTexture::bytes): depth (t0) and stencil (t1).
    D3D12_DESCRIPTOR_RANGE bytesRange = range;
    bytesRange.NumDescriptors = 2;
    params[0].DescriptorTable.pDescriptorRanges = &bytesRange;
    blob.Reset();
    error.Reset();
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        Fatal("renderer: bytes blit root signature: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
    Check(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_r.bytesRootSignature)),
        "CreateRootSignature(bytes blit)");
    // floatDepth (the swapRB slot): the guest buffer is D24FS8, its depth a 20e4 float.
    const std::string bytesBody = R"(
#ifdef SAMPLES
Texture2DMS<float, SAMPLES> depthTex : register(t0);
Texture2DMS<uint2, SAMPLES> stencilTex : register(t1);
#define LOAD(t, p) t.Load(p, 0)
#else
Texture2D<float> depthTex : register(t0);
Texture2D<uint2> stencilTex : register(t1);
#define LOAD(t, p) t.Load(int3(p, 0))
#endif
cbuffer Blit : register(b0) { float scale; uint floatDepth; uint clampDest; float destMin; float destMax; };
float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
uint Depth24(float d)
{
    d = saturate(d);
    if (!floatDepth)
        return uint(round(d * 16777215.0));
    if (d < exp2(-14.0))
        return min(uint(d * exp2(34.0)), 0xFFFFFu);
    const int e = int(floor(log2(d)));
    return (uint(e + 15) << 20) | min(uint((d / exp2(float(e)) - 1.0) * 1048576.0), 0xFFFFFu);
}
float4 ps(float4 pos : SV_Position) : SV_Target
{
    const int2 p = int2(pos.xy);
    const uint d = Depth24(LOAD(depthTex, p)), s = LOAD(stencilTex, p).g;
    return float4(s, d & 255, (d >> 8) & 255, d >> 16) / 255.0;
}
)";
    pd.pRootSignature = g_r.bytesRootSignature.Get();
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    for (uint32_t samples = 1; samples <= 8; samples *= 2)
    {
        if (SupportedMsaa(samples) != samples)
            continue;
        const std::string bytesSource = (samples > 1 ? "#define SAMPLES " + std::to_string(samples) + "\n" : std::string()) + bytesBody;
        ComPtr<ID3DBlob> bytesVs, bytesPs;
        Check(D3DCompile(bytesSource.data(), bytesSource.size(), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &bytesVs, &error), "D3DCompile(bytes blit vs)");
        Check(D3DCompile(bytesSource.data(), bytesSource.size(), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &bytesPs, &error), "D3DCompile(bytes blit ps)");
        pd.VS = { bytesVs->GetBufferPointer(), bytesVs->GetBufferSize() };
        pd.PS = { bytesPs->GetBufferPointer(), bytesPs->GetBufferSize() };
        Check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(samples > 1 ? &g_r.depthBytesBlitMs[samples] : &g_r.depthBytesBlit)),
            "CreateGraphicsPipelineState(depth bytes blit)");
    }
}

void InitPipelineLibrary(ID3D12Device* device);

void Init()
{
    g_r.device = RenderDevice();
    // NGX at device creation: initialised later, mid-frame, DLSS reports itself unavailable
    // (feature init result FAIL_PlatformError), though the same call works here.
    if (GetSettings().upscaler == Settings::Upscaler::Dlss)
        DlssInit(g_r.device);
    g_r.queue = RenderQueue();
    auto* d = g_r.device;

    // Root signature: b0, b1 root CBVs; one table t0-t32; four static samplers.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 2; // t0 upload ring, t1 guest memory
    D3D12_DESCRIPTOR_RANGE bindless[2]{};
    for (UINT i = 0; i < 2; i++)
    {
        // 2D textures in space1, cubes in space2, over the same descriptors.
        bindless[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        bindless[i].NumDescriptors = kBindless;
        bindless[i].RegisterSpace = 1 + i;
        bindless[i].OffsetInDescriptorsFromTableStart = 0;
    }
    D3D12_ROOT_PARAMETER params[6]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 2;
    params[3].DescriptorTable.pDescriptorRanges = bindless;
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC samplers[4]{};
    const D3D12_FILTER filters[4] = { D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_FILTER_MIN_MAG_MIP_POINT,
        D3D12_FILTER_MIN_MAG_MIP_POINT };
    const D3D12_TEXTURE_ADDRESS_MODE modes[4] = { D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_WRAP };
    for (UINT i = 0; i < 4; i++)
    {
        samplers[i].Filter = filters[i];
        // Wrapping linear filtering (surface textures: road, ground) is anisotropic: plain
        // trilinear picks blurred levels at grazing angles (blotchy asphalt). Not the clamped
        // sampler: it also reads shadow maps and other render targets, where averaging depth
        // over a long footprint breaks the shadows (black patches, glitchy car shadows). The
        // level is the player's setting (settings.ini anisotropy, 16 by default; 0 is trilinear).
        static LiveSwitch noAniso("FM2_NO_ANISO"); // A/B
        // Hyper (gpu/hyper.h): capped by the preset (2x costs about what trilinear does; 16x ~2 ms more at 720p on a Vega iGPU).
        const uint32_t anisotropy = std::min(GetSettings().anisotropy, HyperAnisotropyCap());
        if (filters[i] == D3D12_FILTER_MIN_MAG_MIP_LINEAR && modes[i] == D3D12_TEXTURE_ADDRESS_MODE_WRAP && !noAniso && anisotropy >= 2)
        {
            samplers[i].Filter = D3D12_FILTER_ANISOTROPIC;
            samplers[i].MaxAnisotropy = anisotropy;
        }
        // Measurement (REGPU_MEASURE_BILINEAR=1): the wrapping sampler without mip blending (bilinear, nearest mip).
        if (i == 0 && getenv("REGPU_MEASURE_BILINEAR"))
            samplers[i].Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, samplers[i].MaxAnisotropy = 0;
        samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = modes[i];
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = i;
        samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // The samplers sit in a descriptor table, not static samplers: the fetch helper indexes them by the
    // fetch's mode (one sample instruction instead of a branch to each of four), and a shader can't index
    // static samplers.
    D3D12_DESCRIPTOR_RANGE samplerRange{};
    samplerRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    samplerRange.NumDescriptors = 4;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable.NumDescriptorRanges = 1;
    params[4].DescriptorTable.pDescriptorRanges = &samplerRange;
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    {
        D3D12_DESCRIPTOR_HEAP_DESC sh{};
        sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        sh.NumDescriptors = 4;
        sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(d->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&g_r.samplerHeap)), "CreateDescriptorHeap(samplers)");
        const UINT stride = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (UINT i = 0; i < 4; i++)
        {
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = samplers[i].Filter;
            sd.AddressU = samplers[i].AddressU;
            sd.AddressV = samplers[i].AddressV;
            sd.AddressW = samplers[i].AddressW;
            sd.MaxAnisotropy = samplers[i].MaxAnisotropy;
            sd.ComparisonFunc = samplers[i].ComparisonFunc;
            sd.MaxLOD = samplers[i].MaxLOD;
            D3D12_CPU_DESCRIPTOR_HANDLE h = g_r.samplerHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += size_t(i) * stride;
            d->CreateSampler(&sd, h);
            if (filters[i] == D3D12_FILTER_MIN_MAG_MIP_LINEAR && modes[i] == D3D12_TEXTURE_ADDRESS_MODE_WRAP)
                g_filteredSampler = sd, g_filteredSamplerHandle = h; // (the graphics options change its level)
        }
    }
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 5;
    rs.pParameters = params;
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        Fatal("renderer: root signature: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
    Check(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_r.rootSignature)), "CreateRootSignature");
    // Motion-vector pipelines: the same plus b2, last frame's vertex constants of the draw.
    params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[5].Descriptor.ShaderRegister = 2;
    params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    rs.NumParameters = 6;
    blob.Reset();
    error.Reset();
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        Fatal("renderer: motion root signature: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
    Check(d->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_r.motionRootSignature)),
        "CreateRootSignature(motion)");

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kBindlessBase + kBindless;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Check(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_r.srvHeap)), "CreateDescriptorHeap(srv)");
    g_r.srvStride = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    hd.NumDescriptors = 2 + 2 * kFrames; // null 2D, null cube, per frame: ring and guest-memory raw views
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    Check(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_r.stagingHeap)), "CreateDescriptorHeap(staging)");
    hd.NumDescriptors = 1;
    D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
    nullSrv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullSrv.Texture2D.MipLevels = 1;
    d->CreateShaderResourceView(nullptr, &nullSrv, Cpu(g_r.stagingHeap.Get(), 0, g_r.srvStride));
    nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    nullSrv.TextureCube.MipLevels = 1;
    d->CreateShaderResourceView(nullptr, &nullSrv, Cpu(g_r.stagingHeap.Get(), 1, g_r.srvStride));
    d->CopyDescriptorsSimple(2, Cpu(g_r.srvHeap.Get(), kBindlessBase, g_r.srvStride), Cpu(g_r.stagingHeap.Get(), 0, g_r.srvStride),
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    InitPipelineLibrary(d);
    // Guest physical memory for the GPU, in place: vertex fetches read it
    // without copies.
    ComPtr<ID3D12Device13> d13;
    // FM2_NO_GUEST_HEAP=1 maps nothing: vertex data is copied (A/B: whether the CPU's own reads of guest
    // memory slow down once it is shared with the GPU on a given driver).
    const bool noGuestHeap = getenv("FM2_NO_GUEST_HEAP") != nullptr;
    HRESULT hr = noGuestHeap || getenv("FM2_FORCE_DEVICE3") ? E_NOINTERFACE : d->QueryInterface(IID_PPV_ARGS(&d13)); // (FM2_FORCE_DEVICE3: test the fallback)
    if (SUCCEEDED(hr))
        hr = d13->OpenExistingHeapFromFileMapping(PhysicalSection(), IID_PPV_ARGS(&g_r.physicalHeap));
    if (FAILED(hr) && d13)
    {
        Log("renderer: OpenExistingHeapFromFileMapping failed %08X; trying the view address", unsigned(hr));
        hr = d13->OpenExistingHeapFromAddress1(GuestPtr(0xA0000000), 0x20000000, IID_PPV_ARGS(&g_r.physicalHeap));
    }
    // Older runtimes (Windows 10, older drivers) have no ID3D12Device13, but ID3D12Device3 (Windows 10
    // 1709+) opens a heap over the whole allocation an address is in: the 512 MB view of guest
    // physical memory at 0xA0000000 is exactly that. The self-test below checks the GPU sees it.
    if (FAILED(hr) && !d13 && !noGuestHeap)
    {
        ComPtr<ID3D12Device3> d3;
        if (SUCCEEDED(hr = d->QueryInterface(IID_PPV_ARGS(&d3))))
            hr = d3->OpenExistingHeapFromAddress(GuestPtr(0xA0000000), IID_PPV_ARGS(&g_r.physicalHeap));
        if (SUCCEEDED(hr))
            Log("renderer: guest memory opened through ID3D12Device3 (no ID3D12Device13), %llu MB",
                (unsigned long long)(g_r.physicalHeap->GetDesc().SizeInBytes >> 20));
        else
            Log("renderer: mapping guest memory: no ID3D12Device13, and ID3D12Device3 failed %08X", unsigned(hr));
    }
    else if (FAILED(hr))
        Log("renderer: mapping guest memory: OpenExistingHeapFromAddress1 failed %08X", unsigned(hr));
    if (SUCCEEDED(hr))
    {
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = g_r.physicalHeap->GetDesc().SizeInBytes;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        if (FAILED(hr = d->CreatePlacedResource(g_r.physicalHeap.Get(), 0, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_r.physical))))
        {
            Log("renderer: placing the guest memory buffer failed %08X", unsigned(hr));
            g_r.physical.Reset();
        }
    }
    // The calls can succeed on a driver that doesn't alias the memory (vkd3d-proton on RADV, the
    // Steam Deck: no text, no car bodies): test it. FM2_NO_HEAP_SELFTEST=1 trusts the mapping (A/B).
    if (g_r.physical && !getenv("FM2_NO_HEAP_SELFTEST") && !PhysicalHeapAliasesGuest(d, g_r.physical.Get()))
    {
        Log("renderer: the GPU does not see guest memory through the mapped heap; vertex data is copied instead");
        g_r.physical.Reset();
        g_r.physicalHeap.Reset();
    }
    Log("renderer: guest memory %s", g_r.physical ? "mapped for the GPU (zero-copy vertex fetch)" : "not mappable; vertex data is copied");
    // For the launcher's "Reduced performance" warning: what this PC actually got.
    if (FILE* f = _wfopen((UserDir() / "zero_copy.txt").c_str(), L"w"))
    {
        fputs(g_r.physical ? "1" : "0", f);
        fclose(f);
    }

    // Views for the EDRAM surfaces (created on first use).
    hd.NumDescriptors = kMaxSurfaces;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    Check(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_r.rtvHeap)), "CreateDescriptorHeap(rtv)");
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    Check(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_r.dsvHeap)), "CreateDescriptorHeap(dsv)");
    hd.NumDescriptors = 1;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    Check(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_r.blitRtvHeap)), "CreateDescriptorHeap(blit rtv)");
    InitDepthBlit();
    g_r.readback = CreateBuffer(UINT64((OutputWidth() * 4 + 255) & ~255u) * OutputHeight(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    kRingSize = (getenv("FM2_RING_MB") ? std::clamp<UINT64>(UINT64(atoi(getenv("FM2_RING_MB"))), 16, 2048) : g_r.physical && !getenv("FM2_NO_DIRECT_FETCH") ? 128 : 384) << 20;
    Log("renderer: upload ring %llu MB per frame", (unsigned long long)(kRingSize >> 20));
    // GPU upload heaps (OPTIONS16; true only with resizable BAR / Smart Access Memory on): the upload ring can live
    // in VRAM. A second ring per frame slot is made there for the live switch FM2_GPU_UPLOAD_RING
    // (FM2_NO_GPU_UPLOAD_RING=1: not made).
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS16 o16{};
        const bool queried = SUCCEEDED(d->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &o16, sizeof(o16)));
        g_gpuUploadHeap = queried && o16.GPUUploadHeapSupported;
        Log("renderer: GPU upload heaps %s", !queried ? "unknown (OPTIONS16 not reported)" : g_gpuUploadHeap ? "supported (resizable BAR on)" : "not supported");
        // The launcher's "Upload ring in VRAM" (vram_upload_ring=1) starts with the switch on.
        if (GetSettings().vramUploadRing && !getenv("FM2_GPU_UPLOAD_RING"))
            _putenv("FM2_GPU_UPLOAD_RING=1");
        if (getenv("FM2_NO_GPU_UPLOAD_RING"))
            g_gpuUploadHeap = false;
    }
    for (UINT i = 0; i < kFrames; i++)
    {
        FrameResources& f = g_r.frames[i];
        Check(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.allocator)), "CreateCommandAllocator");
        const UINT64 tail = UploadStickyReserve(kRingSize);
        f.ring = CreateBuffer(kRingSize + tail, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        f.ring->Map(0, nullptr, reinterpret_cast<void**>(&f.ringCpu));
        f.ringSize = kRingSize;
        f.ringTail = tail;
        f.ringGen++;
        if (g_gpuUploadHeap && !(f.ringAlt = CreateGpuUploadRing(kRingSize + tail, f.ringAltCpu)))
            g_gpuUploadHeap = false;
        f.ringAltSize = f.ringAlt ? kRingSize : 0;
        f.ringAltTail = f.ringAlt ? tail : 0;
        f.descriptorBase = i * kDescriptorsPerFrame;
    }
    Check(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_r.frames[0].allocator.Get(), nullptr, IID_PPV_ARGS(&g_r.realList)),
        "CreateCommandList");
    g_r.realList->Close();
    g_r.recorder.Init(g_r.realList.Get());
    g_mainContext.list = &g_r.recorder;
    Check(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_r.fence)), "CreateFence");
    g_r.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    PresenterUseRenderer();
    g_r.ok = true;
    Log("renderer: D3D12 renderer ready");
}

double g_gpuWaitSeconds = 0; // CP thread blocked on the host GPU (frame resources)

FrameResources& Frame() { return g_r.frames[g_r.frameIndex]; }
// Asynchronous frame end (from FM3-ReGPU's regpu-async-present): the frame's list is closed and submitted, and
// the present and fence queued, on the command-list replay thread, so the draw thread no longer waits for the
// replay at every swap. g_asyncFrameEnded: the next frame starts in a pool list (BeginFrameIfNeeded).
// g_asyncEndPending: queued and not yet run; other submissions wait for it first (FlushAsyncFrameEnd), so the
// queue order and the fence values stay as they were. FM2_SYNC_PRESENT=1 (live): the old frame end.
bool g_asyncFrameEnded = false;
std::atomic<bool> g_asyncEndPending{ false };
thread_local bool t_inAsyncEnd = false;
ID3D12GraphicsCommandList* AcquireList();
void FlushAsyncFrameEnd()
{
    if (!t_inAsyncEnd && g_asyncEndPending.load(std::memory_order_acquire))
        g_r.recorder.Real();
}

void TransitionColor(D3D12_RESOURCE_STATES to);

// Gets (creating on first use) the host surface for an EDRAM base.
bool TemporalInit();
void BeginTemporalFrame();

Renderer::Surface& GetSurface(bool depth, uint32_t base)
{
    std::lock_guard surfaceLock(g_surfaceMutex);
    auto& map = depth ? g_r.depthSurfaces : g_r.colorSurfaces;
    if (auto it = map.find(base); it != map.end())
        return it->second;
    if (map.size() >= kMaxSurfaces)
        return map.begin()->second; // out of views: share one (should not happen)
    Renderer::Surface& s = map[base];
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = OutputWidth();
    td.Height = OutputHeight();
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.SampleDesc.Count = g_msaa;
    D3D12_CLEAR_VALUE cv{};
    const UINT index = UINT(map.size() - 1);
    if (depth)
    {
        td.Format = DXGI_FORMAT_R32G8X24_TYPELESS; // float depth (the title uses D24FS8, reverse-Z); typeless for resolves
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        cv.DepthStencil.Depth = 1.0f;
        Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                  IID_PPV_ARGS(&s.resource)),
            "CreateCommittedResource(depth surface)"); CountCreate("depth surface");
        s.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        s.view = g_r.dsvHeap->GetCPUDescriptorHandleForHeapStart();
        s.view.ptr += SIZE_T(index) * g_r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
        dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dsvDesc.ViewDimension = g_msaa > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        C().list->CreateDepthStencilView(g_r.device, s.resource.Get(), dsvDesc, s.view); // in order with the recorded commands
    }
    else
    {
        td.Format = kColorFormat;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        // Measurement: REGPU_MEASURE_COLOR_UAV=1 also allows unordered access on the EDRAM colour surfaces, which turns off AMD's
        // colour compression (DCC), so a resolve's transition to shader-readable no longer decompresses the whole surface.
        if (getenv("REGPU_MEASURE_COLOR_UAV"))
            td.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        cv.Format = td.Format;
        Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                  IID_PPV_ARGS(&s.resource)),
            "CreateCommittedResource(colour surface)"); CountCreate("colour surface");
        s.view = g_r.rtvHeap->GetCPUDescriptorHandleForHeapStart();
        s.view.ptr += SIZE_T(index) * g_r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        C().list->CreateRenderTargetView(g_r.device, s.resource.Get(), s.view); // in order with the recorded commands
    }
    Log("renderer: EDRAM %s surface at base %03X", depth ? "depth" : "colour", base);
    return s;
}

// Binds the surfaces for the current RB_COLOR_INFO / RB_DEPTH_INFO bases
// (the list must be open).
FrameResources& Frame();

void PassMark(const char* fmt, uint32_t a, uint32_t b)
{
    if (!g_gpuPasses || !g_passQueries || !C().list)
        return;
    const UINT frameIndex = UINT(&Frame() - g_r.frames);
    auto& marks = g_passMarks[frameIndex];
    if (marks.size() >= kPassMarks)
        return;
    if (!marks.empty())
        marks.back().draws = g_passDraws;
    g_passDraws = 0;
    PassMarkInfo m{};
    // Hyper's pass labels: the phase (scene = drawn at the scene scale before the upscale, post = after it at full
    // size) and the surface's width in game pixels, so each pass's cost can be put down to what it is.
    char what[sizeof(m.label)];
    snprintf(what, sizeof(what), fmt, a, b);
    snprintf(m.label, sizeof(m.label), "%s w%-4u %s", g_scenePhase ? "scene" : "post ", gpureg::Get(0x2000 /* RB_SURFACE_INFO */) & 0x3FFF, what);
    C().list->EndQuery(g_passQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * kPassMarks + UINT(marks.size()));
    marks.push_back(m);
}

void SelectSurfaces(bool force)
{
    const uint32_t colorBase = gpureg::Get(RB_COLOR_INFO) & 0xFFF, depthBase = gpureg::Get(RB_DEPTH_INFO) & 0xFFF;
    if (!force && colorBase == C().colorBase && depthBase == C().depthBase)
        return;
    if (C().colorBase != ~0u && !C().worker) // (workers leave surfaces as render targets)
        g_r.colorSurfaces[C().colorBase].state = C().colorState;
    Renderer::Surface& c = GetSurface(false, colorBase);
    Renderer::Surface& z = GetSurface(true, depthBase);
    C().color = c.resource;
    C().colorState = c.state;
    C().rtv = c.view;
    C().depth = z.resource;
    C().dsv = z.view;
    C().colorBase = colorBase;
    C().depthBase = depthBase;
    PassMark("pass colour %03X depth %03X", colorBase, depthBase);
    TransitionColor(D3D12_RESOURCE_STATE_RENDER_TARGET);
    C().list->OMSetRenderTargets(1, &C().rtv, FALSE, &C().dsv);
    g_drawState.motionTargets = false;
}

// Bindless texture descriptors: one per (resource, format, dimension), kept
// while the texture is in use. Entries unused for a few frames (replaced or
// dropped textures) go back to the free list; their resources are released
// once the GPU is done with the frame that last used them.
UINT BindlessIndexLocked(ID3D12Resource* resource, DXGI_FORMAT format, bool cube);
LiveSwitch g_floatsViaStage("FM2_FLOATS_VIA_STAGE");

// The per-draw functions' switches, at namespace scope: as function-local statics each one checked
// its initialisation guard on every draw (dozens a draw).
LiveSwitch g_sw_FM2_ALL_BOOL_LOOP("FM2_ALL_BOOL_LOOP");
LiveSwitch g_sw_FM2_ALL_CONSTANTS("FM2_ALL_CONSTANTS");
LiveSwitch g_sw_FM2_ASYNC_SHADERS("FM2_ASYNC_SHADERS");
LiveSwitch g_sw_FM2_CAR_FLOATS_VIA_STAGE("FM2_CAR_FLOATS_VIA_STAGE");
LiveSwitch g_sw_FM2_CHECK_TEXTURES_ALWAYS("FM2_CHECK_TEXTURES_ALWAYS");
LiveSwitch g_sw_FM2_CLEAR_FETCH_TABLE("FM2_CLEAR_FETCH_TABLE");
LiveSwitch g_sw_FM2_CONSTANTS_BY_COUNT("FM2_CONSTANTS_BY_COUNT");
LiveSwitch g_sw_FM2_CONSTANTS_IN_RING("FM2_CONSTANTS_IN_RING");
LiveSwitch g_sw_FM2_DUMP_TEXTURES("FM2_DUMP_TEXTURES");
LiveSwitch g_sw_FM2_FULL_CONSTANT_BLOCKS("FM2_FULL_CONSTANT_BLOCKS");
LiveSwitch g_sw_FM2_FULL_TEXTURE_CLEAR("FM2_FULL_TEXTURE_CLEAR");
LiveSwitch g_sw_FM2_VF_TABLE_COPY("FM2_VF_TABLE_COPY");
LiveSwitch g_sw_FM2_NO_DIRECT_FETCH("FM2_NO_DIRECT_FETCH");
LiveSwitch g_sw_FM2_NO_DIRECT_INDEX("FM2_NO_DIRECT_INDEX");
LiveSwitch g_sw_FM2_NO_GPU_SWIZZLE("FM2_NO_GPU_SWIZZLE");
LiveSwitch g_sw_FM2_NO_HALF_PIXEL("FM2_NO_HALF_PIXEL");
LiveSwitch g_sw_FM2_NO_HUD_SQUEEZE("FM2_NO_HUD_SQUEEZE");
LiveSwitch g_sw_FM2_NO_INDEXED("FM2_NO_INDEXED");
LiveSwitch g_sw_FM2_NO_LIVE_CUBE("FM2_NO_LIVE_CUBE");
LiveSwitch g_sw_FM2_NO_MIPS("FM2_NO_MIPS");
LiveSwitch g_sw_FM2_NO_MSAA_SCALE("FM2_NO_MSAA_SCALE");
LiveSwitch g_sw_FM2_NO_NATIVE_BC("FM2_NO_NATIVE_BC");
LiveSwitch g_sw_FM2_NO_POLY_OFFSET("FM2_NO_POLY_OFFSET");
LiveSwitch g_sw_FM2_NO_RENDER("FM2_NO_RENDER");
LiveSwitch g_sw_FM2_NO_SHADER_SCAN("FM2_NO_SHADER_SCAN");
LiveSwitch g_sw_FM2_NO_STALE_RESOLVES("FM2_NO_STALE_RESOLVES");
LiveSwitch g_sw_FM2_NO_UPLOAD_STICKY("FM2_NO_UPLOAD_STICKY");
LiveSwitch g_sw_FM2_OLD_CLAMP("FM2_OLD_CLAMP");
LiveSwitch g_sw_FM2_TEXTURE_CHECK_EVERY4("FM2_TEXTURE_CHECK_EVERY4");
LiveSwitch g_sw_FM2_SHADER_COPY_ALWAYS("FM2_SHADER_COPY_ALWAYS");
// =1: one code buffer per stage, copied at every shader change, as before ShaderCodeCache (A/B).
LiveSwitch g_sw_FM2_SHADER_CODE_ONE_SLOT("FM2_SHADER_CODE_ONE_SLOT");
LiveSwitch g_shaderSetPerf("FM2_PERF");
// =1: DrawImpl asks for the pass size, scales and window scissor each time it needs them, and reads the
// camera clock on every draw, as before PassGeometry (A/B).
LiveSwitch g_sw_FM2_PASS_MATH_EACH("FM2_PASS_MATH_EACH");
LiveSwitch g_sw_FM2_TRACE_CAR_DRAWS("FM2_TRACE_CAR_DRAWS");
LiveSwitch g_sw_FM2_TRACE_DIRECT("FM2_TRACE_DIRECT");
LiveSwitch g_sw_FM2_TRACE_MIDSIZE("FM2_TRACE_MIDSIZE");
// FM2_PS_REUSE=1 (live): a draw whose pixel block matches this thread's last one binds it again (see DrawImpl).
// Off: on the FX it hit ~23% of draws but cost more than it saved (Timeline segment 1: 81 off, 79 on).
LiveSwitch g_sw_FM2_PS_REUSE("FM2_PS_REUSE");
// FM2_CONSTANT_REUSE_STATS (live): how often a draw's constants match the last draw's, logged every 5 s.
// (Counted with fetch_add, not Bump: Bump's plain add on the renderer thread would lose the workers' counts.)
LiveSwitch g_sw_FM2_CONSTANT_REUSE_STATS("FM2_CONSTANT_REUSE_STATS");
struct ConstantReuseStats
{
    std::atomic<uint32_t> draws{ 0 }, vsFloats{ 0 }, psTried{ 0 }, psKey{ 0 }, psFloats{ 0 }, psHits{ 0 };
    std::atomic<uint64_t> psBytesSaved{ 0 }; // ring bytes a reused block did not write
} g_constantReuse;
// Per-draw memo caches (A/B, =1 the old way): bindings rebuilt after every resolve, shader, pipeline and
// fetch-variant lookups through their maps alone, the texture slots' constants cleared up to the highest used one.
LiveSwitch g_sw_FM2_BINDING_EPOCH_STRICT("FM2_BINDING_EPOCH_STRICT");
LiveSwitch g_sw_FM2_SHADER_MAP_ONLY("FM2_SHADER_MAP_ONLY");
LiveSwitch g_sw_FM2_PIPELINE_MAP_ONLY("FM2_PIPELINE_MAP_ONLY");
LiveSwitch g_sw_FM2_VARIANT_MAP_ONLY("FM2_VARIANT_MAP_ONLY");
LiveSwitch g_sw_FM2_SLOT_CLEAR_ALL("FM2_SLOT_CLEAR_ALL");
LiveSwitch g_sw_FM2_NO_LOD_BIAS("FM2_NO_LOD_BIAS");
// FM2_CP_MEMO_STATS=1: the memo caches' hits, all threads summed, logged by the renderer thread every 600 frames.
// Each thread reads the switch once a draw into a plain bool, so with it off a lookup pays no atomic load.
LiveSwitch g_sw_FM2_CP_MEMO_STATS("FM2_CP_MEMO_STATS");
struct CpMemoStats
{
    uint64_t shaderHit, shaderMiss, pipeHit, pipeMiss, variantHit, variantMiss, slotHit, slotRevived, slotEpochMiss, slotMiss;
};
constexpr size_t kMemoStatCount = sizeof(CpMemoStats) / sizeof(uint64_t);
thread_local CpMemoStats t_memoStats{};
thread_local bool t_memoOn = false;
thread_local uint64_t t_memoFlushFrame = 0;
std::atomic<uint64_t> g_memoTotals[kMemoStatCount];
inline void MemoStat(uint64_t& v)
{
    if (t_memoOn)
        v++;
}
// A temporal upscaler's scene: mips biased sharper by log2 of the scale (see the slot loop).
inline float LodShift()
{
    return g_temporal && g_sceneScale < 1.0f && !g_sw_FM2_NO_LOD_BIAS ? std::log2(g_sceneScale) : 0.0f;
}

LiveSwitch g_sw_FM2_UPLOAD_STATS("FM2_UPLOAD_STATS");
LiveSwitch g_sw_FM2_UPLOAD_STATS_EXACT("FM2_UPLOAD_STATS_EXACT");

// Repeated small vertex buffers (HUD, menus: same address, size and bytes every frame) are kept in a tail above
// each slot's ring (the resource is ringSize + ringTail; RingAlloc never reaches it) instead of being copied into
// the ring again each frame. A later frame of the same slot whose bytes are unchanged (memcmp against a CPU copy,
// so exact: the ring is write-combined) points the fetch at the old copy, through the same t0 view. Only the
// renderer thread uses the tail and it is only appended to, so no offset a draw of this frame holds is ever
// overwritten; it starts over at its slot's frame start, when that slot's last frame is done on the GPU
// (BeginFrameIfNeeded waits for it), and whenever the ring is made again. Vulkan copies in vk_draw.cpp, untouched.
// FM2_NO_UPLOAD_STICKY=1 (live, from the next frame): copy every frame, the ring made again at HEAD's size.
// FM2_UPLOAD_STICKY_MB: tail size. FM2_UPLOAD_STICKY_MIN_BYTES: only buffers this big or bigger use it.
// FM2_RING_SCRIBBLE zeroes only [0, ringUsed); with it on the tail is zeroed and started over each frame too.
constexpr uint32_t kStickyMaxBytes = 16 * 1024;
constexpr uint32_t kStickyTableBits = 14;
UINT64 UploadStickyReserve(UINT64 ringSize)
{
    static const UINT64 reserve = (getenv("FM2_UPLOAD_STICKY_MB") ? UINT64(std::clamp(atoi(getenv("FM2_UPLOAD_STICKY_MB")), 0, 512)) : 8ull) << 20;
    // Not on a small ring (FM2_RING_MB): the tail would cost more than a quarter on top. Not past kRingMax either.
    return g_sw_FM2_NO_UPLOAD_STICKY || reserve * 4 > ringSize || ringSize + reserve > kRingMax ? 0 : reserve;
}
struct UploadSticky
{
    struct Slot
    {
        uint32_t gen = 1;                    // copies made under another gen are gone
        uint32_t ringGen = ~0u;              // the ring the tail is in
        UINT64 base = 0, size = 0, used = 0; // the tail: [base, base + size) of the ring
        std::unique_ptr<uint8_t[]> shadow;   // what the tail holds, for the compare
    } slots[kFrames];
    struct Seen
    {
        uint64_t sample = 0, frame = ~0ull; // the last upload's sampled hash and frame
        uint32_t gen[kFrames]{};            // per slot: its tail copy's gen (valid when equal to the slot's)
        uint32_t at[kFrames]{};             // and where it is in the tail
    };
    // Direct-mapped by key, renderer thread only: no allocation or clearing on the CP thread. Another key taking
    // the entry resets it, so a copy is only ever found through its own key.
    struct Entry
    {
        uint64_t key = ~0ull; // (address << 32 | bytes); ~0 is never one (bytes <= kStickyMaxBytes)
        Seen seen;
    } table[1u << kStickyTableBits];
    Seen& Find(uint64_t key, bool& evicted)
    {
        Entry& e = table[(key * 0x9E3779B97F4A7C15ull) >> (64 - kStickyTableBits)];
        evicted = false;
        if (e.key != key)
        {
            evicted = e.key != ~0ull;
            e.key = key;
            e.seen = Seen{};
        }
        return e.seen;
    }
} g_sticky;

// At the frame start (the slot's last frame is done): start over when the ring or the tail moved, or the tail
// is mostly used (dropped copies are not reused).
void UploadStickyBeginFrame(FrameResources& f, UINT slot, bool scribble)
{
    UploadSticky::Slot& s = g_sticky.slots[slot];
    const UINT64 size = f.ringTail;
    const bool sameRing = s.ringGen == f.ringGen;
    if (scribble && sameRing && f.ringCpu && s.base + s.used <= f.ringSize + f.ringTail)
        memset(f.ringCpu + s.base, 0, size_t(s.used));
    if (scribble || !sameRing || s.base != f.ringSize || s.size != size || s.used > size / 4 * 3)
    {
        if (++s.gen == 0)
            s.gen = 1;
        s.ringGen = f.ringGen;
        s.base = f.ringSize;
        s.used = 0;
        if (s.size != size)
        {
            s.size = size;
            s.shadow.reset(size ? new uint8_t[size_t(size)] : nullptr);
        }
    }
}

// FM2_UPLOAD_STATS (live): every 2 s, the renderer thread's vertex uploads per frame: calls, same-frame hits,
// copies and their KB, KB that repeat a recent frame's (same address, size and sampled hash: what the tail can
// keep), tail hits, KB put in the tail, cycles per KB copied vs compared, and keys that took another key's table entry.
// FM2_UPLOAD_STATS_EXACT keeps a CPU copy of each upload to count exact repeats, and same-frame hits whose bytes
// changed under the sampled hash (slow: not for fps runs).
struct UploadStats
{
    uint64_t frames = 0, lastFrame = ~0ull;
    uint64_t calls = 0, frameHits = 0, copies = 0, copyBytes = 0, repeats = 0, repeatBytes = 0;
    uint64_t tailHits = 0, tailBytes = 0, promotedBytes = 0, evicted = 0;
    uint64_t copyCycles = 0, compareCycles = 0, compareBytes = 0;
    uint64_t exactRepeatBytes = 0, staleHits = 0;
    std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> last; // key -> frame, sample of its last upload
    std::unordered_map<uint64_t, std::vector<uint8_t>> bytes;           // _EXACT: key -> its last upload
    std::chrono::steady_clock::time_point logged = std::chrono::steady_clock::now();
} g_uploadStats;

UploadStats& UploadStatsTick()
{
    UploadStats& s = g_uploadStats;
    if (s.lastFrame == g_r.frame)
        return s;
    s.lastFrame = g_r.frame;
    if (const auto now = std::chrono::steady_clock::now(); s.frames && now - s.logged >= std::chrono::seconds(2))
    {
        const double n = double(s.frames);
        Log("upload stats: per frame (%llu): %.0f calls, %.0f same-frame hits, %.0f copies %.1f KB (%.0f %.1f KB repeat a recent frame, "
            "%.1f KB exactly), %.0f tail hits %.1f KB, %.1f KB into the tail, %.0f table evictions; copy %.0f, compare %.0f cycles/KB; %.1f stale hits",
            (unsigned long long)s.frames, s.calls / n, s.frameHits / n, s.copies / n, s.copyBytes / n / 1024, s.repeats / n,
            s.repeatBytes / n / 1024, s.exactRepeatBytes / n / 1024, s.tailHits / n, s.tailBytes / n / 1024, s.promotedBytes / n / 1024,
            s.evicted / n, double(s.copyCycles) * 1024 / double(std::max<uint64_t>(s.copyBytes, 1)),
            double(s.compareCycles) * 1024 / double(std::max<uint64_t>(s.compareBytes, 1)), s.staleHits / n);
        s.frames = s.calls = s.frameHits = s.copies = s.copyBytes = s.repeats = s.repeatBytes = 0;
        s.tailHits = s.tailBytes = s.promotedBytes = s.evicted = s.copyCycles = s.compareCycles = s.compareBytes = 0;
        s.exactRepeatBytes = s.staleHits = 0;
        s.logged = now;
        if (s.last.size() > (1u << 16))
            s.last.clear(), s.bytes.clear();
    }
    s.frames++;
    return s;
}

// An upload that took bytes from the guest (a ring copy or a tail hit).
void UploadStatsUpload(UploadStats& s, uint64_t key, const uint8_t* src, uint32_t bytes, uint64_t sample)
{
    auto& last = s.last[key];
    if (last.first != 0 && last.first != g_r.frame && last.first + kFrames >= g_r.frame && last.second == sample)
        s.repeats++, s.repeatBytes += bytes;
    last = { g_r.frame, sample };
    if (g_sw_FM2_UPLOAD_STATS_EXACT)
    {
        auto& b = s.bytes[key];
        if (b.size() == bytes && memcmp(b.data(), src, bytes) == 0)
            s.exactRepeatBytes += bytes;
        b.assign(src, src + bytes);
    }
}

// A same-frame hit: with _EXACT, did the bytes change since the copy it reuses (missed by the sampled hash)?
void UploadStatsHit(UploadStats& s, uint64_t key, const uint8_t* src, uint32_t bytes)
{
    s.frameHits++;
    if (g_sw_FM2_UPLOAD_STATS_EXACT)
        if (auto it = s.bytes.find(key); it != s.bytes.end() && it->second.size() == bytes && memcmp(it->second.data(), src, bytes) != 0)
            s.staleHits++;
}

// The fetch constant's sampling mode as the shader reads it (tinfo.x): sampler (bits 0-1: 0 linear wrap, 1 linear clamp,
// 2 point clamp, 3 point wrap), exponent adjust (8-13), border (16-17), one-axis clamp (18-19), mirror (20-23). Built
// from the fetch dwords alone, so Hyper's per-pipeline fetch variants can read it before the draw's constants exist.
uint32_t FetchModeBits(const TextureFetch& fetch)
{
    // Clamp X and Y (dword 0 bits 10-12, 13-15): 0 wrap, 1 mirrored repeat, 2 and up clamp,
    // the odd ones mirrored once first. Filter: dword 3 bits 19-20 (mag): 0 point. With only one
    // axis clamped (kerbs: clamped across, repeating along) the wrapping sampler is used and the
    // shader clamps that axis (bits 18, 19). The shader mirrors first (bits 20, 21 repeat; 22, 23
    // once): the telemetry's car diagram draws its symmetric parts mirrored, which clamped smeared
    // the edge column across the other half (report #26). A mirrored axis is still clamped after
    // the fold: wrapped, the filter blended the opposite edge in, a line down menu images.
    const uint32_t clampX = (fetch.dwords[0] >> 10) & 7, clampY = (fetch.dwords[0] >> 13) & 7;
    LiveSwitch &oldClamp = g_sw_FM2_OLD_CLAMP; // A/B: X's mode for both axes (before the kerb fix)
    static LiveSwitch noMirror("FM2_NO_TEXTURE_MIRROR"); // A/B: mirrored modes clamped only
    const bool clamp = oldClamp ? clampX != 0 : clampX != 0 && clampY != 0;
    const bool point = ((fetch.dwords[3] >> 19) & 3) == 0;
    uint32_t x = (point ? (clamp ? 2 : 3) : (clamp ? 1 : 0)) | ((uint32_t(fetch.ExpAdjust()) & 0x3F) << 8);
    if (!clamp && !oldClamp)
        x |= (clampX ? 1u << 18 : 0u) | (clampY ? 1u << 19 : 0u);
    if (!oldClamp && !noMirror)
        x |= (clampX == 1 ? 1u << 20 : 0u) | (clampY == 1 ? 1u << 21 : 0u) | (clampX >= 3 && (clampX & 1) ? 1u << 22 : 0u) |
            (clampY >= 3 && (clampY & 1) ? 1u << 23 : 0u);
    // Clamp to border on both axes (modes 6, 7): the shader returns the border colour
    // outside the image (dword 5 bits 0-1: 1 white, else black).
    if (clampX >= 6 && clampY >= 6)
        x |= (1u << 16) | ((fetch.dwords[5] & 3) == 1 ? 1u << 17 : 0u);
    return x;
}

// Each thread remembers this frame's descriptors (eviction only takes ones unused for frames).
UINT BindlessIndex(ID3D12Resource* resource, DXGI_FORMAT format, bool cube)
{
    const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(resource)) << 8 ^ uint64_t(format) << 1 ^ uint64_t(cube);
    thread_local FrameMap<UINT> known;
    if (const UINT* index = known.Find(key, g_r.frame))
        return *index;
    std::lock_guard textureLock(g_textureMutex);
    const UINT index = BindlessIndexLocked(resource, format, cube);
    known.Put(key, g_r.frame, index);
    return index;
}

UINT BindlessIndexLocked(ID3D12Resource* resource, DXGI_FORMAT format, bool cube)
{
    const uint64_t key = uint64_t(reinterpret_cast<uintptr_t>(resource)) << 8 ^ uint64_t(format) << 1 ^ uint64_t(cube);
    auto it = g_r.bindless.find(key);
    if (it != g_r.bindless.end())
    {
        it->second.lastFrame = g_r.frame;
        return it->second.index;
    }
    UINT index;
    if (!g_r.bindlessFree.empty())
    {
        index = g_r.bindlessFree.back();
        g_r.bindlessFree.pop_back();
    }
    else if (g_r.bindlessNext < kBindless)
        index = g_r.bindlessNext++;
    else
        return cube ? 1u : 0u; // full: draw with a null texture
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.Shader4ComponentMapping = format == DXGI_FORMAT_BC4_UNORM
        ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, 0) // DXT5A: its one channel in all four
        : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (cube)
    {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srv.TextureCube.MipLevels = UINT(-1);
    }
    else
    {
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = UINT(-1); // all levels (resolved mip chains)
    }
    g_r.device->CreateShaderResourceView(resource, &srv, Cpu(g_r.srvHeap.Get(), kBindlessBase + index, g_r.srvStride));
    g_r.bindless[key] = { index, resource, g_r.frame };
    return index;
}

void EvictBindless()
{
    if (g_r.frame % 16 != 0)
        return;
    for (auto it = g_r.bindless.begin(); it != g_r.bindless.end();)
    {
        if (it->second.lastFrame + kFrames + 2 < g_r.frame)
        {
            Frame().garbage.push_back(std::move(it->second.resource));
            g_r.bindlessFree.push_back(it->second.index);
            it = g_r.bindless.erase(it);
        }
        else
            ++it;
    }
}

// The graphics options screen's change (RendererChangeSettings), taken at the start of a frame with the host GPU
// idle. The EDRAM surfaces (made at the output size and sample count on first use) are dropped and come back as
// the new settings say, as do the frame readback, the upscaler's images and the swap chain; resolved images take
// their new size at their next resolve, and the guest redraws every surface it uses each frame. A pipeline's sample
// count is fixed, so a new MSAA level builds them all again: what is drawn first, the rest a few at a time
// (RewarmPipelines), each loading from the pipeline library if it was ever built before. The old ones stay
// allocated: a build still running or a worker's cached pointer may name them, and the level rarely changes.
std::mutex g_settingsChangeMutex;
std::function<void(Settings&)> g_settingsChange;
std::vector<PipelineKey> g_rewarm;
extern std::atomic<int> g_pipelinesQueued; // jobs in the pipeline pool, queued or running
std::shared_ptr<PipelineEntry> EnsurePipeline(const CompiledShader& vs, const CompiledShader& ps, const PipelineKey& key);

void ApplySettingsChange()
{
    std::function<void(Settings&)> change;
    {
        std::lock_guard lock(g_settingsChangeMutex);
        change.swap(g_settingsChange);
    }
    if (!change || !g_r.ok)
        return;
    if (const UINT64 last = g_r.nextFence - 1; g_r.fence->GetCompletedValue() < last)
    {
        g_r.fence->SetEventOnCompletion(last, g_r.fenceEvent);
        WaitForSingleObject(g_r.fenceEvent, INFINITE);
    }
    Settings& st = GetSettings();
    const uint32_t oldW = st.width, oldH = st.height, oldOutW = OutputWidth(), oldOutH = OutputHeight(), oldAniso = st.anisotropy;
    const bool oldFull = st.fullscreen;
    const Settings::Upscaler oldUpscaler = st.upscaler;
    change(st);
    st.ApplyUpscalerRules();
    if (st.upscaler != oldUpscaler)
    {
        g_upscale.reset = true; // a temporal upscaler starts without history
        static const char* names[] = { "off", "FSR 1", "FSR 3", "DLSS", "FSR 4" };
        Log("renderer: upscaler %s (live)", names[std::min<uint32_t>(uint32_t(st.upscaler), 4)]);
    }
    LoadOutputSize();
    const bool sized = st.width != oldW || st.height != oldH, outputSized = OutputWidth() != oldOutW || OutputHeight() != oldOutH;
    const uint32_t samples = SupportedMsaa(st.msaa);
    if (outputSized || samples != g_msaa)
    {
        // Released with this frame, not now: until the frame start rebinds (SelectSurfaces), commands
        // still name the old surfaces' views.
        {
            std::lock_guard surfaceLock(g_surfaceMutex);
            for (auto* map : { &g_r.colorSurfaces, &g_r.depthSurfaces })
            {
                for (auto& [base, s] : *map)
                    Frame().garbage.push_back(std::move(s.resource));
                map->clear();
            }
        }
        C().colorBase = C().depthBase = ~0u; // nothing bound: the frame start selects the new surfaces
        C().color.Reset();
        C().depth.Reset();
        g_upscale.reset = true;
    }
    if (outputSized)
    {
        g_r.readback = CreateBuffer(UINT64((OutputWidth() * 4 + 255) & ~255u) * OutputHeight(), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        g_upscale.depth.Reset();
        g_upscale.motion.Reset();
        g_upscale.reactive.Reset();
        g_upscale.renderWidth = g_upscale.renderHeight = 0;
        Log("renderer: output %ux%u (live)", OutputWidth(), OutputHeight());
    }
    if (sized)
    {
        PresenterResize(st.width, st.height);
        if (!st.fullscreen)
            PresenterSetWindowSize(st.width, st.height);
    }
    if (st.fullscreen != oldFull) // after the size: a window takes it
        PresenterSetFullscreen(st.fullscreen);
    if (samples != g_msaa)
    {
        static std::vector<std::shared_ptr<PipelineEntry>> retired;
        std::lock_guard shaderLock(g_shaderMutex);
        g_rewarm.clear();
        for (auto& [key, entry] : g_r.pipelines)
        {
            if (!(key.flags & 4))
                g_rewarm.push_back(key);
            retired.push_back(std::move(entry));
        }
        g_r.pipelines.clear();
        g_msaa = samples;
        g_pipelineGen++;
        Log("renderer: anti-aliasing %ux (live), %zu pipelines to build again", g_msaa, g_rewarm.size());
    }
    if (st.anisotropy != oldAniso && g_filteredSamplerHandle.ptr)
    {
        // (the GPU is idle and no draws are recording: the descriptor can be written in place)
        D3D12_SAMPLER_DESC sd = g_filteredSampler;
        sd.Filter = st.anisotropy >= 2 ? D3D12_FILTER_ANISOTROPIC : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd.MaxAnisotropy = st.anisotropy >= 2 ? st.anisotropy : 0;
        g_r.device->CreateSampler(&sd, g_filteredSamplerHandle);
        Log("renderer: texture filtering %u (live)", st.anisotropy);
    }
    SaveSettings();
}

// After a new MSAA level: pipelines the game built before, started a few a frame while the pool has room, so what a
// draw is waiting for never queues behind thousands of them.
void RewarmPipelines()
{
    if (g_rewarm.empty() || g_pipelinesQueued.load(std::memory_order_relaxed) >= 8)
        return;
    std::lock_guard shaderLock(g_shaderMutex);
    for (int started = 0; started < 8 && !g_rewarm.empty();)
    {
        const PipelineKey key = g_rewarm.back();
        g_rewarm.pop_back();
        if (g_r.pipelines.count(key))
            continue;
        const auto vs = g_r.shaders.find(key.vs), ps = g_r.shaders.find(key.ps);
        if (vs == g_r.shaders.end() || ps == g_r.shaders.end() || vs->second->state.load() != CompiledShader::Ready || ps->second->state.load() != CompiledShader::Ready)
            continue;
        EnsurePipeline(*vs->second, *ps->second, key);
        started++;
    }
}

// FM2_FLASH_WATCH (a test tool): the last kKeep pictures shown are kept at half size; a flash is some of the
// middle ones well above (or below) both ends, with the ends alike (a lasting change of scene is not one). The
// frames of one are written to out/flash and their brightness and saturation logged.
void HdrProbeReport(uint32_t event);
void FlashWatchRead(FrameResources& f)
{
    if (!f.watchPending || !f.watch)
        return;
    f.watchPending = false;
    const UINT pitch = (f.watchW * 4 + 255) & ~255u, dw = f.watchW / 2, dh = f.watchH / 2;
    uint8_t* data = nullptr;
    if (FAILED(f.watch->Map(0, nullptr, reinterpret_cast<void**>(&data))))
        return;
    std::vector<uint8_t> full(size_t(dw) * dh * 4);
    for (UINT y = 0; y < dh; y++)
    {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(data + size_t(y) * 2 * pitch);
        uint32_t* out = reinterpret_cast<uint32_t*>(&full[size_t(y) * dw * 4]);
        for (UINT x = 0; x < dw; x++)
            out[x] = row[x * 2] | 0xFF000000u;
    }
    const D3D12_RANGE none{ 0, 0 };
    f.watch->Unmap(0, &none);
    struct Seen { uint64_t frame; double mean, sat; std::vector<uint8_t> px; };
    static std::deque<Seen> ring;
    static uint32_t events = 0, quiet = 0;
    constexpr size_t kKeep = 14;
    uint64_t sum = 0, satSum = 0, n = 0;
    for (uint32_t y = 0; y < dh; y += 4)
        for (uint32_t x = 0; x < dw; x += 4, n++)
        {
            const uint8_t* px = &full[(size_t(y) * dw + x) * 4];
            sum += px[0] + px[1] + px[2];
            satSum += std::max({ px[0], px[1], px[2] }) - std::min({ px[0], px[1], px[2] });
        }
    ring.push_back(Seen{ f.watchFrame, double(sum) / (3 * n), double(satSum) / n, std::move(full) });
    if (ring.size() > kKeep)
        ring.pop_front();
    static uint32_t reads = 0;
    if (reads++ % 600 == 0)
        Log("flash: watching, frame %llu mean %.1f saturation %.1f", (unsigned long long)f.watchFrame, ring.back().mean, ring.back().sat);
    if (quiet)
        quiet--;
    if (ring.size() != kKeep || quiet || events >= 30)
        return;
    const double m0 = (ring[0].mean + ring[1].mean + ring[2].mean) / 3, m1 = (ring[kKeep - 1].mean + ring[kKeep - 2].mean) / 2;
    const double s0 = (ring[0].sat + ring[1].sat + ring[2].sat) / 3, s1 = (ring[kKeep - 1].sat + ring[kKeep - 2].sat) / 2;
    double top = 0, topSat = 0, low = 1e9;
    for (size_t i = 3; i + 2 < kKeep; i++)
        top = std::max(top, ring[i].mean), topSat = std::max(topSat, ring[i].sat), low = std::min(low, ring[i].mean);
    const double base = std::max(m0, m1), baseSat = std::max(s0, s1), floor = std::min(m0, m1);
    const bool alike = std::abs(m0 - m1) < 0.06 * base + 2;
    if (!alike || !(top > base * 1.10 + 3 || topSat > baseSat * 1.25 + 4 || low < floor * 0.88 - 3))
        return;
    events++;
    quiet = kKeep;
    std::string line;
    std::filesystem::create_directories("out/flash");
    for (const Seen& s : ring)
    {
        char t[48];
        snprintf(t, sizeof(t), " %.0f/%.0f", s.mean, s.sat);
        line += t;
        char name[96];
        snprintf(name, sizeof(name), "out/flash/e%02u_%07llu.png", events, (unsigned long long)s.frame);
        if (s.px.size() == size_t(dw) * dh * 4)
            WritePng(name, dw, dh, s.px);
    }
    Log("flash: event %u, frames %llu-%llu, mean/saturation:%s", events, (unsigned long long)ring.front().frame, (unsigned long long)ring.back().frame, line.c_str());
    HdrProbeReport(events);
}

// FM2_HDR_PROBE (a test tool, with FM2_FLASH_WATCH): the temporal upscaler's input and output of the last frames
// are kept at half size (half floats). When the flash watch sees a flash, each kept frame is logged (mean, largest
// value, values above the 7e3 range of 31.875, inf/nan) and written to out/flash as in_/out_ pictures.
struct HdrKept
{
    uint64_t frame = 0;
    UINT w[2]{}, h[2]{};
    std::vector<uint16_t> px[2]; // rgba
};
std::deque<HdrKept> g_hdrKept;

void HdrProbeRead(FrameResources& f)
{
    if (!f.probePending)
        return;
    f.probePending = false;
    HdrKept k;
    k.frame = f.probeFrame;
    for (int i = 0; i < 2; i++)
    {
        if (!f.probe[i])
            continue;
        const UINT pitch = (f.probeW[i] * 8 + 255) & ~255u;
        uint8_t* data = nullptr;
        if (FAILED(f.probe[i]->Map(0, nullptr, reinterpret_cast<void**>(&data))))
            continue;
        k.w[i] = f.probeW[i] / 2;
        k.h[i] = f.probeH[i] / 2;
        k.px[i].resize(size_t(k.w[i]) * k.h[i] * 4);
        for (UINT y = 0; y < k.h[i]; y++)
        {
            const uint64_t* row = reinterpret_cast<const uint64_t*>(data + size_t(y) * 2 * pitch);
            uint64_t* out = reinterpret_cast<uint64_t*>(&k.px[i][size_t(y) * k.w[i] * 4]);
            for (UINT x = 0; x < k.w[i]; x++)
                out[x] = row[x * 2];
        }
        const D3D12_RANGE none{ 0, 0 };
        f.probe[i]->Unmap(0, &none);
    }
    g_hdrKept.push_back(std::move(k));
    if (g_hdrKept.size() > 20)
        g_hdrKept.pop_front();
}

void HdrProbeReport(uint32_t event)
{
    auto value = [](uint16_t h) {
        const double v = (h & 0x7C00) ? (1.0 + (h & 1023) / 1024.0) * std::ldexp(1.0, int((h >> 10) & 31) - 15) : (h & 1023) / 1024.0 * std::ldexp(1.0, -14);
        return (h & 0x8000) ? -v : v;
    };
    for (const HdrKept& k : g_hdrKept)
    {
        std::string line;
        for (int i = 0; i < 2; i++)
        {
            if (k.px[i].empty())
                continue;
            double sum[3]{}, top = 0;
            uint64_t over = 0, odd = 0, negative = 0;
            std::vector<uint8_t> rgba(size_t(k.w[i]) * k.h[i] * 4);
            for (size_t n = 0, count = size_t(k.w[i]) * k.h[i]; n < count; n++)
            {
                for (int c = 0; c < 3; c++)
                {
                    const uint16_t h = k.px[i][n * 4 + c];
                    if ((h & 0x7C00) == 0x7C00)
                    {
                        odd++;
                        rgba[n * 4 + c] = 255;
                        continue;
                    }
                    const double v = value(h);
                    sum[c] += v;
                    top = std::max(top, v);
                    if (v > 32.0)
                        over++;
                    if (v < -0.001)
                        negative++;
                    rgba[n * 4 + c] = uint8_t(std::clamp(std::sqrt(std::max(v, 0.0) / 4.0), 0.0, 1.0) * 255.0); // 0..4, gamma 2
                }
                rgba[n * 4 + 3] = 255;
            }
            const double count = double(k.w[i]) * k.h[i];
            char t[200];
            snprintf(t, sizeof(t), " %s mean %.3f %.3f %.3f largest %.1f, above 32: %llu, inf/nan: %llu, negative: %llu;", i ? "output" : "input", sum[0] / count,
                sum[1] / count, sum[2] / count, top, (unsigned long long)over, (unsigned long long)odd, (unsigned long long)negative);
            line += t;
            char name[96];
            snprintf(name, sizeof(name), "out/flash/e%02u_%07llu_%s.png", event, (unsigned long long)k.frame, i ? "out" : "in");
            WritePng(name, k.w[i], k.h[i], rgba);
        }
        Log("probe: event %u frame %llu:%s", event, (unsigned long long)k.frame, line.c_str());
    }
}

// Hyper draw culling (experiment, generic): REGPU_HYPER_CULL_PIXELS=<n> counts the pixels each main-view colour draw
// produced (an occlusion query per draw); a draw that produced n pixels or fewer the last time it was measured is
// skipped, except every REGPU_HYPER_CULL_RETEST (4)-th frame, when it is drawn and measured again. n=0: only draws
// that were entirely hidden (occlusion culling); larger n also drops tiny ones (contribution culling).
namespace drawcull
{
constexpr UINT kPerFrame = 4096;
struct State { uint64_t pixels = ~0ull; bool culled = false; bool pinned = false; uint8_t flips = 0; uint64_t lastUncull = 0; };
std::unordered_map<uint64_t, State> g_states;
std::unordered_map<uint64_t, uint32_t> g_occurrence;
uint64_t g_occurrenceFrame = ~0ull;
ComPtr<ID3D12QueryHeap> g_heap;
ComPtr<ID3D12Resource> g_readback;
struct Pending { uint64_t key; UINT index; };
std::vector<Pending> g_pending[kFrames];
UINT g_used[kFrames] = {};
uint64_t g_drawn = 0, g_skipped = 0, g_logFrame = 0, g_pinned = 0;
int Threshold()
{
    static const int n = HyperCullPixels();
    return n;
}
uint32_t Retest()
{
    static const uint32_t n = getenv("REGPU_HYPER_CULL_RETEST") ? uint32_t(std::max(1, atoi(getenv("REGPU_HYPER_CULL_RETEST")))) : 4;
    return n;
}
// The finished frame in this slot: its counts update the states.
void Collect(UINT frameIndex)
{
    if (g_pending[frameIndex].empty() || !g_readback)
    {
        g_used[frameIndex] = 0;
        return;
    }
    uint64_t* counts = nullptr;
    const D3D12_RANGE range{ size_t(frameIndex) * kPerFrame * 8, size_t(frameIndex + 1) * kPerFrame * 8 };
    if (SUCCEEDED(g_readback->Map(0, &range, reinterpret_cast<void**>(&counts))))
    {
        // Summed over every occurrence of the mesh in that frame (tiles, repeats): culled only if all of them were tiny.
        std::unordered_map<uint64_t, uint64_t> sums;
        for (const Pending& p : g_pending[frameIndex])
            sums[p.key] += counts[p.index];
        for (const auto& [key, pixels] : sums)
            g_states[key].pixels = pixels;
        const D3D12_RANGE none{ 0, 0 };
        g_readback->Unmap(0, &none);
    }
    g_pending[frameIndex].clear();
    g_used[frameIndex] = 0;
}
}

void BeginFrameIfNeeded()
{
    if (g_r.listOpen)
        return;
    FrameResources& f = Frame();
    // The slot is free once its own last frame is done on the GPU. With a temporal upscaler the frame after that
    // one must be done too: its motion-vector draws read their last frame's vertex constants from this slot's
    // ring (see Upscale::DrawConstants), and with the GPU two frames behind they read what this frame was
    // writing over them: wild motion vectors, and the upscaler's picture washed out for a few frames.
    // FM2_NO_RING_HOLD=1 (live): the old wait (A/B).
    static LiveSwitch noRingHold("FM2_NO_RING_HOLD");
    UINT64 waitFor = f.fence;
    if (g_temporal && !noRingHold)
        waitFor = std::max(waitFor, g_r.frames[(g_r.frameIndex + 1) % kFrames].fence);
    if (g_r.fence->GetCompletedValue() < waitFor)
    {
        const auto w0 = std::chrono::steady_clock::now();
        g_r.fence->SetEventOnCompletion(waitFor, g_r.fenceEvent);
        WaitForSingleObject(g_r.fenceEvent, INFINITE);
        g_gpuWaitSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - w0).count();
    }
    f.garbage.clear();
    ApplySettingsChange();
    RewarmPipelines();
    void FinishDepthWriteback(UINT frameIndex);
    void FinishPhotoWriteback(UINT frameIndex);
    void FinishDriveReadback(UINT frameIndex);
    FinishDepthWriteback(UINT(&f - g_r.frames)); // this slot's previous frame has completed
    FinishDriveReadback(UINT(&f - g_r.frames));
    FinishPhotoWriteback(UINT(&f - g_r.frames));
    static LiveSwitch perf("FM2_PERF");
    const UINT frameIndex = UINT(&f - g_r.frames);
    if (!g_occlusionPending[frameIndex].empty())
    {
        // This slot's previous frame has completed: keep its occlusion results.
        uint64_t* counts = nullptr;
        const D3D12_RANGE range{ size_t(frameIndex) * kOcclusionPerFrame * 8, size_t(frameIndex + 1) * kOcclusionPerFrame * 8 };
        if (SUCCEEDED(g_occlusionReadback->Map(0, &range, reinterpret_cast<void**>(&counts))))
        {
            std::lock_guard lock(g_occlusionResultLock);
            for (const auto& [order, index] : g_occlusionPending[frameIndex])
            {
                if (g_occlusionResult.size() <= order)
                    g_occlusionResult.resize(order + 1, -1);
                g_occlusionResult[order] = int64_t(counts[index]);
            }
            const D3D12_RANGE none{ 0, 0 };
            g_occlusionReadback->Unmap(0, &none);
        }
        g_occlusionPending[frameIndex].clear();
    }
    drawcull::Collect(frameIndex);
    if (!g_timestamps)
    {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = 2 * kFrames;
        g_r.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_timestamps));
        g_timestampReadback = CreateBuffer(8 * 2 * kFrames, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (g_gpuPasses && !g_passQueries)
    {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = kPassMarks * kFrames;
        g_r.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_passQueries));
        g_passReadback = CreateBuffer(8ull * kPassMarks * kFrames, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (g_gpuPasses && g_passMarks[frameIndex].size() > 1)
    {
        // This slot's previous frame has completed: add up its passes.
        auto& marks = g_passMarks[frameIndex];
        uint64_t* t = nullptr;
        const D3D12_RANGE range{ size_t(frameIndex) * kPassMarks * 8, size_t(frameIndex + 1) * kPassMarks * 8 };
        if (SUCCEEDED(g_passReadback->Map(0, &range, reinterpret_cast<void**>(&t))))
        {
            UINT64 frequency = 1;
            g_r.queue->GetTimestampFrequency(&frequency);
            const uint64_t* ts = t + size_t(frameIndex) * kPassMarks;
            for (size_t i = 0; i + 1 < marks.size(); i++)
            {
                if (ts[i + 1] < ts[i])
                    continue; // marks from lists that ran out of order
                auto& total = g_passTotals[marks[i].label];
                total.first += double(ts[i + 1] - ts[i]) * 1000.0 / double(frequency);
                total.second += marks[i].draws;
            }
            const D3D12_RANGE none{ 0, 0 };
            g_passReadback->Unmap(0, &none);
            g_passFrames++;
        }
        marks.clear();
        static auto lastLog = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - lastLog > std::chrono::seconds(2) && g_passFrames)
        {
            lastLog = std::chrono::steady_clock::now();
            std::vector<std::pair<double, std::string>> top;
            double sum = 0;
            for (auto& [label, total] : g_passTotals)
            {
                top.push_back({ total.first, label });
                sum += total.first;
            }
            std::sort(top.rbegin(), top.rend());
            Log("gpu passes: %.2f ms/frame over %llu frames", sum / g_passFrames, (unsigned long long)g_passFrames);
            {
                double scene = 0, post = 0;
                for (auto& [ms, label] : top)
                    (label.rfind("scene", 0) == 0 ? scene : post) += ms;
                Log("gpu passes: scene phase %.2f ms, post phase %.2f ms per frame", scene / g_passFrames, post / g_passFrames);
            }
            for (size_t i = 0; i < top.size() && i < (g_gpuShaders ? 30u : 24u); i++)
                Log("gpu passes: %6.3f ms  %5.0f draws  %s", top[i].first / g_passFrames, double(g_passTotals[top[i].second].second) / g_passFrames,
                    top[i].second.c_str());
            g_passTotals.clear();
            g_passFrames = 0;
        }
    }
    g_passMarks[frameIndex].clear();
    if (f.timed && g_timestampReadback)
    {
        // This slot's previous frame has completed (waited for above).
        uint64_t* t = nullptr;
        const D3D12_RANGE range{ size_t(frameIndex) * 16, size_t(frameIndex) * 16 + 16 };
        if (SUCCEEDED(g_timestampReadback->Map(0, &range, reinterpret_cast<void**>(&t))))
        {
            UINT64 frequency = 1;
            g_r.queue->GetTimestampFrequency(&frequency);
            const double ms = double(t[frameIndex * 2 + 1] - t[frameIndex * 2]) * 1000.0 / double(frequency);
            const D3D12_RANGE none{ 0, 0 };
            g_timestampReadback->Unmap(0, &none);
            if (ms > 0 && ms < 1000)
            {
                g_logGpuMs += ms;
                g_logGpuFrames++;
            }
            if (perf && ms > 0 && ms < 1000)
            {
                g_gpuFrameMs += ms;
                g_gpuFrameMaxMs = std::max(g_gpuFrameMaxMs, ms);
                g_gpuFrames++;
            }
        }
        f.timed = false;
    }
    HdrProbeRead(f); // (this slot's previous frame has completed)
    FlashWatchRead(f);
    f.poolUsed = 0;
    if (g_asyncFrameEnded)
    {
        // The last frame ended on the replay thread, which closes its list: this one records into a pool
        // list of its own slot, without waiting for that (Rebind would).
        g_asyncFrameEnded = false;
        g_r.recorder.Switch(AcquireList());
    }
    else
    {
        f.allocator->Reset();
        g_r.recorder.Rebind(g_r.realList.Get()); // (a pool list may have continued last frame)
        C().list->Reset(f.allocator.Get(), nullptr);
    }
    // This frame's scene phase and scale (see UpscaleScene).
    {
        const Settings& st = GetSettings();
        const bool temporalUpscaler = st.upscaler == Settings::Upscaler::Dlss || st.upscaler == Settings::Upscaler::Fsr3 ||
            st.upscaler == Settings::Upscaler::Fsr4;
        const float scale = st.SceneScale();
        g_upscale.switchedThisFrame = false;
        g_upscale.fullResolveBase = ~0u;
        g_upscale.temporalRan = false;
        g_scenePhase = st.upscaler != Settings::Upscaler::Off && (temporalUpscaler || scale < 1.0f) && g_r.frame >= g_upscale.retryFrame &&
            (!temporalUpscaler || (g_upscale.sceneOk && TemporalInit()));
        g_temporal = g_scenePhase && temporalUpscaler;
        g_sceneScale = g_scenePhase ? scale : 1.0f;
        if (g_temporal)
            BeginTemporalFrame();
    }
    PassMark("frame start %u%u", 0, 0);
    if (g_timestamps)
        C().list->EndQuery(g_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 2);
    if (g_gpuStats)
    {
        constexpr UINT64 kStats = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        if (!g_statsHeap)
        {
            D3D12_QUERY_HEAP_DESC qd{};
            qd.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
            qd.Count = kFrames;
            g_r.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_statsHeap));
            g_statsReadback = CreateBuffer(kStats * kFrames, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        // This slot's previous frame has completed (waited for above): add up its statistics.
        if (g_statsPending[frameIndex] && g_statsReadback)
        {
            g_statsPending[frameIndex] = false;
            D3D12_QUERY_DATA_PIPELINE_STATISTICS* s = nullptr;
            const D3D12_RANGE range{ size_t(frameIndex * kStats), size_t((frameIndex + 1) * kStats) };
            if (SUCCEEDED(g_statsReadback->Map(0, &range, reinterpret_cast<void**>(&s))))
            {
                const D3D12_QUERY_DATA_PIPELINE_STATISTICS& d = s[frameIndex];
                g_statsSum.IAVertices += d.IAVertices;
                g_statsSum.VSInvocations += d.VSInvocations;
                g_statsSum.IAPrimitives += d.IAPrimitives;
                g_statsSum.CInvocations += d.CInvocations;
                g_statsSum.CPrimitives += d.CPrimitives;
                g_statsSum.PSInvocations += d.PSInvocations;
                const D3D12_RANGE none{ 0, 0 };
                g_statsReadback->Unmap(0, &none);
                if (++g_statsFrames == 120)
                {
                    const double n = g_statsFrames;
                    Log("gpu stats per frame: %.0fk vertices fetched, %.0fk vertex shader runs, %.0fk triangles in, %.0fk drawn, %.0fk pixel shader runs (%.2f per output pixel)",
                        g_statsSum.IAVertices / n / 1000, g_statsSum.VSInvocations / n / 1000, g_statsSum.IAPrimitives / n / 1000,
                        g_statsSum.CPrimitives / n / 1000, g_statsSum.PSInvocations / n / 1000,
                        g_statsSum.PSInvocations / n / (double(OutputWidth()) * OutputHeight()));
                    g_statsSum = {};
                    g_statsFrames = 0;
                }
            }
        }
        if (g_statsHeap)
            C().list->BeginQuery(g_statsHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, frameIndex);
    }
    if (const UINT64 used = f.ringUsed.load(); used > g_ringPeak)
    {
        g_ringPeak = used;
        if (used > f.ringSize / 2)
            Log("renderer: upload ring peak %llu MB of %llu", (unsigned long long)(used >> 20), (unsigned long long)(f.ringSize >> 20));
    }
    // FM2_GPU_UPLOAD_RING: this slot's ring in VRAM or system memory (its last use finished with its frame).
    if (static LiveSwitch vramRing("FM2_GPU_UPLOAD_RING"); f.ringAlt && bool(vramRing) != f.ringInVram)
    {
        std::swap(f.ring, f.ringAlt);
        std::swap(f.ringCpu, f.ringAltCpu);
        std::swap(f.ringSize, f.ringAltSize);
        std::swap(f.ringTail, f.ringAltTail);
        f.ringInVram = !f.ringInVram;
        f.ringGen++;
        if (frameIndex == 0)
            Log("renderer: upload ring in %s", f.ringInVram ? "VRAM (GPU upload heap)" : "system memory");
    }
    // Grown, or made again for a new repeated-upload tail size (FM2_NO_UPLOAD_STICKY toggled): the tail is
    // only resource space above ringSize, so RingAlloc's room is the same either way.
    const UINT64 want = std::max(g_ringWant.load(), f.ringSize);
    if (const UINT64 tail = UploadStickyReserve(want); want > f.ringSize || tail != f.ringTail)
    {
        f.garbage.push_back(f.ring); // the old ring may still be referenced by views until this frame's end
        uint8_t* cpu = nullptr;
        ComPtr<ID3D12Resource> vram = f.ringInVram ? CreateGpuUploadRing(want + tail, cpu) : nullptr;
        if (vram)
        {
            f.ring = vram;
            f.ringCpu = cpu;
        }
        else
        {
            f.ring = CreateBuffer(want + tail, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
            f.ring->Map(0, nullptr, reinterpret_cast<void**>(&f.ringCpu));
        }
        const bool grown = want > f.ringSize;
        f.ringSize = want;
        f.ringTail = tail;
        f.ringGen++;
        if (grown)
            Log("renderer: upload ring grown to %llu MB", (unsigned long long)(want >> 20));
    }
    // FM2_RING_SCRIBBLE (live, a test): what the slot's last frame left in the ring is zeroed before this frame
    // writes to it, so anything on the GPU that still reads it (see the wait above) shows at once.
    static LiveSwitch ringScribble("FM2_RING_SCRIBBLE");
    if (ringScribble && f.ringCpu)
        memset(f.ringCpu, 0, size_t(std::min<UINT64>(f.ringUsed.load(), f.ringSize)));
    // How often the frame that reads this ring (the next slot's) was still on the GPU at this point.
    {
        static uint32_t early = 0, total = 0;
        total++;
        if (g_temporal && g_r.fence->GetCompletedValue() < g_r.frames[(g_r.frameIndex + 1) % kFrames].fence)
            early++;
        if (total % 600 == 0)
        {
            if (early)
                Log("ring: reused in %u of 600 frames while the frame reading it was still on the GPU", early);
            early = 0;
        }
    }
    UploadStickyBeginFrame(f, frameIndex, ringScribble);
    f.ringUsed = 0;
    f.ringEpoch++; // (draws remember their last pixel constant block by offset: not across this)
    if (g_sw_FM2_CONSTANT_REUSE_STATS)
    {
        static auto last = std::chrono::steady_clock::now();
        if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds(5))
        {
            last = now;
            auto take = [](std::atomic<uint32_t>& v) { return v.exchange(0); };
            const uint32_t draws = take(g_constantReuse.draws), vs = take(g_constantReuse.vsFloats), tried = take(g_constantReuse.psTried),
                key = take(g_constantReuse.psKey), floats = take(g_constantReuse.psFloats), hits = take(g_constantReuse.psHits);
            const uint64_t saved = g_constantReuse.psBytesSaved.exchange(0);
            Log("constants: %u draws in 5 s: vertex floats as the last draw's with the same mask %u; pixel block tried %u, same key %u, same floats %u, reused %u (%llu KB not written)",
                draws, vs, tried, key, floats, hits, (unsigned long long)(saved / 1024));
        }
    }
    f.uploads.clear();
    // Per-frame table: t0 this frame's ring, t1 guest physical memory.
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.Buffer.NumElements = UINT((f.ringSize + f.ringTail) / 4); // (the tail's copies are fetched through it too)
        raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        g_r.device->CreateShaderResourceView(f.ring.Get(), &raw, Cpu(g_r.srvHeap.Get(), f.descriptorBase, g_r.srvStride));
        if (ID3D12Resource* arena = VertexCacheBeginFrame())
        {
            raw.Buffer.NumElements = UINT(arena->GetDesc().Width / 4);
            g_r.device->CreateShaderResourceView(arena, &raw, Cpu(g_r.srvHeap.Get(), f.descriptorBase + 1, g_r.srvStride));
        }
        else if (g_r.physical)
        {
            raw.Buffer.NumElements = UINT(g_r.physical->GetDesc().Width / 4);
            g_r.device->CreateShaderResourceView(g_r.physical.Get(), &raw, Cpu(g_r.srvHeap.Get(), f.descriptorBase + 1, g_r.srvStride));
        }
        else
            g_r.device->CreateShaderResourceView(f.ring.Get(), &raw, Cpu(g_r.srvHeap.Get(), f.descriptorBase + 1, g_r.srvStride));
        // A second pair for draws whose large vertex buffers are all in the arena (stablegeo): t0 the ring, t1 the arena.
        f.descriptorsUsed = 2;
        if (ID3D12Resource* arena = StableGeometryArena())
        {
            raw.Buffer.NumElements = UINT((f.ringSize + f.ringTail) / 4);
            g_r.device->CreateShaderResourceView(f.ring.Get(), &raw, Cpu(g_r.srvHeap.Get(), f.descriptorBase + 2, g_r.srvStride));
            raw.Buffer.NumElements = UINT(arena->GetDesc().Width / 4);
            g_r.device->CreateShaderResourceView(arena, &raw, Cpu(g_r.srvHeap.Get(), f.descriptorBase + 3, g_r.srvStride));
            f.descriptorsUsed = 4;
        }
    }
    EvictBindless();
    EvictTextures();
    ReclaimTextureBlocks();
    ID3D12DescriptorHeap* heaps[] = { g_r.srvHeap.Get(), g_r.samplerHeap.Get() };
    C().list->SetDescriptorHeaps(2, heaps);
    C().list->SetGraphicsRootSignature(g_r.rootSignature.Get());
    g_drawState.Invalidate();
    SelectSurfaces(true);
    C().list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_r.listOpen = true;
}

// Allocates from the frame's upload ring; returns the offset (or ~0).
UINT64 RingAlloc(UINT64 bytes, UINT64 alignment = 256)
{
    FrameResources& f = Frame();
    UINT64 used = f.ringUsed.load(std::memory_order_relaxed), offset;
    for (;;)
    {
        offset = (used + alignment - 1) & ~(alignment - 1);
        if (offset + bytes > f.ringSize || f.ringUsed.compare_exchange_weak(used, offset + bytes, std::memory_order_relaxed))
            break;
    }
    if (offset + bytes > f.ringSize)
    {
        for (UINT64 want = g_ringWant.load(), grown = std::min(std::max(f.ringSize * 2, offset + bytes), kRingMax);
             want < grown && !g_ringWant.compare_exchange_weak(want, grown);)
            ;
        static UINT64 lastFull = 0;
        static int fullLogs = 0;
        if ((RendererTracing() || fullLogs < 20) && lastFull != g_r.frame && ++fullLogs)
        {
            lastFull = g_r.frame;
            Log("ring full: %llu bytes requested, %llu used, %llu uploads cached", (unsigned long long)bytes, (unsigned long long)f.ringUsed.load(), (unsigned long long)f.uploads.size());
        }
        return ~0ull;
    }
    return offset;
}

// Copies a guest range into the ring once per frame; draws sharing a vertex
// buffer reuse the copy. A sampled hash catches ranges rewritten mid-frame.
UINT64 UploadGuest(uint32_t guest, uint32_t bytes)
{
    FrameResources& f = Frame();
    const uint8_t* src = GuestPtr<uint8_t>(guest);
    // Small buffers are often rewritten between draws (UI quads), so hash all
    // of them; large ones (static geometry) are sampled.
    uint64_t sample = bytes;
    static const uint32_t fullHashBytes = getenv("FM2_UPLOAD_FULL_HASH_KB") ? uint32_t(atoi(getenv("FM2_UPLOAD_FULL_HASH_KB"))) * 1024u : 16384u;
    if (bytes <= fullHashBytes)
        sample = ContentHash(src, bytes);
    else
        for (uint32_t i = 0; i < 16 && bytes >= 8; i++)
        {
            uint64_t v;
            memcpy(&v, src + (uint64_t(bytes - 8) * i / 15), 8);
            sample = (sample ^ v) * 0x100000001B3ull;
        }
    const uint64_t key = uint64_t(guest) << 32 | bytes;
    UploadStats* stats = g_sw_FM2_UPLOAD_STATS && !C().worker ? &UploadStatsTick() : nullptr;
    if (stats)
        stats->calls++;
    // Each recording thread keeps its own cache (cleared when the frame changes).
    thread_local FrameMap<std::pair<UINT64, uint64_t>> uploads;
    if (const auto* known = uploads.Find(key, g_r.frame); known && known->second == sample)
    {
        if (stats)
            UploadStatsHit(*stats, key, src, bytes);
        return known->first;
    }
    if (RendererTracing() && bytes > (16u << 10))
        Log("upload: %08X %u bytes (ring %llu)", guest, bytes, (unsigned long long)f.ringUsed.load());
    // An earlier frame's copy in this slot's tail with the same bytes, or one to keep there (see UploadSticky).
    static const uint32_t stickyMinBytes = getenv("FM2_UPLOAD_STICKY_MIN_BYTES") ? uint32_t(atoi(getenv("FM2_UPLOAD_STICKY_MIN_BYTES"))) : 0u;
    if (bytes <= kStickyMaxBytes && bytes >= stickyMinBytes && f.ringTail && !C().worker)
    {
        const UINT slot = UINT(&f - g_r.frames);
        UploadSticky::Slot& s = g_sticky.slots[slot];
        bool evicted;
        UploadSticky::Seen& seen = g_sticky.Find(key, evicted);
        if (evicted && stats)
            stats->evicted++;
        if (seen.gen[slot] == s.gen)
        {
            const uint64_t t0 = stats ? __rdtsc() : 0;
            const bool same = memcmp(s.shadow.get() + seen.at[slot], src, bytes) == 0;
            if (stats)
                stats->compareCycles += __rdtsc() - t0, stats->compareBytes += bytes;
            if (same)
            {
                const UINT64 offset = s.base + seen.at[slot];
                seen.sample = sample, seen.frame = g_r.frame;
                uploads.Put(key, g_r.frame, { offset, sample });
                if (stats)
                    stats->tailHits++, stats->tailBytes += bytes, UploadStatsUpload(*stats, key, src, bytes, sample);
                return offset;
            }
            seen.gen[slot] = 0; // changed: dropped (draws of this frame may still use it, so it is not written over)
        }
        // Same address, size and sampled hash in one of the last few frames: likely the same every frame.
        const bool repeat = seen.frame != ~0ull && seen.frame != g_r.frame && seen.frame + kFrames >= g_r.frame && seen.sample == sample;
        seen.sample = sample, seen.frame = g_r.frame;
        const UINT64 at = (s.used + 15) & ~15ull, need = std::max<uint32_t>(bytes, 16) + 16;
        if (repeat && at + need <= s.size)
        {
            const uint64_t t0 = stats ? __rdtsc() : 0;
            // The guest bytes read once, into the shadow, and the ring copy made from that: the title may be
            // rewriting them on another core, and later frames trust the ring because the shadow matches.
            memcpy(s.shadow.get() + at, src, bytes);
            memcpy(f.ringCpu + s.base + at, s.shadow.get() + at, bytes);
            s.used = at + need;
            seen.gen[slot] = s.gen;
            seen.at[slot] = uint32_t(at);
            uploads.Put(key, g_r.frame, { s.base + at, sample });
            if (stats)
            {
                stats->copies++, stats->copyBytes += bytes, stats->copyCycles += __rdtsc() - t0, stats->promotedBytes += bytes;
                UploadStatsUpload(*stats, key, src, bytes, sample);
            }
            return s.base + at;
        }
    }
    const UINT64 offset = RingAlloc(std::max<uint32_t>(bytes, 16) + 16, 16);
    if (offset == ~0ull)
        return offset;
    const uint64_t t0 = stats ? __rdtsc() : 0;
    memcpy(f.ringCpu + offset, src, bytes);
    if (stats)
    {
        stats->copies++, stats->copyBytes += bytes, stats->copyCycles += __rdtsc() - t0;
        UploadStatsUpload(*stats, key, src, bytes, sample);
    }
    uploads.Put(key, g_r.frame, { offset, sample });
    return offset;
}

// Index buffers for indexed draws: the guest's big-endian indices, swapped once into an
// arena on the GPU and checked for changes once per frame (sampled, like textures). Real
// indexed draws let the GPU reuse transformed vertices; the vertex shader then gets the
// index as its vertex ID ("auto" index mode, see hlsl.cpp).
struct IndexArena
{
    static constexpr uint64_t kBytes = 128ull << 20;
    ComPtr<ID3D12Resource> buffer;
    uint64_t used = 0;
    std::unordered_map<uint32_t, std::vector<uint64_t>> free; // offsets by size class (log2)
    struct Entry
    {
        uint64_t offset = 0, hash = 0, checkedFrame = ~0ull;
        uint32_t sizeClass = 0;
        D3D12_GPU_VIRTUAL_ADDRESS staged = 0; // this frame's copy in the upload ring (frame stagedFrame)
        uint64_t stagedFrame = ~0ull;
        uint64_t failFrame = ~0ull; // FM2_INDEX_CHECKED_LATE: its copy found the ring full this frame
    };
    std::unordered_map<uint64_t, Entry> entries;
    bool full = false;
    // Copies into the arena, made at the end of the frame in one batch (a barrier
    // on the arena mid-frame would drain the GPU each time new geometry streams in).
    struct Copy
    {
        ID3D12Resource* ring;
        uint64_t from, to, bytes;
    };
    std::vector<Copy> pending;
    // FM2_INDEX_STATS
    uint64_t hashedBytes = 0, hashedBuffers = 0, smallBytes = 0, smallBuffers = 0, changedBytes = 0, changedBuffers = 0;
    uint64_t hashTicks = 0, swapTicks = 0, swapBytes = 0;
} g_indexArena;

// This frame's index uploads, copied into the arena once its draws are recorded.
void FlushIndexCopies()
{
    IndexArena& arena = g_indexArena;
    if (arena.pending.empty())
        return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = arena.buffer.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_INDEX_BUFFER;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    C().list->ResourceBarrier(1, &b);
    for (const auto& c : arena.pending)
        C().list->CopyBufferRegion(arena.buffer.Get(), c.to, c.ring, c.from, c.bytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    arena.pending.clear();
}

// The view of the guest index buffer at physical address `base` (count indices), swapped
// into the arena; false when it cannot be cached (the draw fetches indices itself).
bool GetIndexBufferLocked(uint32_t base, uint32_t count, bool is32, uint32_t endian, D3D12_INDEX_BUFFER_VIEW& view);
// Each thread remembers this frame's index buffers (checked once per frame).
bool GetIndexBuffer(uint32_t base, uint32_t count, bool is32, uint32_t endian, D3D12_INDEX_BUFFER_VIEW& view)
{
    thread_local FrameMap<D3D12_INDEX_BUFFER_VIEW> known;
    const uint64_t key = uint64_t(base) << 32 ^ uint64_t(count) << 3 ^ uint64_t(is32) << 2 ^ endian;
    if (const auto* v = known.Find(key, g_r.frame))
    {
        view = *v;
        return true;
    }
    std::lock_guard textureLock(g_textureMutex);
    if (!GetIndexBufferLocked(base, count, is32, endian, view))
        return false;
    known.Put(key, g_r.frame, view);
    return true;
}

// ---- Hyper mesh decimation (gpu/hyper.h). A triangle-list draw of a big mesh gets a simplified index buffer:
// the same vertices, fewer triangles. The positions come from the vertex shader's first fetch (TranslatedShader::
// positionFetch), read from guest memory; meshoptimizer simplifies on a worker thread, keeping open borders so
// track pieces still meet. Until a mesh is done (and for meshes it can't help) the draw uses its own indices.
// Cached by the index data's address, size and content.
bool DynamicBuffer(uint32_t address, uint32_t bytes);

// The content hash of the index buffer GetIndexBufferLocked last returned (checked this frame), so hyperdec::Apply need not
// hash the same indices again. REGPU_MEASURE_DOUBLE_HASH=1: Apply hashes on its own, as before (A/B).
struct LastIndexHash { uint32_t base = 0, bytes = 0; uint64_t frame = ~0ull, hash = 0; };
thread_local LastIndexHash g_lastIndexHash;
namespace hyperdec
{
struct Mesh
{
    std::atomic<int> state{ 0 }; // 0 queued, 1 ready, 2 not decimated
    std::vector<uint32_t> indices; // result: vertex IDs as in the source
    uint64_t hash = 0, checkedFrame = ~0ull;
    ComPtr<ID3D12Resource> buffer;
    D3D12_INDEX_BUFFER_VIEW view{};
    uint32_t count = 0;
};
struct Job
{
    std::shared_ptr<Mesh> mesh;
    std::vector<uint32_t> indices; // rebased to the first vertex
    std::vector<float> positions;  // xyz per vertex
    uint32_t firstVertex = 0, target = 0;
};
std::mutex g_mutex;
std::condition_variable g_cv;
std::deque<Job> g_jobs;
std::unordered_map<uint64_t, std::shared_ptr<Mesh>> g_meshes;
std::atomic<uint32_t> g_done{ 0 }, g_kept{ 0 };

void Worker()
{
    for (;;)
    {
        Job job;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait(lock, [] { return !g_jobs.empty(); });
            job = std::move(g_jobs.front());
            g_jobs.pop_front();
        }
        const size_t vertices = job.positions.size() / 3;
        std::vector<uint32_t> out(job.indices.size());
        float error = 0;
        static const float maxError = getenv("REGPU_HYPER_DECIMATE_ERROR") ? float(atof(getenv("REGPU_HYPER_DECIMATE_ERROR"))) : 0.2f;
        const size_t n = meshopt_simplify(out.data(), job.indices.data(), job.indices.size(), job.positions.data(), vertices, 12, job.target,
            maxError, meshopt_SimplifyLockBorder, &error);
        // REGPU_HYPER_VCACHE (experiment, lossless: same triangles, new order): 1 reorders each mesh's triangles for the
        // post-transform vertex cache (meshopt_optimizeVertexCache), 2 also for less overdraw (meshopt_optimizeOverdraw).
        // Meshes the simplifier can't cut get the reordered original indices.
        static const int vcache = getenv("REGPU_HYPER_VCACHE") ? atoi(getenv("REGPU_HYPER_VCACHE")) : 0;
        const bool cut = n >= 3 && n < job.indices.size() * 9 / 10;
        if (vcache > 0 && !cut)
        {
            out = job.indices;
            out.resize(job.indices.size());
        }
        if (vcache > 0)
        {
            const size_t m = cut ? n : out.size();
            std::vector<uint32_t> tmp(m);
            meshopt_optimizeVertexCache(tmp.data(), out.data(), m, vertices);
            if (vcache >= 2)
                meshopt_optimizeOverdraw(out.data(), tmp.data(), m, job.positions.data(), vertices, 12, 1.05f);
            else
                std::copy(tmp.begin(), tmp.end(), out.begin());
        }
        if (cut || (vcache > 0 && out.size() >= 3))
        {
            if (cut)
                out.resize(n);
            for (uint32_t& i : out)
                i += job.firstVertex;
            job.mesh->indices = std::move(out);
            job.mesh->state.store(1, std::memory_order_release);
            g_done++;
        }
        else
        {
            static int logged = 0;
            if (logged++ < 8)
                Log("hyper decimate: %zu indices simplified only to %zu (error %.3f)", job.indices.size(), n, error);
            job.mesh->state.store(2, std::memory_order_release);
            g_kept++;
        }
    }
}

uint32_t Word(const uint8_t* p, uint32_t endian)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return endian == 2 ? __builtin_bswap32(v) : endian == 1 ? ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu) : v;
}

float Half(uint16_t h)
{
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    const float v = e ? std::ldexp(1.0f + m / 1024.0f, int(e) - 15) : std::ldexp(m / 1024.0f, -14);
    return s ? -v : v;
}

// The vertex's position, false for formats it can't read.
bool Position(const uint8_t* v, uint32_t format, uint32_t endian, float* xyz)
{
    const bool isSigned = format & 0x100;
    switch (format & 0xFF)
    {
    case 57: // 32_32_32_FLOAT
    case 38: // 32_32_32_32_FLOAT
        for (int i = 0; i < 3; i++)
        {
            const uint32_t w = Word(v + i * 4, endian);
            memcpy(&xyz[i], &w, 4);
        }
        return std::isfinite(xyz[0]) && std::isfinite(xyz[1]) && std::isfinite(xyz[2]);
    case 26: // 16_16_16_16
    {
        const uint32_t w0 = Word(v, endian), w1 = Word(v + 4, endian);
        const uint32_t u[3] = { w0 & 0xFFFF, w0 >> 16, w1 & 0xFFFF };
        for (int i = 0; i < 3; i++)
            xyz[i] = isSigned ? float(int16_t(u[i])) : float(u[i]);
        return true;
    }
    case 32: // 16_16_16_16_FLOAT
    {
        const uint32_t w0 = Word(v, endian), w1 = Word(v + 4, endian);
        xyz[0] = Half(uint16_t(w0));
        xyz[1] = Half(uint16_t(w0 >> 16));
        xyz[2] = Half(uint16_t(w1));
        return std::isfinite(xyz[0]) && std::isfinite(xyz[1]) && std::isfinite(xyz[2]);
    }
    }
    return false;
}

// Replaces view and drawCount with the decimated mesh's when there is one.
void Apply(const TranslatedShader& vs, uint32_t base, uint32_t count, bool is32, uint32_t endian, D3D12_INDEX_BUFFER_VIEW& view, uint32_t& drawCount)
{
    static const uint32_t kMinIndices = getenv("REGPU_HYPER_DECIMATE_MIN") ? uint32_t(atoi(getenv("REGPU_HYPER_DECIMATE_MIN"))) : 300;
    const uint32_t percent = HyperDecimatePercent();
    if (!percent)
        return;
    static uint64_t seen = 0, tooSmall = 0, noFetch = 0, dynamic = 0, used = 0, logFrame = 0;
    seen++;
    if (g_r.frame >= logFrame + 600)
    {
        logFrame = g_r.frame;
        Log("hyper decimate: %llu draws, %llu small, %llu no position fetch, %llu dynamic, %llu decimated; meshes %u done, %u kept",
            (unsigned long long)seen, (unsigned long long)tooSmall, (unsigned long long)noFetch, (unsigned long long)dynamic, (unsigned long long)used,
            g_done.load(), g_kept.load());
    }
    if (count < kMinIndices)
        return void(tooSmall++);
    if (!vs.positionFetch[0] || C().worker)
        return void(noFetch++);
    const uint32_t k = vs.positionFetch[0] - 1, format = vs.positionFetch[1], stride = vs.positionFetch[2], offset = vs.positionFetch[3];
    if (!stride || k >= 96)
        return;
    const uint32_t d0 = gpureg::Get(gpureg::FetchConstants + k * 2), d1 = gpureg::Get(gpureg::FetchConstants + k * 2 + 1);
    const uint32_t address = d0 & 0x1FFFFFFC, bytes = ((d1 >> 2) & 0xFFFFFF) * 4, vendian = d1 & 3;
    if (!address || !bytes || DynamicBuffer(address, bytes))
        return void(dynamic++);
    const uint32_t indexOffset = gpureg::Get(VGT_INDX_OFFSET);
    const uint64_t key = (uint64_t(base) << 32) ^ (uint64_t(count) << 2) ^ (uint64_t(address) * 0x9E3779B97F4A7C15ull) ^ (uint64_t(stride) << 56) ^
        (uint64_t(offset) << 48) ^ indexOffset;
    static const bool started = [] { std::thread(Worker).detach(); return true; }();
    (void)started;
    std::shared_ptr<Mesh>& slot = g_meshes[key];
    const uint8_t* src = GuestPtr<uint8_t>(GpuPhysToGuest(base));
    const uint32_t indexBytes = count * (is32 ? 4 : 2);
    if (slot && slot->checkedFrame != g_r.frame)
    {
        slot->checkedFrame = g_r.frame;
        static const bool doubleHash = getenv("REGPU_MEASURE_DOUBLE_HASH") != nullptr;
        const bool known = !doubleHash && g_lastIndexHash.frame == g_r.frame && g_lastIndexHash.base == base && g_lastIndexHash.bytes == indexBytes;
        if ((known ? g_lastIndexHash.hash : IndexHash(src, indexBytes)) != slot->hash)
        {
            if (slot->buffer)
                Frame().garbage.push_back(std::move(slot->buffer)); // (frames in flight may still draw with it)
            slot.reset(); // new content at the same place: simplified again
        }
    }
    if (!slot)
    {
        auto mesh = std::make_shared<Mesh>();
        mesh->hash = g_lastIndexHash.frame == g_r.frame && g_lastIndexHash.base == base && g_lastIndexHash.bytes == indexBytes ? g_lastIndexHash.hash : IndexHash(src, indexBytes);
        mesh->checkedFrame = g_r.frame;
        slot = mesh;
        Job job;
        job.mesh = mesh;
        job.indices.resize(count);
        uint32_t lo = ~0u, hi = 0;
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t v;
            if (is32)
                v = Word(src + i * 4, endian);
            else
            {
                uint16_t h;
                memcpy(&h, src + i * 2, 2);
                v = endian ? __builtin_bswap16(h) : h;
            }
            job.indices[i] = v;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        // Vertex ID = index + VGT_INDX_OFFSET; each within the fetch constant's buffer.
        if (hi - lo > 1u << 20 || (uint64_t(hi) + indexOffset) * stride * 4 + uint64_t(offset) * 4 + 16 > bytes)
        {
            static int logged = 0;
            if (logged++ < 8)
                Log("hyper decimate: out of range: indices %u-%u offset %u stride %u fetch offset %u, buffer %u bytes", lo, hi, indexOffset, stride, offset, bytes);
            mesh->state = 2;
            return;
        }
        job.firstVertex = lo;
        job.positions.resize(size_t(hi - lo + 1) * 3);
        const uint8_t* vb = GuestPtr<uint8_t>(GpuPhysToGuest(address));
        for (uint32_t v = lo; v <= hi; v++)
            if (!Position(vb + ((uint64_t(v) + indexOffset) * stride + offset) * 4, format, vendian, &job.positions[size_t(v - lo) * 3]))
            {
                static int logged = 0;
                if (logged++ < 8)
                    Log("hyper decimate: position format %u (signed %d) not read", format & 0xFF, (format >> 8) & 1);
                mesh->state = 2;
                return;
            }
        for (uint32_t& i : job.indices)
            i -= lo;
        job.target = uint32_t(uint64_t(count) * percent / 100 / 3 * 3);
        std::lock_guard lock(g_mutex);
        g_jobs.push_back(std::move(job));
        g_cv.notify_one();
        return;
    }
    Mesh& m = *slot;
    if (m.state.load(std::memory_order_acquire) != 1)
        return;
    if (!m.buffer)
    {
        const UINT64 size = UINT64(m.indices.size()) * (is32 ? 4 : 2);
        m.buffer = CreateBuffer((size + 255) & ~255ull, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!m.buffer)
        {
            m.state = 2;
            return;
        }
        uint8_t* p = nullptr;
        const D3D12_RANGE none{ 0, 0 };
        m.buffer->Map(0, &none, reinterpret_cast<void**>(&p));
        for (size_t i = 0; i < m.indices.size(); i++)
            if (is32)
                memcpy(p + i * 4, &m.indices[i], 4);
            else
            {
                const uint16_t h = uint16_t(m.indices[i]);
                memcpy(p + i * 2, &h, 2);
            }
        m.buffer->Unmap(0, nullptr);
        m.view = { m.buffer->GetGPUVirtualAddress(), UINT(size), is32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT };
        m.count = uint32_t(m.indices.size());
        m.indices = {};
    }
    view = m.view;
    drawCount = m.count;
    used++;
}
}

bool GetIndexBufferLocked(uint32_t base, uint32_t count, bool is32, uint32_t endian, D3D12_INDEX_BUFFER_VIEW& view)
{
    IndexArena& arena = g_indexArena;
    const uint32_t bytes = count * (is32 ? 4 : 2);
    if (!bytes || bytes > (16u << 20))
        return false;
    if (arena.full && arena.entries.size())
    {
        // Start over: copies in this frame run after the frames in flight are done.
        Log("index arena: full, starting over (%zu buffers)", arena.entries.size());
        arena.entries.clear();
        arena.free.clear();
        arena.used = 0;
        arena.full = false;
    }
    if (!arena.buffer)
    {
        arena.buffer = CreateBuffer(IndexArena::kBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        if (!arena.buffer)
            return false;
    }
    const uint64_t key = uint64_t(base) << 32 ^ uint64_t(bytes) << 3 ^ uint64_t(is32) << 2 ^ endian;
    auto [it, inserted] = arena.entries.try_emplace(key);
    IndexArena::Entry& e = it->second;
    if (inserted)
    {
        uint32_t sizeClass = 8; // 256 bytes
        while ((1ull << sizeClass) < bytes)
            sizeClass++;
        auto& list = arena.free[sizeClass];
        if (!list.empty())
        {
            e.offset = list.back();
            list.pop_back();
        }
        else if (arena.used + (1ull << sizeClass) <= IndexArena::kBytes)
        {
            e.offset = arena.used;
            arena.used += 1ull << sizeClass;
        }
        else
        {
            arena.entries.erase(it);
            arena.full = true;
            return false;
        }
        e.sizeClass = sizeClass;
    }
    view = { arena.buffer->GetGPUVirtualAddress() + e.offset, bytes, is32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT };
    if (e.checkedFrame == g_r.frame)
    {
        if (e.stagedFrame == g_r.frame)
            view.BufferLocation = e.staged;
        g_lastIndexHash = { base, bytes, g_r.frame, e.hash };
        return true;
    }
    const bool checkedLate = g_sw_FM2_INDEX_CHECKED_LATE;
    if (checkedLate && e.failFrame == g_r.frame)
        return false; // (no ring space for it this frame: not hashed again)
    if (!checkedLate)
        e.checkedFrame = g_r.frame;
    const uint8_t* src = GuestPtr<uint8_t>(GpuPhysToGuest(base));
    // Every index, not every 256 bytes: a track section streamed in at the same address and size
    // can differ only between the sampled words, and its chunk of road then drew the old indices
    // (black wedges on Sebring Club after a lap or two, report #4).
    const bool stats = g_sw_FM2_INDEX_STATS;
    const uint64_t hashStart = stats ? __rdtsc() : 0;
    const uint64_t hash = IndexHash(src, bytes);
    if (stats)
    {
        arena.hashTicks += __rdtsc() - hashStart;
        arena.hashedBytes += bytes;
        arena.hashedBuffers++;
        if (bytes <= 240) // XXH3's scalar path
        {
            arena.smallBytes += bytes;
            arena.smallBuffers++;
        }
        if (inserted || hash != e.hash)
        {
            arena.changedBytes += bytes;
            arena.changedBuffers++;
        }
        static uint64_t lastTick = GetTickCount64(), lastFrame = g_r.frame;
        if (GetTickCount64() - lastTick >= 5000)
        {
            const double frames = double(std::max<uint64_t>(g_r.frame - lastFrame, 1));
            Log("index stats: %.0f buffers %.2f MB hashed a frame (%.0f buffers %.3f MB of 240 bytes or less; %s, %.2f cycles a byte), "
                "%.1f buffers %.3f MB new or changed (swap %.2f cycles a byte)",
                double(arena.hashedBuffers) / frames, double(arena.hashedBytes) / frames / 1048576.0,
                double(arena.smallBuffers) / frames, double(arena.smallBytes) / frames / 1048576.0,
                g_sw_FM2_INDEX_FULLHASH ? "FullHash" : "XXH3", arena.hashedBytes ? double(arena.hashTicks) / double(arena.hashedBytes) : 0.0,
                double(arena.changedBuffers) / frames, double(arena.changedBytes) / frames / 1048576.0,
                arena.swapBytes ? double(arena.swapTicks) / double(arena.swapBytes) : 0.0);
            arena.hashedBytes = arena.hashedBuffers = arena.smallBytes = arena.smallBuffers = 0;
            arena.changedBytes = arena.changedBuffers = arena.hashTicks = arena.swapTicks = arena.swapBytes = 0;
            lastTick = GetTickCount64();
            lastFrame = g_r.frame;
        }
    }
    // (Late: an entry whose first copy failed was never written, stagedFrame ~0, so it must be copied.)
    if (!inserted && hash == e.hash && (!checkedLate || e.stagedFrame != ~0ull))
    {
        e.checkedFrame = g_r.frame;
        g_lastIndexHash = { base, bytes, g_r.frame, e.hash };
        return true;
    }
    // Swap into the upload ring (as the vertex shader would read them), then copy.
    const UINT64 offset = RingAlloc((bytes + 15) & ~15u, 16);
    if (offset == ~0ull)
    {
        if (checkedLate)
            e.failFrame = g_r.frame;
        return false;
    }
    e.checkedFrame = g_r.frame;
    const uint64_t swapStart = stats ? __rdtsc() : 0;
    uint8_t* dst = Frame().ringCpu + offset;
    if (is32)
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t v;
            memcpy(&v, src + i * 4, 4);
            if (endian == 2)
                v = __builtin_bswap32(v);
            else if (endian == 1)
                v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
            memcpy(dst + i * 4, &v, 4);
        }
    else
        for (uint32_t i = 0; i < count; i++)
        {
            uint16_t v;
            memcpy(&v, src + i * 2, 2);
            if (endian == 1 || endian == 2)
                v = __builtin_bswap16(v);
            memcpy(dst + i * 2, &v, 2);
        }
    if (stats)
    {
        arena.swapTicks += __rdtsc() - swapStart;
        arena.swapBytes += bytes;
    }
    // This frame draws from the upload ring; the arena gets the copy at the end of the frame.
    e.staged = Frame().ring->GetGPUVirtualAddress() + offset;
    e.stagedFrame = g_r.frame;
    view.BufferLocation = e.staged;
    arena.pending.push_back({ Frame().ring.Get(), offset, e.offset, bytes });
    e.hash = hash;
    g_lastIndexHash = { base, bytes, g_r.frame, e.hash };
    return true;
}

// Large vertex buffers, kept in an arena in video memory (bound as t1 in place of the mapped heap)
// and copied again only when one of their pages was written (memory.cpp's write watch: no
// hashing). Where guest memory isn't mapped for the GPU (the Steam Deck's vkd3d, some Intel
// drivers) they would otherwise be copied every frame; where it is, the GPU would read them from
// system memory over PCIe in every draw (1.5 ms a frame on a 4070 at 1440p).
// The launcher's "Vertex arena" debug setting (vertex_arena=0) or FM2_NO_VERTEX_CACHE=1 turns it
// off; FM2_VERTEX_HASH=1 hashes every byte of them each frame instead of watching (A/B).
struct VertexArena
{
    static constexpr uint64_t kBytes = 512ull << 20;
    ComPtr<ID3D12Resource> buffer;
    uint64_t used = 0;
    std::unordered_map<uint32_t, std::vector<uint64_t>> free; // offsets by size class (log2)
    struct Entry
    {
        uint64_t offset = 0, hash = 0, checkedFrame = ~0ull;
        uint32_t sizeClass = 0;
        uint64_t staged = ~0ull, stagedFrame = ~0ull; // this frame's copy in the upload ring
        bool watched = false;   // its pages were write-watched when it was last copied
        uint64_t copiedSeq = 0; // WriteWatchSeq() then: a page written after it, even re-armed by another entry, is a change
        bool hashed = false;    // its memory couldn't be watched (memory.cpp): hashed each frame instead
        uint32_t changes = 0;   // checks in a row that found it changed
        uint64_t dynamicUntil = 0; // changing every frame: copied each frame, unwatched, until then
    };
    std::unordered_map<uint64_t, Entry> entries;
    bool full = false;
    std::vector<IndexArena::Copy> pending;
    uint64_t hashed = 0, uploaded = 0; // bytes checked and copied, for the log line
} g_vertexArena;

// Decided at each frame's start (t1 is bound then), so a switch flipped mid-frame waits a frame.
// With the arena on, vertex and index data aren't read in place even where guest memory is mapped.
bool g_vertexCacheThisFrame = false;
namespace stablegeo { void BeginFrame(bool allowed); }
ID3D12Resource* VertexCacheBeginFrame()
{
    static LiveSwitch off("FM2_NO_VERTEX_CACHE");
    VertexArena& arena = g_vertexArena;
    g_vertexCacheThisFrame = false;
    static const bool arenaSetting = GetSettings().vertexArena; // (read once: the options screen's change is for the next start)
    static const bool forced = getenv("REGPU_MEASURE_FORCE_ARENA") != nullptr;
    stablegeo::BeginFrame(!off && arenaSetting && !forced && g_r.physical && WriteWatchUnavailable());
    if (off || !arenaSetting)
        return nullptr;
    // Where the write watch can't work (guest memory shared with the GPU can't be made read-only:
    // the main PC's 4070 and the FX's GTX 970), the arena would have to hash every buffer each frame
    // to see changes: 65 fps on the FX against 80 read in place. Read in place instead, from the
    // frame after the first failure. Without zero-copy the arena is the only way: it hashes.
    if (g_r.physical && WriteWatchUnavailable() && !forced) // measurement: keep the arena (hashing)
    {
        static bool logged = false;
        if (!logged)
            Log("vertex arena: off, vertex data is read in place (guest memory can't be write-watched)");
        logged = true;
        return nullptr;
    }
    if (!arena.buffer)
    {
        arena.buffer = CreateBuffer(VertexArena::kBytes, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Log("vertex arena: %s", arena.buffer ? "512 MB on the GPU for large vertex buffers" : "couldn't be created");
    }
    g_vertexCacheThisFrame = arena.buffer != nullptr;
    return arena.buffer.Get();
}

void FlushVertexCopies()
{
    VertexArena& arena = g_vertexArena;
    if (arena.pending.empty())
        return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = arena.buffer.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    C().list->ResourceBarrier(1, &b);
    for (const auto& c : arena.pending)
        C().list->CopyBufferRegion(arena.buffer.Get(), c.to, c.ring, c.from, c.bytes);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    arena.pending.clear();
}

// Where a large vertex buffer is this frame: its offset in the arena (arena true, read through
// t1) or in the upload ring (arena false: new or changed, copied into the arena at the frame's
// end). ~0 when neither has room (the caller copies it as before).
uint64_t VertexCacheLocked(uint32_t address, uint32_t bytes, bool& arenaHit)
{
    VertexArena& arena = g_vertexArena;
    arenaHit = false;
    if (bytes > (64u << 20))
        return ~0ull;
    if (arena.full && arena.entries.size())
    {
        Log("vertex arena: full, starting over (%zu buffers)", arena.entries.size());
        arena.entries.clear();
        arena.free.clear();
        arena.used = 0;
        arena.full = false;
    }
    const uint64_t key = uint64_t(address) << 32 ^ bytes;
    auto [it, inserted] = arena.entries.try_emplace(key);
    VertexArena::Entry& e = it->second;
    if (inserted)
    {
        uint32_t sizeClass = 12; // 4 KB
        while ((1ull << sizeClass) < bytes)
            sizeClass++;
        auto& list = arena.free[sizeClass];
        if (!list.empty())
        {
            e.offset = list.back();
            list.pop_back();
        }
        else if (arena.used + (1ull << sizeClass) <= VertexArena::kBytes)
        {
            e.offset = arena.used;
            arena.used += 1ull << sizeClass;
        }
        else
        {
            arena.entries.erase(it);
            arena.full = true;
            return ~0ull;
        }
        e.sizeClass = sizeClass;
    }
    if (e.checkedFrame == g_r.frame)
    {
        if (e.stagedFrame == g_r.frame)
            return e.staged;
        arenaHit = true;
        return e.offset;
    }
    e.checkedFrame = g_r.frame;
    const uint8_t* src = GuestPtr<uint8_t>(GpuPhysToGuest(address));
    const uint32_t physical = address & 0x1FFFFFFF;
    // Changed? Its pages are write-watched (memory.cpp): unchanged while none was written since
    // the last copy, no hashing. FM2_VERTEX_HASH=1 hashes every byte each frame instead (A/B).
    static LiveSwitch hashOnly("FM2_VERTEX_HASH");
    uint64_t hash = 0;
    bool unchanged;
    if (hashOnly || e.hashed)
    {
        hash = FullHash(src, bytes);
        arena.hashed += bytes;
        unchanged = !inserted && hash == e.hash;
    }
    else
        unchanged = !inserted && e.watched && WriteWatchClean(physical, bytes, e.copiedSeq);
    // FM2_VERTEX_VERIFY=1 (diagnostic): a buffer the watch calls unchanged is hashed anyway, and one
    // that changed without a write being seen is logged (its first 20) and copied.
    static LiveSwitch verify("FM2_VERTEX_VERIFY");
    if (verify && !hashOnly)
    {
        const uint64_t now = FullHash(src, bytes);
        if (unchanged && e.hash && now != e.hash)
        {
            static int logged = 0;
            if (logged++ < 20)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                VirtualQuery(src, &mbi, sizeof(mbi));
                Log("vertex arena: %08X (%u bytes, frame %llu) changed with no write seen: copied at seq %llu, now %llu, page protect %lX, watched %d",
                    address, bytes, (unsigned long long)g_r.frame, (unsigned long long)e.copiedSeq, (unsigned long long)WriteWatchSeq(), mbi.Protect,
                    int(e.watched));
            }
            unchanged = false;
        }
        hash = now;
    }
    if (unchanged)
    {
        e.changes = 0;
        arenaHit = true;
        return e.offset;
    }
    const UINT64 offset = RingAlloc((bytes + 15) & ~15u, 16);
    if (offset == ~0ull)
    {
        e.checkedFrame = ~0ull; // not staged: checked again next time
        return ~0ull;
    }
    // Rewritten frame after frame (or sharing pages with data that is): watching it would fault
    // on every write, so it is copied each frame for a while, then watched again.
    if ((e.watched || hashOnly) && !inserted && ++e.changes >= 4)
    {
        e.dynamicUntil = g_r.frame + 120;
        e.changes = 0;
    }
    e.watched = !hashOnly && g_r.frame >= e.dynamicUntil;
    e.copiedSeq = WriteWatchSeq() + 1; // (a write between now and the copy counts as after it: copied again)
    if (e.watched && !WriteWatchArm(physical, bytes)) // before the copy: a write after it faults and is seen
    {
        e.watched = false;
        e.hashed = true;
    }
    if (e.hashed && !hash)
        hash = FullHash(src, bytes);
    memcpy(Frame().ringCpu + offset, src, bytes);
    arena.uploaded += bytes;
    e.staged = offset;
    e.stagedFrame = g_r.frame;
    arena.pending.push_back({ Frame().ring.Get(), offset, e.offset, bytes });
    e.hash = hash;
    return offset;
}

uint64_t VertexCache(uint32_t address, uint32_t bytes, bool& arenaHit)
{
    std::lock_guard textureLock(g_textureMutex);
    return VertexCacheLocked(address, bytes, arenaHit);
}

// Stable geometry in video memory: with guest memory mapped for the GPU and no write watch (VertexCacheBeginFrame),
// large vertex buffers are read in place, over PCIe, in every draw: 65 MB of car a frame in the showroom, 5.2 ms of
// GPU time on a 4070 against 1.9 from video memory, and 9 ms at 4K on a 4090 behind a PCIe 3.0 CPU. Here a buffer
// that has not changed for a while gets a copy in the vertex arena, and a draw whose large buffers all have one reads
// them there (its table 2 is the second pair of descriptors, t1 = the arena). Anything else is read in place as before.
//
// Finding changes: a helper thread checks the copies in use against guest memory, a batch per frame: spot reads of
// every one, and the full hash of a few MB in rotation. A mismatch drops the copy, and the buffer is read in place from then on.
// So the first time a buffer is rewritten while it is being drawn it can show its old content for some frames (one or
// two, or about 15 for a small change the spot reads miss: a new tyre mark). One that was not drawn
// for some frames may have been streamed over (another piece of track at the same address): it is read in place until
// its full hash has been checked again.
// FM2_NO_STABLE_GEOMETRY=1 (live): off. FM2_VERTEX_VERIFY=1 hashes every copy at its use and logs stale ones.
namespace stablegeo
{
constexpr uint64_t kStableFrames = 60, kGapFrames = 3, kForgetFrames = 600;
constexpr uint64_t kCopyBudget = 1 << 20, kRotateBudget = 4 << 20, kVerifyBudget = 12 << 20;
struct Entry
{
    const uint8_t* source = nullptr;
    uint32_t bytes = 0;
    uint64_t offset = ~0ull; // in the arena; kept when the copy is dropped, for the next one
    uint64_t hash = 0, spots = 0;
    uint64_t seenFrame = ~0ull, stableSince = 0, retryFrame = 0, readyFrame = 0;
    uint64_t distrustBatch = 0; // trusted again by a full check of a later batch than this
    uint64_t result = ~0ull;    // this frame's answer
    bool resident = false, trusted = false;
};
struct Job
{
    Entry* entry;
    const uint8_t* source;
    uint64_t hash, spots;
    uint32_t bytes;
    bool full, match;
};
std::unordered_map<uint64_t, Entry> g_entries;
std::vector<Entry*> g_active; // residents drawn this frame
std::vector<Job> g_jobs;      // the helper's while g_state is 1
std::atomic<int> g_state{ 0 }; // 0 idle, 1 a batch to check, 2 checked
uint64_t g_batch = 1, g_cursor = 0, g_used = 0, g_copied = 0;
bool g_on = false, g_full = false;
uint64_t g_statHits = 0, g_statDraws = 0, g_statDropped = 0, g_statStale = 0, g_statResident = 0;

uint64_t Spots(const uint8_t* data, uint32_t bytes)
{
    return ContentHash(data, bytes, std::max<size_t>(256, (bytes / 24) & ~size_t(3)));
}

void Helper()
{
    for (;;)
    {
        g_state.wait(0);
        g_state.wait(2);
        if (g_state.load(std::memory_order_acquire) != 1)
            continue;
        for (Job& j : g_jobs)
            j.match = Spots(j.source, j.bytes) == j.spots && (!j.full || XXH3_64bits(j.source, j.bytes) == j.hash);
        g_state.store(2, std::memory_order_release);
        g_state.notify_all();
    }
}

bool Supported()
{
    static const bool ok = [] {
        D3D12_FEATURE_DATA_ARCHITECTURE a{};
        const bool uma = FAILED(g_r.device->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &a, sizeof(a))) || a.UMA;
        const uint32_t threads = std::thread::hardware_concurrency();
        const bool on = !uma && threads >= 8 && RendererDrawWorkers() == 0;
        Log("stable geometry: %s", on ? "on (unchanging vertex buffers are copied to video memory)" : uma ? "off (the GPU shares system memory)" : "off (too few CPU threads)");
        if (on)
            std::thread(Helper).detach();
        return on;
    }();
    return ok;
}

// At a frame's start, before its draws: takes the helper's answers and hands it the next batch.
void BeginFrame(bool allowed)
{
    static LiveSwitch off("FM2_NO_STABLE_GEOMETRY");
    g_on = allowed && !off && g_vertexArena.buffer && Supported();
    g_copied = 0;
    if (!g_on)
    {
        g_active.clear();
        return;
    }
    if (g_state.load(std::memory_order_acquire) == 1)
    {
        g_active.clear(); // still checking (a slow machine, or a very short frame): this frame's go with the next batch
        return;
    }
    for (const Job& j : g_jobs)
    {
        Entry& e = *j.entry;
        if (!e.resident || e.hash != j.hash)
            continue;
        if (!j.match)
        {
            e.resident = e.trusted = false;
            e.stableSince = g_r.frame;
            e.retryFrame = ~0ull; // it changes while in use (tyre marks, a damaged car): in place from here on (see Find)
            g_statDropped++;
        }
        else if (j.full && g_batch > e.distrustBatch)
            e.trusted = true;
    }
    g_jobs.clear();
    if (g_full)
    {
        Log("stable geometry: full, starting over (%zu buffers)", g_entries.size());
        g_entries.clear();
        g_active.clear();
        g_used = 0;
        g_full = false;
    }
    g_used = std::max(g_used, g_vertexArena.used);
    uint64_t rotate = 0, verify = 0, resident = 0;
    const size_t n = g_active.size();
    size_t next = g_cursor;
    for (size_t i = 0; i < n; i++)
    {
        Entry& e = *g_active[(g_cursor + i) % n];
        if (!e.resident)
            continue;
        resident += e.bytes;
        Job j{ &e, e.source, e.hash, e.spots, e.bytes, false, false };
        if (!e.trusted)
        {
            if ((j.full = verify < kVerifyBudget))
                verify += e.bytes;
        }
        else if (rotate < kRotateBudget)
        {
            j.full = true;
            rotate += e.bytes;
            next = g_cursor + i + 1;
        }
        g_jobs.push_back(j);
    }
    g_statResident = resident;
    g_cursor = n ? next % n : 0;
    g_active.clear();
    g_batch++;
    if (!g_jobs.empty())
    {
        g_state.store(1, std::memory_order_release);
        g_state.notify_all();
    }
    else
        g_state.store(0, std::memory_order_release);
}

// Where this buffer's copy is in the arena, ~0 to read it in place.
uint64_t Find(uint32_t address, uint32_t bytes, Entry*& entry)
{
    Entry& e = g_entries[uint64_t(address) << 32 | bytes];
    entry = &e;
    if (e.seenFrame == g_r.frame)
        return e.result;
    const bool gap = e.seenFrame == ~0ull || g_r.frame - e.seenFrame > kGapFrames;
    if (e.retryFrame && (e.seenFrame == ~0ull || g_r.frame - e.seenFrame > kForgetFrames))
        e.retryFrame = 0; // unused for long: probably something else at this address now
    e.seenFrame = g_r.frame;
    e.result = ~0ull;
    if (!e.resident)
    {
        if (gap)
            e.stableSince = g_r.frame;
        return ~0ull;
    }
    if (gap)
    {
        e.trusted = false;
        e.distrustBatch = g_batch;
    }
    g_active.push_back(&e);
    if (!e.trusted || g_r.frame < e.readyFrame)
        return ~0ull;
    if (static LiveSwitch verify("FM2_VERTEX_VERIFY"); verify && XXH3_64bits(e.source, bytes) != e.hash && g_statStale++ < 40)
        Log("stable geometry: %08X (%u bytes) stale in frame %llu, spots %s", address, bytes, (unsigned long long)g_r.frame,
            Spots(e.source, bytes) == e.spots ? "same" : "differ");
    return e.result = e.offset;
}

// A buffer read in place this frame: copied into the arena (at the frame's end) once it has been stable for a while.
void Consider(uint32_t address, uint32_t bytes, Entry& e)
{
    if (e.resident || g_full || g_r.frame < e.retryFrame || g_r.frame - e.stableSince < kStableFrames || bytes > (32u << 20) ||
        (g_copied && g_copied + bytes > kCopyBudget))
        return;
    if (e.offset == ~0ull)
    {
        const uint64_t at = (g_used + 255) & ~255ull;
        if (at + bytes > VertexArena::kBytes)
        {
            g_full = true;
            return;
        }
        e.offset = at;
        g_used = at + bytes;
    }
    const UINT64 ring = RingAlloc((bytes + 15) & ~15u, 16);
    if (ring == ~0ull)
        return;
    e.source = GuestPtr<uint8_t>(GpuPhysToGuest(address));
    e.bytes = bytes;
    // Hashed before it is copied: a write in between leaves the copy newer than its hash, which the checks see.
    e.hash = XXH3_64bits(e.source, bytes);
    e.spots = Spots(e.source, bytes);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    memcpy(Frame().ringCpu + ring, e.source, bytes);
    g_vertexArena.pending.push_back({ Frame().ring.Get(), ring, e.offset, bytes });
    g_copied += bytes;
    e.resident = true;
    e.trusted = false; // until a full check after the copy
    e.distrustBatch = g_batch;
    e.readyFrame = g_r.frame + 1;
}
}

ID3D12Resource* StableGeometryArena() { return stablegeo::g_on ? g_vertexArena.buffer.Get() : nullptr; }

// Compile activity, for the on-screen overlay and FM2_PERF.
struct CompileStats
{
    std::atomic<int> busy{ 0 };            // jobs (shader compiles, pipeline builds) in flight
    std::atomic<uint32_t> shadersBuilt{ 0 }, shadersCached{ 0 }, pipelinesBuilt{ 0 }, pipelinesLoaded{ 0 };
    std::atomic<uint64_t> lastColdMs{ 0 };  // steady-clock ms of the last real compile
    std::atomic<uint32_t> warmTotal{ 0 }, warmDone{ 0 };
    std::atomic<uint32_t> staticDone{ 0 }, staticTotal{ 0 }; // first boot: static shaders compiled / to compile
    std::mutex mutex;
    std::string current;                    // what the oldest in-flight job is
    std::chrono::steady_clock::time_point currentSince;
    void Begin(const std::string& what)
    {
        std::lock_guard lock(mutex);
        if (busy.load() == 0)
            currentSince = std::chrono::steady_clock::now();
        current = what;
        busy++;
    }
    void End(bool cold)
    {
        busy--;
        if (cold)
            lastColdMs = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
} g_stats;

// Everything the title has ever bound is recorded (shader microcode as files in
// shadercache/, pipeline states in pipelines.manifest) so later runs rebuild all of
// it in the background at boot instead of stalling the first time a race needs it.
// Cache files written off the command processor thread: opening a file can take
// milliseconds (more with a virus scanner), which showed as frame spikes whenever a race
// met a new pipeline.
struct DiskWriter
{
    std::mutex mutex;
    std::condition_variable cv, idle;
    std::deque<std::function<void()>> queue;
    bool busy = false;

    void Push(std::function<void()> job)
    {
        static std::once_flag started;
        std::call_once(started, [this] {
            std::thread([this] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                for (;;)
                {
                    std::function<void()> next;
                    {
                        std::unique_lock lock(mutex);
                        cv.wait(lock, [this] { return !queue.empty(); });
                        next = std::move(queue.front());
                        queue.pop_front();
                        busy = true;
                    }
                    next();
                    std::lock_guard lock(mutex);
                    busy = false;
                    if (queue.empty())
                        idle.notify_all();
                }
            }).detach();
        });
        {
            std::lock_guard lock(mutex);
            queue.push_back(std::move(job));
        }
        cv.notify_one();
    }
    // Waits until everything queued is written (at exit).
    void Flush()
    {
        std::unique_lock lock(mutex);
        idle.wait_for(lock, std::chrono::seconds(5), [this] { return queue.empty() && !busy; });
    }
} g_diskWriter;

struct Manifest
{
    std::mutex mutex;
    std::unordered_set<PipelineKey, PipelineKeyHash> known;
    std::vector<PipelineKey> pending; // loaded at start, not built yet
    size_t next = 0;
    std::unordered_set<uint64_t> shaderFiles;

    static std::filesystem::path Path() { return UserDir() / "pipelines.manifest"; }
    static std::filesystem::path UcodePath(bool pixel, uint64_t hash)
    {
        char name[48];
        snprintf(name, sizeof(name), "%s_%016llx.ucode", pixel ? "ps" : "vs", (unsigned long long)hash);
        return UserDir() / "shadercache" / name;
    }
    void Load()
    {
        std::ifstream in(Path());
        std::string line;
        while (std::getline(in, line))
        {
            PipelineKey k{};
            unsigned long long vs, ps;
            if (sscanf(line.c_str(), "P %llx %llx %x %x %x %x %x", &vs, &ps, &k.blend, &k.depth, &k.stencilMaskMode, &k.flags, &k.fetchMask) >= 6)
            {
                k.vs = vs;
                k.ps = ps;
                if (known.insert(k).second)
                    pending.push_back(k);
            }
        }
        g_stats.warmTotal = uint32_t(pending.size());
        Log("renderer: manifest lists %zu pipelines to rebuild", pending.size());
    }
    void RecordPipeline(const PipelineKey& k)
    {
        std::lock_guard lock(mutex);
        if (!known.insert(k).second)
            return;
        g_diskWriter.Push([k] {
            std::ofstream out(Path(), std::ios::app);
            out << "P " << std::hex << k.vs << ' ' << k.ps << ' ' << k.blend << ' ' << k.depth << ' ' << k.stencilMaskMode << ' ' << k.flags;
            if (k.fetchMask) // (a 7th field only when set: older readers stop at the 6th)
                out << ' ' << k.fetchMask;
            out << '\n';
        });
    }
    void RecordShader(bool pixel, uint64_t hash, const std::vector<uint32_t>& codeBE)
    {
        std::lock_guard lock(mutex);
        if (codeBE.empty() || !shaderFiles.insert(hash).second)
            return;
        g_diskWriter.Push([path = UcodePath(pixel, hash), code = codeBE] {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec))
                std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        });
    }
    static bool LoadShader(bool pixel, uint64_t hash, std::vector<uint32_t>& out)
    {
        std::ifstream in(UcodePath(pixel, hash), std::ios::binary | std::ios::ate);
        if (!in)
            return false;
        out.resize(size_t(in.tellg()) / 4);
        in.seekg(0);
        in.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size() * 4));
        return !out.empty();
    }
} g_manifest;

// Shader compilation runs on worker threads so the command processor never
// stalls on fxc: a draw whose shaders are still compiling is skipped. The
// bytecode is cached on disk by HLSL hash, so later runs start warm.
// Shader cache entries' seed: pixel 3 since they compile without FM2_VERTEX_STAGE (the 1 entries
// sampled without mipmapping); pixel 4 and vertex 5 since the register file compiles as variables
// (RegistersAsVariables: the cache is keyed on the HLSL before that rewrite).
// Experiment (Hyper, generic): REGPU_HYPER_SHADER_OPT=0-3 compiles game shaders with fxc optimisation level 0-3 instead of
// D3DCOMPILE_SKIP_OPTIMIZATION (-1, the default). Slower first compiles (cached afterwards); the level is in the cache seed.
int ShaderOptLevel()
{
    static const int level = getenv("REGPU_HYPER_SHADER_OPT") ? std::clamp(atoi(getenv("REGPU_HYPER_SHADER_OPT")), -1, 3) : -1;
    return level;
}

uint64_t CacheSeed(bool pixel)
{
    const uint64_t base = RegistersAsArray() ? (pixel ? 3 : 2) : (pixel ? 4 : 5);
    return (ShaderOptLevel() < 0 ? base : base + 16 * uint64_t(ShaderOptLevel() + 1));
}


std::filesystem::path ShaderCachePath(uint64_t key)
{
    char name[32];
    snprintf(name, sizeof(name), "%016llx.dxbc", (unsigned long long)key);
    return UserDir() / "shadercache" / name;
}

struct ShaderCompiler
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<CompiledShader*> queue;
    std::deque<CompiledShader*> background; // static shaders: compiled when nothing urgent waits
    std::vector<std::thread> workers;
    std::atomic<int> jobs{ 0 };   // urgent, queued or compiling (holds wait for these)
    std::atomic<int> waiting{ 0 }; // background, queued or parked
    // Once the game runs, background pushes (memory-scan finds: mostly stale copies the
    // game never draws) are parked instead: translated, compiled only if a draw promotes them.
    std::atomic<bool> park{ false };
    std::unordered_set<const CompiledShader*> parked;

    void Start()
    {
        std::filesystem::create_directories(UserDir() / "shadercache");
        // All but one core: the first boot compiles the whole game behind the overlay.
        const unsigned n = std::max(2u, std::thread::hardware_concurrency() - 1);
        for (unsigned i = 0; i < n; i++)
            workers.emplace_back([this] { Run(); });
        for (auto& w : workers)
            w.detach();
    }

    void Push(CompiledShader* cs, bool later = false)
    {
        {
            std::lock_guard lock(mutex);
            if (later)
            {
                waiting++;
                if (park.load())
                    parked.insert(cs);
                else
                    background.push_back(cs);
            }
            else
            {
                jobs++;
                queue.push_back(cs);
            }
        }
        cv.notify_one();
    }

    // A shader no draw waits for (the motion-vector variants: draws go without motion until theirs is
    // ready): compiled when nothing urgent is queued, parked or not, and never part of what a hold waits for.
    void PushQuiet(CompiledShader* cs)
    {
        {
            std::lock_guard lock(mutex);
            waiting++;
            background.push_back(cs);
        }
        cv.notify_one();
    }

    // Moves a background shader something now needs to the front of the urgent queue.
    void Promote(const CompiledShader& cs)
    {
        if (cs.state.load(std::memory_order_relaxed) != CompiledShader::Pending || !waiting.load(std::memory_order_relaxed))
            return;
        bool found = false;
        {
            std::lock_guard lock(mutex);
            if (parked.erase(&cs))
                found = true;
            else if (auto it = std::find(background.begin(), background.end(), &cs); it != background.end())
            {
                background.erase(it);
                found = true;
            }
            if (found)
            {
                waiting--;
                jobs++;
                queue.push_front(const_cast<CompiledShader*>(&cs));
            }
        }
        // A worker may be asleep (nothing was queued): a promoted parked shader sat in the queue, report #92.
        if (found)
            cv.notify_one();
    }

    void Run()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;)
        {
            CompiledShader* cs;
            bool urgent;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [this] { return !queue.empty() || !background.empty(); });
                urgent = !queue.empty();
                auto& from = urgent ? queue : background;
                cs = from.front();
                from.pop_front();
                if (!urgent)
                    waiting--;
            }
            if (urgent)
            {
                char label[64];
                snprintf(label, sizeof(label), "%s %08llx", cs->pixel ? "pixel shader" : "vertex shader", (unsigned long long)(cs->hash >> 32));
                g_stats.Begin(label);
                Compile(*cs);
                g_stats.End(true);
                jobs--;
            }
            else
                Compile(*cs);
        }
    }

    static UINT OptFlags()
    {
        switch (ShaderOptLevel())
        {
        case 0: return D3DCOMPILE_OPTIMIZATION_LEVEL0;
        case 1: return D3DCOMPILE_OPTIMIZATION_LEVEL1;
        case 2: return D3DCOMPILE_OPTIMIZATION_LEVEL2;
        case 3: return D3DCOMPILE_OPTIMIZATION_LEVEL3;
        default: return D3DCOMPILE_SKIP_OPTIMIZATION;
        }
    }

    static void Compile(CompiledShader& cs)
    {
        ComPtr<ID3DBlob> errors;
        // Runtime compiles skip optimisation: fxc can take minutes on the
        // larger translated shaders.
        const auto start = std::chrono::steady_clock::now();
        // The translated source picks its sampling form per stage (see hlsl.cpp: a vertex
        // shader cannot sample with an implicit LOD).
        // Only for vertex shaders: D3DCompile ends the list at a null *name*, so { "FM2_VERTEX_STAGE",
        // nullptr } still defined it, and every pixel shader sampled at the bias as an absolute LOD
        // (mip 0): no mipmapping anywhere, minified ground textures sparkled (the grainy asphalt,
        // sand and gravel since 0.5.3).
        const D3D_SHADER_MACRO vertexMacros[] = { { "FM2_VERTEX_STAGE", "" }, { nullptr, nullptr } };
        const std::string hlsl = RegistersAsVariables(cs.info.hlsl);
        const HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), nullptr, cs.pixel ? nullptr : vertexMacros, nullptr, "main",
            cs.pixel ? "ps_5_1" : "vs_5_1", OptFlags() | D3DCOMPILE_ENABLE_UNBOUNDED_DESCRIPTOR_TABLES, 0, &cs.code, &errors);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (FAILED(hr))
        {
            Log("renderer: %s %016llx failed to compile:\n%s", cs.pixel ? "ps" : "vs", (unsigned long long)cs.hash,
                errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
            cs.state.store(CompiledShader::Failed, std::memory_order_release);
            return;
        }
        g_stats.shadersBuilt++;
        if (ms > 200)
            Log("renderer: %s %016llx compiled in %.0f ms (background)", cs.pixel ? "ps" : "vs", (unsigned long long)cs.hash, ms);
        std::ofstream(ShaderCachePath(cs.cacheKey), std::ios::binary)
            .write(static_cast<const char*>(cs.code->GetBufferPointer()), std::streamsize(cs.code->GetBufferSize()));
        cs.state.store(CompiledShader::Ready, std::memory_order_release);
    }
} g_compiler;

// Shaders by canonical key: the microcode with the vertex fetch fields the title patches at
// load masked out. A patched copy of a translated shader shares its HLSL and bytecode and
// only needs its own fetch layout (TranslateVertexFetchLayout), not a full translation
// (which took up to ~18 ms on the command processor for a large shader).
std::unordered_map<uint64_t, const CompiledShader*> g_canonical;
// Bytecode already loaded, by HLSL hash: a shader whose HLSL matches one in memory doesn't
// read the shader cache from disk again.
std::unordered_map<uint64_t, ComPtr<ID3DBlob>> g_bytecode;

uint64_t CanonicalKey(const ucode::Shader& parsed)
{
    std::vector<uint32_t> w = parsed.words;
    for (const ucode::Cf& cf : parsed.cf)
    {
        if (cf.IsExec())
            for (uint32_t k = 0; k < cf.count(); k++)
            {
                const uint32_t index = cf.address() + k;
                if (!((cf.sequence() >> (2 * k)) & 1) || (index + 1) * 3 > w.size() || (w[index * 3] & 0x1F) != 0)
                    continue;
                w[index * 3] &= ~0x1FF00000u;   // fetch constant
                w[index * 3 + 1] &= 0x80000000u; // swizzle, format, sign, rounding, exponent, mini
                w[index * 3 + 2] &= 0x80000000u; // stride, offset
            }
        if (cf.IsEnd())
            break;
    }
    return Fnv(w.data(), w.size() * 4, 0x5A17);
}

// background: queued behind everything a draw needs (the static shader set).
// Live pixel shader edits (the debug server's "ps HASH EXPR"): draws with that shader use an alias hash
// instead, translated afresh with its output replaced, so they get their own pipelines and the original
// shader is untouched (shaders are never removed). A new edit gets a new alias; clearing it goes back.
std::mutex g_psEditMutex;
std::unordered_map<uint64_t, uint64_t> g_psEditAlias; // shader -> alias
std::unordered_map<uint64_t, std::string> g_psEditExpr; // alias -> the expression it returns
std::atomic<bool> g_psEdits{ false };
std::unordered_set<uint64_t> g_psEditEver; // every alias made (kept out of the pipeline manifest)
std::atomic<bool> g_psEditMade{ false }; // set (under g_psEditMutex) with the first alias, never cleared
// The debug server's drawstats: draws per (vs, ps) over one frame.
std::atomic<int> g_drawStats{ 0 }; // 1 armed for the next frame, 2 counting, 0 off
std::mutex g_drawStatsMutex;
std::map<std::pair<uint64_t, uint64_t>, uint32_t> g_drawStatsCounts;
bool IsPsEditAlias(uint64_t hash)
{
    // Asked several times a draw and edits are rare: no lock until one is made. A draw only holds an alias
    // from PsEditAlias, which took the mutex the flag was set under, so it sees the flag.
    if (!g_psEditMade.load(std::memory_order_relaxed) && !g_sw_FM2_PS_EDIT_LOCK)
        return false;
    std::lock_guard lock(g_psEditMutex);
    return g_psEditEver.count(hash) != 0;
}
// Hyper lean fetch: the alias hash of a pixel shader's variant without the fetch helper's run-time texture-mode
// checks (DrawImpl picks it per draw). Registered as an edit alias so the pipeline manifest leaves it out.
std::unordered_set<uint64_t> g_leanFetchAliases;
uint64_t LeanFetchAlias(uint64_t hash)
{
    const uint64_t alias = hash ^ 0x4C45414E46455443ull;
    thread_local std::unordered_set<uint64_t> made;
    if (made.insert(alias).second)
    {
        std::lock_guard lock(g_psEditMutex);
        g_leanFetchAliases.insert(alias);
        g_psEditEver.insert(alias);
    }
    return alias;
}
bool IsLeanFetchAlias(uint64_t hash)
{
    std::lock_guard lock(g_psEditMutex);
    return g_leanFetchAliases.count(hash) != 0;
}
// Hyper lean fetch v2 (REGPU_HYPER_LEAN_FETCH=2): the variant bakes each used slot's texture-mode state (mirror, border,
// axis clamp and exponent bits of tinfo.x, the whole tinfo.w: type and swizzle, and whether the resolve scale applies)
// as literals, so the compiler folds the fetch helper's checks for every draw, not only plain ones.
struct BakedFetch
{
    uint32_t x[32] = {}, w[32] = {};
    uint8_t s[32] = {};
    uint32_t fastMul = 0; // REGPU_HYPER_LEAN_FETCH=3: plain multiplies too (3D draws only, see DrawImpl)
};
std::unordered_map<uint64_t, BakedFetch> g_bakedFetch;
uint64_t BakedFetchAlias(uint64_t hash, uint32_t used, const uint32_t (*tinfo)[4], const float (*tbias)[4], bool fastMul)
{
    BakedFetch b;
    b.fastMul = fastMul;
    for (uint32_t m = used; m; m &= m - 1)
    {
        const uint32_t slot = uint32_t(std::countr_zero(m));
        b.x[slot] = tinfo[slot][0] & 0xFFFF00u;
        b.w[slot] = tinfo[slot][3];
        b.s[slot] = tbias[slot][2] > 0.0f && (tbias[slot][2] != 1.0f || tbias[slot][3] != 1.0f);
    }
    const uint64_t alias = Fnv(&b, sizeof(b), hash ^ 0x42414B4546455443ull);
    thread_local std::unordered_set<uint64_t> made;
    thread_local std::unordered_map<uint64_t, uint32_t> perShader;
    if (!made.count(alias))
    {
        if (++perShader[hash] > 24)
            return 0; // too many texture-state combinations for this shader: keep the generic one
        made.insert(alias);
        std::lock_guard lock(g_psEditMutex);
        g_bakedFetch.emplace(alias, b);
        g_psEditEver.insert(alias);
    }
    return alias;
}
bool GetBakedFetch(uint64_t hash, BakedFetch& out)
{
    std::lock_guard lock(g_psEditMutex);
    auto it = g_bakedFetch.find(hash);
    if (it == g_bakedFetch.end())
        return false;
    out = it->second;
    return true;
}
uint64_t PsEditAlias(uint64_t hash)
{
    if (!g_psEdits.load(std::memory_order_relaxed))
        return hash;
    std::lock_guard lock(g_psEditMutex);
    auto it = g_psEditAlias.find(hash);
    return it == g_psEditAlias.end() ? hash : it->second;
}

// The car body's dirt map (a DXT1 1024x128 the game updates as dirt builds up) is wrapped round the car:
// the body vertex shader takes u from an atan2 of the normal, whose branch cut runs along the top centre
// line, so u is ~1 on one side of the bonnet and ~0 on the other. The triangles across that line
// interpolate the long way round and squeeze the whole map into a strip: once there is dirt, dark streaks
// along the bonnet (the AE86 at Tsukuba from lap 2). Seam-safe sampling: those vertex shaders also output
// frac(u + 0.5) (o[9], with a flag in .y), and pixel shaders that sample at that u take whichever of the
// two changes less across the pixel. Elsewhere both give the same texel. FM2_NO_SEAM_FIX=1 turns it off.
// The easter egg's squash, for every mesh of a car (body, tyres, brakes, glass): the clip position is moved
// by K (opos.xyw - o.xyw), the reference car's axes scaled about its origin (dealer.cpp DealerCarDraw), so
// all of a car's parts squash together whatever transform each was drawn with. Off (vsquash zero) normally.
bool AddCarSquash(std::string& hlsl)
{
    static const std::string end = "}\nvoid GuestVS(uint vindex, out float4 opos, out float4 o[16])\n";
    const size_t e = hlsl.find(end);
    if (e == std::string::npos)
        return false;
    hlsl.insert(e, "            if (vsquash[3].w > 0) { float3 q = opos.xyw - float3(vsquash[0].w, vsquash[1].w, vsquash[2].w);\n"
                   "                opos += float4(dot(vsquash[0].xyz, q), dot(vsquash[1].xyz, q), dot(vsquash[2].xyz, q), dot(vsquash[3].xyz, q)); }\n");
    return true;
}

// Other car meshes: their positions are dequantised like the body's, q * w + vc[191] (tyres), or + vc[184] in
// a lit shader (brake discs and calipers, number plates; the unlit ones draw shadow maps, in the light's view).
// The driver is skinned (bones from vc[60 + a0], c8-c11 into the world, c28-c31 onto the screen): `originRow`
// 31 tells dealer.cpp where its origin is.
bool MarkCarPart(std::string& hlsl, uint8_t& originRow)
{
    if (hlsl.find("(vc[(60 + a0) & 255]") != std::string::npos && hlsl.find(" + (vc[31].xyzw); opos.xyzw") != std::string::npos &&
        hlsl.find("vc[32]") != std::string::npos)
    {
        originRow = 31;
        return AddCarSquash(hlsl);
    }
    static const std::regex tyre(R"(\(r\[\d+\]\.\w+\), \(r\[\d+\]\.wwww\)\) \+ \(vc\[191\])");
    static const std::regex part(R"(\(r\[\d+\]\.\w+\), \(r\[\d+\]\.wwww\)\) \+ \(vc\[184\])");
    const bool car = std::regex_search(hlsl, tyre) || (std::regex_search(hlsl, part) && hlsl.find("vc[32]") != std::string::npos);
    return car && AddCarSquash(hlsl);
}

// Returns true for a car-body vertex shader (it also gets the easter egg's bounce: see dealer.cpp).
bool ApplyDirtSeamFix(std::string& hlsl, bool pixel)
{
    static LiveSwitch off("FM2_NO_SEAM_FIX");
    if (!pixel)
    {
        // o[0].z = u (from the angle), o[0].w = v; o[9] is free in these shaders.
        static const std::string uv = "(r[0].wwww) + (vc[189].xxxx); s = (vc[190].x) + (r[0].y); ps = s; o[0].z = v.z; o[0].w = s.xxxx.w; }";
        const size_t at = hlsl.find(uv);
        if (at == std::string::npos)
            return false;
        if (!off && hlsl.find("o[9]") == std::string::npos)
            hlsl.insert(at + uv.size(), " o[9] = float4(frac(o[0].z + 0.5), 1, 0, 0);");
        AddCarSquash(hlsl);
        return true;
    }
    if (off)
        return false;
    static const std::string coord = "float3(r[0].z, r[0].w, r[0].x)";
    static const std::string init = "for (int j = 0; j < 16; j++) r[j] = input.o[j];";
    const size_t start = hlsl.find(init);
    if (start == std::string::npos || hlsl.find(coord) == std::string::npos)
        return false;
    // Chosen before the shader's control-flow loop (derivatives there would be per-branch).
    hlsl.insert(start + init.size(),
        "\n    float seamU = input.o[9].y > 0.5 && fwidth(input.o[9].x) < fwidth(input.o[0].z) ? input.o[9].x - 0.5 : input.o[0].z;");
    for (size_t at; (at = hlsl.find(coord)) != std::string::npos;)
        hlsl.replace(at, coord.size(), "float3(input.o[9].y > 0.5 ? seamU : r[0].z, r[0].w, r[0].x)");
    return false;
}

const CompiledShader& GetShaderLocked(uint64_t hash, const std::vector<uint32_t>& codeBE, bool pixel, bool background);
// In front of each thread's map, a direct-mapped copy: the map's hash and node hop were ~1.5% of the command
// processor (two lookups a draw, mostly the same few shaders). Shaders are never removed, so an entry never goes stale.
struct RecentShader
{
    uint64_t hash = 0;
    const CompiledShader* cs = nullptr;
};
thread_local RecentShader t_recentShaders[256];
inline RecentShader& RecentShaderSlot(uint64_t hash) { return t_recentShaders[size_t(hash * 0x9E3779B97F4A7C15ull >> 56)]; }
// Shaders are never removed: each thread remembers the ones it looked up (no lock per draw).
const CompiledShader& GetShader(uint64_t hash, const std::vector<uint32_t>& codeBE, bool pixel, bool background = false)
{
    // A shader this thread already looked up as a background one (DrainScan, on the command processor) may be parked:
    // a draw that needs it moves it to the compile queue, as GetShaderLocked does. Without this the race waited 180 s
    // on a parked shader nothing compiled, on the loading screen with the race's sound playing (report #92: only a
    // shader not in the cache, there because low performance mode keys its shaders apart).
    // FM2_SHADER_MEMO_NO_PROMOTE (a live switch): as before.
    static LiveSwitch noPromote("FM2_SHADER_MEMO_NO_PROMOTE");
    const auto found = [&](const CompiledShader& cs) -> const CompiledShader& {
        if (!background && cs.state.load(std::memory_order_relaxed) == CompiledShader::Pending && !noPromote)
            g_compiler.Promote(cs);
        return cs;
    };
    RecentShader& hot = RecentShaderSlot(hash);
    const bool useRecent = !g_sw_FM2_SHADER_MAP_ONLY;
    if (useRecent && hot.cs && hot.hash == hash)
    {
        MemoStat(t_memoStats.shaderHit);
        return found(*hot.cs);
    }
    MemoStat(t_memoStats.shaderMiss);
    thread_local std::unordered_map<uint64_t, const CompiledShader*> known;
    if (auto it = known.find(hash); it != known.end())
    {
        if (useRecent)
            hot = { hash, it->second };
        return found(*it->second);
    }
    std::lock_guard shaderLock(g_shaderMutex);
    const CompiledShader& cs = GetShaderLocked(hash, codeBE, pixel, background);
    known.emplace(hash, &cs);
    if (useRecent)
        hot = { hash, &cs };
    return cs;
}
// In g_r.shaders? One this thread has looked up is there for good (GetShaderLocked only adds).
bool ShaderInMap(uint64_t hash)
{
    const RecentShader& hot = RecentShaderSlot(hash);
    if (hot.cs && hot.hash == hash && !g_sw_FM2_SHADER_MAP_ONLY)
        return true;
    return g_r.shaders.find(hash) != g_r.shaders.end();
}

// The shipped bytecode for a shader cache key (gpu/shader_seed.h), or nullptr. A map: the seed also holds
// the pixel shader variants, hundreds of entries.
const SeedShader* FindSeedShader(uint64_t key)
{
    static const std::unordered_map<uint64_t, const SeedShader*> byKey = [] {
        std::unordered_map<uint64_t, const SeedShader*> m;
        for (const SeedShader& s : kSeedShaders)
            m.emplace(s.key, &s);
        return m;
    }();
    const auto it = byKey.find(key);
    return it == byKey.end() ? nullptr : it->second;
}

const CompiledShader& GetShaderLocked(uint64_t hash, const std::vector<uint32_t>& codeBE, bool pixel, bool background)
{
    auto it = g_r.shaders.find(hash);
    if (it != g_r.shaders.end())
    {
        if (!background)
            g_compiler.Promote(*it->second);
        return *it->second;
    }
    static std::once_flag started;
    std::call_once(started, [] { g_compiler.Start(); });
    auto& slot = g_r.shaders[hash];
    slot = std::make_unique<CompiledShader>();
    CompiledShader& cs = *slot;
    cs.hash = hash;
    cs.pixel = pixel;
    // Not saved yet: the memory scan also finds stale copies in freed blocks (heap links
    // over the first words), so only shaders a pipeline uses go into the cache.
    cs.ucodeBE = codeBE;
    const auto getStart = std::chrono::steady_clock::now();
    static LiveSwitch perfLog("FM2_PERF");
    const char* path = "full";
    struct LogSlow
    {
        std::chrono::steady_clock::time_point start;
        const CompiledShader& cs;
        const char*& path;
        ~LogSlow()
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (perfLog && ms > 5.0)
                Log("perf: GetShader %s %016llx took %.1f ms (%s, %zu dwords)", cs.pixel ? "ps" : "vs", (unsigned long long)cs.hash, ms, path,
                    cs.ucodeBE.size());
        }
    } logSlow{ getStart, cs, path };
    const ucode::Shader parsed = ucode::Parse(codeBE.data(), uint32_t(codeBE.size()), pixel);
    static LiveSwitch noCanonical("FM2_NO_CANONICAL");
    // Baked vertex fetch puts each copy's layout in its code, so copies can't share one compile.
    const uint64_t canonical = pixel || noCanonical || BakedVertexFetch() || IsPsEditAlias(hash) ? 0 : CanonicalKey(parsed);
    if (canonical)
        path = g_canonical.count(canonical) ? (g_canonical[canonical]->IsReady() ? "full, layout fallback" : "full, base not ready") : "full, new canonical";
    if (canonical)
        if (auto c = g_canonical.find(canonical); c != g_canonical.end() && c->second->IsReady())
        {
            const CompiledShader& base = *c->second;
            TranslatedShader layout;
            if (TranslateVertexFetchLayout(parsed, layout))
            {
                cs.info.ok = true;
                cs.info.usedTextureSlots = base.info.usedTextureSlots;
                cs.info.constantsUsed = base.info.constantsUsed; // same ALU code
                cs.info.constantMask = base.info.constantMask;
                cs.info.interpolatorsWritten = base.info.interpolatorsWritten;
                cs.info.readsBools = base.info.readsBools; // same control flow
                cs.info.readsLoops = base.info.readsLoops;
                cs.info.vertexFetchLayout = std::move(layout.vertexFetchLayout);
                cs.info.vertexFetchConstants = std::move(layout.vertexFetchConstants);
                cs.info.positionFetch = layout.positionFetch;
                cs.cacheKey = base.cacheKey;
                cs.code = base.code;
                cs.hlslSource = &base;
                cs.carBody = base.carBody;
                cs.carPart = base.carPart;
                cs.carOriginRow = base.carOriginRow;
                cs.state = CompiledShader::Ready;
                g_stats.shadersCached++;
                path = "variant";
                return cs;
            }
        }
    cs.info = TranslateShader(parsed);
    // Only a translation whose fetches all read vfl can stand in for its patched copies; one
    // with baked fetch fields would hand them the wrong layout.
    if (canonical && cs.info.ok)
        if (TranslatedShader check; TranslateVertexFetchLayout(parsed, check))
            g_canonical.emplace(canonical, &cs);
    if (!cs.info.ok)
    {
        Log("renderer: %s %016llx not translated: %s", pixel ? "ps" : "vs", (unsigned long long)hash, cs.info.error.c_str());
        // FM2_DUMP_SHADERS: keep the microcode too, so a missing instruction can be looked
        // at with tools/xenos_dis (the on-load dump only covers shaders that get this far).
        static const bool dumpShaders = getenv("FM2_DUMP_SHADERS") != nullptr;
        if (dumpShaders)
        {
            const auto dir = UserDir() / "shaders";
            std::filesystem::create_directories(dir);
            char name[64];
            snprintf(name, sizeof(name), "fail_%s_%016llx.bin", pixel ? "ps" : "vs", (unsigned long long)hash);
            std::ofstream(dir / name, std::ios::binary)
                .write(reinterpret_cast<const char*>(cs.ucodeBE.data()), std::streamsize(cs.ucodeBE.size() * 4));
        }
        cs.state = CompiledShader::Failed;
        return cs;
    }
    cs.carBody = ApplyDirtSeamFix(cs.info.hlsl, pixel);
    cs.carPart = !pixel && !cs.carBody && MarkCarPart(cs.info.hlsl, cs.carOriginRow);
    if (cs.carBody)
        Log("renderer: vs %016llx is a car body", (unsigned long long)hash);
    if (g_dumpHlsl)
    {
        std::filesystem::create_directories("out/hlsl");
        char name[64];
        snprintf(name, sizeof(name), "out/hlsl/%s_%016llx.hlsl", pixel ? "ps" : "vs", (unsigned long long)hash);
        if (FILE* f = fopen(name, "wb"))
        {
            fwrite(cs.info.hlsl.data(), 1, cs.info.hlsl.size(), f);
            fclose(f);
        }
    }
    // Debug: FM2_DEBUG_VS=<hash>:<statement> appends a statement to that vertex
    // shader's guest program (it can read r[] and write o[]).
    if (const char* dbg = getenv("FM2_DEBUG_VS"); dbg && !pixel && strtoull(dbg, nullptr, 16) == hash)
        if (const char* stmt = strchr(dbg, ':'))
        {
            // "<hash>:@<block>:<statement>" inserts at the start of control-flow block <block>.
            std::string s = stmt + 1, marker = "}\nvoid GuestVS(uint vindex, out float4 opos, out float4 o[16])\n";
            if (s[0] == '@')
            {
                const size_t colon = s.find(':');
                marker = "        if (cfpc == " + s.substr(1, colon - 1) + "u)\n        {\n";
                s = s.substr(colon + 1);
            }
            if (size_t at = cs.info.hlsl.find(marker); at != std::string::npos)
                cs.info.hlsl.insert(marker[0] == '}' ? at : at + marker.size(), "            " + s + "\n");
        }
    // Debug: FM2_TINT_PS=h1,h2,... paints those pixel shaders in distinct flat
    // colours (red, green, blue, yellow, magenta, cyan, white, orange, ...).
    if (const char* list = getenv("FM2_TINT_PS"); list && pixel)
    {
        static const char* kTints[] = { "1,0,0", "0,1,0", "0,0,1", "1,1,0", "1,0,1", "0,1,1", "1,1,1", "1,0.5,0", "0.5,0,1", "0,0.5,0.3",
            "0.5,0.5,0.5", "0.3,0.15,0" };
        int n = 0;
        for (const char* s = list; *s && n < 12; n++)
        {
            char* end;
            const uint64_t h = strtoull(s, &end, 16);
            if (h == hash)
                if (size_t at = cs.info.hlsl.rfind("return oC[0];"); at != std::string::npos)
                    cs.info.hlsl.replace(at, 13, std::string("return float4(") + kTints[n] + ", 1);");
            s = *end == ',' ? end + 1 : end;
            if (end == s && *end != ',')
                break;
        }
    }
    // Debug: FM2_DEBUG_PS=<hash>:<expr> replaces that pixel shader's output, e.g.
    // "a62c809452fcc71b:float4(input.o[4].xyz, 1)".
    // FM2_DEBUG_PS_ALL=<expr> does the same for every pixel shader.
    if (const char* all = getenv("FM2_DEBUG_PS_ALL"); all && pixel)
        if (size_t at = cs.info.hlsl.rfind("return oC[0];"); at != std::string::npos)
            cs.info.hlsl.replace(at, 13, std::string("return ") + all + ";");
    if (const char* dbg = getenv("FM2_DEBUG_PS"); dbg && pixel && strtoull(dbg, nullptr, 16) == hash)
        if (const char* expr = strchr(dbg, ':'))
            if (size_t at = cs.info.hlsl.rfind("return oC[0];"); at != std::string::npos)
                cs.info.hlsl.replace(at, 13, std::string("return ") + (expr + 1) + ";");
    if (!pixel && g_psEdits.load(std::memory_order_relaxed))
    {
        std::string stmt;
        {
            std::lock_guard lock(g_psEditMutex);
            if (auto e = g_psEditExpr.find(hash); e != g_psEditExpr.end())
                stmt = e->second;
        }
        const std::string marker = "}\nvoid GuestVS(uint vindex, out float4 opos, out float4 o[16])\n";
        // "@TEXT|STATEMENT" runs it after the first line holding TEXT instead of at the end.
        size_t at = std::string::npos;
        if (!stmt.empty() && stmt[0] == '@')
        {
            const size_t bar = stmt.find('|');
            if (bar != std::string::npos)
                if (size_t hit = cs.info.hlsl.find(stmt.substr(1, bar - 1)); hit != std::string::npos)
                    at = cs.info.hlsl.find('\n', hit) + 1;
            stmt = bar == std::string::npos ? "" : stmt.substr(bar + 1);
        }
        else if (!stmt.empty())
            at = cs.info.hlsl.find(marker);
        if (!stmt.empty() && at != std::string::npos && at != 0)
        {
            cs.info.hlsl.insert(at, "            " + stmt + "\n");
            Log("debug: vs alias %016llx runs %s", (unsigned long long)hash, stmt.c_str());
        }
        else if (!stmt.empty())
            Log("debug: vs alias %016llx: the anchor wasn't found", (unsigned long long)hash);
    }
    if (pixel && g_psEdits.load(std::memory_order_relaxed))
    {
        std::string expr;
        {
            std::lock_guard lock(g_psEditMutex);
            if (auto e = g_psEditExpr.find(hash); e != g_psEditExpr.end())
                expr = e->second;
        }
        if (!expr.empty())
        {
            if (size_t at = cs.info.hlsl.rfind("return oC[0];"); at != std::string::npos)
                cs.info.hlsl.replace(at, 13, "return " + expr + ";");
            Log("debug: ps alias %016llx returns %s", (unsigned long long)hash, expr.c_str());
        }
    }
    // The debug edits above can read any constant: give those shaders the bool and loop constants.
    if (getenv("FM2_DEBUG_VS") || getenv("FM2_DEBUG_PS") || getenv("FM2_DEBUG_PS_ALL") || g_psEdits.load(std::memory_order_relaxed))
        cs.info.readsBools = cs.info.readsLoops = true;
    // Measurement (ceiling, can break textures that mirror, clamp to border or are offset): REGPU_MEASURE_FAST_TFETCH=1
    // makes every 2D texture fetch a plain sample (no run-time mirror, border, axis-clamp, texel-offset or filter checks),
    // to measure what the generic fetch helper's checks cost.
    // Hyper lean vertex fetch (REGPU_HYPER_LEAN_VFETCH=1, lossless): the shader's vertex fetch layout (vfl: constant slot, format,
    // sign/normalise, stride, offset, exponent, swizzle) is fixed per vertex shader, so it is baked in as constants: the
    // compiler folds the format switch and drops the loads a format does not use. Patched copies no longer share a compile.
    if (!pixel && HyperLeanVFetch() && !cs.info.vertexFetchLayout.empty())
    {
        std::string table = "static const uint4 kVfl[" + std::to_string(cs.info.vertexFetchLayout.size()) + "] = {";
        for (const auto& l : cs.info.vertexFetchLayout)
            table += " uint4(" + std::to_string(l[0]) + "u, " + std::to_string(l[1]) + "u, " + std::to_string(l[2]) + "u, " + std::to_string(l[3]) + "u),";
        table.back() = ' ';
        table += "};\n";
        std::string& h = cs.info.hlsl;
        if (size_t at = h.find("float4 VFetchK(uint k, float i)"); at != std::string::npos)
        {
            h.insert(at, table);
            for (const char* from : { "uint4 p = vfl[k];", "uint sw = vfl[k].w & 0xFFFu;" })
                if (size_t f = h.find(from); f != std::string::npos)
                    h.replace(f, strlen(from), std::string(from).replace(std::string(from).find("vfl"), 3, "kVfl"));
        }
    }
    // Measurement (ceiling, can break vertices): REGPU_MEASURE_VFETCH_FIXED=1: vertex fetch always reads guest memory in place
    // with the 32-bit byte swap (no run-time memory or endian choice).
    if (!pixel && getenv("REGPU_MEASURE_VFETCH_FIXED"))
        if (size_t at = cs.info.hlsl.find("return Swap(vf[fetch].z ? gphys.Load(a) : gmem.Load(a), vf[fetch].y);"); at != std::string::npos)
            cs.info.hlsl.replace(at, strlen("return Swap(vf[fetch].z ? gphys.Load(a) : gmem.Load(a), vf[fetch].y);"),
                "uint v = gphys.Load(a); return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);");
    if (getenv("REGPU_MEASURE_FAST_TFETCH"))
    {
        const std::string from = "    float2 uv = coord.xy;\n    const float2 texelSize";
        if (size_t at = cs.info.hlsl.find(from); at != std::string::npos)
            cs.info.hlsl.insert(at, "    if (!vertexStage && !(filt & 4u) && pforceLod.x < 0.0) return FM2_SAMPLE_BIAS_2D(t, gSamplers[tinfo[slot].x & 3u], coord.xy, bias);\n");
    }
    // Measurement: REGPU_MEASURE_TFETCH_SKIP=<bitmask> drops one part of the 2D fetch helper at a time, to split the
    // FAST_TFETCH gain: 1 mirror, 2 border, 4 axis clamp, 8 tbias scale, 16 filter override, 32 forced-LOD branch,
    // 64 exponent adjust + swizzle (TFetch wrapper).
    // Measurement (ceiling, can change the picture): REGPU_MEASURE_FAST_MUL=1 drops the Direct3D 9 rule that zero times
    // anything is zero (Mul9), so multiplies are plain.
    if (getenv("REGPU_MEASURE_FAST_MUL"))
    {
        auto rep = [&](const char* from, const char* to) {
            if (size_t at = cs.info.hlsl.find(from); at != std::string::npos)
                cs.info.hlsl.replace(at, strlen(from), to);
        };
        rep("float4 Mul9(float4 a, float4 b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float4 Mul9(float4 a, float4 b) { return a * b; }");
        rep("float Mul9(float a, float b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float Mul9(float a, float b) { return a * b; }");
    }
    const char* skipEnv = getenv("REGPU_MEASURE_TFETCH_SKIP");
    const bool leanVariant = pixel && IsLeanFetchAlias(hash);
    if (skipEnv || leanVariant)
    {
        const unsigned m = (skipEnv ? unsigned(strtoul(skipEnv, nullptr, 0)) : 0u) | (leanVariant ? 1u | 2u | 4u | 8u | 32u | 64u : 0u);
        auto kill = [&](const char* from, const char* to) {
            if (size_t at = cs.info.hlsl.find(from); at != std::string::npos)
                cs.info.hlsl.replace(at, strlen(from), to);
        };
        if (m & 1) {
            kill("if ((tinfo[slot].x >> 20) & 1u) uv.x", "if (false) uv.x");
            kill("if ((tinfo[slot].x >> 21) & 1u) uv.y", "if (false) uv.y");
            kill("if ((tinfo[slot].x >> 22) & 1u) uv.x", "if (false) uv.x");
            kill("if ((tinfo[slot].x >> 23) & 1u) uv.y", "if (false) uv.y");
        }
        if (m & 2) kill("if (((tinfo[slot].x >> 16) & 1u) && any(", "if (false && any(");
        if (m & 4) {
            kill("if ((tinfo[slot].x >> 18) & 1u) uv.x", "if (false) uv.x");
            kill("if ((tinfo[slot].x >> 19) & 1u) uv.y", "if (false) uv.y");
        }
        if (m & 8) kill("if (tbias[slot].z > 0.0) uv *=", "if (false) uv *=");
        if (m & 16) kill("if ((filt & 3u) <= 1u)\n", "if (false)\n");
        if (m & 32) kill("if (pforceLod.x >= 0.0 || (filt & 4u))", "if (filt & 4u)");
        if (m & 64) kill("    uint w = tinfo[slot].w;\n    if (!(w >> 31))", "    uint w = 0;\n    return v;\n    if (!(w >> 31))");
    }
    if (BakedFetch b; pixel && GetBakedFetch(hash, b))
    {
        // Measurement (ceiling, breaks the picture): REGPU_MEASURE_FLAT_MAIN=1: main-view pixel shaders return flat grey, so the
        // compiler drops their work: what main-view pixel shading costs in all.
        if (getenv("REGPU_MEASURE_FLAT_MAIN"))
            if (size_t at = cs.info.hlsl.rfind("return oC[0];"); at != std::string::npos)
                cs.info.hlsl.replace(at, 13, "return float4(0.5, 0.5, 0.5, 1);");
        auto all = [&](const std::string& from, const std::string& to) {
            for (size_t at = cs.info.hlsl.find(from); at != std::string::npos; at = cs.info.hlsl.find(from, at + to.size()))
                cs.info.hlsl.replace(at, from.size(), to);
        };
        std::string decl = "static const uint kLeanX[32] = {";
        for (int i = 0; i < 32; i++) decl += std::to_string(b.x[i]) + "u,";
        decl += "};\nstatic const uint kLeanW[32] = {";
        for (int i = 0; i < 32; i++) decl += std::to_string(b.w[i]) + "u,";
        decl += "};\nstatic const bool kLeanS[32] = {";
        for (int i = 0; i < 32; i++) decl += b.s[i] ? "true," : "false,";
        decl += "};\n";
        if (size_t at = cs.info.hlsl.find("float4 TFetchRaw(uint slot"); at != std::string::npos)
        {
            cs.info.hlsl.insert(at, decl);
            all("tinfo[slot].x >> ", "kLeanX[slot] >> ");
            all("tinfo[slot].x << 18", "kLeanX[slot] << 18");
            all("tinfo[slot].w", "kLeanW[slot]");
            all("if (tbias[slot].z > 0.0) uv *=", "if (kLeanS[slot]) uv *=");
            all("pforceLod.x >= 0.0 || ", "");
        }
        if (b.fastMul)
        {
            all("float4 Mul9(float4 a, float4 b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float4 Mul9(float4 a, float4 b) { return a * b; }");
            all("float Mul9(float a, float b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float Mul9(float a, float b) { return a * b; }");
        }
    }
    // Measurement (ceiling, breaks filters): REGPU_MEASURE_NO_TEXEL_OFFSET=1 zeroes every fetch's texel offset, so
    // multi-tap filters (soft shadows, blurs) collapse onto one texel.
    if (getenv("REGPU_MEASURE_NO_TEXEL_OFFSET"))
    {
        const std::string from = "    float2 uv = coord.xy;\n    const float2 texelSize";
        if (size_t at = cs.info.hlsl.find(from); at != std::string::npos)
            cs.info.hlsl.insert(at, "    texel = float2(0.0, 0.0);\n");
    }
    // Experiment (Hyper, generic): REGPU_HYPER_PLAIN_MUL=1 (pixel shaders) or 2 (both stages) drops the Xenos
    // "zero times anything is zero" rule from MUL/DOT: a plain a * b instead of a compare and select per component.
    // Can change effects that switch terms off with a zero weight against an infinity or NaN.
    {
        static const int plainMul = getenv("REGPU_HYPER_PLAIN_MUL") ? atoi(getenv("REGPU_HYPER_PLAIN_MUL")) : 0;
        // 3 (both stages): near-exact and cheaper. IEEE a * b differs from the Xenos rule only when a zero meets an infinity
        // or NaN, and then gives NaN: so "NaN -> 0" keeps the rule with one compare (differs only for NaN times non-zero).
        if (plainMul == 3)
        {
            const std::pair<const char*, const char*> swaps[] = {
                { "float4 Mul9(float4 a, float4 b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float4 Mul9(float4 a, float4 b) { float4 m = a * b; return m == m ? m : 0; }" },
                { "float Mul9(float a, float b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float Mul9(float a, float b) { float m = a * b; return m == m ? m : 0; }" },
            };
            for (const auto& [from, to] : swaps)
                if (size_t at = cs.info.hlsl.find(from); at != std::string::npos)
                    cs.info.hlsl.replace(at, strlen(from), to);
        }
        else if (plainMul == 2 || (plainMul == 1 && pixel) || ((plainMul == 4 || plainMul == 5) && !pixel))
        {
            const std::pair<const char*, const char*> swaps[] = {
                { "float4 Mul9(float4 a, float4 b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float4 Mul9(float4 a, float4 b) { return a * b; }" },
                { "float Mul9(float a, float b) { return (a == 0 || b == 0) ? 0 : a * b; }", "float Mul9(float a, float b) { return a * b; }" },
            };
            for (const auto& [from, to] : swaps)
                if (size_t at = cs.info.hlsl.find(from); at != std::string::npos)
                    cs.info.hlsl.replace(at, strlen(from), to);
        }
    }
    cs.cacheKey = Fnv(cs.info.hlsl.data(), cs.info.hlsl.size(), CacheSeed(pixel));
    static LiveSwitch shaderKeys("FM2_SHADER_KEYS"); // for tools/shader_seed.py
    if (shaderKeys)
        Log("shader key: %s %016llx %016llx", pixel ? "ps" : "vs", (unsigned long long)hash, (unsigned long long)cs.cacheKey);
    // Test (report #92, with DrawImpl's half): FM2_TEST_SCAN_FIRST=1 treats background finds once the game runs as
    // not in the cache, so they are parked and compile only when a draw promotes them.
    static const bool scanFirst = getenv("FM2_TEST_SCAN_FIRST") != nullptr;
    if (scanFirst && background && g_compiler.park.load())
    {
        g_compiler.Push(&cs, background);
        return cs;
    }
    if (auto b = g_bytecode.find(cs.cacheKey); b != g_bytecode.end())
    {
        cs.code = b->second;
        cs.state = CompiledShader::Ready;
        g_stats.shadersCached++;
        return cs;
    }
    if (std::ifstream in{ ShaderCachePath(cs.cacheKey), std::ios::binary | std::ios::ate })
    {
        const auto size = size_t(in.tellg());
        if (size && SUCCEEDED(D3DCreateBlob(size, &cs.code)))
        {
            in.seekg(0);
            in.read(static_cast<char*>(cs.code->GetBufferPointer()), std::streamsize(size));
            cs.state = CompiledShader::Ready;
            g_bytecode.emplace(cs.cacheKey, cs.code);
            g_stats.shadersCached++;
            return cs;
        }
    }
    // Shaders the game makes at run time (so the first boot's scan can't find them) that nearly every player
    // compiles, up to 28 s each: they come with the game. A translator change just misses here and compiles.
    if (const SeedShader* seed = FindSeedShader(cs.cacheKey))
        if (SUCCEEDED(D3DCreateBlob(seed->dwords * 4, &cs.code)))
        {
            memcpy(cs.code->GetBufferPointer(), seed->code, seed->dwords * 4);
            std::ofstream(ShaderCachePath(cs.cacheKey), std::ios::binary)
                .write(static_cast<const char*>(cs.code->GetBufferPointer()), std::streamsize(cs.code->GetBufferSize()));
            cs.state = CompiledShader::Ready;
            g_bytecode.emplace(cs.cacheKey, cs.code);
            g_stats.shadersCached++;
            return cs;
        }
    g_compiler.Push(&cs, background);
    return cs;
}

// Motion-vector variant of a translated shader (temporal upscalers). Built by rewriting the
// generated HLSL, so default shaders (and their caches) stay as they are:
// - the vertex constants gain last frame's c[] (vcPrev, see DrawImpl) and the frame's
//   jitter (vjitter, NDC units);
// - the vertex shader runs the guest program a second time with vcPrev (GuestVSPrev), puts
//   both clip positions in two more interpolants and jitters only the rasterized position;
// - the pixel shader also writes the motion to SV_Target1 as a UV offset (previous minus
//   current, in the 0..1 range of the target).
// Empty when the shader's text is not in the expected shape.
std::string MotionVariant(const std::string& hlsl, bool pixel)
{
    std::string h = hlsl;
    auto replace = [&](const std::string& from, const std::string& to) {
        const size_t at = h.find(from);
        if (at == std::string::npos)
            return false;
        h.replace(at, from.size(), to);
        return true;
    };
    if (!replace("    float4 vwide;\n};", "    float4 vwide;\n    float4 vjitter;\n};\ncbuffer VSPrevious : register(b2)\n{\n    float4 vcPrev[256];\n};") ||
        !replace("    float2 pcoord : TEXCOORD16; // point sprite coordinate\n",
            "    float2 pcoord : TEXCOORD16; // point sprite coordinate\n    float4 mcur : TEXCOORD17;\n    float4 mprev : TEXCOORD18;\n"))
        return {};
    if (pixel)
    {
        if (!replace("float4 main(VSOut input) : SV_Target0\n{", "struct PSMotionOut { float4 c : SV_Target0; float2 mv : SV_Target1; float reactive : SV_Target2; };\n"
                                                                    "PSMotionOut main(VSOut input)\n{"))
            return {};
        const size_t at = h.rfind("    return oC[0];\n}");
        if (at == std::string::npos)
            return {};
        h.replace(at, std::string("    return oC[0];\n}").size(),
            "    PSMotionOut motionOut;\n"
            "    motionOut.c = oC[0];\n"
            "    float2 cur = input.mcur.xy / input.mcur.w, prev = input.mprev.xy / input.mprev.w;\n"
            "    motionOut.mv = (prev - cur) * float2(0.5, -0.5);\n"
            // The reactive mask: how much this draw covers: its alpha (scaled by mcur.z, set for draws that blend
            // by their alpha) or its brightness (by mprev.z, for the others: additive light). Both are 0 unless
            // the draw is dynamic geometry (see Upscale::reactive).
            "    motionOut.reactive = saturate(input.mcur.z * oC[0].a + input.mprev.z * max(oC[0].r, max(oC[0].g, oC[0].b)));\n"
            "    return motionOut;\n}");
        return h;
    }
    // Vertex shader: GuestVSPrev, a copy of the guest program reading last frame's constants.
    const std::string sig = "void GuestVS(uint vindex, out float4 opos, out float4 o[16], out float4 opts)\n{";
    const size_t start = h.find(sig);
    const size_t end = h.find("}\nvoid GuestVS(uint vindex, out float4 opos, out float4 o[16])\n", start);
    if (start == std::string::npos || end == std::string::npos)
        return {};
    std::string prev = h.substr(start, end + 2 - start);
    prev.replace(0, std::string("void GuestVS(").size(), "void GuestVSPrev(");
    for (size_t at = 0; (at = prev.find("vc[", at)) != std::string::npos; at += 7)
        prev.replace(at, 3, "vcPrev[");
    h.insert(end + 2, prev);
    // The viewport transform (from the target size to the clip position) as a function.
    const std::string from = "    float2 size = float2(vinfo.zw);\n";
    const std::string last = "    r.pos = float4(ndc * w, p.z * w, w);\n";
    const size_t a = h.find(from), b = h.find(last);
    const size_t mainAt = h.find("VSOut main(uint id : SV_VertexID)\n{");
    if (a == std::string::npos || b == std::string::npos || mainAt == std::string::npos || b < a || a < mainAt)
        return {};
    std::string body = h.substr(a, b - a);
    for (size_t at = 0; (at = body.find("r.pos", at)) != std::string::npos; at += 3)
        body.replace(at, 5, "pos");
    const std::string fn = "float4 ToClip(float4 pos, float2 pointOffset)\n{\n" + body + "    return float4(ndc * w, p.z * w, w);\n}\n";
    h.replace(a, b + last.size() - a,
        "    r.pos = ToClip(r.pos, pointOffset);\n"
        "    r.mcur = r.pos;\n"
        "    r.mprev = r.pos;\n"
        "    if (!isPoint && !rect)\n"
        "    {\n"
        "        float4 q, qo[16], qpts;\n"
        "        GuestVSPrev(e, q, qo, qpts);\n"
        "        r.mprev = ToClip(q, pointOffset);\n"
        "    }\n"
        "    r.pos.xy += vjitter.xy * r.pos.w;\n"
        "    r.mcur.z = vjitter.z;\n" // (the pixel shader uses xy and w only of these two: their z carry the reactive scales)
        "    r.mprev.z = vjitter.w;\n");
    h.insert(mainAt, fn);
    // VSOut members the original code never sets.
    return h;
}

// The motion-vector variant of a shader (compiled on first use; nullptr if it cannot be made).
std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> g_motionShaders;
const CompiledShader* MotionShaderLookup(const CompiledShader& base);
const CompiledShader* MotionShader(const CompiledShader& base)
{
    if (base.motion && base.motion->state.load(std::memory_order_acquire) != CompiledShader::Pending)
        return base.motion->state.load(std::memory_order_acquire) == CompiledShader::Failed ? nullptr : base.motion;
    const CompiledShader* m = MotionShaderLookup(base);
    base.motion = m;
    return m;
}

const CompiledShader* MotionShaderLookup(const CompiledShader& base)
{
    const CompiledShader& source = base.hlslSource ? *base.hlslSource : base;
    auto [it, inserted] = g_motionShaders.try_emplace(source.cacheKey);
    if (!inserted)
        return it->second->state.load(std::memory_order_acquire) == CompiledShader::Failed ? nullptr : it->second.get();
    it->second = std::make_unique<CompiledShader>();
    CompiledShader& cs = *it->second;
    cs.hash = source.hash;
    cs.pixel = source.pixel;
    cs.info = source.info;
    cs.info.hlsl = MotionVariant(source.info.hlsl, source.pixel);
    if (cs.info.hlsl.empty())
    {
        LOG_ONCE("upscale: no motion-vector variant for %s %016llx", source.pixel ? "ps" : "vs", (unsigned long long)source.hash);
        cs.state = CompiledShader::Failed;
        return nullptr;
    }
    // FM2_MOTION_SALT=<number>: other cache names, so the variants compile again (testing a first run).
    static const uint64_t salt = getenv("FM2_MOTION_SALT") ? strtoull(getenv("FM2_MOTION_SALT"), nullptr, 0) : 0;
    cs.cacheKey = Fnv(cs.info.hlsl.data(), cs.info.hlsl.size(), CacheSeed(source.pixel)) ^ salt;
    if (auto b = g_bytecode.find(cs.cacheKey); b != g_bytecode.end())
    {
        cs.code = b->second;
        cs.state = CompiledShader::Ready;
        return &cs;
    }
    if (std::ifstream in{ ShaderCachePath(cs.cacheKey), std::ios::binary | std::ios::ate })
    {
        const auto size = size_t(in.tellg());
        if (size && SUCCEEDED(D3DCreateBlob(size, &cs.code)))
        {
            in.seekg(0);
            in.read(static_cast<char*>(cs.code->GetBufferPointer()), std::streamsize(size));
            cs.state = CompiledShader::Ready;
            g_bytecode.emplace(cs.cacheKey, cs.code);
            return &cs;
        }
    }
    // Not urgent: as urgent jobs they made any hold wait for every variant (the first FSR 3 race on the
    // FX froze for most of a minute: ~130 variants at 2 s each). FM2_MOTION_URGENT=1: as before.
    static const bool urgent = getenv("FM2_MOTION_URGENT") != nullptr;
    if (urgent)
        g_compiler.Push(&cs, false);
    else
        g_compiler.PushQuiet(&cs);
    return &cs;
}

// Hyper (gpu/hyper.h, no-discard pixel shaders): the pixel shader without the alpha-test switch (its only discard
// unless the guest code kills pixels itself), for draws with the alpha test off. Compiled on first use; nullptr if
// there is nothing to take out.
std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> g_noDiscardShaders;
const CompiledShader* NoDiscardShader(const CompiledShader& base)
{
    const CompiledShader& source = base.hlslSource ? *base.hlslSource : base;
    auto [it, inserted] = g_noDiscardShaders.try_emplace(source.cacheKey);
    if (!inserted)
        return it->second && it->second->state.load(std::memory_order_acquire) == CompiledShader::Ready ? it->second.get() : nullptr;
    std::string h = source.info.hlsl;
    const size_t s = h.rfind("    switch (pinfo.x)"), e = s == std::string::npos ? s : h.find("    }\n", s);
    if (!source.pixel || s == std::string::npos || e == std::string::npos)
    {
        it->second = nullptr;
        return nullptr;
    }
    h.erase(s, e + 6 - s);
    it->second = std::make_unique<CompiledShader>();
    CompiledShader& cs = *it->second;
    cs.hash = source.hash;
    cs.pixel = true;
    cs.info = source.info;
    cs.info.hlsl = std::move(h);
    cs.cacheKey = Fnv(cs.info.hlsl.data(), cs.info.hlsl.size(), CacheSeed(true));
    if (auto b = g_bytecode.find(cs.cacheKey); b != g_bytecode.end())
    {
        cs.code = b->second;
        cs.state = CompiledShader::Ready;
        return &cs;
    }
    if (std::ifstream in{ ShaderCachePath(cs.cacheKey), std::ios::binary | std::ios::ate })
    {
        const auto size = size_t(in.tellg());
        if (size && SUCCEEDED(D3DCreateBlob(size, &cs.code)))
        {
            in.seekg(0);
            in.read(static_cast<char*>(cs.code->GetBufferPointer()), std::streamsize(size));
            cs.state = CompiledShader::Ready;
            g_bytecode.emplace(cs.cacheKey, cs.code);
            return &cs;
        }
    }
    g_compiler.Push(&cs, false);
    return nullptr;
}

// Hyper (experiment, REGPU_HYPER_FETCHSPEC=1): a pixel shader specialised to the sampling modes its draw binds. Each used
// slot's mode bits (FetchModeBits: sampler, exponent, mirror, clamp, border) and cube-ness become constants in the fetch
// helper, so the compiler drops the checks that don't apply. Sizes, descriptor index, swizzle and sub-image scale stay
// dynamic, so one variant serves every texture bound with the same modes. `sig` holds (slot, mode bits, cube) per slot.
std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> g_fetchSpecShaders;
const CompiledShader* FetchSpecShader(const CompiledShader& draw, uint64_t sigHash, const std::vector<std::array<uint32_t, 3>>& sig,
    const std::vector<std::pair<std::string, std::string>>& subs = {})
{
    const CompiledShader& source = draw.hlslSource ? *draw.hlslSource : draw;
    auto [it, inserted] = g_fetchSpecShaders.try_emplace(source.cacheKey ^ (sigHash * 0x9E3779B97F4A7C15ull));
    if (!inserted)
        return it->second && it->second->state.load(std::memory_order_acquire) == CompiledShader::Ready ? it->second.get() : nullptr;
    std::string h = source.info.hlsl;
    const std::string decl = "float4 TFetchRaw(uint slot, float3 coord, bool denorm, bool vertexStage, float bias, float2 texel, uint filt);";
    const size_t at = h.find(decl);
    if (!source.pixel || at == std::string::npos || (sig.empty() && subs.empty()))
    {
        it->second = nullptr;
        return nullptr;
    }
    // Climb 2 (tail / bias specialisation): constant-buffer reads that are fixed for this draw become literals.
    for (const auto& [from, to] : subs)
        for (size_t p = h.find(from); p != std::string::npos; p = h.find(from, p + to.size()))
            h.replace(p, from.size(), to);
    std::string specX = "uint SpecX(uint s)\n{\n    switch (s)\n    {\n", specCube = "bool SpecCube(uint s)\n{\n    switch (s)\n    {\n";
    for (const auto& [slot, x, cube] : sig)
    {
        char line[96];
        snprintf(line, sizeof(line), "    case %uu: return 0x%Xu;\n", slot, x);
        specX += line;
        snprintf(line, sizeof(line), "    case %uu: return %s;\n", slot, cube ? "true" : "false");
        specCube += line;
    }
    specX += "    default: return tinfo[s].x;\n    }\n}\n";
    specCube += "    default: return (tinfo[s].w & 0xFFu) == 3;\n    }\n}\n";
    h.insert(at, specX + specCube);
    const size_t body = at + specX.size() + specCube.size() + decl.size();
    auto replaceAll = [&](const std::string& from, const std::string& to) {
        for (size_t p = h.find(from, body); p != std::string::npos; p = h.find(from, p + to.size()))
            h.replace(p, from.size(), to);
    };
    replaceAll("(tinfo[slot].w & 0xFFu) == 3", "SpecCube(slot)");
    replaceAll("tinfo[slot].x", "SpecX(slot)");
    it->second = std::make_unique<CompiledShader>();
    CompiledShader& cs = *it->second;
    cs.hash = source.hash;
    cs.pixel = true;
    cs.info = source.info;
    cs.info.hlsl = std::move(h);
    cs.cacheKey = Fnv(cs.info.hlsl.data(), cs.info.hlsl.size(), CacheSeed(true));
    if (auto b = g_bytecode.find(cs.cacheKey); b != g_bytecode.end())
    {
        cs.code = b->second;
        cs.state = CompiledShader::Ready;
        return &cs;
    }
    if (std::ifstream in{ ShaderCachePath(cs.cacheKey), std::ios::binary | std::ios::ate })
    {
        const auto size = size_t(in.tellg());
        if (size && SUCCEEDED(D3DCreateBlob(size, &cs.code)))
        {
            in.seekg(0);
            in.read(static_cast<char*>(cs.code->GetBufferPointer()), std::streamsize(size));
            cs.state = CompiledShader::Ready;
            g_bytecode.emplace(cs.cacheKey, cs.code);
            return &cs;
        }
    }
    g_compiler.Push(&cs, false);
    return nullptr;
}

// FM2_SPLIT_ALPHA_TEST (from FM3-ReGPU; FM2_NO_SPLIT_ALPHA_TEST=1 live = off): draws with the alpha test off use a
// variant of their pixel shader without the run-time alpha test (the `switch (pinfo.x)` ending in `discard`). A
// shader that may discard can lose early depth rejection on PC GPUs, so hidden pixels run the whole shader; Xenos
// tests alpha in fixed function after the shader. The guest's own kill instructions stay in both. Key flag 8.
std::string NoKillVariant(const std::string& hlsl)
{
    const std::string start = "    switch (pinfo.x)\n    {\n", end = "    }\n";
    const size_t a = hlsl.find(start);
    if (a == std::string::npos || hlsl.find(start, a + 1) != std::string::npos)
        return {};
    const size_t b = hlsl.find(end, a);
    if (b == std::string::npos)
        return {};
    std::string h = hlsl;
    h.erase(a, b + end.size() - a);
    return h;
}

std::atomic<uint32_t> g_variantSeedHits{ 0 }; // variants (alpha test, plain fetch) that came from the shader seed

// FM2_VARIANT_SALT=<number>: other cache keys for those variants, so they miss the seed and the cache (testing a
// fresh install).
uint64_t VariantSalt()
{
    static const uint64_t salt = getenv("FM2_VARIANT_SALT") ? strtoull(getenv("FM2_VARIANT_SALT"), nullptr, 0) : 0;
    return salt;
}

// A variant's bytecode without fxc: already loaded, shipped in the shader seed (fresh installs) or in the cache.
// The seed goes first (no file read); a seed hit is still copied to the cache, once, because tools/shader_seed.py
// takes a refreshed seed's bytecode from there. Called with g_shaderMutex held.
bool LoadVariantCode(CompiledShader& cs)
{
    if (auto b = g_bytecode.find(cs.cacheKey); b != g_bytecode.end())
        cs.code = b->second;
    else if (const SeedShader* seed = FindSeedShader(cs.cacheKey); seed && SUCCEEDED(D3DCreateBlob(seed->dwords * 4, &cs.code)))
    {
        memcpy(cs.code->GetBufferPointer(), seed->code, seed->dwords * 4);
        g_bytecode.emplace(cs.cacheKey, cs.code);
        g_variantSeedHits++;
        g_diskWriter.Push([path = ShaderCachePath(cs.cacheKey), seed] {
            std::error_code ec;
            if (!std::filesystem::exists(path, ec))
                std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(seed->code), std::streamsize(seed->dwords * 4));
        });
    }
    else
    {
        std::ifstream in{ ShaderCachePath(cs.cacheKey), std::ios::binary | std::ios::ate };
        const auto size = in ? size_t(in.tellg()) : 0;
        if (!size || FAILED(D3DCreateBlob(size, &cs.code)))
            return false;
        in.seekg(0);
        in.read(static_cast<char*>(cs.code->GetBufferPointer()), std::streamsize(size));
        g_bytecode.emplace(cs.cacheKey, cs.code);
    }
    cs.state = CompiledShader::Ready;
    return true;
}

// Variants looked up with queue = false (the seed pipelines' boot look) that need fxc: left pending, not queued,
// until a draw or a pipeline build asks for them. Under g_shaderMutex.
std::unordered_set<CompiledShader*> g_variantsUnqueued;

void QueueVariant(CompiledShader& cs, bool queue)
{
    if (queue)
        g_compiler.PushQuiet(&cs);
    else
        g_variantsUnqueued.insert(&cs);
}

// A variant left unqueued: queued now that something needs it.
void QueueIfLeft(CompiledShader& cs, bool queue)
{
    if (queue && !g_variantsUnqueued.empty() && g_variantsUnqueued.erase(&cs))
        g_compiler.PushQuiet(&cs);
}

bool IsUnqueued(const CompiledShader& cs)
{
    return !g_variantsUnqueued.empty() && g_variantsUnqueued.count(const_cast<CompiledShader*>(&cs));
}

std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> g_noKillShaders;
// The variant (its compile queued on first use unless the shader cache has it); may be pending or failed.
// The base shader must be ready (its HLSL). Called with g_shaderMutex held.
const CompiledShader* NoKillVariantOf(const CompiledShader& base, bool queue = true)
{
    if (const CompiledShader* k = base.noKill)
        return k;
    const CompiledShader& source = base.hlslSource ? *base.hlslSource : base;
    auto [it, inserted] = g_noKillShaders.try_emplace(source.cacheKey);
    if (!inserted)
        QueueIfLeft(*it->second, queue);
    if (inserted)
    {
        it->second = std::make_unique<CompiledShader>();
        CompiledShader& cs = *it->second;
        cs.hash = source.hash;
        cs.pixel = true;
        cs.ucodeBE = source.ucodeBE;
        cs.info = source.info;
        cs.info.hlsl = NoKillVariant(source.info.hlsl);
        if (cs.info.hlsl.empty())
        {
            LOG_ONCE("renderer: no alpha-test-free variant for ps %016llx", (unsigned long long)source.hash);
            cs.state = CompiledShader::Failed;
        }
        else
        {
            cs.cacheKey = Fnv(cs.info.hlsl.data(), cs.info.hlsl.size(), CacheSeed(true)) ^ VariantSalt();
            static LiveSwitch shaderKeys("FM2_SHADER_KEYS"); // for tools/shader_seed.py --variants
            if (shaderKeys)
                Log("shader key: psk %016llx %016llx", (unsigned long long)cs.hash, (unsigned long long)cs.cacheKey);
            if (!LoadVariantCode(cs))
                QueueVariant(cs, queue);
        }
    }
    // (Not kept on the base while unqueued: the draw's next look comes back here and queues it.)
    if (IsUnqueued(*it->second))
        return it->second.get();
    base.noKill = it->second.get();
    return base.noKill;
}

// FM2_FETCH_VARIANTS (from FM3-ReGPU; FM2_NO_FETCH_VARIANTS=1 live = off): a pixel shader's variant in which the
// fetches of the slots in `mask` call TFetchPlain instead of TFetch. Every TFetch carries the exponent adjust,
// swizzle, cube, mirror, border, single-axis clamp and sub-image paths; the draw picks the slots whose fetch
// constant uses none of them this draw (PlainFetchSlots), so the result is the same, with less code. The helper
// goes into the variant only: the shared preamble stays as it is (changing it recompiles every cached shader).
std::string FetchVariant(const std::string& hlsl, uint32_t mask)
{
    static const char* kPlain = R"(
float4 TFetchPlain(uint slot, float3 coord, bool denorm, bool vertexStage, float bias, float2 texel, uint filt)
{
    Texture2D<float4> t = gtex[asuint(tbias[slot].y)];
    float2 uv = coord.xy;
    const float2 texelSize = float2(max(tinfo[slot].yz & 0xFFFFu, uint2(1, 1)));
    if (denorm) uv = (uv + texel) / texelSize;
    else uv += texel / texelSize;
    uint mode = tinfo[slot].x & 3u;
    if ((filt & 3u) <= 1u)
    {
        const bool clampMode = mode == 1u || mode == 2u;
        mode = (filt & 3u) == 0u ? (clampMode ? 2u : 3u) : (clampMode ? 1u : 0u);
    }
    if (vertexStage)
        return t.SampleLevel(sLinearClamp, uv, max(bias, 0));
    if (pforceLod.x >= 0.0 || (filt & 4u))
    {
        const float lod = clamp((filt & 4u) ? bias : pforceLod.x, 0.0, 16.0);
        return t.SampleLevel(gSamplers[mode], uv, lod);
    }
    return FM2_SAMPLE_BIAS_2D(t, gSamplers[mode], uv, bias);
}

)";
    std::string out;
    out.reserve(hlsl.size() + 1024);
    size_t pos = 0, replaced = 0;
    for (size_t at; (at = hlsl.find("TFetch(", pos)) != std::string::npos;)
    {
        const size_t num = at + 7;
        size_t end = num;
        while (end < hlsl.size() && isdigit(uint8_t(hlsl[end])))
            end++;
        const bool call = end > num && end < hlsl.size() && hlsl[end] == ',' && (at == 0 || !isalnum(uint8_t(hlsl[at - 1])));
        const uint32_t slot = call ? uint32_t(atoi(hlsl.c_str() + num)) : 32;
        out.append(hlsl, pos, at - pos);
        out += call && slot < 32 && ((mask >> slot) & 1) ? (replaced++, "TFetchPlain(") : "TFetch(";
        pos = num;
    }
    out.append(hlsl, pos, std::string::npos);
    const size_t mainAt = out.find("float4 main(");
    if (!replaced || mainAt == std::string::npos)
        return {};
    out.insert(mainAt, kPlain);
    return out;
}

std::unordered_map<uint64_t, std::unique_ptr<CompiledShader>> g_fetchShaders; // (base cacheKey, mask) -> variant
std::unordered_map<uint64_t, uint32_t> g_fetchVariantCount;                  // base cacheKey -> variants made

// The variant (its compile queued on first use unless the shader cache has it); nullptr once the base has 16.
// Failed when there's nothing to replace. `base` must be ready (its HLSL). Called with g_shaderMutex held.
const CompiledShader* FetchVariantOf(const CompiledShader& base, uint32_t mask, bool queue = true)
{
    const uint64_t id = base.cacheKey * 0x9E3779B97F4A7C15ull ^ mask;
    if (auto it = g_fetchShaders.find(id); it != g_fetchShaders.end())
    {
        QueueIfLeft(*it->second, queue);
        return it->second.get();
    }
    if (g_fetchVariantCount[base.cacheKey] >= 16)
        return nullptr;
    auto cs = std::make_unique<CompiledShader>();
    cs->hash = base.hash;
    cs->pixel = true;
    cs->ucodeBE = base.ucodeBE;
    cs->info = base.info;
    cs->info.hlsl = FetchVariant(base.info.hlsl, mask);
    if (cs->info.hlsl.empty())
        cs->state = CompiledShader::Failed;
    else
    {
        g_fetchVariantCount[base.cacheKey]++;
        cs->cacheKey = Fnv(cs->info.hlsl.data(), cs->info.hlsl.size(), CacheSeed(true)) ^ VariantSalt();
        static LiveSwitch shaderKeys("FM2_SHADER_KEYS"); // for tools/shader_seed.py --variants
        if (shaderKeys)
            Log("shader key: psf %016llx %x %016llx", (unsigned long long)cs->hash, mask, (unsigned long long)cs->cacheKey);
        if (!LoadVariantCode(*cs))
            QueueVariant(*cs, queue);
    }
    return g_fetchShaders.emplace(id, std::move(cs)).first->second.get();
}

D3D12_BLEND Blend(uint32_t f)
{
    switch (f)
    {
    case 0: return D3D12_BLEND_ZERO;
    case 1: return D3D12_BLEND_ONE;
    case 4: return D3D12_BLEND_SRC_COLOR;
    case 5: return D3D12_BLEND_INV_SRC_COLOR;
    case 6: return D3D12_BLEND_SRC_ALPHA;
    case 7: return D3D12_BLEND_INV_SRC_ALPHA;
    case 8: return D3D12_BLEND_DEST_COLOR;
    case 9: return D3D12_BLEND_INV_DEST_COLOR;
    case 10: return D3D12_BLEND_DEST_ALPHA;
    case 11: return D3D12_BLEND_INV_DEST_ALPHA;
    case 12: return D3D12_BLEND_BLEND_FACTOR;
    case 14: return D3D12_BLEND_ALPHA_FACTOR;
    case 13: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 15: return D3D12_BLEND_INV_ALPHA_FACTOR;
    case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
    default: return D3D12_BLEND_ONE;
    }
}

D3D12_BLEND AlphaBlend(uint32_t f)
{
    // Colour factors are invalid for alpha in D3D12: use their alpha forms.
    switch (f)
    {
    case 4: return D3D12_BLEND_SRC_ALPHA;
    case 5: return D3D12_BLEND_INV_SRC_ALPHA;
    case 8: return D3D12_BLEND_DEST_ALPHA;
    case 9: return D3D12_BLEND_INV_DEST_ALPHA;
    default: return Blend(f);
    }
}

D3D12_BLEND_OP BlendOp(uint32_t op)
{
    switch (op)
    {
    case 1: return D3D12_BLEND_OP_SUBTRACT;
    case 2: return D3D12_BLEND_OP_MIN;
    case 3: return D3D12_BLEND_OP_MAX;
    case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
    default: return D3D12_BLEND_OP_ADD;
    }
}

// Persistent pipeline library: compiled GPU code survives between runs
// (Documents/fm2/pipelines.bin; keyed by the driver, so a driver update just misses).
struct PipelineLibrary
{
    ComPtr<ID3D12PipelineLibrary> library;
    std::atomic<int> stored{ 0 };
    std::mutex saveMutex;
    // Stores and loads share the library; serializing takes it alone. Serialize running
    // during a StorePipeline is not something the runtime promises to handle, and a cold
    // load with many pipelines building at once locked up (Mugello).
    std::shared_mutex access;
    std::chrono::steady_clock::time_point lastSave = std::chrono::steady_clock::now();
    std::vector<char> loaded;
    // Compaction: entries are never removed, and every translator or driver change leaves the old
    // ones behind (574 MB read at every boot on a dev PC). Every pipeline this session loads or
    // builds also goes into `fresh`; once that holds every pipeline the manifest lists, it replaces
    // the old library and is what gets saved.
    ComPtr<ID3D12PipelineLibrary> fresh;
    std::atomic<size_t> freshCount{ 0 };

    static std::filesystem::path Path() { return UserDir() / "pipelines.bin"; }

    void Init(ID3D12Device* device)
    {
        ComPtr<ID3D12Device1> d1;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d1))))
            return;
        if (std::ifstream in{ Path(), std::ios::binary | std::ios::ate })
        {
            loaded.resize(size_t(in.tellg()));
            in.seekg(0);
            in.read(loaded.data(), std::streamsize(loaded.size()));
        }
        if (FAILED(d1->CreatePipelineLibrary(loaded.data(), loaded.size(), IID_PPV_ARGS(&library))))
        {
            loaded.clear();
            if (FAILED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library))))
                library.Reset();
        }
        Log("renderer: pipeline library %s (%zu bytes loaded)", library ? "ready" : "unavailable", loaded.size());
        if (library && !loaded.empty() && !getenv("FM2_NO_LIBRARY_COMPACT") && FAILED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&fresh))))
            fresh.Reset();
    }

    // The shaders' compiled code is part of the name: the game's shader hashes alone stay the same
    // when the translation changes (a translator update, FM2_DYNAMIC_VFETCH), and a stale entry under
    // the name then failed to load and blocked storing the new one, rebuilding it every launch.
    static std::wstring Name(const PipelineKey& k, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd)
    {
        uint64_t code = Fnv(pd.VS.pShaderBytecode, pd.VS.BytecodeLength, 3) * 0x9E3779B97F4A7C15ull ^
            (pd.PS.pShaderBytecode ? Fnv(pd.PS.pShaderBytecode, pd.PS.BytecodeLength, 4) : 0);
        // The fixed-function state too: a library entry is only loaded with the description it was
        // stored with. When the renderer's state for a key changed (depth bias, formats, sample count),
        // the old entry kept the name, failed to load and blocked storing the new one: most pipelines
        // were built again at every launch (2723 of 3031 in the benchmark).
        code = (code ^ Fnv(&pd.BlendState, sizeof(pd.BlendState), 5)) * 0x9E3779B97F4A7C15ull;
        code = (code ^ Fnv(&pd.RasterizerState, sizeof(pd.RasterizerState), 6)) * 0x9E3779B97F4A7C15ull;
        code = (code ^ Fnv(&pd.DepthStencilState, sizeof(pd.DepthStencilState), 7)) * 0x9E3779B97F4A7C15ull;
        code = (code ^ Fnv(pd.RTVFormats, sizeof(pd.RTVFormats), 8)) * 0x9E3779B97F4A7C15ull;
        const uint32_t misc[] = { pd.SampleMask, uint32_t(pd.IBStripCutValue), uint32_t(pd.PrimitiveTopologyType), pd.NumRenderTargets, uint32_t(pd.DSVFormat),
            pd.SampleDesc.Count, pd.SampleDesc.Quality, pd.InputLayout.NumElements };
        code = (code ^ Fnv(misc, sizeof(misc), 9)) * 0x9E3779B97F4A7C15ull;
        wchar_t name[128];
        swprintf(name, 128, L"%016llx_%016llx_%08x_%08x_%08x_%08x_%016llx", (unsigned long long)k.vs, (unsigned long long)k.ps, k.blend, k.depth,
            k.stencilMaskMode, k.flags, (unsigned long long)code);
        return name;
    }

    HRESULT CreateOrLoad(ID3D12Device* device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& pd, const PipelineKey& key, ComPtr<ID3D12PipelineState>& pso, bool* hit)
    {
        *hit = false;
        if (library)
        {
            const std::wstring name = Name(key, pd);
            {
                std::shared_lock lock(access);
                *hit = SUCCEEDED(library->LoadGraphicsPipeline(name.c_str(), &pd, IID_PPV_ARGS(&pso)));
            }
            if (*hit)
            {
                KeepFresh(name, pso.Get());
                return S_OK;
            }
            // The slow part (the driver compiling) runs outside the lock.
            const HRESULT hr = device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
            if (SUCCEEDED(hr))
            {
                std::shared_lock lock(access);
                if (SUCCEEDED(library->StorePipeline(name.c_str(), pso.Get())))
                    stored++;
            }
            if (SUCCEEDED(hr))
                KeepFresh(name, pso.Get());
            return hr;
        }
        return device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
    }

    void KeepFresh(const std::wstring& name, ID3D12PipelineState* pso)
    {
        if (!fresh)
            return;
        {
            std::shared_lock lock(access); // (stores share the library, as in CreateOrLoad)
            if (!fresh)
                return;
            if (SUCCEEDED(fresh->StorePipeline(name.c_str(), pso)))
                freshCount++;
        }
        size_t listed;
        {
            std::lock_guard manifestLock(g_manifest.mutex);
            listed = g_manifest.known.size();
        }
        if (!listed || freshCount < listed)
            return;
        bool swap = false;
        {
            std::unique_lock lock(access);
            // Only when it saves something: else the old library stays and is not written again.
            if (fresh && fresh->GetSerializedSize() * 10 < loaded.size() * 9)
            {
                library = fresh;
                swap = true;
            }
            fresh.Reset();
        }
        if (swap)
        {
            Log("renderer: pipeline library compacted to this session's %zu pipelines; saved at the next save", freshCount.load());
            stored++;
        }
    }

    // Writes the library out when new pipelines were stored (at most every 10 s). Never on
    // the calling thread: serializing and writing the whole library (tens to hundreds of MB)
    // there stalled the command processor for one frame every 10 s of a race. force (exit)
    // writes synchronously.
    std::atomic<bool> saving{ false };

    void MaybeSave(bool force = false)
    {
        if (!library || !stored.load())
            return;
        if (force)
        {
            SaveNow();
            return;
        }
        if (std::chrono::steady_clock::now() - lastSave < std::chrono::seconds(10) || saving.exchange(true))
            return;
        lastSave = std::chrono::steady_clock::now();
        std::thread([this] {
            // Not lower: it holds the library alone while serializing, and starving it then
            // would stall every pipeline build.
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            SaveNow();
            saving = false;
        }).detach();
    }

    void SaveNow()
    {
        std::lock_guard lock(saveMutex);
        const int pending = stored.exchange(0);
        if (!pending)
            return;
        const auto start = std::chrono::steady_clock::now();
        std::vector<char> blob;
        {
            std::unique_lock lock(access);
            blob.resize(library->GetSerializedSize());
            if (blob.empty() || FAILED(library->Serialize(blob.data(), blob.size())))
            {
                stored += pending;
                return;
            }
        }
        const auto serialized = std::chrono::steady_clock::now();
        const auto tmp = Path().string() + ".tmp";
        { std::ofstream(tmp, std::ios::binary).write(blob.data(), std::streamsize(blob.size())); }
        std::error_code ec;
        std::filesystem::rename(tmp, Path(), ec);
        if (ec)
            std::filesystem::remove(tmp, ec);
        if (getenv("FM2_PERF"))
            Log("perf: pipeline library saved in the background (%.0f MB): serialize %.0f ms, write %.0f ms", blob.size() / 1048576.0,
                std::chrono::duration<double, std::milli>(serialized - start).count(),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - serialized).count());
    }
} g_pipelineLibrary;

void InitPipelineLibrary(ID3D12Device* device)
{
    g_pipelineLibrary.Init(device);
    g_manifest.Load();
    ShaderScanStart();
}

struct PipelinePool
{
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;

    PipelinePool()
    {
        const unsigned n = std::clamp(std::thread::hardware_concurrency() * 3 / 4, 2u, 12u);
        for (unsigned i = 0; i < n; i++)
            std::thread([this] { Run(); }).detach();
    }
    void Push(std::function<void()> job)
    {
        {
            std::lock_guard lock(mutex);
            queue.push_back(std::move(job));
        }
        cv.notify_one();
    }
    void Run()
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;)
        {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [this] { return !queue.empty(); });
                job = std::move(queue.front());
                queue.pop_front();
            }
            job();
        }
    }
};

std::atomic<int> g_pipelinesQueued{ 0 };

std::shared_ptr<PipelineEntry> EnsurePipeline(const CompiledShader& vs, const CompiledShader& psIn, const PipelineKey& key)
{
    if (auto it = g_r.pipelines.find(key); it != g_r.pipelines.end())
        return it->second;
    // Flag 8 (FM2_SPLIT_ALPHA_TEST): the manifest and re-warms pass the base pixel shader; use its variant when
    // that is ready, else the base (the same picture, as pinfo.x is 7 for these draws, just no gain).
    const CompiledShader* psUse = &psIn;
    if ((key.flags & 8) && psIn.IsReady() && psIn.noKill != &psIn)
        if (const CompiledShader* k = NoKillVariantOf(psIn); k && k != &psIn && k->IsReady())
            psUse = k;
    // fetchMask (FM2_FETCH_VARIANTS): the draw passes the variant itself; a manifest rebuild passes the base, made
    // into its variant here when that is ready (else the base: the same picture).
    if (key.fetchMask && psUse->IsReady() && psUse->info.hlsl.find("TFetchPlain(") == std::string::npos)
        if (const CompiledShader* f = FetchVariantOf(*psUse, key.fetchMask); f && f->IsReady())
            psUse = f;
    const CompiledShader& ps = *psUse;
    const uint32_t blend = key.blend, depth = key.depth;
    const uint32_t mask = (key.stencilMaskMode >> 24) & 0xF, mode = (key.stencilMaskMode >> 28) & 7, stencil = key.stencilMaskMode & 0xFFFFFF;
    const bool alphaToMask = key.flags & 1, cullable = (key.flags >> 1) & 1;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_r.rootSignature.Get();
    pd.VS = { vs.code->GetBufferPointer(), vs.code->GetBufferSize() };
    pd.PS = { ps.code->GetBufferPointer(), ps.code->GetBufferSize() };
    auto& rt = pd.BlendState.RenderTarget[0];
    const uint32_t srcC = blend & 31, opC = (blend >> 5) & 7, dstC = (blend >> 8) & 31;
    const uint32_t srcA = (blend >> 16) & 31, opA = (blend >> 21) & 7, dstA = (blend >> 24) & 31;
    rt.BlendEnable = !(srcC == 1 && dstC == 0 && opC == 0 && srcA == 1 && dstA == 0 && opA == 0);
    rt.SrcBlend = Blend(srcC);
    rt.DestBlend = Blend(dstC);
    rt.BlendOp = BlendOp(opC);
    rt.SrcBlendAlpha = AlphaBlend(srcA);
    rt.DestBlendAlpha = AlphaBlend(dstA);
    rt.BlendOpAlpha = BlendOp(opA);
    rt.RenderTargetWriteMask = UINT8(mask);
    pd.BlendState.AlphaToCoverageEnable = alphaToMask; // one sample: coverage where alpha >= 0.5
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    // Polygon offset slope (MakePipelineKey): the scale is in 1/16 subpixel units, as in Xenia.
    pd.RasterizerState.SlopeScaledDepthBias = float(int16_t((key.flags >> 8) & 0xFFFF)) / 16.0f / 16.0f;
    pd.DepthStencilState.DepthEnable = (depth >> 1) & 1;
    pd.DepthStencilState.DepthWriteMask = ((depth >> 2) & 1) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC(((depth >> 4) & 7) + 1);
    // Stencil: Xenos ops (the D3D9 order) 0 keep, 1 zero, 2 replace, 3 incr clamp, 4 decr clamp,
    // 5 invert, 6 incr wrap, 7 decr wrap. Back faces use their own ops when enabled.
    static const D3D12_STENCIL_OP kOps[8] = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE, D3D12_STENCIL_OP_INCR_SAT,
        D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT, D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
    static LiveSwitch noStencil("FM2_NO_STENCIL");
    if ((depth & 1) && !noStencil)
    {
        auto& ds = pd.DepthStencilState;
        ds.StencilEnable = TRUE;
        ds.StencilReadMask = UINT8(stencil >> 8);
        ds.StencilWriteMask = UINT8(stencil >> 16);
        auto faceOps = [&](uint32_t shift) {
            D3D12_DEPTH_STENCILOP_DESC op{};
            op.StencilFunc = D3D12_COMPARISON_FUNC(((depth >> shift) & 7) + 1);
            op.StencilFailOp = kOps[(depth >> (shift + 3)) & 7];
            op.StencilPassOp = kOps[(depth >> (shift + 6)) & 7];
            op.StencilDepthFailOp = kOps[(depth >> (shift + 9)) & 7];
            return op;
        };
        ds.FrontFace = faceOps(8);
        // Rectangles and point sprites aren't polygons to the Xenos: they have no back face (the facing
        // test applies to triangles only), so their host triangles take the front ops too. A rectangle
        // list drawn clockwise with two-sided stencil (a depth reset under a windscreen: NOTEQUAL front,
        // ALWAYS back) otherwise applied the back ops and reset the whole screen. From the FM4 port.
        // FM2_RECT_BACK_STENCIL=1: the facing decides (A/B; read when a pipeline is built).
        static LiveSwitch rectBackStencil("FM2_RECT_BACK_STENCIL");
        ds.BackFace = (depth >> 7) & 1 && (cullable || rectBackStencil) ? faceOps(20) : ds.FrontFace;
    }
    // Culling: bit 0 front, bit 1 back; bit 2 set means clockwise faces are front.
    static LiveSwitch flip("FM2_CULL_FLIP");
    pd.RasterizerState.FrontCounterClockwise = ((mode & 4) == 0) != flip;
    // Only real triangle primitives keep the guest winding; generated geometry
    // (rectangle corners, point sprites) is never culled.
    static LiveSwitch noCull("FM2_NO_CULL"); // A/B
    pd.RasterizerState.CullMode = !cullable || noCull ? D3D12_CULL_MODE_NONE
        : (mode & 3) == 1 ? D3D12_CULL_MODE_FRONT : (mode & 3) == 2 ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = kColorFormat;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    pd.SampleDesc.Count = g_msaa;
    const bool motion = key.flags & 4; // motion-vector variants: a second target for the motion
    if (motion)
    {
        pd.pRootSignature = g_r.motionRootSignature.Get();
        pd.NumRenderTargets = 3;
        pd.RTVFormats[1] = DXGI_FORMAT_R16G16_FLOAT;
        pd.RTVFormats[2] = DXGI_FORMAT_R8_UNORM;
        pd.BlendState.IndependentBlendEnable = TRUE;
        auto& mv = pd.BlendState.RenderTarget[1];
        mv = D3D12_RENDER_TARGET_BLEND_DESC{};
        // Blended draws (glass, smoke) keep the motion of what is behind them.
        mv.RenderTargetWriteMask = rt.BlendEnable ? 0 : D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
        // The reactive mask (Upscale::reactive): blended draws keep the larger of what is there and what they
        // write. Opaque draws leave it alone: the dynamic blended draws come last in the scene, and a
        // full-screen opaque pass after them would otherwise wipe it.
        auto& re = pd.BlendState.RenderTarget[2];
        re = D3D12_RENDER_TARGET_BLEND_DESC{};
        re.BlendEnable = TRUE;
        re.SrcBlend = re.SrcBlendAlpha = D3D12_BLEND_ONE;
        re.DestBlend = re.DestBlendAlpha = D3D12_BLEND_ONE;
        re.BlendOp = re.BlendOpAlpha = D3D12_BLEND_OP_MAX;
        re.RenderTargetWriteMask = rt.BlendEnable ? D3D12_COLOR_WRITE_ENABLE_RED : 0;
    }
    auto entry = std::make_shared<PipelineEntry>();
    g_r.pipelines[key] = entry;
    if (!motion && !(key.flags & ((1u << 25) | (1u << 29))) &&!IsPsEditAlias(key.ps) && !IsPsEditAlias(key.vs)) // the manifest rebuilds pipelines from the base shaders (not live edits)
    {
        g_manifest.RecordShader(false, key.vs, vs.ucodeBE);
        g_manifest.RecordShader(true, key.ps, ps.ucodeBE);
        g_manifest.RecordPipeline(key);
    }
    static PipelinePool pool;
    char label[64];
    snprintf(label, sizeof(label), "pipeline %08llx/%08llx", (unsigned long long)(key.vs >> 32), (unsigned long long)(key.ps >> 32));
    g_stats.Begin(label);
    g_pipelinesQueued++;
    pool.Push([entry, pd, vsKeep = vs.code, psKeep = ps.code, key]() mutable {
        const auto createStart = std::chrono::steady_clock::now();
        bool hit = false;
        const HRESULT hr = g_pipelineLibrary.CreateOrLoad(g_r.device, pd, key, entry->pso, &hit);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - createStart).count();
        if (ms > 30.0 && getenv("FM2_PERF"))
            Log("perf: pipeline %016llx/%016llx took %.1f ms to create (background)", (unsigned long long)key.vs, (unsigned long long)key.ps, ms);
        if (FAILED(hr))
            Log("renderer: pipeline %016llx/%016llx failed (%08X)", (unsigned long long)key.vs, (unsigned long long)key.ps, unsigned(hr));
        (hit ? g_stats.pipelinesLoaded : g_stats.pipelinesBuilt)++;
        entry->state.store(FAILED(hr) ? 2 : 1, std::memory_order_release);
        g_stats.End(!hit);
        g_pipelinesQueued--;
    });
    g_pipelinesCreated++;
    g_frameEvents.pipelines++;
    return entry;
}

void WaitHoldingImpl(const std::function<bool()>& done);

// Waits for the build (draws are never dropped: a missing pipeline used to leave
// shadow passes undrawn). Cold builds can take 100+ ms; the overlay says so.
ID3D12PipelineState* WaitForPipeline(const std::shared_ptr<PipelineEntry>& entry)
{
    static LiveSwitch async("FM2_ASYNC_PIPELINES");
    if (async && entry->state.load(std::memory_order_acquire) == 0)
        return nullptr;
    WaitHoldingImpl([&] { return entry->state.load(std::memory_order_acquire) != 0; });
    return entry->state.load() == 1 ? entry->pso.Get() : nullptr;
}

// Hyper no-discard (gpu/hyper.h): set while a draw's pipeline is looked up with its pixel shader's no-discard variant,
// so that pipeline has its own key (the key names shaders by guest hash, the same for both).
thread_local bool g_noDiscardKey = false;
thread_local uint64_t g_fetchSalt = 0; // Hyper fetch specialisation: the variant's signature, folded into the PS hash (flags bit 29)
thread_local bool g_cullProbe = false; // Hyper culling: this draw only re-measures a culled draw (REGPU_HYPER_CULL_PROBE)
PipelineKey MakePipelineKey(uint64_t vsHash, uint64_t psHash, bool depthOnly, bool cullable)
{
    uint32_t blend = gpureg::Get(RB_BLENDCONTROL0);
    uint32_t depth = gpureg::Get(RB_DEPTHCONTROL);
    // Measurement (ceiling, can change the picture): REGPU_MEASURE_OPAQUE_ZWRITE=1 draws every blended draw that writes
    // depth (FM2's cars) with blending off.
    if (static const bool opaqueZ = getenv("REGPU_MEASURE_OPAQUE_ZWRITE") != nullptr; opaqueZ && !depthOnly && (depth & 6) == 6 &&
        (blend & 0xFF1F1F1F) != 0x00010001)
        blend = 0x00010001;
    // Debug: FM2_NO_ZTEST=a-b turns the depth test off for draws a..b-1 of the FM2_DUMP_FRAME frame.
    static uint32_t noZFrom = 0, noZTo = 0;
    static const bool noZParsed = [] { if (const char* s = getenv("FM2_NO_ZTEST")) sscanf(s, "%u-%u", &noZFrom, &noZTo); return true; }();
    static const uint64_t noZFrame = getenv("FM2_DUMP_FRAME") ? strtoull(getenv("FM2_DUMP_FRAME"), nullptr, 10) : 0;
    (void)noZParsed;
    if (noZTo && g_r.frame + 1 == noZFrame && g_r.drawsThisFrame >= noZFrom && g_r.drawsThisFrame < noZTo)
        depth &= ~(getenv("FM2_NO_ZWRITE") ? 4u : 2u);
    static LiveSwitch zFuncAlways("FM2_ZFUNC_ALWAYS");
    if (zFuncAlways)
        depth |= 0x70; // debug: depth func ALWAYS for every draw
    if (g_cullProbe)
        depth &= ~4u; // the re-measure writes no depth either
    const uint32_t mask = depthOnly || g_cullProbe ? 0 : gpureg::Get(RB_COLOR_MASK) & 0xF;
    // Stencil masks (not the reference, which is dynamic) and culling are pipeline state.
    const uint32_t stencil = gpureg::Get(RB_STENCILREFMASK) & 0xFFFF00, mode = gpureg::Get(PA_SU_SC_MODE_CNTL) & 7;
    // Alpha-to-mask (RB_COLORCONTROL bit 4): cut-out foliage and fences.
    // Hyper experiment REGPU_HYPER_A2M_TEST=1: alpha-to-mask draws use a plain alpha test instead (DrawImpl).
    static const bool a2mTest = getenv("REGPU_HYPER_A2M_TEST") != nullptr;
    const bool alphaToMask = ((gpureg::Get(RB_COLORCONTROL) >> 4) & 1) && !a2mTest;
    // Polygon offset's slope term (the constant one is in the vertex shader): the scale in 1/16-subpixel
    // units, kept in flags bits 8-23 (pipeline state). FM2_NO_POLY_OFFSET=1 leaves it out.
    uint32_t slope = 0;
    {
        static LiveSwitch noPolyOffset("FM2_NO_POLY_OFFSET");
        const uint32_t sc = gpureg::Get(PA_SU_SC_MODE_CNTL);
        if (!noPolyOffset && cullable && (sc & (3u << 11)))
        {
            const float scale = (sc >> 11) & 1 ? RegFloat(0x2380) : RegFloat(0x2382);
            slope = uint32_t(std::clamp(scale * 16.0f, -32768.0f, 32767.0f)) & 0xFFFF;
        }
    }
    return PipelineKey{ vsHash, psHash ^ g_fetchSalt, blend, depth, stencil | (mask << 24) | (mode << 28),
        uint32_t(alphaToMask) | (uint32_t(cullable) << 1) | (slope << 8) | (g_noDiscardKey ? 1u << 25 : 0u) | (g_fetchSalt ? 1u << 29 : 0u) };
}

// Alpha-blended colour draws (smoke, sparks, glows) are skippable for the moment it
// takes to build their pipeline; opaque and depth-only draws (shadow maps, geometry)
// are not: dropping those leaves holes or a black ground.
std::chrono::steady_clock::time_point g_lastLongHold{}; // end of the last hold of 2 s or more

// Once a loading hold has finished and the game is running (4 s later), new content that
// shows up first-time (other cars, effects at speed) builds in the background and the
// draw is skipped for the half second that takes, instead of freezing every frame.
bool GameSettled()
{
    static LiveSwitch never("FM2_NO_SETTLED_SKIP");
    return !never && g_lastLongHold.time_since_epoch().count() != 0 && std::chrono::steady_clock::now() - g_lastLongHold > std::chrono::seconds(4);
}

// Set by the draw: a rectangle list or a draw of six vertices or fewer (a screen pass: tonemap, exposure,
// bloom, blur, HUD panels). Skipped while its pipeline built, a post pass left that whole frame washed out
// (PGR4 first sessions); these wait for their pipeline instead, a one-off hitch on first use.
// FM2_SKIP_SCREEN_PASSES=1: skippable like the rest, as before.
thread_local bool g_screenPassDraw = false;
bool ScreenPassMustDraw()
{
    static LiveSwitch skipScreenPasses("FM2_SKIP_SCREEN_PASSES");
    return g_screenPassDraw && !skipScreenPasses;
}

bool SkippableDraw(bool depthOnly, uint32_t blend)
{
    static LiveSwitch noSkip("FM2_NO_SKIP_BLENDED");
    if (noSkip || depthOnly || ScreenPassMustDraw())
        return false;
    const bool opaque = (blend & 0xFF1F1F1F) == 0x00010001 || (blend & 0x1F) == 1 && ((blend >> 8) & 0x1F) == 0;
    return !opaque || GameSettled();
}

double g_pipeSplit[3] = {}; // measurement: see DrawImpl
ID3D12PipelineState* GetPipeline(const CompiledShader& vs, const CompiledShader& ps, bool depthOnly, bool cullable, bool motion = false, bool noKill = false,
    uint32_t fetchMask = 0)
{
    PipelineKey key = MakePipelineKey(C().vsHash, C().psHash, depthOnly, cullable);
    if (motion)
        key.flags |= 4;
    if (noKill)
        key.flags |= 8; // the pixel shader's variant without the alpha test (NoKillVariantOf)
    key.fetchMask = fetchMask; // its plain-fetch variant (FetchVariantOf)
    thread_local std::unordered_map<PipelineKey, ID3D12PipelineState*, PipelineKeyHash> ready; // (cleared when the pipelines are replaced)
    thread_local uint32_t readyGen = 0;
    // In front of it, a direct-mapped copy of what it holds: draws mostly repeat a recent pipeline, and the
    // map's node hop was most of GetPipeline's ~2% of the command processor.
    struct Recent
    {
        PipelineKey key{};
        ID3D12PipelineState* pso = nullptr;
    };
    thread_local Recent recent[128];
    if (const uint32_t gen = g_pipelineGen.load(std::memory_order_acquire); gen != readyGen)
    {
        readyGen = gen;
        ready.clear();
        for (Recent& r : recent)
            r.pso = nullptr;
    }
    const bool useRecent = !g_sw_FM2_PIPELINE_MAP_ONLY;
    Recent& hot = recent[size_t(uint64_t(PipelineKeyHash{}(key)) * 0x9E3779B97F4A7C15ull >> 57)];
    if (useRecent && hot.pso && hot.key == key)
    {
        MemoStat(t_memoStats.pipeHit);
        return hot.pso;
    }
    MemoStat(t_memoStats.pipeMiss);
    if (auto r = ready.find(key); r != ready.end())
    {
        if (useRecent)
            hot = { key, r->second };
        return r->second;
    }
    std::shared_ptr<PipelineEntry> entry;
    {
        const auto lockStart = g_perfTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::lock_guard shaderLock(g_shaderMutex);
        if (g_perfTiming)
            if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lockStart).count(); ms > 2.0)
                Log("perf: GetPipeline waited %.1f ms for the shader lock", ms);
        auto it = g_r.pipelines.find(key);
        if (it != g_r.pipelines.end() && it->second->state.load(std::memory_order_acquire) == 1)
        {
            ready.emplace(key, it->second->pso.Get());
            if (useRecent)
                hot = { key, it->second->pso.Get() };
            return it->second->pso.Get();
        }
        entry = EnsurePipeline(vs, ps, key);
    }
    // A motion pipeline is never waited for: the draw uses its plain pipeline (no motion) until this one is built.
    static const bool motionWaits = getenv("FM2_MOTION_URGENT") != nullptr;
    if (motion && !motionWaits && entry->state.load(std::memory_order_acquire) != 1)
        return nullptr;
    // A plain-fetch variant's pipeline builds in the background: the draw keeps the base's until then.
    if (fetchMask && entry->state.load(std::memory_order_acquire) != 1)
        return nullptr;
    if (SkippableDraw(depthOnly, key.blend) && entry->state.load(std::memory_order_acquire) == 0)
    {
        g_skippedPipeline++;
        return nullptr; // builds in the background; later frames draw it
    }
    g_waitWhat = depthOnly ? "pipeline (depth only)" : "pipeline";
    g_waitBlend = key.blend;
    const auto waitStart = g_perfTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ID3D12PipelineState* pso = WaitForPipeline(entry);
    if (g_perfTiming)
        if (const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count(); ms > 2.0)
            Log("perf: GetPipeline waited %.1f ms for pipeline %016llx/%016llx (state was %d)", ms, (unsigned long long)key.vs, (unsigned long long)key.ps, 0);
    return pso;
}

const ResolvedTexture* ResolvedFor(const TextureFetch& fetch);

// Cube textures: six faces, each a padded 2D slice. Faces the title rendered
// and resolved (dynamic reflections) are copied from their host textures every
// frame; static faces are decoded once and re-decoded when their data changes.
ID3D12Resource* GetCubeTexture(const TextureFetch& fetch, DXGI_FORMAT& format)
{
    TextureScope textureScope;
    const uint32_t w = fetch.Width(), h = fetch.Height();
    if (w != h || w > 2048)
        return nullptr;
    const uint32_t stride = TextureFaceStride(fetch);
    CachedTexture& cached = g_r.cubes[TextureKey(fetch.Address(), fetch.Format(), w, h)];
    if (cached.resource && cached.checkedFrame == g_r.frame)
    {
        format = cached.format;
        return cached.resource.Get();
    }
    cached.checkedFrame = g_r.frame;

    // Faces the title resolved into?
    const ResolvedTexture* faces[6]{};
    bool resolved = false;
    // ResolvedFor: never for a compressed cube, and not once the title has reused the memory. The showroom's
    // DXT5 reflection cube landed on an old resolve after many races, and the car reflected that (report #56).
    for (uint32_t i = 0; i < 6; i++)
    {
        TextureFetch face = fetch;
        face.dwords[1] = (face.dwords[1] & 0xFFF) | ((fetch.Address() + i * stride) & 0xFFFFF000);
        const ResolvedTexture* r = ResolvedFor(face);
        if (r && r->format != DXGI_FORMAT_R32_FLOAT && r->width >= w && r->height >= h)
        {
            faces[i] = r;
            resolved = true;
        }
    }
    DXGI_FORMAT want = DXGI_FORMAT_R8G8B8A8_UNORM;
    for (uint32_t i = 0; i < 6 && resolved; i++)
        if (faces[i])
        {
            want = faces[i]->format;
            break;
        }
    // Faces the title rendered are at the render scale; the cube matches them (their own host
    // size: the current pass's scale differs when the cube is first fetched in another pass,
    // which rebuilt the cube mid-race, a 4-5 ms draw).
    uint32_t cw = w, ch = h;
    for (uint32_t i = 0; i < 6 && resolved; i++)
        if (faces[i] && faces[i]->format == want && faces[i]->hostWidth && faces[i]->width)
        {
            cw = uint32_t(std::lround(double(w) * faces[i]->hostWidth / faces[i]->width));
            ch = uint32_t(std::lround(double(h) * faces[i]->hostHeight / faces[i]->height));
            break;
        }
    if (!cached.resource || cached.width != cw || cached.height != ch || cached.format != want)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = cw;
        td.Height = ch;
        td.DepthOrArraySize = 6;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Format = want;
        if (cached.resource)
            Frame().garbage.push_back(std::move(cached.resource));
        Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                  IID_PPV_ARGS(&cached.resource)),
            "CreateCommittedResource(cube)"); CountCreate("cube");
        cached.width = cw;
        cached.height = ch;
        cached.format = want;
        cached.contentHash = 0;
    }
    format = want;

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = cached.resource.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;

    if (resolved)
    {
        D3D12_RESOURCE_BARRIER fb[6]{};
        UINT n = 0;
        for (uint32_t i = 0; i < 6; i++)
        {
            if (!faces[i] || faces[i]->format != want)
                continue;
            fb[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            fb[n].Transition.pResource = faces[i]->resource.Get();
            fb[n].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            fb[n].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            n++;
        }
        C().list->ResourceBarrier(1, &b);
        if (n)
            C().list->ResourceBarrier(n, fb);
        for (uint32_t i = 0; i < 6; i++)
        {
            if (!faces[i] || faces[i]->format != want)
                continue;
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = cached.resource.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = i;
            src.pResource = faces[i]->resource.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX box{ 0, 0, 0, std::min(cw, faces[i]->hostWidth), std::min(ch, faces[i]->hostHeight), 1 };
            C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
        for (UINT k = 0; k < n; k++)
            std::swap(fb[k].Transition.StateBefore, fb[k].Transition.StateAfter);
        if (n)
            C().list->ResourceBarrier(n, fb);
    }
    else
    {
        // Static: hash all six faces, decode on change.
        const uint8_t* source = GuestPtr<uint8_t>(GpuPhysToGuest(fetch.Address()));
        const uint64_t hash = ContentHash(source, size_t(stride) * 6) ^ (uint64_t(fetch.Swizzle()) << 8) ^ (uint64_t(fetch.Endian()) << 44);
        if (cached.contentHash == hash)
            return cached.resource.Get();
        const UINT rowPitch = (w * 4 + 255) & ~255u;
        const UINT64 faceBytes = (UINT64(rowPitch) * h + 511) & ~511ull;
        const UINT64 offset = RingAlloc(faceBytes * 6, 512);
        if (offset == ~0ull)
            return nullptr;
        C().list->ResourceBarrier(1, &b);
        for (uint32_t i = 0; i < 6; i++)
        {
            TextureFetch face = fetch;
            face.dwords[1] = (face.dwords[1] & 0xFFF) | ((fetch.Address() + i * stride) & 0xFFFFF000);
            face.dwords[5] = (face.dwords[5] & ~(3u << 9)) | (1u << 9); // decode as 2D
            std::vector<uint8_t> rgba;
            if (!DecodeTexture(face, rgba))
                rgba.assign(size_t(w) * h * 4, 0);
            if (getenv("FM2_DUMP_CUBES"))
            {
                char name[80];
                std::filesystem::create_directories("out/cube");
                snprintf(name, sizeof(name), "out/cube/%08X_face%u_stride%X.png", fetch.Address(), i, stride);
                WritePng(name, w, h, rgba);
            }
            for (uint32_t y = 0; y < h; y++)
                memcpy(Frame().ringCpu + offset + faceBytes * i + UINT64(y) * rowPitch, &rgba[size_t(y) * w * 4], size_t(w) * 4);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = cached.resource.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = i;
            src.pResource = Frame().ring.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = offset + faceBytes * i;
            src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, rowPitch };
            C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        cached.contentHash = hash;
    }
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    return cached.resource.Get();
}

// A render target the title resolved together with its mip chain (it
// downsamples and resolves each level itself): levels 1+ follow each other
// from the fetch constant's mip address, each padded to 32x32 texels and
// 4 KB. Assembled into one mipmapped host texture every frame it is used.
ID3D12Resource* ResolvedMipChain(const TextureFetch& fetch, const ResolvedTexture& level0)
{
    TextureScope textureScope;
    const uint32_t w = std::min(fetch.Width(), level0.width), h = std::min(fetch.Height(), level0.height);
    const UINT bpp = level0.format == DXGI_FORMAT_R8G8B8A8_UNORM ? 4 : 8;
    std::vector<const ResolvedTexture*> levels{ &level0 };
    uint32_t address = fetch.MipAddress();
    for (uint32_t i = 1; i <= fetch.MipMaxLevel() && (w >> i || h >> i); i++)
    {
        const uint32_t lw = std::max(w >> i, 1u), lh = std::max(h >> i, 1u);
        auto it = g_r.resolved.find(address & 0x1FFFFFFF);
        if (it == g_r.resolved.end() || it->second.format != level0.format || it->second.width < lw || it->second.height < lh)
            break;
        levels.push_back(&it->second);
        const uint32_t bytes = ((lw + 31) & ~31u) * ((lh + 31) & ~31u) * bpp;
        address += std::max((bytes + 4095) & ~4095u, 4096u);
    }
    if (levels.size() < 2)
        return nullptr;
    // The levels are host textures (scaled with the render resolution): the chain is too.
    // (At game size it held each level's top-left corner only: Laguna Seca's track-wide
    // shadow map read from the wrong place, black patches on the road.)
    const uint32_t hw = std::max(uint32_t(uint64_t(level0.hostWidth) * w / std::max(level0.width, 1u)), 1u);
    const uint32_t hh = std::max(uint32_t(uint64_t(level0.hostHeight) * h / std::max(level0.height, 1u)), 1u);

    auto& chain = g_r.mipChains[fetch.Address()];
    const UINT count = UINT(levels.size());
    // Assembled again whenever one of its levels has been resolved since, not once per frame: a fetch
    // reads memory as it is at the draw (one title blurs a shadow in two transposed passes, both
    // resolved to level 0, and the chain built after the first was kept: the shadow came out
    // sideways). From the FM4 port. FM2_MIP_CHAIN_PER_FRAME=1: once per frame (A/B).
    static LiveSwitch perFrame("FM2_MIP_CHAIN_PER_FRAME");
    uint64_t sources = count;
    for (const ResolvedTexture* level : levels)
        sources = (sources ^ level->serial) * 0x100000001B3ull;
    if (chain.resource && (perFrame ? chain.checkedFrame == g_r.frame : chain.contentHash == sources))
        return chain.resource.Get();
    chain.checkedFrame = g_r.frame;
    chain.contentHash = sources;
    if (!chain.resource || chain.width != hw || chain.height != hh || chain.format != level0.format ||
        chain.resource->GetDesc().MipLevels != count)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = hw;
        td.Height = hh;
        td.DepthOrArraySize = 1;
        td.MipLevels = UINT16(count);
        td.SampleDesc.Count = 1;
        td.Format = level0.format;
        if (chain.resource)
            Frame().garbage.push_back(std::move(chain.resource));
        Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                  IID_PPV_ARGS(&chain.resource)),
            "CreateCommittedResource(mip chain)"); CountCreate("mip chain");
        chain.width = hw;
        chain.height = hh;
        chain.format = level0.format;
    }
    std::vector<D3D12_RESOURCE_BARRIER> b(count + 1);
    for (UINT i = 0; i <= count; i++)
    {
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition.pResource = i < count ? levels[i]->resource.Get() : chain.resource.Get();
        b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b[i].Transition.StateAfter = i < count ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    }
    // Several levels can share one host texture only if the title resolved
    // them to the same address, which it does not; still, transition each once.
    C().list->ResourceBarrier(UINT(b.size()), b.data());
    for (UINT i = 0; i < count; i++)
    {
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = chain.resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = i;
        src.pResource = levels[i]->resource.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{ 0, 0, 0, std::min(std::max(hw >> i, 1u), levels[i]->hostWidth), std::min(std::max(hh >> i, 1u), levels[i]->hostHeight), 1 };
        C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    for (auto& x : b)
        std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
    C().list->ResourceBarrier(UINT(b.size()), b.data());
    return chain.resource.Get();
}

// The resolved texture a fetch reads, if any. Resolves are never block compressed,
// so a compressed fetch at an address we resolved to earlier is a different image the
// title has since loaded there (menu thumbnails reusing a shadow blob's memory).
// A hash of the guest memory a resolved image covers (sampled: it only has to notice new contents).
// (Only the image's own bytes: an 8-bit car shadow hashed as 32-bit took in the memory after it,
// which changes when parts are fitted, and the shadow fell back to that memory as noise.)
uint64_t GuestImageHash(uint32_t base, uint32_t width, uint32_t height, uint32_t bpp)
{
    const size_t bytes = std::min<size_t>(size_t(width) * height * bpp, 4u << 20);
    return ContentHash(GuestPtr<uint8_t>(GpuPhysToGuest(base)), std::max<size_t>(bytes, 64), 256);
}

// Records what guest memory holds under a resolved image (after a resolve, or after we write it back).
void NoteResolvedMemory(uint32_t base, ResolvedTexture& r)
{
    r.memHash = GuestImageHash(base, r.width, r.height, r.guestBpp);
    r.memChecked = g_r.frame;
    r.stale = false;
}

const ResolvedTexture* ResolvedFor(const TextureFetch& fetch)
{
    const char* name = TextureFormatName(fetch.Format());
    if (name && (strncmp(name, "DXT", 3) == 0 || strncmp(name, "DXN", 3) == 0 || strncmp(name, "CTX", 3) == 0))
        return nullptr;
    auto it = g_r.resolved.find(fetch.Address() & 0x1FFFFFFF);
    if (it == g_r.resolved.end())
        return nullptr;
    // A resolve not repeated lately whose memory has changed since: the title reused the address for a
    // texture of its own (the event screens' eligibility icons sat on an old menu resolve: white boxes).
    // Checked every 32 frames; a new resolve there makes it current again.
    LiveSwitch &noStaleCheck = g_sw_FM2_NO_STALE_RESOLVES; // A/B
    ResolvedTexture& r = it->second;
    if (!noStaleCheck && r.frame + 8 < g_r.frame && r.frame != ~0ull)
    {
        if (!r.stale && g_r.frame - r.memChecked >= 32)
        {
            r.memChecked = g_r.frame;
            if (GuestImageHash(it->first, r.width, r.height, r.guestBpp) != r.memHash)
            {
                r.stale = true;
                Log("renderer: resolve at %08X (%ux%u) is stale: the memory was reused", it->first, r.width, r.height);
            }
        }
        if (r.stale)
            return nullptr;
    }
    static const bool bySize = getenv("REGPU_HYPER_RESOLVE_BY_SIZE") && atoi(getenv("REGPU_HYPER_RESOLVE_BY_SIZE")) != 0;
    if (bySize && (r.width != fetch.Width() || r.height != fetch.Height()))
        for (const ResolvedTexture& spare : r.spares)
            if (spare.resource && spare.width == fetch.Width() && spare.height == fetch.Height())
                return &spare;
    return &r;
}

// The guest bytes a texture check hashes, and how densely.
void TextureHashSpan(const TextureFetch& fetch, uint32_t w, uint32_t h, const uint8_t*& source, size_t& bytes, size_t& stride)
{
    source = GuestPtr<uint8_t>(GpuPhysToGuest(fetch.Address()));
    // The whole base level: the old guess (pitch * height / 2) covered only the first half of a
    // one-byte-per-texel texture (DXT5), so a thumbnail filled in later went unnoticed.
    bytes = std::max<size_t>({ size_t(std::max(fetch.Pitch(), w)) * h / 2, TextureSourceSize(fetch), 64 });
    // Only what changes the decoded image: sampler state (clamp, filter) varies per draw.
    // Small textures (icons, thumbnails) are hashed densely, big ones sampled: a change confined
    // to a few dwords must not slip between the samples.
    stride = bytes <= (64u << 10) ? 4 : bytes <= (512u << 10) ? 64 : 256;
}

// Decodes (if changed) and uploads a texture; returns its resource.
ID3D12Resource* GetTextureLocked(const TextureFetch& fetch, DXGI_FORMAT& format, bool& native);
// Textures are checked and uploaded once per frame; each thread remembers what it got this
// frame, so repeated bindings take no lock.
ID3D12Resource* GetTexture(const TextureFetch& fetch, DXGI_FORMAT& format, bool& native)
{
    struct Known
    {
        ID3D12Resource* resource;
        DXGI_FORMAT format;
        bool native;
    };
    thread_local FrameMap<Known> known;
    // (Resolved textures can change within a frame: not cached.)
    const bool cacheable = !ResolvedFor(fetch) && !RendererTracing();
    const uint64_t key = TextureKey(fetch.Address(), fetch.Format(), fetch.Width(), fetch.Height()) ^ uint64_t(fetch.dwords[0]) << 7 ^
        uint64_t(fetch.dwords[3] & 0xFFF) << 41 ^ uint64_t(fetch.dwords[1] & 0xC0) << 50;
    if (cacheable)
        if (const Known* k = known.Find(key, g_r.frame))
        {
            format = k->format;
            native = k->native;
            return k->resource;
        }
    ID3D12Resource* r = GetTextureLocked(fetch, format, native);
    if (cacheable && r)
        known.Put(key, g_r.frame, { r, format, native });
    return r;
}

// A resolved image averaged down to game size (its width x height), for bloom's reads (see
// GetTextureLocked). Rebuilt when the image is resolved again.
ID3D12Resource* SceneAtGameSize(uint32_t base, const ResolvedTexture& src)
{
    const float k = float(src.hostWidth) / float(std::max(src.width, 1u));
    if (k < 1.5f || !src.resource)
        return nullptr;
    // By size and format too: one base holds the 1280x720 scene and the 320x180 bloom buffer in turn,
    // and a slot per base was recreated several times a frame (the frame-time spikes since 0.8.1).
    auto& c = g_r.gameSize[uint64_t(base) << 32 | uint64_t(src.width & 0x3FFF) << 18 | uint64_t(src.height & 0x3FFF) << 4 | (uint32_t(src.format) & 0xF)];
    if (c.resource && c.contentHash == src.serial && c.checkedFrame == g_r.frame)
        return c.resource.Get();
    FrameResources& f = Frame();
    if (f.descriptorsUsed >= kDescriptorsPerFrame)
        return nullptr;
    if (!c.resource || c.width != src.width || c.height != src.height || c.format != src.format)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = src.width;
        td.Height = src.height;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Format = src.format;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (c.resource)
            f.garbage.push_back(std::move(c.resource));
        Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                  D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                  IID_PPV_ARGS(&c.resource)),
            "CreateCommittedResource(scene at game size)"); CountCreate("scene at game size");
        c.width = src.width;
        c.height = src.height;
        c.format = src.format;
    }
    const UINT slot = f.descriptorBase + f.descriptorsUsed++;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = src.format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(src.resource.Get(), &srv, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    const auto rtv = g_r.blitRtvHeap->GetCPUDescriptorHandleForHeapStart();
    C().list->CreateRenderTargetView(g_r.device, c.resource.Get(), rtv);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = c.resource.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    C().list->ResourceBarrier(1, &b);
    C().list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    C().list->SetGraphicsRootSignature(g_r.blitRootSignature.Get());
    C().list->SetPipelineState(src.format == DXGI_FORMAT_R8G8B8A8_UNORM ? g_r.boxBlit8.Get() : g_r.boxBlit16.Get());
    C().list->SetGraphicsRootDescriptorTable(0, Gpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    const uint32_t constants[5] = { std::bit_cast<uint32_t>(k), 0, 0, 0, 0 };
    C().list->SetGraphicsRoot32BitConstants(1, 5, constants, 0);
    const D3D12_VIEWPORT vp{ 0, 0, float(src.width), float(src.height), 0, 1 };
    const D3D12_RECT all{ 0, 0, LONG(src.width), LONG(src.height) };
    C().list->RSSetViewports(1, &vp);
    C().list->RSSetScissorRects(1, &all);
    C().list->DrawInstanced(3, 1, 0, 0);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    C().list->OMSetRenderTargets(1, &C().rtv, FALSE, &C().dsv);
    C().list->SetGraphicsRootSignature(g_r.rootSignature.Get());
    g_drawState.Invalidate();
    c.contentHash = src.serial;
    c.checkedFrame = g_r.frame;
    return c.resource.Get();
}

// PlayStation button prompts (gpu/ps_glyphs.h, tools/ps_glyphs.py) in place of the game's Xbox
// ones while a PlayStation pad is the controller in use (input/wheel.cpp). Each Xbox prompt is
// recognised by its size, format and a hash of its data; checked again every 60 frames.
ID3D12Resource* PsGlyphFor(const TextureFetch& fetch)
{
    const uint32_t w = fetch.Width(), h = fetch.Height(), fmt = fetch.Format();
    bool candidate = false;
    for (const PsGlyph& g : kPsGlyphs)
        candidate |= g.width == w && g.height == h && g.format == fmt;
    if (!candidate)
        return nullptr;
    struct Seen { uint64_t frame = ~0ull; int glyph = -1; };
    static std::unordered_map<uint32_t, Seen> seen;
    Seen& s = seen[fetch.Address()];
    if (s.frame == ~0ull || g_r.frame - s.frame >= 60)
    {
        s.frame = g_r.frame;
        s.glyph = -1;
        for (size_t i = 0; i < std::size(kPsGlyphs) && s.glyph < 0; i++)
        {
            const PsGlyph& g = kPsGlyphs[i];
            if (g.width != w || g.height != h || g.format != fmt)
                continue;
            const uint8_t* p = GuestPtr<uint8_t>(GpuPhysToGuest(fetch.Address()));
            uint64_t hash = 0xCBF29CE484222325ull;
            for (uint32_t k = 0; k < g.bytes; k++)
                hash = (hash ^ p[k]) * 0x100000001B3ull;
            if (hash == g.hash)
                s.glyph = int(i);

        }
    }
    if (s.glyph < 0)
        return nullptr;
    // kSeriesGlyphs holds the same textures in the same order.
    const bool series = PromptStyleInUse() == PromptStyle::XboxSeries;
    if (series && size_t(s.glyph) >= std::size(kSeriesGlyphs))
        return nullptr;
    static ComPtr<ID3D12Resource> made[2][std::size(kPsGlyphs)];
    ComPtr<ID3D12Resource>& r = made[series][s.glyph];
    if (r)
        return r.Get();
    const PsGlyph& g = series ? kSeriesGlyphs[s.glyph] : kPsGlyphs[s.glyph];
    // An overlay: the game's own texture with the button's box cleared, the PlayStation one over it.
    std::vector<uint8_t> pixels(g.rgba, g.rgba + size_t(g.width) * g.height * 4);
    if (g.clear[2] > g.clear[0])
    {
        std::vector<uint8_t> base;
        if (!DecodeTexture(fetch, base) || base.size() < pixels.size())
            return nullptr;
        for (uint32_t y = g.clear[1]; y < g.clear[3]; y++)
            for (uint32_t x = g.clear[0]; x < g.clear[2]; x++)
                base[(size_t(y) * g.width + x) * 4 + 3] = 0;
        for (size_t i = 0; i < pixels.size(); i += 4)
        {
            const uint32_t a = pixels[i + 3], ba = base[i + 3], oa = a + ba * (255 - a) / 255;
            for (int c = 0; c < 3; c++)
                base[i + c] = uint8_t(oa ? (pixels[i + c] * a + base[i + c] * ba * (255 - a) / 255) / oa : 0);
            base[i + 3] = uint8_t(oa);
        }
        pixels.swap(base);
    }
    const UINT rowPitch = (g.width * 4 + 255) & ~255u;
    const UINT64 offset = RingAlloc(UINT64(rowPitch) * g.height, 512);
    if (offset == ~0ull)
        return nullptr;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = g.width;
    td.Height = g.height;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    r = CreateTexture(td, D3D12_RESOURCE_STATE_COPY_DEST, "PlayStation prompt");
    for (uint32_t y = 0; y < g.height; y++)
        memcpy(Frame().ringCpu + offset + UINT64(y) * rowPitch, pixels.data() + size_t(y) * g.width * 4, size_t(g.width) * 4);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = r.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = Frame().ring.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = offset;
    src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, g.width, g.height, 1, rowPitch };
    C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    C().list->ResourceBarrier(1, &b);
    return r.Get();
}

ID3D12Resource* GetTextureLocked(const TextureFetch& fetch, DXGI_FORMAT& format, bool& native)
{
    TextureScope textureScope;
    native = false;
    format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (const ResolvedTexture* resolvedTexture = ResolvedFor(fetch))
    {
        // The full-screen scene image rendered this frame: the draw is a screen layer (the
        // post-processing composite, a grid of rectangles). HUD elements sample only atlases
        // and reduced-size buffers (a 320x180 blur of the scene behind their panels).
        // (By the size the draw fetches it at: the HUD samples the scene image too, at 320x180.)
        if (resolvedTexture->frame == g_r.frame && fetch.Width() >= kWidth)
            g_drawSamplesResolve = true;
        format = resolvedTexture->format;
        // A depth resolve fetched as 8888 (k_8_8_8_8, format 6): its D24S8 words, stencil first.
        static LiveSwitch noDepthBytes("FM2_NO_DEPTH_AS_8888"); // A/B: the depth itself, as before
        if (format == DXGI_FORMAT_R32_FLOAT && fetch.Format() == 6 && resolvedTexture->bytes && !noDepthBytes)
        {
            format = DXGI_FORMAT_R8G8B8A8_UNORM;
            return resolvedTexture->bytes.Get();
        }
        // Bloom reads at game size: its downsample reads the scene (into a quarter-size viewport)
        // and its blur and composite read the 320x180 result, all with taps placed for game-size
        // texels. Scaled up with the output they sampled sharp copies the taps didn't blend: the
        // blur's glow came out as stacked stripes (report #9: lines above sunlit car roofs at
        // 1440p, none at 720p). FM2_SCALED_BLOOM: A/B.
        static LiveSwitch scaledBloom("FM2_SCALED_BLOOM");
        const bool sixteenNine = fetch.Width() * 9 == fetch.Height() * 16;
        const bool downsample = fetch.Width() >= kWidth && std::fabs(RegFloat(PA_CL_VPORT_XSCALE)) * 2.0f <= float(kWidth) / 4.0f + 1.0f;
        const bool bloomBuffer = resolvedTexture->width <= kWidth / 4 && fetch.Width() >= 64;
        if (!scaledBloom && sixteenNine && (downsample || bloomBuffer) && resolvedTexture->frame == g_r.frame &&
            resolvedTexture->format != DXGI_FORMAT_R32_FLOAT && fetch.Width() <= resolvedTexture->width)
            if (ID3D12Resource* averaged = SceneAtGameSize(fetch.Address(), *resolvedTexture))
                return averaged;
        if (fetch.MipMaxLevel() > 0 && fetch.MipAddress())
            if (ID3D12Resource* chain = ResolvedMipChain(fetch, *resolvedTexture))
                return chain;
        return resolvedTexture->resource.Get();
    }
    if (fetch.Type() != 2 || fetch.Dimension() != 1 || !TextureFormatSupported(fetch.Format()))
    {
        NoteTextureFailure("not a supported 2D texture", fetch);
        return nullptr;
    }
    static LiveSwitch noPsGlyphs("FM2_NO_PS_PROMPTS");
    if (!noPsGlyphs && !GetSettings().xboxPrompts && PromptStyleInUse() != PromptStyle::Xbox360)
        if (ID3D12Resource* glyph = PsGlyphFor(fetch))
        {
            format = DXGI_FORMAT_R8G8B8A8_UNORM;
            return glyph;
        }
    const uint32_t w = fetch.Width(), h = fetch.Height();
    auto& cached = g_r.textures[TextureKey(fetch.Address(), fetch.Format(), w, h)];
    cached.lastUsed = g_r.frame;
    LiveSwitch &dumpAll = g_sw_FM2_DUMP_TEXTURES;
    const bool forceDecode = dumpAll && RendererTracing();
    if (cached.resource && cached.checkedFrame == g_r.frame && !forceDecode)
    {
        format = cached.format;
        native = cached.native;
        return cached.resource.Get();
    }
    // A texture unchanged for many checks (most of them: loaded once) is checked every 4th
    // frame (staggered), not every frame: hashing all textures in use cost ~0.5 ms a frame.
    // Ones that change (video, render-to-texture on the CPU) never get here.
    LiveSwitch &checkAlways = g_sw_FM2_CHECK_TEXTURES_ALWAYS; // A/B
    const uint64_t textureKey = TextureKey(fetch.Address(), fetch.Format(), w, h);
    // Unchanged for 300 checks (a few seconds): every 16th frame (a CPU-side update shows up at most
    // ~0.1 s late). FM2_TEXTURE_CHECK_EVERY4=1 keeps every 4th (A/B).
    LiveSwitch &every4 = g_sw_FM2_TEXTURE_CHECK_EVERY4;
    const uint64_t checkMask = !every4 && cached.unchanged >= 300 ? 15 : 3;
    // A video's textures sit unchanged while it's paused (a menu tile not highlighted), long enough to be staggered,
    // and each on its own frames: when it played again its brightness and colour planes came from different frames
    // for a frame or two (report #15: the Enzo video over Free Run). Textures that keep changing aren't staggered.
    if (cached.resource && !checkAlways && !forceDecode && cached.unchanged >= 30 && cached.changes < 8 &&
        ((g_r.frame + (textureKey >> 32)) & checkMask) != 0)
    {
        if (((g_r.frame + 1 + (textureKey >> 32)) & checkMask) == 0) // due next frame: hashed ahead
        {
            const uint8_t* source;
            size_t bytes, stride;
            TextureHashSpan(fetch, w, h, source, bytes, stride);
            prehash::Ahead(textureKey, source, bytes, stride);
        }
        cached.checkedFrame = g_r.frame;
        format = cached.format;
        native = cached.native;
        return cached.resource.Get();
    }
    cached.checkedFrame = g_r.frame;
    // DXT formats stay compressed on the GPU (BC1-BC4): no decode, a quarter to an eighth of
    // the upload. D3D12 needs block-aligned sizes; others are decoded to RGBA8.
    LiveSwitch &noNativeBC = g_sw_FM2_NO_NATIVE_BC;
    const uint32_t bc = !noNativeBC && w % 4 == 0 && h % 4 == 0 && !forceDecode ? TextureBCKind(fetch.Format()) : 0;
    const uint8_t* source;
    size_t sourceBytes, hashStride;
    TextureHashSpan(fetch, w, h, source, sourceBytes, hashStride);
    const uint64_t hash = prehash::Hash(textureKey, source, sourceBytes, hashStride) ^ (bc ? 0 : uint64_t(fetch.Swizzle()) << 8) ^ (uint64_t(fetch.Pitch()) << 24) ^
        (uint64_t(fetch.Tiled()) << 40) ^ (uint64_t(fetch.Endian()) << 44);
    if (cached.resource && cached.contentHash == hash && !forceDecode)
    {
        cached.unchanged++;
        format = cached.format;
        native = cached.native;
        return cached.resource.Get();
    }
    const auto uploadStart = g_perfTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool wasNew = !cached.resource;
    cached.unchanged = 0;
    if (!wasNew)
        cached.changes++;
    struct UploadLog
    {
        std::chrono::steady_clock::time_point start;
        const TextureFetch& fetch;
        bool isNew;
        ~UploadLog()
        {
            if (!g_perfTiming)
                return;
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (ms > 2.0)
                Log("perf: texture %08X %s %ux%u %s took %.1f ms", fetch.Address(), TextureFormatName(fetch.Format()), fetch.Width(), fetch.Height(),
                    isNew ? "new" : "changed", ms);
        }
    } uploadLog{ uploadStart, fetch, wasNew };
    // The title's own mip levels (distant surfaces sample the smaller, averaged ones: without
    // them the road and grass shimmer and look grainy). Down to the packed tail.
    LiveSwitch &noMips = g_sw_FM2_NO_MIPS; // A/B
    std::vector<TextureFetch> levels{ fetch };
    for (uint32_t l = 1; !noMips && !forceDecode; l++)
    {
        TextureFetch level;
        if (!TextureMipLevel(fetch, l, level))
            break;
        levels.push_back(level);
    }
    const UINT16 mipCount = UINT16(levels.size());
    // Diagnostic: textures the title gives mip levels that get none here (they shimmer and look
    // grainy in the distance), once each.
    if (mipCount == 1 && fetch.MipMaxLevel() > 0 && !noMips && !forceDecode)
    {
        static std::unordered_set<uint64_t> reported;
        if (reported.insert(textureKey).second && reported.size() <= 200)
        {
            const bool pow2 = !(w & (w - 1)) && !(h & (h - 1));
            Log("mips: %08X %s %ux%u has %u levels but none uploaded: %s", fetch.Address(), TextureFormatName(fetch.Format()), w, h,
                fetch.MipMaxLevel(), !fetch.MipAddress() ? "no mip address" : !fetch.Tiled() ? "not tiled" : !pow2 ? "not a power of two" : "level 1 is in the packed tail");
        }
    }
    if (bc)
    {
        static const DXGI_FORMAT bcFormats[] = { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM,
            DXGI_FORMAT_BC4_UNORM };
        const DXGI_FORMAT bcFormat = bcFormats[bc];
        const uint32_t blockBytes = bc == 1 || bc == 4 ? 8 : 16;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (!cached.resource || cached.width != w || cached.height != h || cached.format != bcFormat || cached.resource->GetDesc().MipLevels != mipCount)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = w;
            td.Height = h;
            td.DepthOrArraySize = 1;
            td.MipLevels = mipCount;
            td.SampleDesc.Count = 1;
            td.Format = bcFormat;
            RetireTexture(std::move(cached.resource));
            cached.resource = CreateTexture(td, D3D12_RESOURCE_STATE_COPY_DEST, "texture");
            cached.width = w;
            cached.height = h;
            cached.format = bcFormat;
        }
        else
        {
            b.Transition.pResource = cached.resource.Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            C().list->ResourceBarrier(1, &b);
        }
        for (UINT16 l = 0; l < mipCount; l++)
        {
            const uint32_t lw = levels[l].Width(), lh = levels[l].Height();
            const UINT rowPitch = (((lw + 3) / 4) * blockBytes + 255) & ~255u;
            const UINT64 offset = RingAlloc(UINT64(rowPitch) * ((lh + 3) / 4), 512);
            if (offset == ~0ull)
            {
                NoteTextureFailure("upload ring full (compressed)", fetch);
                return nullptr;
            }
            CopyTextureBlocks(levels[l], Frame().ringCpu + offset, rowPitch);
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = cached.resource.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = l;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = Frame().ring.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = offset;
            src.PlacedFootprint.Footprint = { bcFormat, (lw + 3) & ~3u, (lh + 3) & ~3u, 1, rowPitch };
            C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        b.Transition.pResource = cached.resource.Get();
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        C().list->ResourceBarrier(1, &b);
        cached.contentHash = hash;
        cached.native = true;
        format = bcFormat;
        native = true;
        return cached.resource.Get();
    }

    std::vector<uint8_t> rgba;
    if (!DecodeTexture(fetch, rgba))
    {
        NoteTextureFailure("decode failed", fetch);
        return nullptr;
    }
    if (RendererTracing())
        Log("texture upload: %08X %s %ux%u (%s)", fetch.Address(), TextureFormatName(fetch.Format()), w, h, cached.resource ? "changed" : "new");
    static const uint32_t dumpAddress = getenv("FM2_DUMP_TEXTURE") ? uint32_t(strtoul(getenv("FM2_DUMP_TEXTURE"), nullptr, 16)) : 0;
    if (RendererTracing() && getenv("FM2_DUMP_TEXTURES"))
    {
        char name[64];
        snprintf(name, sizeof(name), "out/tex/%08X_%s_%ux%u.png", fetch.Address(), TextureFormatName(fetch.Format()), w, h);
        std::filesystem::create_directories("out/tex");
        WritePng(name, w, h, rgba);
    }
    if (dumpAddress && fetch.Address() == dumpAddress)
    {
        WritePng("texture.png", w, h, rgba);
        Log("renderer: wrote texture.png (%s %ux%u, endian %u, tiled %u, pitch %u)", TextureFormatName(fetch.Format()), w, h, fetch.Endian(),
            fetch.Tiled(), fetch.Pitch());
    }
    if (!cached.resource || cached.width != w || cached.height != h || cached.format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        cached.resource->GetDesc().MipLevels != mipCount)
    {
        cached.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        cached.native = false;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = mipCount;
        td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        RetireTexture(std::move(cached.resource));
        cached.resource = CreateTexture(td, D3D12_RESOURCE_STATE_COPY_DEST, "texture");
        cached.width = w;
        cached.height = h;
    }
    else
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = cached.resource.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        C().list->ResourceBarrier(1, &b);
    }
    for (UINT16 l = 0; l < mipCount; l++)
    {
        if (l > 0 && !DecodeTexture(levels[l], rgba))
        {
            NoteTextureFailure("mip decode failed", fetch);
            return nullptr;
        }
        const uint32_t lw = levels[l].Width(), lh = levels[l].Height();
        const UINT rowPitch = (lw * 4 + 255) & ~255u;
        const UINT64 offset = RingAlloc(UINT64(rowPitch) * lh, 512);
        if (offset == ~0ull)
        {
            NoteTextureFailure("upload ring full", fetch);
            return nullptr;
        }
        for (uint32_t y = 0; y < lh; y++)
            memcpy(Frame().ringCpu + offset + UINT64(y) * rowPitch, &rgba[size_t(y) * lw * 4], size_t(lw) * 4);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = cached.resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = l;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = Frame().ring.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = offset;
        src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, lw, lh, 1, rowPitch };
        C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = cached.resource.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    C().list->ResourceBarrier(1, &b);
    cached.contentHash = hash;
    return cached.resource.Get();
}

// F12 capture: every distinct texture a draw of the traced frame binds goes into
// out/capture/textures.txt with its decoded image in out/capture/tex/, and a texture that could not
// be bound (the draw samples the white fallback) is named in out/play.log with the reason.
void CaptureTexture(const TextureFetch& fetch, uint32_t slot, bool cube, bool bound, uint32_t index, bool native, const char* why)
{
    static uint64_t captureFrame = 0;
    static std::set<uint64_t> seen;
    static std::ofstream summary;
    const uint64_t frame = TraceFrame();
    if (frame != captureFrame)
    {
        captureFrame = frame;
        seen.clear();
        std::filesystem::create_directories("out/capture/tex");
        std::filesystem::remove_all("out/capture/mem");
        summary.close();
        summary.open("out/capture/textures.txt");
        summary << "frame " << frame << " (draw numbers are those of the 'draw #N' lines in out/play.log)\n";
        summary << "draw slot address format size pitch tiled swizzle: status [image]\n";
    }
    const bool resolved = ResolvedFor(fetch) != nullptr;
    if (!bound && !cube)
        Log("    texture t%u %08X %s %ux%u is not bound: the draw samples white (%s)", slot, fetch.Address(), TextureFormatName(fetch.Format()), fetch.Width(),
            fetch.Height(), why[0] ? why : "unknown");
    const uint64_t key = (uint64_t(fetch.Address()) << 24) ^ (uint64_t(fetch.Format()) << 16) ^ (uint64_t(fetch.Width()) << 4) ^ fetch.Height() ^
        (uint64_t(cube) << 62);
    if (!seen.insert(key).second)
        return;
    char status[160];
    if (!bound)
        snprintf(status, sizeof(status), "WHITE FALLBACK: %s", why[0] ? why : "unknown");
    else if (resolved)
        snprintf(status, sizeof(status), "a resolved render target (out/res)");
    else
        snprintf(status, sizeof(status), "bound%s, bindless %u", native ? " (compressed on the GPU)" : "", index);
    std::string image;
    std::vector<uint8_t> rgba;
    if (!cube && !resolved && fetch.Type() == 2 && fetch.Dimension() == 1 && TextureFormatSupported(fetch.Format()) && DecodeTexture(fetch, rgba))
    {
        char name[160];
        snprintf(name, sizeof(name), "out/capture/tex/%08X_%s_%ux%u.png", fetch.Address(), TextureFormatName(fetch.Format()), fetch.Width(), fetch.Height());
        if (WritePng(name, fetch.Width(), fetch.Height(), rgba))
            image = name;
    }
    // The raw bytes of the base level as the game left them (out/capture/mem/), to look at a texture the
    // decode shows as noise: wrong layout, or not written yet.
    if (!cube && !resolved && fetch.Type() == 2)
    {
        const size_t bytes = std::min<size_t>(TextureSourceSize(fetch), 16u << 20);
        if (bytes)
        {
            std::filesystem::create_directories("out/capture/mem");
            char name[160];
            snprintf(name, sizeof(name), "out/capture/mem/%08X_%s_%ux%u.bin", fetch.Address(), TextureFormatName(fetch.Format()), fetch.Width(), fetch.Height());
            std::ofstream raw(name, std::ios::binary);
            raw.write(reinterpret_cast<const char*>(GuestPtr<uint8_t>(GpuPhysToGuest(fetch.Address()))), std::streamsize(bytes));
        }
    }
    char line[400];
    snprintf(line, sizeof(line), "%u t%u %08X %s %ux%u pitch %u %s sw%03X: %s %s%s\n", g_r.drawsThisFrame.load(), slot, fetch.Address(),
        TextureFormatName(fetch.Format()), fetch.Width(), fetch.Height(), fetch.Pitch(), fetch.Tiled() ? "tiled" : "linear", fetch.Swizzle(), status,
        cube ? "(cube map) " : "", image.c_str());
    summary << line;
    summary.flush();
}

}

namespace
{
// Expanded index lists (strips with restarts, fans, points, rectangles), kept across frames
// and keyed by the draw's index parameters and a sampled hash of the guest indices (like
// index buffers); each is copied into the ring once per frame.
struct IndexListEntry
{
    bool valid = false, ok = false;
    uint64_t sample = 0;
    std::vector<uint32_t> list;
    uint64_t frame = ~0ull; // the frame `offset` belongs to
    UINT64 offset = 0;
};

IndexListEntry* CachedIndexList(uint32_t initiator, uint32_t dmaBase, uint32_t dmaSize)
{
    const uint32_t source = (initiator >> 6) & 3, count = initiator >> 16;
    const bool is32 = (initiator >> 11) & 1;
    uint64_t key = 0xCBF29CE484222325ull;
    for (uint32_t v : { initiator, dmaBase, dmaSize, gpureg::Get(VGT_INDX_OFFSET), gpureg::Get(PA_SU_SC_MODE_CNTL) & (1u << 21),
             gpureg::Get(VGT_MULTI_PRIM_IB_RESET_INDX) })
        key = (key ^ v) * 0x100000001B3ull;
    uint64_t sample = 0;
    if (source == 0)
    {
        const uint32_t available = (dmaSize & 0xFFFFFF) * (is32 ? 1 : 2);
        const uint32_t bytes = std::min(count, available) * (is32 ? 4 : 2);
        sample = ContentHash(GuestPtr<uint8_t>(GpuPhysToGuest(dmaBase & ~(is32 ? 3u : 1u))), bytes);
    }
    thread_local std::unordered_map<uint64_t, IndexListEntry> cache;
    if (cache.size() > 8192)
        cache.clear();
    IndexListEntry& e = cache[key];
    if (!e.valid || e.sample != sample)
    {
        e.valid = true;
        e.sample = sample;
        e.frame = ~0ull;
        e.ok = gpu::BuildIndexList(initiator, dmaBase, dmaSize, e.list);
    }
    return e.ok ? &e : nullptr;
}

// Origin (screen rows) and screen rectangle of the tile pass being replayed.
struct TileState
{
    int originY = 0;
    D3D12_RECT rect{ 0, 0, 1 << 14, 1 << 14 };
    uint32_t surface = ~0u; // RB_SURFACE_INFO of the tiled pass (~0: any)
};
thread_local TileState g_tile;
static LiveSwitch g_noForeignTile("FM2_NO_FOREIGN_TILE"); // A/B for the paint-editor tile fix

// Tiling: each tile pass is shifted into EDRAM by the window offset and
// clipped to the tile. We render in screen space, so draws (and resolves)
// stay unshifted and are clipped to the tile's screen rectangle.
D3D12_RECT WindowScissor()
{
    const uint32_t offsetReg = gpureg::Get(PA_SC_WINDOW_OFFSET);
    const int32_t wx = int32_t(offsetReg << 17) >> 17, wy = int32_t((offsetReg >> 16) << 17) >> 17;
    const bool vertexOffset = (gpureg::Get(PA_SU_SC_MODE_CNTL) >> 16) & 1;
    const uint32_t tl = gpureg::Get(PA_SC_WINDOW_SCISSOR_TL), br = gpureg::Get(PA_SC_WINDOW_SCISSOR_BR);
    int32_t x0 = int32_t(tl & 0x3FFF), y0 = int32_t((tl >> 16) & 0x3FFF), x1 = int32_t(br & 0x3FFF), y1 = int32_t((br >> 16) & 0x3FFF);
    if (!(tl >> 31))
    {
        x0 += wx; x1 += wx; y0 += wy; y1 += wy; // to EDRAM space
    }
    if (vertexOffset)
    {
        x0 -= wx; x1 -= wx; y0 -= wy; y1 -= wy; // back to screen space
    }
    // Taller than the screen on a pass narrower than it: a tall render target (see PassHeight).
    const uint32_t surfaceInfo = gpureg::Get(0x2000 /* RB_SURFACE_INFO */);
    static LiveSwitch noTall("FM2_NO_TALL_PASS");
    if (!noTall && y1 > int32_t(kHeight) && y1 <= 2048 && (surfaceInfo & 0x3FFF) < kWidth)
    {
        if (g_tallInfo != surfaceInfo || g_tallHeight != uint32_t(y1))
            Log("tall pass: scissor y %d..%d x %d..%d window offset %d,%d vertexOffset %d surface %08X", y0, y1, x0, x1, wx, wy, int(vertexOffset), surfaceInfo);
        g_tallInfo = surfaceInfo;
        g_tallHeight = uint32_t(y1);
        g_tallKey = LayoutKey(surfaceInfo);
        // FM2_CAPTURE_TALL=1: trace this very frame from here on (its dump is taken at the swap).
        static LiveSwitch captureTall("FM2_CAPTURE_TALL");
        static bool traced = false;
        if (captureTall && !traced)
        {
            traced = true;
            g_hotkeyFrame = g_r.frame + 1;
            g_tallSeen = true;
        }
    }
    const LONG maxY = LONG(PassHeight());
    const LONG maxX = LONG(PassWidth());
    return { std::clamp<LONG>(x0, 0, maxX), std::clamp<LONG>(y0, 0, maxY), std::clamp<LONG>(x1, 0, maxX), std::clamp<LONG>(y1, 0, maxY) };
}

// One draw's pass size, scales and window scissor, taken once: DrawImpl asked for them ~30 times a draw, each
// through the register file and the thread_local memos. The registers can't change during a draw; the rest
// they depend on is kept here, and the scissor is taken afresh if any of it moved before its second use.
struct PassGeometry
{
    bool each = false; // FM2_PASS_MATH_EACH: everything asked again, as before
    D3D12_RECT window{};
    uint32_t width = 0, height = 0;
    bool wide = false;
    float scaleX = 1, scaleY = 1, scaleWide = 1;
    float sceneScale = 1;
    uint32_t tallInfo = 0, tallHeight = 0, tallKey = 0, generation = 0, outputWidth = 0, outputHeight = 0;

    // Taken where DrawImpl first checks the window scissor, before point size and DealerCarDraw: nothing
    // between there and the viewport may change g_sceneScale, the tall pass or the MSAA layouts.
    static PassGeometry Measure()
    {
        PassGeometry p;
        p.window = WindowScissor(); // first: it may mark a tall pass, which the sizes read
        p.width = PassWidth();
        p.height = PassHeight();
        p.wide = WidePass();
        p.scaleY = ScaleY();
        p.scaleWide = ScaleWide();
        p.scaleX = p.wide ? p.scaleWide : p.scaleY; // ScaleX()
        p.sceneScale = g_sceneScale;
        p.tallInfo = g_tallInfo;
        p.tallHeight = g_tallHeight;
        p.tallKey = g_tallKey;
        p.generation = g_nativeMsaaGeneration.load(std::memory_order_relaxed);
        p.outputWidth = g_outputWidth.load(std::memory_order_relaxed);
        p.outputHeight = g_outputHeight.load(std::memory_order_relaxed);
        return p;
    }
    static PassGeometry Each()
    {
        PassGeometry p;
        p.each = true;
        (void)WindowScissor();
        return p;
    }
    bool Current() const
    {
        return sceneScale == g_sceneScale && tallInfo == g_tallInfo && tallHeight == g_tallHeight && tallKey == g_tallKey &&
            generation == g_nativeMsaaGeneration.load(std::memory_order_relaxed) && outputWidth == g_outputWidth.load(std::memory_order_relaxed) &&
            outputHeight == g_outputHeight.load(std::memory_order_relaxed);
    }
    // The window scissor again, for the viewport.
    D3D12_RECT Window()
    {
        if (each)
            return WindowScissor();
        if (!Current())
        {
            // Not expected: something in the draw moved the pass state after it was measured.
            static std::atomic<int> logged{ 0 };
            if (logged.fetch_add(1, std::memory_order_relaxed) < 5)
                Log("pass geometry: re-measured before the viewport");
            *this = Measure();
        }
        return window;
    }
    uint32_t Width() const { return each ? PassWidth() : width; }
    uint32_t Height() const { return each ? PassHeight() : height; }
    bool IsWide() const { return each ? WidePass() : wide; }
    float XScale() const { return each ? ScaleX() : scaleX; }
    float YScale() const { return each ? ScaleY() : scaleY; }
    float WideScale() const { return each ? ScaleWide() : scaleWide; }
    // A scale of exactly 1 (the game's own resolution) leaves a coordinate as it is: lround(v * 1.0) is v.
    LONG ScaledX(LONG v) const { return scaleX == 1.0f ? v : LONG(std::lround(double(v) * scaleX)); }
    LONG ScaledY(LONG v) const { return scaleY == 1.0f ? v : LONG(std::lround(double(v) * scaleY)); }
    D3D12_RECT Host(const D3D12_RECT& r) const
    {
        if (each)
            return ToHost(r);
        return { ScaledX(r.left), ScaledY(r.top), ScaledX(r.right), ScaledY(r.bottom) };
    }
};

void TransitionColor(D3D12_RESOURCE_STATES to)
{
    if (C().colorState == to)
        return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = C().color.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = C().colorState;
    b.Transition.StateAfter = to;
    C().list->ResourceBarrier(1, &b);
    C().colorState = to;
}

// Draws the resolve rectangle of the colour (or depth) buffer into the
// destination's host texture at the same pixels, converting the format and
// scaling colour by the resolve's exponent bias.
// Makes `dest` the variant of that size and format (an earlier one from its spares, or new).
void EnsureResolved(ResolvedTexture& dest, uint32_t width, uint32_t height, uint32_t hostWidth, uint32_t hostHeight, DXGI_FORMAT format)
{
    auto swapVariant = [](ResolvedTexture& a, ResolvedTexture& b) {
        std::swap(a.resource, b.resource);
        std::swap(a.bytes, b.bytes);
        std::swap(a.width, b.width);
        std::swap(a.height, b.height);
        std::swap(a.hostWidth, b.hostWidth);
        std::swap(a.hostHeight, b.hostHeight);
        std::swap(a.frame, b.frame);
        std::swap(a.serial, b.serial);
        std::swap(a.format, b.format);
        std::swap(a.swapped, b.swapped);
    };
    if (!dest.resource || dest.width != width || dest.height != height || dest.hostWidth != hostWidth || dest.hostHeight != hostHeight ||
        dest.format != format)
    {
        bool found = false;
        for (ResolvedTexture& spare : dest.spares)
            if (spare.resource && spare.width == width && spare.height == height && spare.hostWidth == hostWidth &&
                spare.hostHeight == hostHeight && spare.format == format)
            {
                swapVariant(dest, spare);
                found = true;
                break;
            }
        if (!found)
        {
            if (dest.resource)
            {
                // The displaced variant stays available; bound the pool.
                if (dest.spares.size() >= 6)
                {
                    Frame().garbage.push_back(std::move(dest.spares.front().resource));
                    dest.spares.erase(dest.spares.begin());
                }
                dest.spares.emplace_back();
                swapVariant(dest, dest.spares.back());
            }
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = hostWidth;
            td.Height = hostHeight;
            td.DepthOrArraySize = 1;
            td.MipLevels = 1;
            td.SampleDesc.Count = 1;
            td.Format = format;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            // Colour images can also be an upscaler's output (written by compute).
            if (format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R10G10B10A2_UNORM)
                td.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                      IID_PPV_ARGS(&dest.resource)),
                "CreateCommittedResource(resolve)");
            CountCreate("resolve");
            dest.width = width;
            dest.height = height;
            dest.hostWidth = hostWidth;
            dest.hostHeight = hostHeight;
            dest.format = format;
            dest.swapped = false;
        }
    }
}

// destRange: the destination's fixed-point range after the scale (the 16-bit integer range for the
// 16-bit fixed formats); null none.
uint32_t g_censusDestFormat = 0; // measurement: the guest destination format of the resolve being blitted
void BlitResolve(bool depth, uint32_t base, uint32_t width, uint32_t height, DXGI_FORMAT format, const D3D12_RECT& rect, float scale, bool swapRB = false,
    const float* destRange = nullptr)
{
    ResolvedTexture& dest = g_r.resolved[base];
    // Rounded down, not to nearest: only the rows (and columns) whose pixel centres the draws covered hold
    // the image. At a scale that leaves a fraction (1080p is 1.5x 720p) a 32x1 image became a 2-row texture
    // whose second row was never drawn, and sampling it blended in garbage (PGR4's exposure chain).
    // FM2_ROUND_RESOLVE_SIZE=1: to nearest, as before (A/B).
    static LiveSwitch roundSize("FM2_ROUND_RESOLVE_SIZE");
    const uint32_t hostWidth = roundSize ? uint32_t(HostX(LONG(width))) : std::max(1u, uint32_t(double(width) * ScaleX() + 1e-3));
    const uint32_t hostHeight = roundSize ? uint32_t(HostY(LONG(height))) : std::max(1u, uint32_t(double(height) * ScaleY() + 1e-3));
    EnsureResolved(dest, width, height, hostWidth, hostHeight, format);
    // What memory holds under the image, for the stale check (ResolveCurrent): once per frame, as tiles
    // land in the same image. An image resolved every frame (shadow maps, bloom) only needs it every
    // 8th: the check waits until a resolve has not been repeated for 8 frames, so its baseline is
    // never older than that. Hashing each of PGR4's 31 resolves a frame took 0.9 ms on an FX-8350.
    // (Write-backs record our own writes as they happen.) FM2_RESOLVE_BASELINE_EVERY_FRAME=1: every frame.
    static LiveSwitch baselineEveryFrame("FM2_RESOLVE_BASELINE_EVERY_FRAME");
    // (Resolved within the last 4 frames counts: images refreshed every second or third frame, like
    // reflection faces, were hashed on every resolve.)
    const bool continuing = dest.frame != ~0ull && dest.frame + 4 >= g_r.frame && g_r.frame - dest.memChecked < 8 && !dest.stale;
    if (dest.frame != g_r.frame && (baselineEveryFrame || !continuing))
        NoteResolvedMemory(base, dest);
    dest.frame = g_r.frame;
    dest.serial = ++g_resolveSerial;
    const D3D12_RECT sr{ rect.left, rect.top, std::min<LONG>(rect.right, width), std::min<LONG>(rect.bottom, height) };
    // Measurement (FM2_PERF): resolves per frame by size, format and depth, every 600 frames.
    if (static LiveSwitch perfLog("FM2_PERF"); perfLog)
    {
        static std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, bool>, uint32_t> census;
        static uint64_t censusStart = g_r.frame;
        census[{ width, height, uint32_t(rect.right - rect.left) * uint32_t(rect.bottom - rect.top), uint32_t(format) * 100 + g_censusDestFormat, depth }]++;
        if (g_r.frame - censusStart >= 600)
        {
            const double frames = double(g_r.frame - censusStart);
            for (const auto& [k, n] : census)
                Log("perf: resolve census %ux%u rect %u px format %u%s: %.2f per frame", std::get<0>(k), std::get<1>(k), std::get<2>(k),
                    std::get<3>(k), std::get<4>(k) ? " depth" : "", n / frames);
            census.clear();
            censusStart = g_r.frame;
        }
    }
    FrameResources& f = Frame();
    if (sr.right <= sr.left || sr.bottom <= sr.top || f.descriptorsUsed >= kDescriptorsPerFrame)
        return;

    const UINT slot = f.descriptorBase + f.descriptorsUsed++;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : kColorFormat;
    srv.ViewDimension = g_msaa > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(depth ? C().depth.Get() : C().color.Get(), &srv, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    const auto rtv = g_r.blitRtvHeap->GetCPUDescriptorHandleForHeapStart();
    C().list->CreateRenderTargetView(g_r.device, dest.resource.Get(), rtv); // in order with the recorded commands

    D3D12_RESOURCE_BARRIER b[2]{};
    UINT barriers = 1;
    b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = dest.resource.Get();
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (depth)
    {
        b[1].Transition.pResource = C().depth.Get();
        b[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barriers = 2;
    }
    else
        TransitionColor(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    C().list->ResourceBarrier(barriers, b);
    PassMark("rsv blit%.0u%.0u", 0, 0); // FM2_GPU_PASSES: the resolve's barriers end here, its blit starts

    const bool ms = g_msaa > 1;
    ID3D12PipelineState* pso = depth ? (ms ? g_r.depthBlitMs[g_msaa].Get() : g_r.depthBlit.Get())
        : format == DXGI_FORMAT_R8G8B8A8_UNORM ? (ms ? g_r.colorBlitMs8[g_msaa].Get() : g_r.colorBlit8.Get())
        : format == DXGI_FORMAT_R10G10B10A2_UNORM && !ms ? g_r.colorBlit1010.Get()
        : (ms ? g_r.colorBlitMs16[g_msaa].Get() : g_r.colorBlit16.Get());
    C().list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    C().list->SetGraphicsRootSignature(g_r.blitRootSignature.Get());
    C().list->SetPipelineState(pso);
    C().list->SetGraphicsRootDescriptorTable(0, Gpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    const uint32_t blitConstants[5] = { std::bit_cast<uint32_t>(scale), uint32_t(swapRB), uint32_t(destRange != nullptr),
        std::bit_cast<uint32_t>(destRange ? destRange[0] : 0.0f), std::bit_cast<uint32_t>(destRange ? destRange[1] : 0.0f) };
    C().list->SetGraphicsRoot32BitConstants(1, 5, blitConstants, 0);
    // Width and height stay in game pixels (the size the title knows); the texture and the
    // rectangle are scaled.
    const D3D12_VIEWPORT vp{ 0, 0, float(hostWidth), float(hostHeight), 0, 1 };
    const D3D12_RECT hostRect = ToHost(sr);
    C().list->RSSetViewports(1, &vp);
    C().list->RSSetScissorRects(1, &hostRect);
    // Measurement (ceiling, breaks the picture): REGPU_MEASURE_SKIP_RESOLVE=<min width> leaves out the copy of resolves
    // at least that wide (game pixels).
    static const uint32_t skipResolveWidth = getenv("REGPU_MEASURE_SKIP_RESOLVE") ? uint32_t(atoi(getenv("REGPU_MEASURE_SKIP_RESOLVE"))) : 0;
    if (!skipResolveWidth || width < skipResolveWidth)
        C().list->DrawInstanced(3, 1, 0, 0);
    PassMark("rsv after%.0u%.0u", 0, 0); // FM2_GPU_PASSES: the blit is done; what follows is the resolve's tail

    // Depth: also the D24S8 words as 8888 (ResolvedTexture::bytes), while the depth buffer is readable.
    ID3D12PipelineState* bytesPso = ms ? g_r.depthBytesBlitMs[g_msaa].Get() : g_r.depthBytesBlit.Get();
    if (depth && bytesPso && f.descriptorsUsed + 2 <= kDescriptorsPerFrame)
    {
        if (!dest.bytes)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = dest.hostWidth;
            td.Height = dest.hostHeight;
            td.DepthOrArraySize = 1;
            td.MipLevels = 1;
            td.SampleDesc.Count = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                      IID_PPV_ARGS(&dest.bytes)),
                "CreateCommittedResource(resolve bytes)");
            CountCreate("resolve");
        }
        const UINT pair = f.descriptorBase + f.descriptorsUsed;
        f.descriptorsUsed += 2;
        g_r.device->CreateShaderResourceView(C().depth.Get(), &srv, Cpu(g_r.srvHeap.Get(), pair, g_r.srvStride));
        D3D12_SHADER_RESOURCE_VIEW_DESC stencil = srv;
        stencil.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        if (!ms)
            stencil.Texture2D.PlaneSlice = 1;
        g_r.device->CreateShaderResourceView(C().depth.Get(), &stencil, Cpu(g_r.srvHeap.Get(), pair + 1, g_r.srvStride));
        C().list->CreateRenderTargetView(g_r.device, dest.bytes.Get(), rtv);
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = dest.bytes.Get();
        t.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        t.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        C().list->ResourceBarrier(1, &t);
        C().list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        C().list->SetGraphicsRootSignature(g_r.bytesRootSignature.Get());
        C().list->SetPipelineState(bytesPso);
        C().list->SetGraphicsRootDescriptorTable(0, Gpu(g_r.srvHeap.Get(), pair, g_r.srvStride));
        const uint32_t bytesConstants[5] = { 0, (gpureg::Get(RB_DEPTH_INFO) >> 16) & 1, 0, 0, 0 };
        C().list->SetGraphicsRoot32BitConstants(1, 5, bytesConstants, 0);
        C().list->DrawInstanced(3, 1, 0, 0);
        std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
        C().list->ResourceBarrier(1, &t);
    }

    std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
    std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
    C().list->ResourceBarrier(barriers, b);
    TransitionColor(D3D12_RESOURCE_STATE_RENDER_TARGET);
    // Back to the main targets and root signature.
    C().list->OMSetRenderTargets(1, &C().rtv, FALSE, &C().dsv);
    C().list->SetGraphicsRootSignature(g_r.rootSignature.Get());
    g_drawState.Invalidate();
}

// EDRAM resolve: copy a rectangle of the render target to the destination
// (as a host texture), then optionally clear colour and depth.
// ---- Upscaling ---------------------------------------------------------------------------
// Temporal upscalers (DLSS, FSR 3): the motion target, jitter, and the evaluation.
bool InitUpscale();
bool TemporalInit()
{
    if (!InitUpscale())
        return false;
    if (!g_upscale.motion)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = OutputWidth();
        td.Height = OutputHeight();
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R16G16_FLOAT;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = td.Format;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                IID_PPV_ARGS(&g_upscale.motion))))
            return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 2;
        if (FAILED(g_r.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_upscale.motionRtvHeap))))
            return false;
        g_upscale.motionRtv = g_upscale.motionRtvHeap->GetCPUDescriptorHandleForHeapStart();
        g_r.device->CreateRenderTargetView(g_upscale.motion.Get(), nullptr, g_upscale.motionRtv);
        td.Format = cv.Format = DXGI_FORMAT_R8_UNORM;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                IID_PPV_ARGS(&g_upscale.reactive))))
            return false;
        g_upscale.reactiveRtv = g_upscale.motionRtv;
        g_upscale.reactiveRtv.ptr += g_r.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        g_r.device->CreateRenderTargetView(g_upscale.reactive.Get(), nullptr, g_upscale.reactiveRtv);
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                IID_PPV_ARGS(&g_upscale.depth))))
            return false;
    }
    return true;
}

// A tile of the scene was resolved (its depth may be cleared next): keep its depth.
void CopySceneDepth(const D3D12_RECT& gameRect)
{
    const D3D12_RECT r = ToHost(gameRect);
    FrameResources& f = Frame();
    if (!g_upscale.depth || !C().depth)
    {
        g_tstat.depthNoTarget++;
        return;
    }
    if (r.right <= r.left || r.bottom <= r.top || f.descriptorsUsed + 2 > kDescriptorsPerFrame)
    {
        g_tstat.depthEmpty++;
        return;
    }
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(C().depth.Get(), &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_r.device->CreateUnorderedAccessView(g_upscale.depth.Get(), nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = C().depth.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    C().list->ResourceBarrier(1, &b);
    uint32_t c[24] = {};
    c[0] = uint32_t(r.left);
    c[1] = uint32_t(r.top);
    c[20] = uint32_t(r.right - r.left);
    c[21] = uint32_t(r.bottom - r.top);
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.depthCopy.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch((c[20] + 7) / 8, (c[21] + 7) / 8, 1);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
    g_tstat.depthCopies++;
}

float Halton(uint32_t index, uint32_t base)
{
    float f = 1.0f, r = 0.0f;
    for (; index; index /= base)
    {
        f /= float(base);
        r += f * float(index % base);
    }
    return r;
}

// Start of a temporal frame: jitter, a cleared motion target, the next constants map.
void BeginTemporalFrame()
{
    g_tstat.frames++;
    g_upscale.cutSamples = g_upscale.cutHits = 0;
    if (static LiveSwitch motionStats("FM2_MOTION_STATS"); motionStats)
    {
        g_motionUnknownFrames++;
        static auto last = std::chrono::steady_clock::now();
        if (const auto now = std::chrono::steady_clock::now(); now - last >= std::chrono::seconds(5))
        {
            last = now;
            std::vector<std::pair<uint64_t, MotionUnknownStat>> v;
            for (const auto& e : g_motionUnknown)
                if (e.second.unknown)
                    v.push_back(e);
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.unknown > b.second.unknown; });
            const double frames = std::max(1u, g_motionUnknownFrames);
            Log("motion: %.0f frames, %zu of %zu vertex shaders had draws not found in last frame", frames, v.size(), g_motionUnknown.size());
            for (size_t i = 0; i < v.size() && i < 10; i++)
                Log("motion:   vs %016llx ps %016llx: %.2f of %.2f draws a frame not found; %u vertex fetches, %s", (unsigned long long)v[i].first,
                    (unsigned long long)v[i].second.psHash, v[i].second.unknown / frames, v[i].second.draws / frames, v[i].second.vfetch,
                    v[i].second.dma ? "indexed" : "not indexed");
            g_motionUnknown.clear();
            g_motionUnknownFrames = 0;
        }
    }
    else if (!g_motionUnknown.empty())
        g_motionUnknown.clear();
    static auto statsLogged = std::chrono::steady_clock::now();
    if (const auto now = std::chrono::steady_clock::now(); now - statsLogged >= std::chrono::seconds(1))
    {
        statsLogged = now;
        auto take = [](std::atomic<uint32_t>& v) { return v.exchange(0); };
        const uint32_t frames = take(g_tstat.frames), draws = take(g_tstat.draws), edram4 = take(g_tstat.edram4), wide = take(g_tstat.widePass),
            want = take(g_tstat.wantMotion), missing = take(g_tstat.shaderMissing), notReady = take(g_tstat.shaderNotReady), noPso = take(g_tstat.noPipeline),
            motion = take(g_tstat.motion), known = take(g_tstat.known), resolves = take(g_tstat.resolves), fullWidth = take(g_tstat.resolveFullWidth),
            done = take(g_tstat.sceneDone), evaluated = take(g_tstat.evaluated), copies = take(g_tstat.depthCopies), noTarget = take(g_tstat.depthNoTarget),
            empty = take(g_tstat.depthEmpty), cuts = take(g_tstat.cuts), cutSamples = take(g_tstat.cutSamples), cutHits = take(g_tstat.cutHits),
            generated = take(g_tstat.generated), hudSnaps = take(g_tstat.hudSnaps), hudless = take(g_tstat.hudless);
        static LiveSwitch quiet("FM2_NO_TEMPORAL_STATS");
        if (!quiet)
            Log("temporal: %u frames: scene draws %u (edram mode 4: %u, wide pass: %u, want motion: %u; motion shader missing %u, not ready %u, no pipeline %u; "
                "writing motion %u, known from last frame %u); colour resolves %u (full width %u), scenes done %u (upscaler ran %u), depth copies %u (skipped: no target %u, empty %u); "
                "camera cuts %u (%u of %u sampled transforms turned); frames generated %u (%u with the HUD-less picture, %u copies of it)",
                frames, draws, edram4, wide, want, missing, notReady, noPso, motion, known, resolves, fullWidth, done, evaluated, copies, noTarget, empty,
                cuts, cutHits, cutSamples, generated, hudless, hudSnaps);
    }
    g_upscale.renderWidth = uint32_t(std::lround(OutputWidth() * double(g_sceneScale)));
    g_upscale.renderHeight = uint32_t(std::lround(OutputHeight() * double(g_sceneScale)));
    // Phases: 8 per pixel of upscale area (DLSS guidance), at most 64.
    const double ratio = double(OutputWidth()) / std::max(1u, g_upscale.renderWidth);
    const uint32_t phases = std::clamp(uint32_t(std::ceil(8.0 * ratio * ratio)), 8u, 64u);
    const uint32_t index = uint32_t(g_r.frame % phases) + 1;
    static LiveSwitch noJitter("FM2_NO_JITTER");
    g_upscale.jitterPx[0] = noJitter ? 0.0f : Halton(index, 2) - 0.5f;
    g_upscale.jitterPx[1] = noJitter ? 0.0f : Halton(index, 3) - 0.5f;
    g_upscale.jitterNdc[0] = 2.0f * g_upscale.jitterPx[0] / float(std::max(1u, g_upscale.renderWidth));
    g_upscale.jitterNdc[1] = -2.0f * g_upscale.jitterPx[1] / float(std::max(1u, g_upscale.renderHeight));
    g_upscale.constantsFrame++;
    g_upscale.occurrences.clear();
    if (g_upscale.constantsFrame % 600 == 0) // draws not seen for a while
        std::erase_if(g_upscale.constants, [](const auto& e) { return e.second.frame + 2 < g_upscale.constantsFrame; });
    const float zero[4] = {};
    C().list->ClearRenderTargetView(g_upscale.motionRtv, zero, 0, nullptr);
    C().list->ClearRenderTargetView(g_upscale.reactiveRtv, zero, 0, nullptr);
}

void UpscaleResolved(uint32_t base);

// DLSS or FSR 3 on the scene image at `base`: colour (render size), depth and motion (top left of
// output-sized textures); the upscaled image replaces it like UpscaleResolved.
// Frame generation (gpu/fsrfg.h): this frame's depth and motion, as the upscaler just had them (both in
// NON_PIXEL_SHADER_RESOURCE, `width` x `height` in their top left), go to AMD's frame generation, which works
// on the picture as presented. FM2 draws its scene turned by half a turn and turns it back in post-processing,
// so both are turned first (TurnMain), and the jitter with them.
bool InitUpscale();
FsrFgFrame g_fgPending{};
bool g_fgPendingValid = false;
void PrepareFrameGen(uint32_t width, uint32_t height, uint32_t outWidth, uint32_t outHeight, const DlssFrame& in, bool depthInverted)
{
    if (!InitUpscale() || !g_upscale.turn)
        return;
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 4 > kDescriptorsPerFrame)
        return;
    auto ensure = [&](ComPtr<ID3D12Resource>& t, DXGI_FORMAT format, const char* kind) {
        if (t && t->GetDesc().Width == width && t->GetDesc().Height == height)
            return true;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = width;
        td.Height = height;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        RetireTexture(std::move(t));
        t = CreateTexture(td, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kind);
        return t != nullptr;
    };
    if (!ensure(g_upscale.turnedDepth, DXGI_FORMAT_R32_FLOAT, "turned depth") || !ensure(g_upscale.turnedMotion, DXGI_FORMAT_R16G16_FLOAT, "turned motion"))
        return;
    auto barrier = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        C().list->ResourceBarrier(1, &b);
    };
    // (The upscaler may have left its own heaps on the list.)
    ID3D12DescriptorHeap* heaps[] = { g_r.srvHeap.Get(), g_r.samplerHeap.Get() };
    C().list->SetDescriptorHeaps(2, heaps);
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetPipelineState(g_upscale.turn.Get());
    for (int pass = 0; pass < 2; pass++)
    {
        const bool motion = pass == 1;
        ID3D12Resource* source = motion ? in.motion : in.depth;
        ID3D12Resource* turned = motion ? g_upscale.turnedMotion.Get() : g_upscale.turnedDepth.Get();
        const DXGI_FORMAT format = motion ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R32_FLOAT;
        const UINT slots = f.descriptorBase + f.descriptorsUsed;
        f.descriptorsUsed += 2;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        g_r.device->CreateShaderResourceView(source, &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = format;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_r.device->CreateUnorderedAccessView(turned, nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
        uint32_t c[24] = {};
        c[16] = motion ? 0u : 1u; // rcasCon.x: motion's directions turn too
        c[20] = width;            // outSize.xy
        c[21] = height;
        barrier(turned, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
        C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
        C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
        C().list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        barrier(turned, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    FsrFgFrame fg{};
    fg.depth = g_upscale.turnedDepth.Get();
    fg.motion = g_upscale.turnedMotion.Get();
    fg.renderWidth = width;
    fg.renderHeight = height;
    fg.displayWidth = outWidth;
    fg.displayHeight = outHeight;
    fg.jitterX = -in.jitterX;
    fg.jitterY = -in.jitterY;
    fg.motionScaleX = in.motionScaleX;
    fg.motionScaleY = in.motionScaleY;
    fg.frameTimeMs = in.frameTimeMs;
    fg.reset = in.reset;
    fg.depthInverted = depthInverted;
    // Handed over at the swap (FinishFrameGen): the picture without the HUD is only known then.
    g_fgPending = fg;
    g_fgPendingValid = true;
}

bool EvaluateTemporal(uint32_t base, bool dlss)
{
    if (dlss && !DlssInit(g_r.device))
        return false;
    auto it = g_r.resolved.find(base);
    if (it == g_r.resolved.end() || !it->second.resource)
        return false;
    ResolvedTexture& dest = it->second;
    if (dest.format != DXGI_FORMAT_R8G8B8A8_UNORM && dest.format != DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        LOG_ONCE("upscale: the scene image's format %d is not one the temporal upscalers take (FSR 1 instead)", int(dest.format));
        return false;
    }
    const ComPtr<ID3D12Resource> color = dest.resource;
    const uint32_t inWidth = dest.hostWidth, inHeight = dest.hostHeight;
    const float savedScale = g_sceneScale;
    g_sceneScale = 1.0f;
    const uint32_t outWidth = uint32_t(HostX(LONG(dest.width))), outHeight = uint32_t(HostY(LONG(dest.height)));
    g_sceneScale = savedScale;
    if (outWidth < inWidth || outHeight < inHeight)
        return false;
    const uint64_t frame = dest.frame;
    const DXGI_FORMAT format = dest.format;
    const bool swapped = dest.swapped;
    // DLAA (native scale): the output must be another texture; the pool keys variants on
    // size, so a same-size output gets its own texture, copied back after.
    const bool dlaa = outWidth == inWidth && outHeight == inHeight;
    if (dlaa)
    {
        if (!g_upscale.dlaaOut || g_upscale.dlaaOut->GetDesc().Width != outWidth || g_upscale.dlaaOut->GetDesc().Height != outHeight ||
            g_upscale.dlaaOut->GetDesc().Format != format)
        {
            if (g_upscale.dlaaOut)
                Frame().garbage.push_back(std::move(g_upscale.dlaaOut));
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = color->GetDesc();
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&g_upscale.dlaaOut))))
                return false;
        }
    }
    else
        EnsureResolved(dest, dest.width, dest.height, outWidth, outHeight, format);
    dest.frame = frame;
    dest.swapped = swapped;

    DlssSetup setup;
    setup.renderWidth = inWidth;
    setup.renderHeight = inHeight;
    setup.outputWidth = outWidth;
    setup.outputHeight = outHeight;
    setup.quality = GetSettings().quality;
    setup.hdr = format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    DlssFrame in{};
    in.color = color.Get();
    in.depth = g_upscale.depth.Get();
    in.motion = g_upscale.motion.Get();
    static LiveSwitch noReactiveInput("FM2_NO_REACTIVE_INPUT"); // A/B: the mask is drawn but not given to the upscaler
    in.reactive = noReactiveInput ? nullptr : g_upscale.reactive.Get();
    in.output = dlaa ? g_upscale.dlaaOut.Get() : dest.resource.Get();
    static const float jitterSign = getenv("FM2_DLSS_JITTER_FLIP") ? -1.0f : 1.0f;
    in.jitterX = g_upscale.jitterPx[0] * jitterSign;
    in.jitterY = g_upscale.jitterPx[1] * jitterSign;
    in.motionScaleX = float(inWidth);
    in.motionScaleY = float(inHeight);
    in.frameTimeMs = float(std::chrono::duration<double, std::milli>(now - last).count());
    static LiveSwitch fixedDt("FM2_FSR_FIXED_DT"); // A/B: the upscaler is told every frame took 1/60 s
    if (fixedDt)
        in.frameTimeMs = 16.6f;
    // A camera cut (see Upscale::cut): most of the sampled draws' transforms turned a long way since last frame.
    static LiveSwitch noCutReset("FM2_NO_CUT_RESET");
    g_upscale.cut = g_upscale.cutSamples >= 8 && g_upscale.cutHits * 2 > g_upscale.cutSamples;
    g_tstat.cutSamples += g_upscale.cutSamples;
    g_tstat.cutHits += g_upscale.cutHits;
    if (g_upscale.cut)
    {
        g_tstat.cuts++;
        static uint32_t logged = 0;
        if (logged++ < 20)
            Log("temporal: camera cut at frame %llu (%u of %u sampled draws)%s", (unsigned long long)g_r.frame, g_upscale.cutHits, g_upscale.cutSamples,
                noCutReset ? ", history kept (FM2_NO_CUT_RESET)" : ": upscaler history dropped");
    }
    in.reset = g_upscale.reset || (g_upscale.cut && !noCutReset);
    last = now;

    auto barrier = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        C().list->ResourceBarrier(1, &b);
    };
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barrier(g_upscale.depth.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(g_upscale.motion.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(g_upscale.reactive.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(in.output, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    PassMark("temporal upscaler%.0u%.0u", 0, 0); // FM2_GPU_PASSES: FSR 2/3 or DLSS dispatch starts here
    // NGX records into the real command list (after everything recorded so far).
    const bool ok = dlss ? DlssEvaluate(C().list->Real(), setup, in)
                         : GetSettings().upscaler == Settings::Upscaler::Fsr4 ? Fsr4Evaluate(g_r.device, C().list->Real(), setup, in, GetSettings().sharpness)
                                                                             : Fsr3Evaluate(g_r.device, C().list->Real(), setup, in, GetSettings().sharpness);
    if (ok)
    {
        g_tstat.evaluated++;
        g_upscale.temporalRan = true;
    }
    // Frame generation: needs the swap chain made for it at the start (frame_generation=1). FM2_NO_FRAMEGEN=1
    // (live): no made frames (the swap chain stays).
    static LiveSwitch noFrameGen("FM2_NO_FRAMEGEN");
    if (ok && !dlss && FsrFgHasSwapChain() && !noFrameGen)
        PrepareFrameGen(inWidth, inHeight, outWidth, outHeight, in, setup.depthInverted);
    g_upscale.viewValid = ok; // (FM2_VIEW_MOTION / FM2_VIEW_DEPTH show them at the end of the frame)
    g_upscale.viewWidth = inWidth;
    g_upscale.viewHeight = inHeight;
    barrier(in.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    static LiveSwitch hdrProbe("FM2_HDR_PROBE");
    if (hdrProbe && ok && setup.hdr)
    {
        FrameResources& pf = Frame();
        ID3D12Resource* images[2] = { in.color, in.output };
        for (int i = 0; i < 2; i++)
        {
            const D3D12_RESOURCE_DESC d = images[i]->GetDesc();
            if (d.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
                continue;
            const UINT w = UINT(d.Width), h = d.Height, pitch = (w * 8 + 255) & ~255u;
            if (!pf.probe[i] || pf.probeW[i] != w || pf.probeH[i] != h)
            {
                pf.probe[i] = CreateBuffer(UINT64(pitch) * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
                pf.probeW[i] = w;
                pf.probeH[i] = h;
            }
            barrier(images[i], read, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = pf.probe[i].Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R16G16B16A16_FLOAT, w, h, 1, pitch };
            src.pResource = images[i];
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            C().list->Real()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            barrier(images[i], D3D12_RESOURCE_STATE_COPY_SOURCE, read);
        }
        pf.probeFrame = g_r.frame;
        pf.probePending = true;
    }
    PassMark("after temporal upscaler%.0u%.0u", 0, 0);
    if (dlaa && ok)
    {
        barrier(in.output, read, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(color.Get(), read, D3D12_RESOURCE_STATE_COPY_DEST);
        C().list->Real()->CopyResource(color.Get(), in.output);
        barrier(color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, read);
        barrier(in.output, D3D12_RESOURCE_STATE_COPY_SOURCE, read);
    }
    barrier(g_upscale.motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    barrier(g_upscale.reactive.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    barrier(g_upscale.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // NGX may have changed the list's heaps, root signatures and pipeline: set ours again.
    ID3D12DescriptorHeap* heaps[] = { g_r.srvHeap.Get(), g_r.samplerHeap.Get() };
    C().list->SetDescriptorHeaps(2, heaps);
    C().list->SetGraphicsRootSignature(g_r.rootSignature.Get());
    C().list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_drawState.Invalidate();
    SelectSurfaces(true);
    if (!ok && !dlaa) // keep the image: show the small one upscaled by FSR 1 instead
    {
        dest.resource = color;
        dest.hostWidth = inWidth;
        dest.hostHeight = inHeight;
        return false;
    }
    return true;
}

// The temporal upscale of the scene image at `base` (colour, depth, motion, jitter); FSR 1
// where the chosen upscaler is not available.
void TemporalEvaluate(uint32_t base)
{
    const bool done = EvaluateTemporal(base, GetSettings().upscaler == Settings::Upscaler::Dlss);
    if (!done)
        UpscaleResolved(base);
    g_upscale.reset = false;
}

// The scene (everything up to the full-screen resolve of the main view) renders at
// g_sceneScale; that resolved image is upscaled to the output size (FSR 1: EASU, then RCAS
// sharpening) and post-processing and the HUD render at full size from it.

bool InitUpscale()
{
    if (g_upscale.tried)
        return g_upscale.ready;
    g_upscale.tried = true;
    D3D12_DESCRIPTOR_RANGE srv{}, uav{};
    srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.NumDescriptors = 1;
    uav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 24;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uav;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 3;
    rs.pParameters = params;
    rs.NumStaticSamplers = 1;
    rs.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(g_r.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_upscale.root))))
    {
        Log("upscale: root signature failed: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_upscale.root.Get();
    pd.CS = { kEasuMain, sizeof(kEasuMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.easu))))
        return false;
    pd.CS = { kRcasMain, sizeof(kRcasMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.rcas))))
        return false;
    pd.CS = { kDepthCopyMain, sizeof(kDepthCopyMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.depthCopy))))
        return false;
    pd.CS = { kGammaMain, sizeof(kGammaMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.gamma))))
        return false;
    pd.CS = { kHyperUpscaleMain, sizeof(kHyperUpscaleMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.hyperUpscale))))
        return false;
    pd.CS = { kEnhanceMain, sizeof(kEnhanceMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.enhance))))
        return false;
    pd.CS = { kPillarMain, sizeof(kPillarMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.pillar))))
        return false;
    pd.CS = { kViewMain, sizeof(kViewMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.view))))
        return false;
    pd.CS = { kTurnMain, sizeof(kTurnMain) };
    if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_upscale.turn))))
        return false;
    g_upscale.ready = true;
    Log("upscale: FSR 1 ready (scene at %.0f%% of %ux%u)", GetSettings().SceneScale() * 100.0f, OutputWidth(), OutputHeight());
    return true;
}

// ---- Display gamma ---------------------------------------------------------------------
// The console's display maps the front buffer through a 256-entry table the title uploads
// (DC_LUT_30_COLOR); FM2's darkens slightly (about x^1.15, with a darker toe). Without it the
// picture is ~20% brighter than the console's. FM2_NO_GAMMA=1 shows the front buffer as is.
std::atomic<uint32_t> g_gammaTable[256];
std::atomic<bool> g_gammaSet{ false };
ComPtr<ID3D12Resource> g_gammaOut;
ComPtr<ID3D12Resource> g_enhanceOut; // enhanced lighting output (Settings::enhance)
ComPtr<ID3D12Resource> g_pillarOut;  // ultrawide menus squeezed to 16:9 (PillarFrontBuffer)

// The display's gamma table as the 17 points the gamma pass takes; false when it is off, unset or does nothing.
bool GammaPoints(float points[17])
{
    static LiveSwitch off("FM2_NO_GAMMA");
    if (off || !g_gammaSet.load(std::memory_order_relaxed))
        return false;
    bool identity = true;
    for (uint32_t k = 0; k <= 16; k++)
    {
        const float at = k * 255.0f / 16.0f;
        const uint32_t i = std::min(uint32_t(at), 254u);
        const float t = at - float(i);
        const float a = float((g_gammaTable[i].load(std::memory_order_relaxed) >> 10) & 0x3FF) / 1023.0f;
        const float b = float((g_gammaTable[i + 1].load(std::memory_order_relaxed) >> 10) & 0x3FF) / 1023.0f;
        points[k] = a + (b - a) * t;
        identity &= std::fabs(points[k] - k / 16.0f) < 0.002f;
    }
    return !identity;
}

// Returns the graded copy of `image` (in COPY_SOURCE state), or null to show it as is.
ID3D12Resource* GradeFrontBuffer(ID3D12Resource* image)
{
    // Hyper's cheap upscale applied the curve already (Fsr1Present).
    if (g_upscale.gammaFused && image == g_upscale.presentOut.Get())
        return nullptr;
    float points[17];
    if (!GammaPoints(points) || !InitUpscale())
        return nullptr;
    const D3D12_RESOURCE_DESC desc = image->GetDesc();
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 2 > kDescriptorsPerFrame)
        return nullptr;
    if (!g_gammaOut || g_gammaOut->GetDesc().Width != desc.Width || g_gammaOut->GetDesc().Height != desc.Height)
    {
        D3D12_RESOURCE_DESC td = desc;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        RetireTexture(std::move(g_gammaOut));
        g_gammaOut = CreateTexture(td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, "gamma");
    }
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(image, &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_r.device->CreateUnorderedAccessView(g_gammaOut.Get(), nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    uint32_t c[24] = {};
    memcpy(c, points, sizeof(points));
    c[20] = uint32_t(desc.Width);
    c[21] = desc.Height;
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.gamma.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch(UINT((desc.Width + 7) / 8), (desc.Height + 7) / 8, 1);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_gammaOut.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    C().list->ResourceBarrier(1, &b);
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
    return g_gammaOut.Get();
}

// Enhanced lighting (Settings::enhance): the frame through the local-contrast pass. `image` is
// in COPY_SOURCE and so is the result; returns null when the option is off.
ID3D12Resource* EnhanceFrontBuffer(ID3D12Resource* image)
{
    if (!GetSettings().enhance || !image || !InitUpscale())
        return nullptr;
    const D3D12_RESOURCE_DESC desc = image->GetDesc();
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 2 > kDescriptorsPerFrame)
        return nullptr;
    if (!g_enhanceOut || g_enhanceOut->GetDesc().Width != desc.Width || g_enhanceOut->GetDesc().Height != desc.Height)
    {
        D3D12_RESOURCE_DESC td = desc;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        RetireTexture(std::move(g_enhanceOut));
        g_enhanceOut = CreateTexture(td, D3D12_RESOURCE_STATE_COPY_SOURCE, "enhance");
    }
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(image, &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_r.device->CreateUnorderedAccessView(g_enhanceOut.Get(), nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));

    D3D12_RESOURCE_BARRIER b[2]{};
    for (auto& x : b)
        x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = image;
    b[0].Transition.Subresource = 0;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[1].Transition.pResource = g_enhanceOut.Get();
    b[1].Transition.Subresource = 0;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    C().list->ResourceBarrier(2, b);

    // The strength (0.35) rides in the rcasCon slot of the constants (index 16), as float bits.
    const float strength = 0.35f;
    uint32_t c[24] = {};
    c[16] = std::bit_cast<uint32_t>(strength);
    c[20] = uint32_t(desc.Width);
    c[21] = desc.Height;
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.enhance.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch(UINT((desc.Width + 7) / 8), (desc.Height + 7) / 8, 1);

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    C().list->ResourceBarrier(2, b);
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
    return g_enhanceOut.Get();
}

// FM2_VIEW_MOTION / FM2_VIEW_DEPTH (live, tools/fm2ctl.py): the temporal upscaler's motion or depth input of
// this frame in place of the finished frame (HUD included, hidden), to tune the motion path (from Aiden's FM4
// port). Motion: grey is still, red and green are motion (about +-8 render pixels over the full range); depth:
// the stored value (reversed depth reads white when near). `shown` gives the size; the result is in
// COPY_SOURCE. Null when off, or this frame had no temporal scene.
ComPtr<ID3D12Resource> g_viewOut;
ID3D12Resource* ViewFrontBuffer(ID3D12Resource* shown)
{
    static LiveSwitch viewMotion("FM2_VIEW_MOTION"), viewDepth("FM2_VIEW_DEPTH"), viewReactive("FM2_VIEW_REACTIVE"); // (reactive: white where set)
    if (!shown || !g_upscale.viewValid || !(viewMotion || viewDepth || viewReactive) || !InitUpscale() || !g_upscale.view || !g_upscale.motion || !g_upscale.depth ||
        !g_upscale.reactive)
        return nullptr;
    g_upscale.viewValid = false;
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 2 > kDescriptorsPerFrame)
        return nullptr;
    const D3D12_RESOURCE_DESC desc = shown->GetDesc();
    if (!g_viewOut || g_viewOut->GetDesc().Width != desc.Width || g_viewOut->GetDesc().Height != desc.Height)
    {
        D3D12_RESOURCE_DESC td = desc;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        RetireTexture(std::move(g_viewOut));
        g_viewOut = CreateTexture(td, D3D12_RESOURCE_STATE_COPY_SOURCE, "view");
        if (!g_viewOut)
            return nullptr;
    }
    const bool motion = viewMotion;
    const bool reactive = !motion && viewReactive;
    ID3D12Resource* source = motion ? g_upscale.motion.Get() : reactive ? g_upscale.reactive.Get() : g_upscale.depth.Get();
    // Motion and the reactive mask rest as render targets, depth as UAV.
    const D3D12_RESOURCE_STATES sourceRest = motion || reactive ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto barrier = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        C().list->ResourceBarrier(1, &b);
    };
    barrier(source, sourceRest, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(g_viewOut.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = motion ? DXGI_FORMAT_R16G16_FLOAT : reactive ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(source, &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_r.device->CreateUnorderedAccessView(g_viewOut.Get(), nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    uint32_t c[24] = {};
    c[16] = motion ? 0u : 1u;                              // rcasCon.x
    const float gain = float(g_upscale.viewWidth) / 16.0f; // one render pixel of motion is 1/width: +-8 px fills the range
    memcpy(&c[17], &gain, sizeof(gain));                   // rcasCon.y
    c[18] = g_upscale.viewWidth;                           // rcasCon.zw
    c[19] = g_upscale.viewHeight;
    c[20] = uint32_t(desc.Width);
    c[21] = desc.Height;
    // FM2 draws its scene rotated by half a turn and its post-processing turns it back (see the scene image in
    // out/res): the view is turned too, to match the picture. FM2_VIEW_AS_DRAWN=1 (live): as the upscaler gets it.
    static LiveSwitch asDrawn("FM2_VIEW_AS_DRAWN");
    c[22] = asDrawn ? 0u : 1u; // outSize.z
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.view.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch((c[20] + 7) / 8, (c[21] + 7) / 8, 1);
    barrier(g_viewOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, sourceRest);
    g_drawState.Invalidate();
    return g_viewOut.Get();
}

// Ultrawide menus (no race on screen): the frame, drawn as at 16:9 but stretched across the width, squeezed back
// into the middle 16:9 on black. `image` is in COPY_SOURCE and so is the result; null when not needed.
ID3D12Resource* PillarFrontBuffer(ID3D12Resource* image)
{
    if (!image || OutputWide() <= 1.001f || RaceView() || !InitUpscale())
        return nullptr;
    const D3D12_RESOURCE_DESC desc = image->GetDesc();
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 2 > kDescriptorsPerFrame)
        return nullptr;
    if (!g_pillarOut || g_pillarOut->GetDesc().Width != desc.Width || g_pillarOut->GetDesc().Height != desc.Height)
    {
        D3D12_RESOURCE_DESC td = desc;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        RetireTexture(std::move(g_pillarOut));
        g_pillarOut = CreateTexture(td, D3D12_RESOURCE_STATE_COPY_SOURCE, "pillar");
    }
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(image, &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_r.device->CreateUnorderedAccessView(g_pillarOut.Get(), nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));

    D3D12_RESOURCE_BARRIER b[2]{};
    for (auto& x : b)
        x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource = image;
    b[0].Transition.Subresource = 0;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[1].Transition.pResource = g_pillarOut.Get();
    b[1].Transition.Subresource = 0;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    C().list->ResourceBarrier(2, b);

    // The middle 16:9 of the output: where it starts and how wide it is (outSize.zw).
    const uint32_t keep = std::min(uint32_t(desc.Width), (desc.Height * 16 / 9) & ~1u);
    uint32_t c[24] = {};
    c[20] = uint32_t(desc.Width);
    c[21] = desc.Height;
    c[22] = (uint32_t(desc.Width) - keep) / 2;
    c[23] = keep;
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.pillar.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch(UINT((desc.Width + 7) / 8), (desc.Height + 7) / 8, 1);

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    C().list->ResourceBarrier(2, b);
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
    return g_pillarOut.Get();
}

// Upscales the resolved image at `base` (rendered at the scene scale) to the output size in
// place: the resolve keeps the small image among its spares and shows the upscaled one.
void UpscaleResolved(uint32_t base)
{
    auto it = g_r.resolved.find(base);
    if (it == g_r.resolved.end() || !it->second.resource || !InitUpscale())
        return;
    ResolvedTexture& dest = it->second;
    if (dest.format != DXGI_FORMAT_R8G8B8A8_UNORM && dest.format != DXGI_FORMAT_R16G16B16A16_FLOAT)
        return;
    const ComPtr<ID3D12Resource> source = dest.resource;
    const uint32_t inWidth = dest.hostWidth, inHeight = dest.hostHeight;
    const float savedScale = g_sceneScale;
    g_sceneScale = 1.0f;
    const uint32_t outWidth = uint32_t(HostX(LONG(dest.width))), outHeight = uint32_t(HostY(LONG(dest.height)));
    g_sceneScale = savedScale;
    if (outWidth <= inWidth || outHeight <= inHeight)
        return;
    const uint64_t frame = dest.frame;
    const DXGI_FORMAT format = dest.format;
    const bool swapped = dest.swapped;
    EnsureResolved(dest, dest.width, dest.height, outWidth, outHeight, format);
    dest.frame = frame;
    dest.swapped = swapped;
    if (!g_upscale.temp || g_upscale.tempWidth != outWidth || g_upscale.tempHeight != outHeight)
    {
        if (g_upscale.temp)
            Frame().garbage.push_back(std::move(g_upscale.temp));
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = outWidth;
        td.Height = outHeight;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Check(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                  IID_PPV_ARGS(&g_upscale.temp)),
            "CreateCommittedResource(upscale)");
        g_upscale.tempWidth = outWidth;
        g_upscale.tempHeight = outHeight;
    }
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 4 > kDescriptorsPerFrame)
        return;
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 4;
    auto srvOf = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        g_r.device->CreateShaderResourceView(r, &v, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    };
    auto uavOf = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_r.device->CreateUnorderedAccessView(r, nullptr, &v, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    };
    srvOf(source.Get(), format, slots);
    uavOf(g_upscale.temp.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, slots + 1);
    srvOf(g_upscale.temp.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, slots + 2);
    uavOf(dest.resource.Get(), format, slots + 3);

    // FSR 1 constants (FsrEasuCon / FsrRcasCon): the whole source texture is the input.
    auto bits = [](float v) { return std::bit_cast<uint32_t>(v); };
    uint32_t c[24] = {};
    const float iw = float(inWidth), ih = float(inHeight), ow = float(outWidth), oh = float(outHeight);
    c[0] = bits(iw / ow); c[1] = bits(ih / oh); c[2] = bits(0.5f * iw / ow - 0.5f); c[3] = bits(0.5f * ih / oh - 0.5f);
    c[4] = bits(1.0f / iw); c[5] = bits(1.0f / ih); c[6] = bits(1.0f / iw); c[7] = bits(-1.0f / ih);
    c[8] = bits(-1.0f / iw); c[9] = bits(2.0f / ih); c[10] = bits(1.0f / iw); c[11] = bits(2.0f / ih);
    c[12] = bits(0.0f); c[13] = bits(4.0f / ih);
    // RCAS: sharpness in stops (0 sharpest); the setting's 1 is sharpest.
    const float sharp = std::exp2(-2.0f * (1.0f - GetSettings().sharpness));
    c[16] = bits(sharp);
    const uint16_t h = DirectX::PackedVector::XMConvertFloatToHalf(sharp);
    c[17] = uint32_t(h) | uint32_t(h) << 16;
    c[20] = outWidth;
    c[21] = outHeight;

    auto barrier = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        C().list->ResourceBarrier(1, &b);
    };
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const UINT gx = (outWidth + 15) / 16, gy = (outHeight + 15) / 16;
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.easu.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch(gx, gy, 1);
    barrier(g_upscale.temp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    barrier(dest.resource.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    C().list->SetPipelineState(g_upscale.rcas.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots + 2, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 3, g_r.srvStride));
    C().list->Dispatch(gx, gy, 1);
    barrier(dest.resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    barrier(g_upscale.temp.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
}

// FSR 1 on the whole frame (the launcher's render scale and sharpening): the front buffer's image
// upscaled (EASU, when it was rendered smaller) and sharpened (RCAS) into a texture of its own,
// which is shown instead. The title's image is left as it is: it reads it back in later frames,
// and sharpening it in place sharpened it again every frame (banding, posterised colour).
// Returns null to show the image as it is.
ID3D12Resource* Fsr1Present(const ResolvedTexture& image)
{
    static LiveSwitch noFsr1("FM2_NO_FSR1"); // A/B: the image as rendered (stretched when it is smaller)
    if (noFsr1 || !image.resource || image.format != DXGI_FORMAT_R8G8B8A8_UNORM || !InitUpscale())
        return nullptr;
    const uint32_t inWidth = image.hostWidth, inHeight = image.hostHeight;
    const uint32_t outWidth = OutputWidth(), outHeight = OutputHeight();
    const bool upscale = inWidth < outWidth || inHeight < outHeight;
    if (!upscale && GetSettings().sharpness <= 0.0f)
        return nullptr;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = outWidth;
    td.Height = outHeight;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    if (!g_upscale.presentOut || g_upscale.presentOut->GetDesc().Width != outWidth || g_upscale.presentOut->GetDesc().Height != outHeight)
    {
        if (g_upscale.presentOut)
            Frame().garbage.push_back(std::move(g_upscale.presentOut));
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, read, nullptr, IID_PPV_ARGS(&g_upscale.presentOut))))
            return nullptr;
    }
    if (upscale && (!g_upscale.temp || g_upscale.tempWidth != outWidth || g_upscale.tempHeight != outHeight))
    {
        if (g_upscale.temp)
            Frame().garbage.push_back(std::move(g_upscale.temp));
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                IID_PPV_ARGS(&g_upscale.temp))))
            return nullptr;
        g_upscale.tempWidth = outWidth;
        g_upscale.tempHeight = outHeight;
    }
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 4 > kDescriptorsPerFrame)
        return nullptr;
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 4;
    auto srvOf = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        g_r.device->CreateShaderResourceView(r, &v, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    };
    auto uavOf = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_r.device->CreateUnorderedAccessView(r, nullptr, &v, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    };
    // EASU's input and output, then RCAS's input (EASU's output, or the image itself) and output.
    srvOf(image.resource.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, slots);
    if (upscale)
    {
        uavOf(g_upscale.temp.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, slots + 1);
        srvOf(g_upscale.temp.Get(), DXGI_FORMAT_R16G16B16A16_FLOAT, slots + 2);
    }
    else
        srvOf(image.resource.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, slots + 2);
    uavOf(g_upscale.presentOut.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, slots + 3);

    // FSR 1 constants (FsrEasuCon / FsrRcasCon).
    auto bits = [](float v) { return std::bit_cast<uint32_t>(v); };
    uint32_t c[24] = {};
    const float iw = float(inWidth), ih = float(inHeight), ow = float(outWidth), oh = float(outHeight);
    c[0] = bits(iw / ow); c[1] = bits(ih / oh); c[2] = bits(0.5f * iw / ow - 0.5f); c[3] = bits(0.5f * ih / oh - 0.5f);
    c[4] = bits(1.0f / iw); c[5] = bits(1.0f / ih); c[6] = bits(1.0f / iw); c[7] = bits(-1.0f / ih);
    c[8] = bits(-1.0f / iw); c[9] = bits(2.0f / ih); c[10] = bits(1.0f / iw); c[11] = bits(2.0f / ih);
    c[12] = bits(0.0f); c[13] = bits(4.0f / ih);
    // RCAS: sharpness in stops (0 sharpest); the setting's 1 is sharpest, 0 the softest RCAS.
    const float sharp = std::exp2(-2.0f * (1.0f - GetSettings().sharpness));
    c[16] = bits(sharp);
    const uint16_t h = DirectX::PackedVector::XMConvertFloatToHalf(sharp);
    c[17] = uint32_t(h) | uint32_t(h) << 16;
    c[20] = outWidth;
    c[21] = outHeight;

    auto barrier = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        C().list->ResourceBarrier(1, &b);
    };
    // Hyper (gpu/hyper.h): one bilinear upscale with the display gamma, in place of EASU, RCAS and the gamma pass.
    g_upscale.gammaFused = false;
    if (upscale && HyperCheapUpscale() && g_upscale.hyperUpscale)
    {
        float points[17];
        const bool gamma = GammaPoints(points);
        uint32_t h[24] = {};
        if (gamma)
            memcpy(h, points, sizeof(points));
        h[20] = outWidth;
        h[21] = outHeight;
        h[22] = gamma ? 1u : 0u;
        C().list->SetComputeRootSignature(g_upscale.root.Get());
        C().list->SetComputeRoot32BitConstants(0, 24, h, 0);
        barrier(g_upscale.presentOut.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        C().list->SetPipelineState(g_upscale.hyperUpscale.Get());
        C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
        C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 3, g_r.srvStride));
        C().list->Dispatch((outWidth + 7) / 8, (outHeight + 7) / 8, 1);
        barrier(g_upscale.presentOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
        g_upscale.gammaFused = gamma;
        g_drawState.Invalidate(); // the compute pipeline replaced the draw's
        return g_upscale.presentOut.Get();
    }
    const UINT gx = (outWidth + 15) / 16, gy = (outHeight + 15) / 16;
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    if (upscale)
    {
        C().list->SetPipelineState(g_upscale.easu.Get());
        C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
        C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
        C().list->Dispatch(gx, gy, 1);
        barrier(g_upscale.temp.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    }
    barrier(g_upscale.presentOut.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    C().list->SetPipelineState(g_upscale.rcas.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots + 2, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 3, g_r.srvStride));
    C().list->Dispatch(gx, gy, 1);
    barrier(g_upscale.presentOut.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    if (upscale)
        barrier(g_upscale.temp.Get(), read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
    return g_upscale.presentOut.Get();
}

// ---- SMAA 1x -------------------------------------------------------------------------------
// The launcher's SMAA setting: SMAA 1x on the whole frame as the title resolved it (after MSAA,
// before FSR 1), HUD included like FSR 1. Three compute passes: luma edges, blending weights
// (SMAA's area and search lookup textures), neighbourhood blending into a texture of its own,
// shown instead (the title reads its image back in later frames).
struct Smaa
{
    bool tried = false, ready = false, uploaded = false;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> edges[4], weights[4], blend[4]; // per preset: low, medium, high, ultra
    ComPtr<ID3D12Resource> area, search, areaUpload, searchUpload;
    ComPtr<ID3D12Resource> edgesTex, weightsTex, out; // at the image's size
    uint32_t width = 0, height = 0;
} g_smaa;

bool InitSmaa()
{
    if (g_smaa.tried)
        return g_smaa.ready;
    g_smaa.tried = true;
    D3D12_DESCRIPTOR_RANGE srv{}, uav{};
    srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv.NumDescriptors = 3;
    uav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uav;
    // SMAA's samplers: linear and point, clamped.
    D3D12_STATIC_SAMPLER_DESC samplers[2]{};
    for (UINT i = 0; i < 2; i++)
    {
        samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = i;
        samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 3;
    rs.pParameters = params;
    rs.NumStaticSamplers = 2;
    rs.pStaticSamplers = samplers;
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
        FAILED(g_r.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g_smaa.root))))
    {
        Log("smaa: root signature failed: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
        return false;
    }
    struct Bytes { const unsigned char* data; size_t size; };
    const Bytes shaders[4][3] = {
        { { kSmaaEdgesLow, sizeof(kSmaaEdgesLow) }, { kSmaaWeightsLow, sizeof(kSmaaWeightsLow) }, { kSmaaBlendLow, sizeof(kSmaaBlendLow) } },
        { { kSmaaEdgesMedium, sizeof(kSmaaEdgesMedium) }, { kSmaaWeightsMedium, sizeof(kSmaaWeightsMedium) }, { kSmaaBlendMedium, sizeof(kSmaaBlendMedium) } },
        { { kSmaaEdgesHigh, sizeof(kSmaaEdgesHigh) }, { kSmaaWeightsHigh, sizeof(kSmaaWeightsHigh) }, { kSmaaBlendHigh, sizeof(kSmaaBlendHigh) } },
        { { kSmaaEdgesUltra, sizeof(kSmaaEdgesUltra) }, { kSmaaWeightsUltra, sizeof(kSmaaWeightsUltra) }, { kSmaaBlendUltra, sizeof(kSmaaBlendUltra) } },
    };
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_smaa.root.Get();
    for (int p = 0; p < 4; p++)
    {
        ComPtr<ID3D12PipelineState>* out[3] = { std::addressof(g_smaa.edges[p]), std::addressof(g_smaa.weights[p]), std::addressof(g_smaa.blend[p]) };
        for (int s = 0; s < 3; s++)
        {
            pd.CS = { shaders[p][s].data, shaders[p][s].size };
            if (FAILED(g_r.device->CreateComputePipelineState(&pd, IID_PPV_ARGS(out[s]->ReleaseAndGetAddressOf()))))
            {
                Log("smaa: pipeline %d/%d failed", p, s);
                return false;
            }
        }
    }
    // The lookup textures (AreaTex.h: RG8 160x560, SearchTex.h: R8 64x16), uploaded on first use.
    auto lookup = [](uint32_t w, uint32_t h, DXGI_FORMAT format, uint32_t pitch, const unsigned char* bytes, ComPtr<ID3D12Resource>& tex,
                      ComPtr<ID3D12Resource>& upload) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Format = format;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))))
            return false;
        const UINT aligned = (pitch + 255) & ~255u;
        D3D12_HEAP_PROPERTIES up{};
        up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = UINT64(aligned) * h;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(g_r.device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))))
            return false;
        uint8_t* cpu = nullptr;
        if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&cpu))))
            return false;
        for (uint32_t y = 0; y < h; y++)
            memcpy(cpu + size_t(y) * aligned, bytes + size_t(y) * pitch, pitch);
        upload->Unmap(0, nullptr);
        return true;
    };
    if (!lookup(AREATEX_WIDTH, AREATEX_HEIGHT, DXGI_FORMAT_R8G8_UNORM, AREATEX_PITCH, areaTexBytes, g_smaa.area, g_smaa.areaUpload) ||
        !lookup(SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, DXGI_FORMAT_R8_UNORM, SEARCHTEX_PITCH, searchTexBytes, g_smaa.search, g_smaa.searchUpload))
    {
        Log("smaa: lookup textures failed");
        return false;
    }
    g_smaa.ready = true;
    Log("smaa: ready (preset %u)", GetSettings().smaa);
    return true;
}

// Returns SMAA's output for `image` (same size, in the shader-read state), or null to show the
// image as it is (SMAA off, or something failed).
ID3D12Resource* SmaaPresent(const ResolvedTexture& image)
{
    static LiveSwitch noSmaa("FM2_NO_SMAA"); // A/B
    const uint32_t preset = GetSettings().smaa;
    if (!preset || noSmaa || !image.resource || image.format != DXGI_FORMAT_R8G8B8A8_UNORM || !InitSmaa())
        return nullptr;
    // A temporal upscaler anti-aliased this frame's scene: SMAA after it only blurs. (On the frames it does
    // not run on, the showroom and the menus, SMAA still does.)
    if (g_upscale.temporalRan)
        return nullptr;
    const uint32_t w = image.hostWidth, h = image.hostHeight;
    const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto barrier = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = r;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        C().list->ResourceBarrier(1, &b);
    };
    if (!g_smaa.uploaded)
    {
        auto copy = [&](ID3D12Resource* tex, ID3D12Resource* upload, DXGI_FORMAT format, UINT width, UINT height, UINT pitch) {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = tex;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src.pResource = upload;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Footprint = { format, width, height, 1, (pitch + 255) & ~255u };
            C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            barrier(tex, D3D12_RESOURCE_STATE_COPY_DEST, read);
        };
        copy(g_smaa.area.Get(), g_smaa.areaUpload.Get(), DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH);
        copy(g_smaa.search.Get(), g_smaa.searchUpload.Get(), DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, SEARCHTEX_PITCH);
        // The upload buffers stay alive until the frame that used them has finished.
        Frame().garbage.push_back(std::move(g_smaa.areaUpload));
        Frame().garbage.push_back(std::move(g_smaa.searchUpload));
        g_smaa.uploaded = true;
    }
    if (!g_smaa.out || g_smaa.width != w || g_smaa.height != h)
    {
        for (ComPtr<ID3D12Resource>* r : { std::addressof(g_smaa.edgesTex), std::addressof(g_smaa.weightsTex), std::addressof(g_smaa.out) })
            if (*r)
                Frame().garbage.push_back(std::move(*r));
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const struct { ComPtr<ID3D12Resource>* r; DXGI_FORMAT f; } targets[] = {
            { std::addressof(g_smaa.edgesTex), DXGI_FORMAT_R8G8_UNORM }, { std::addressof(g_smaa.weightsTex), DXGI_FORMAT_R8G8B8A8_UNORM },
            { std::addressof(g_smaa.out), DXGI_FORMAT_R8G8B8A8_UNORM } };
        for (const auto& t : targets)
        {
            td.Format = t.f;
            if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, read, nullptr, IID_PPV_ARGS(t.r->ReleaseAndGetAddressOf()))))
                return nullptr;
        }
        g_smaa.width = w;
        g_smaa.height = h;
    }
    FrameResources& f = Frame();
    // Three passes of (3 SRVs + 1 UAV).
    if (f.descriptorsUsed + 12 > kDescriptorsPerFrame)
        return nullptr;
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 12;
    auto srvOf = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        g_r.device->CreateShaderResourceView(r, &v, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    };
    auto uavOf = [&](ID3D12Resource* r, DXGI_FORMAT fmt, UINT slot) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = fmt;
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        g_r.device->CreateUnorderedAccessView(r, nullptr, &v, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    };
    ID3D12Resource* color = image.resource.Get();
    // Edges: image -> edges. Weights: edges, area, search -> weights. Blend: image, weights -> out.
    // Unused SRV slots repeat a valid view (every descriptor of a bound table must be valid).
    srvOf(color, DXGI_FORMAT_R8G8B8A8_UNORM, slots + 0);
    srvOf(color, DXGI_FORMAT_R8G8B8A8_UNORM, slots + 1);
    srvOf(color, DXGI_FORMAT_R8G8B8A8_UNORM, slots + 2);
    uavOf(g_smaa.edgesTex.Get(), DXGI_FORMAT_R8G8_UNORM, slots + 3);
    srvOf(g_smaa.edgesTex.Get(), DXGI_FORMAT_R8G8_UNORM, slots + 4);
    srvOf(g_smaa.area.Get(), DXGI_FORMAT_R8G8_UNORM, slots + 5);
    srvOf(g_smaa.search.Get(), DXGI_FORMAT_R8_UNORM, slots + 6);
    uavOf(g_smaa.weightsTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, slots + 7);
    srvOf(color, DXGI_FORMAT_R8G8B8A8_UNORM, slots + 8);
    srvOf(g_smaa.weightsTex.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, slots + 9);
    srvOf(color, DXGI_FORMAT_R8G8B8A8_UNORM, slots + 10);
    uavOf(g_smaa.out.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, slots + 11);

    const float c[4] = { 1.0f / float(w), 1.0f / float(h), float(w), float(h) };
    const int p = int(std::min<uint32_t>(preset, 4)) - 1;
    const UINT gx = (w + 7) / 8, gy = (h + 7) / 8;
    C().list->SetComputeRootSignature(g_smaa.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 4, c, 0);
    struct Pass { ID3D12PipelineState* pso; ID3D12Resource* target; UINT base; } passes[] = {
        { g_smaa.edges[p].Get(), g_smaa.edgesTex.Get(), slots + 0 },
        { g_smaa.weights[p].Get(), g_smaa.weightsTex.Get(), slots + 4 },
        { g_smaa.blend[p].Get(), g_smaa.out.Get(), slots + 8 },
    };
    for (const Pass& pass : passes)
    {
        barrier(pass.target, read, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        C().list->SetPipelineState(pass.pso);
        C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), pass.base, g_r.srvStride));
        C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), pass.base + 3, g_r.srvStride));
        C().list->Dispatch(gx, gy, 1);
        barrier(pass.target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, read);
    }
    g_drawState.Invalidate(); // the compute pipeline replaced the draw's
    return g_smaa.out.Get();
}

// The scene is complete (its full-screen image resolved): upscale it, and render the rest of
// the frame (post-processing, HUD) at full size.
void UpscaleScene(uint32_t base)
{
    if (g_temporal)
        TemporalEvaluate(base);
    else
        UpscaleResolved(base);
    g_sceneScale = 1.0f;
    g_scenePhase = false;
    g_upscale.switchedThisFrame = true;
}

// The scene's upscale, once all the resolves of its last tile are done (see Upscale::pending).
void FlushPendingUpscale()
{
    if (!g_upscale.pending)
        return;
    g_upscale.pending = false;
    UpscaleScene(g_upscale.pendingBase);
}

// Copies the render target resolved to `base` into guest memory, tiled, for the title to read.
void WriteResolveToGuest(uint32_t base, uint32_t width, uint32_t height, uint32_t info);
void WriteDepthToGuest(uint32_t base, uint32_t width, uint32_t height, uint32_t info, const D3D12_RECT& rect);
void WritePhotoToGuest(uint32_t base, uint32_t width, uint32_t height, uint32_t info);
extern uint64_t g_lastFocusFrame;

// ---- Frame generation: the picture before the HUD ----------------------------------------
// AMD's frame generation moves every pixel of the presented picture with the scene's motion, HUD included,
// unless it is given the picture without the HUD: what differs between the two is HUD and stays put.
// In a race the game draws, into the front buffer's surface and once per tile: the HUD FIRST (it writes depth;
// its see-through panels sample a small blurred copy of the scene), then the post-processing composite (one
// draw that samples this frame's full-size scene image: g_drawSamplesResolve), depth-tested so it only fills
// what the HUD left, then the resolve to the front buffer. So the composite draw is issued a second time into
// a surface of our own with no depth buffer bound (every pixel passes): the picture with no HUD. At the
// resolve that surface goes through the resolve's own 8888 conversion, so the two pictures match bit for bit
// where there is no HUD. Only on frames the temporal upscaler ran on, with frame generation on.
struct Hudless
{
    ComPtr<ID3D12Resource> surface;       // the composite drawn again without the HUD's depth (as the colour surfaces)
    // As 8888, before and after the display's gamma table (GradeHudless). Two graded ones, alternating by frame,
    // when the frame generation runs beside the next frame (FsrFgAsync): it still reads last frame's.
    ComPtr<ID3D12Resource> image, graded[2];
    int gradedSlot = 0;
    uint64_t frame = ~0ull;              // the frame `image` was written in
    bool redrawThis = false;             // this draw is a composite draw: issue it again into `surface`
    bool redrawn = false;                // `surface` holds a composite not yet copied to `image`
    uint32_t colorBase = ~0u;            // the surface the composite went into
    LONG top = 0, bottom = 0;            // rows copied this frame (game pixels)
    uint32_t base = ~0u;                 // where that surface was then resolved to (the front buffer, checked at the swap)
    bool plain = false;                  // ...by a plain 8888 copy, as the copy here assumes
    uint32_t snaps = 0;
    bool gradedShown[2] = {};            // FM2_VIEW_HUDLESS left that `graded` in COPY_SOURCE
} g_hudless;

bool HudlessTracking()
{
    return g_upscale.temporalRan && g_fgPendingValid && g_msaa == 1;
}

void HudlessTrace(const char* what, uint32_t a = 0, uint32_t b = 0);
void SnapHudless()
{
    const D3D12_RECT tile = WindowScissor();
    const D3D12_RECT sr{ std::clamp<LONG>(tile.left, 0, kWidth), std::clamp<LONG>(tile.top, 0, kHeight), std::clamp<LONG>(tile.right, 0, kWidth),
        std::clamp<LONG>(tile.bottom, 0, kHeight) };
    FrameResources& f = Frame();
    if (sr.right <= sr.left || sr.bottom <= sr.top || f.descriptorsUsed >= kDescriptorsPerFrame)
        return;
    const uint32_t width = OutputWidth(), height = OutputHeight();
    if (!g_hudless.image || g_hudless.image->GetDesc().Width != width || g_hudless.image->GetDesc().Height != height)
    {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = width;
        td.Height = height;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        RetireTexture(std::move(g_hudless.image));
        g_hudless.image = CreateTexture(td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "hudless");
        if (!g_hudless.image)
            return;
    }
    if (g_hudless.frame != g_r.frame)
    {
        g_hudless.frame = g_r.frame;
        g_hudless.top = kHeight;
        g_hudless.bottom = 0;
        g_hudless.base = ~0u;
        g_hudless.plain = false;
        g_hudless.snaps = 0;
    }
    g_hudless.top = std::min(g_hudless.top, sr.top);
    g_hudless.bottom = std::max(g_hudless.bottom, sr.bottom);
    g_hudless.snaps++;
    g_tstat.hudSnaps++;
    HudlessTrace("HUD-less rows to 8888 / colour surface", uint32_t(sr.top) << 16 | uint32_t(sr.bottom), C().colorBase);

    // As BlitResolve's colour path, into our own texture.
    const UINT slot = f.descriptorBase + f.descriptorsUsed++;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = kColorFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(g_hudless.surface.Get(), &srv, Cpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    const auto rtv = g_r.blitRtvHeap->GetCPUDescriptorHandleForHeapStart();
    C().list->CreateRenderTargetView(g_r.device, g_hudless.image.Get(), rtv); // in order with the recorded commands
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_hudless.image.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    C().list->ResourceBarrier(1, &b);
    C().list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    C().list->SetGraphicsRootSignature(g_r.blitRootSignature.Get());
    C().list->SetPipelineState(g_r.colorBlit8.Get());
    C().list->SetGraphicsRootDescriptorTable(0, Gpu(g_r.srvHeap.Get(), slot, g_r.srvStride));
    const uint32_t blitConstants[5] = { std::bit_cast<uint32_t>(1.0f), 0, 0, 0, 0 };
    C().list->SetGraphicsRoot32BitConstants(1, 5, blitConstants, 0);
    const D3D12_VIEWPORT vp{ 0, 0, float(width), float(height), 0, 1 };
    const D3D12_RECT hostRect = ToHost(sr);
    C().list->RSSetViewports(1, &vp);
    C().list->RSSetScissorRects(1, &hostRect);
    C().list->DrawInstanced(3, 1, 0, 0);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    C().list->OMSetRenderTargets(1, &C().rtv, FALSE, &C().dsv);
    C().list->SetGraphicsRootSignature(g_r.rootSignature.Get());
    g_drawState.Invalidate();
}

// Around the second issue of a composite draw (everything else about the draw is already set): our surface
// as the only target, no depth buffer. False: not this draw.
bool HudlessBeginRedraw()
{
    if (!g_hudless.redrawThis)
        return false;
    g_hudless.redrawThis = false;
    static LiveSwitch off("FM2_NO_HUDLESS");
    if (off || !HudlessTracking())
        return false;
    const uint32_t width = OutputWidth(), height = OutputHeight();
    if (!g_hudless.surface || g_hudless.surface->GetDesc().Width != width || g_hudless.surface->GetDesc().Height != height)
    {
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = width;
        td.Height = height;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = kColorFormat;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        RetireTexture(std::move(g_hudless.surface));
        g_hudless.surface = CreateTexture(td, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "hudless surface");
        if (!g_hudless.surface)
            return false;
    }
    const auto rtv = g_r.blitRtvHeap->GetCPUDescriptorHandleForHeapStart();
    C().list->CreateRenderTargetView(g_r.device, g_hudless.surface.Get(), rtv); // in order with the recorded commands
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_hudless.surface.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    C().list->ResourceBarrier(1, &b);
    C().list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    // The composite is blended in BEHIND what is there (source x (1 - destination alpha) + destination: the HUD
    // was drawn first and left its alpha), so this tile starts empty and transparent: the composite alone.
    const D3D12_RECT tile = WindowScissor();
    const D3D12_RECT rows = ToHost(D3D12_RECT{ std::clamp<LONG>(tile.left, 0, kWidth), std::clamp<LONG>(tile.top, 0, kHeight),
        std::clamp<LONG>(tile.right, 0, kWidth), std::clamp<LONG>(tile.bottom, 0, kHeight) });
    const float none[4] = { 0, 0, 0, 0 };
    if (rows.right > rows.left && rows.bottom > rows.top)
        C().list->ClearRenderTargetView(rtv, none, 1, &rows);
    return true;
}

void HudlessEndRedraw()
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_hudless.surface.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    C().list->ResourceBarrier(1, &b);
    C().list->OMSetRenderTargets(1, &C().rtv, FALSE, &C().dsv);
    g_hudless.redrawn = true;
    g_hudless.colorBase = C().colorBase;
    HudlessTrace("composite drawn again without the HUD: blend / depth control", gpureg::Get(RB_BLENDCONTROL0), gpureg::Get(RB_DEPTHCONTROL));
    HudlessTrace("  colour control / mode control", gpureg::Get(RB_COLORCONTROL), gpureg::Get(RB_MODECONTROL));
}

// FM2_HUDLESS_TRACE=1 (live): the draws after the upscale, as runs by surface and kind, with the resolves
// and the copies between them (switch it on for a moment: it logs every frame).
LiveSwitch g_hudlessTrace("FM2_HUDLESS_TRACE");
void HudlessTrace(const char* what, uint32_t a, uint32_t b)
{
    static uint32_t runBase = ~0u, runCount = 0;
    static bool runSamples = false;
    if (!g_hudlessTrace)
        return;
    const bool draw = what == nullptr;
    if (draw && a == runBase && bool(b) == runSamples)
    {
        runCount++;
        return;
    }
    if (runCount)
        Log("hud trace:   %u draws into colour %03X, %s", runCount, runBase, runSamples ? "sampling this frame's full-size image" : "other");
    runCount = 0;
    runBase = ~0u;
    if (draw)
    {
        runBase = a;
        runSamples = bool(b);
        runCount = 1;
    }
    else
        Log("hud trace: %s %08X %08X (frame %llu)", what, a, b, (unsigned long long)g_r.frame);
}

// Once a draw's textures are known.
void HudlessNoteDraw(bool samplesResolve)
{
    if (g_upscale.temporalRan)
        HudlessTrace(nullptr, C().colorBase, samplesResolve);
    g_hudless.redrawThis = samplesResolve && HudlessTracking();
}

// The HUD-less picture through the display's gamma table, as GradeFrontBuffer does to the picture shown. Left
// in NON_PIXEL_SHADER_RESOURCE (AMD's frame generation reads it at the present). Null: not available.
bool GammaPoints(float points[17]);
ID3D12Resource* GradeHudless()
{
    float points[17];
    if (!g_hudless.image || !InitUpscale() || !GammaPoints(points))
        return nullptr;
    const D3D12_RESOURCE_DESC desc = g_hudless.image->GetDesc();
    g_hudless.gradedSlot = FsrFgAsync() ? int(g_r.frame & 1) : 0;
    ComPtr<ID3D12Resource>& graded = g_hudless.graded[g_hudless.gradedSlot];
    bool& shownBefore = g_hudless.gradedShown[g_hudless.gradedSlot];
    FrameResources& f = Frame();
    if (f.descriptorsUsed + 2 > kDescriptorsPerFrame)
        return nullptr;
    if (!graded || graded->GetDesc().Width != desc.Width || graded->GetDesc().Height != desc.Height)
    {
        D3D12_RESOURCE_DESC td = desc;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        RetireTexture(std::move(graded));
        shownBefore = false;
        graded = CreateTexture(td, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, "hudless graded");
        if (!graded)
            return nullptr;
    }
    const UINT slots = f.descriptorBase + f.descriptorsUsed;
    f.descriptorsUsed += 2;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    g_r.device->CreateShaderResourceView(g_hudless.image.Get(), &srv, Cpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_r.device->CreateUnorderedAccessView(graded.Get(), nullptr, &uav, Cpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    uint32_t c[24] = {};
    memcpy(c, points, sizeof(float) * 17);
    c[20] = uint32_t(desc.Width);
    c[21] = desc.Height;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = graded.Get();
    b.Transition.StateBefore = shownBefore ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    C().list->ResourceBarrier(1, &b);
    shownBefore = false;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    C().list->SetComputeRootSignature(g_upscale.root.Get());
    C().list->SetComputeRoot32BitConstants(0, 24, c, 0);
    C().list->SetPipelineState(g_upscale.gamma.Get());
    C().list->SetComputeRootDescriptorTable(1, Gpu(g_r.srvHeap.Get(), slots, g_r.srvStride));
    C().list->SetComputeRootDescriptorTable(2, Gpu(g_r.srvHeap.Get(), slots + 1, g_r.srvStride));
    C().list->Dispatch(UINT((desc.Width + 7) / 8), (desc.Height + 7) / 8, 1);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    C().list->ResourceBarrier(1, &b);
    g_drawState.Invalidate();
    return graded.Get();
}

// At the swap: this frame's depth and motion (PrepareFrameGen) and, when it was caught whole, the picture
// without the HUD go to the frame generation. `graded`: the front buffer was shown through the gamma table and
// nothing else (no enhance, pillar or debug view), so the HUD-less picture can be made to match it.
// FM2_VIEW_HUDLESS=1 (live): returns that picture to show in place of the frame (in COPY_SOURCE; the frame
// generation then gets none), to compare the two; otherwise null.
ID3D12Resource* FinishFrameGen(uint32_t frontBuffer, bool graded)
{
    if (!g_fgPendingValid)
        return nullptr;
    g_fgPendingValid = false;
    const bool whole = g_hudless.frame == g_r.frame && g_hudless.base == frontBuffer && g_hudless.plain && g_hudless.top <= 0 &&
        g_hudless.bottom >= LONG(kHeight);
    static LiveSwitch off("FM2_NO_HUDLESS");
    const Settings& st = GetSettings();
    ID3D12Resource* hudless = nullptr;
    if (whole && graded && !off && OutputWidth() == st.width && OutputHeight() == st.height)
        hudless = GradeHudless();
    static bool had = true;
    if ((hudless != nullptr) != had)
    {
        had = hudless != nullptr;
        Log("framegen: frame %llu %s the picture without the HUD (%u copies, rows %ld-%ld, resolved to %08X%s, front buffer %08X%s)",
            (unsigned long long)g_r.frame, had ? "has" : "has NOT", g_hudless.frame == g_r.frame ? g_hudless.snaps : 0u, g_hudless.top, g_hudless.bottom,
            g_hudless.base, g_hudless.plain ? "" : " not plainly", frontBuffer, graded ? "" : ", shown not just graded");
    }
    static LiveSwitch view("FM2_VIEW_HUDLESS");
    ID3D12Resource* show = view ? hudless : nullptr;
    if (show)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = show;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        C().list->ResourceBarrier(1, &b);
        g_hudless.gradedShown[g_hudless.gradedSlot] = true;
        hudless = nullptr;
    }
    g_fgPending.hudless = hudless;
    if (hudless)
        g_tstat.hudless++;
    if (FsrFgPrepare(g_r.device, C().list->Real(), g_fgPending))
        g_tstat.generated++;
    return show;
}

// Hyper frozen 3D helper passes (experiment, generic): REGPU_HYPER_FREEZE=<frames>. An offscreen surface narrower than
// half the screen that draws with depth testing (a 3D helper view: reflections, environment or lighting views) is drawn
// and resolved normally for that many frames, then its draws and resolves are skipped: the textures it fed keep their
// last content (frozen reflections and lighting).
struct FreezeState { uint64_t frames = 0, lastFrame = ~0ull; };
std::unordered_map<uint32_t, FreezeState> g_freeze; // by RB_SURFACE_INFO
uint32_t FreezeAfter()
{
    static const uint32_t after = getenv("REGPU_HYPER_FREEZE") ? uint32_t(std::max(0, atoi(getenv("REGPU_HYPER_FREEZE")))) : 0;
    return after;
}
// REGPU_HYPER_FREEZE_REFRESH=<n>: a frozen surface is still drawn every n-th frame (odd n keeps double-buffered views
// alternating). REGPU_HYPER_FREEZE_SHADOWS=1: depth-only helper passes (shadow maps) are frozen too (use with a refresh).
uint32_t FreezeRefresh()
{
    static const uint32_t n = getenv("REGPU_HYPER_FREEZE_REFRESH") ? uint32_t(std::max(0, atoi(getenv("REGPU_HYPER_FREEZE_REFRESH")))) : 0;
    return n;
}
bool FrozenSurface(uint32_t surfaceInfo)
{
    if (!FreezeAfter())
        return false;
    auto it = g_freeze.find(surfaceInfo);
    if (it == g_freeze.end() || it->second.frames <= FreezeAfter())
        return false;
    return !(FreezeRefresh() && g_r.frame % FreezeRefresh() == 0);
}

void Resolve()
{
    if (FrozenSurface(gpureg::Get(0x2000)))
    {
        static uint64_t skipped = 0;
        if (++skipped % 3000 == 1)
            Log("hyper freeze: %llu resolves of frozen helper surfaces skipped", (unsigned long long)skipped);
        return;
    }
    g_resolveEpoch++; // texture bindings may now map to a new resolve
    if (!g_r.ok)
        Init();
    BeginFrameIfNeeded();
    SelectSurfaces(false);
    PassMark("resolve to %08X (colour %03X)", gpureg::Get(RB_COPY_DEST_BASE), C().colorBase);
    const uint32_t control = gpureg::Get(RB_COPY_CONTROL);
    const uint32_t command = (control >> 20) & 3;

    // The rectangle: three float2 vertices in vertex fetch constant 0.
    const uint32_t d0 = gpureg::Get(gpureg::FetchConstants), d1 = gpureg::Get(gpureg::FetchConstants + 1);
    const uint32_t vertices = GpuPhysToGuest(d0 & 0xFFFFFFFC);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (int i = 0; i < 3; i++)
    {
        uint32_t xv = *GuestPtr<uint32_t>(vertices + i * 8), yv = *GuestPtr<uint32_t>(vertices + i * 8 + 4);
        if ((d1 & 3) == 2)
        {
            xv = __builtin_bswap32(xv);
            yv = __builtin_bswap32(yv);
        }
        float x, y;
        memcpy(&x, &xv, 4);
        memcpy(&y, &yv, 4);
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    }
    // Clamped to the tile, as the hardware does: in a tile pass the
    // resolves for the other tiles become empty.
    const D3D12_RECT tile = WindowScissor();
    D3D12_RECT rect{ std::clamp<LONG>(LONG(std::lround(x0)), tile.left, tile.right), std::clamp<LONG>(LONG(std::lround(y0)), tile.top, tile.bottom),
        std::clamp<LONG>(LONG(std::lround(x1)), tile.left, tile.right), std::clamp<LONG>(LONG(std::lround(y1)), tile.top, tile.bottom) };
    if (rect.right <= rect.left || rect.bottom <= rect.top)
        return;

    const uint32_t sourceSelect = control & 7;
    const uint64_t traceFrame = TraceFrame();
    // FM2_TRACE_RESOLVES=1: every resolve (not just those of the traced frame), with its time.
    static LiveSwitch traceAllResolves("FM2_TRACE_RESOLVES");
    // FM2_TRACE_RESOLVES_MIN=<width>: only resolves at least that wide (less slowdown).
    static const long traceMinWidth = getenv("FM2_TRACE_RESOLVES_MIN") ? atol(getenv("FM2_TRACE_RESOLVES_MIN")) : 0;
    if ((traceAllResolves && rect.right - rect.left >= traceMinWidth) || (traceFrame && g_r.frame + 1 == traceFrame))
        Log("resolve: control %08X dest %08X pitch %08X info %08X rect %ld,%ld-%ld,%ld clear %08X depth clear %08X (color info %08X depth info %08X surface %08X)", control,
            gpureg::Get(RB_COPY_DEST_BASE), gpureg::Get(RB_COPY_DEST_PITCH), gpureg::Get(RB_COPY_DEST_INFO), rect.left, rect.top, rect.right, rect.bottom,
            gpureg::Get(RB_COLOR_CLEAR), gpureg::Get(RB_DEPTH_CLEAR), gpureg::Get(RB_COLOR_INFO), gpureg::Get(RB_DEPTH_INFO), gpureg::Get(RB_SURFACE_INFO));
    // FM2_CAPTURE_ON_RESOLVE=<dest hex>[,<skip>]: trace the frame after the skip-th resolve to that address
    // (passes that run only now and then, like the livery editor's moving-layer preview).
    if (static const char* onResolve = getenv("FM2_CAPTURE_ON_RESOLVE"); onResolve)
    {
        static const uint32_t dest = uint32_t(strtoul(onResolve, nullptr, 16));
        static int skip = strchr(onResolve, ',') ? atoi(strchr(onResolve, ',') + 1) : 0;
        if ((gpureg::Get(RB_COPY_DEST_BASE) & 0x1FFFFFFF) == dest && skip-- == 0)
        {
            g_hotkeyFrame = g_r.frame + 2;
            Log("capture: resolve to %08X seen, tracing frame %llu", dest, (unsigned long long)(g_r.frame + 2));
        }
    }
    if (command != 3 && sourceSelect <= 4)
    {
        // Each tile resolves to the destination row it starts at; key the
        // host texture by the image's own base so the tiles land together.
        const uint32_t pitchReg = gpureg::Get(RB_COPY_DEST_PITCH);
        const uint32_t pitch = pitchReg & 0x3FFF;
        const uint32_t base = ((gpureg::Get(RB_COPY_DEST_BASE) & 0x1FFFFFFF) - uint32_t(rect.top) * pitch * 4) & 0x1FFFFFFF;
        const uint32_t width = std::clamp<uint32_t>(pitch, 1, std::max<uint32_t>(kWidth, BigPassSize()));
        // Taller than the screen is possible: the paint editor's 1024x1024 livery target is
        // resolved 720 rows at a time and sampled as 1024 rows. The texture keeps all its rows
        // (clamped to kHeight it was stretched 1.4x vertically when sampled).
        constexpr uint32_t kMaxResolveHeight = 2048;
        uint32_t height = std::clamp<uint32_t>(((pitchReg >> 16) & 0x3FFF) + uint32_t(rect.top), 1, kMaxResolveHeight);
        // A later tile into an image that already holds its rows keeps the image: Photo Mode's
        // depth copies give the full 720 rows for every tile (976, 1232 with the tile's offset),
        // and each "taller" copy recreated the texture, dropping the tiles before it (the lower
        // two thirds of the picture came out black). It grows only when the rows don't fit.
        static LiveSwitch noKeep("FM2_NO_HEIGHT_KEEP");
        if (auto it = g_r.resolved.find(base); !noKeep && it != g_r.resolved.end() && it->second.resource && rect.top > 0 &&
                                                uint32_t(rect.bottom) <= it->second.height && it->second.height < height)
            height = it->second.height;
        const uint32_t info = gpureg::Get(RB_COPY_DEST_INFO);
        const bool depth = sourceSelect == 4;
        // Destination: 8888 stays 8-bit (clamped, as the hardware does); other
        // formats keep the HDR range. The exponent bias scales colour copies.
        const uint32_t destFormat = (info >> 7) & 0x3F;
        g_censusDestFormat = destFormat; // measurement (resolve census)
        const DXGI_FORMAT format = depth ? DXGI_FORMAT_R32_FLOAT
            : destFormat == 6 ? DXGI_FORMAT_R8G8B8A8_UNORM
            // Hyper (gpu/hyper.h): k_2_10_10_10 kept at its own 32 bits (not with MSAA: no multisampled blit for it;
            // not with a temporal upscaler, which needs the scene in half floats to run in HDR mode: in 10:10:10 it ran
            // in LDR and every edge flickered, 6.3% of pixels parked, 14 Nov). By the setting, not the per-frame state: a scene
            // surface made before the first temporal frame kept 10:10:10 and FSR 3 stayed in LDR.
            : destFormat == 7 && HyperResolve1010() && g_msaa <= 1 && !TemporalUpscalerSet() ? DXGI_FORMAT_R10G10B10A2_UNORM
            : DXGI_FORMAT_R16G16B16A16_FLOAT;
        const int bias = int32_t(info << 10) >> 26; // bits 16-21, signed
        // Bit 24 (copy swap): the destination stores red and blue exchanged; the
        // fetch swizzle swaps them back when the title samples it.
        const bool swapRB = !depth && ((info >> 24) & 1);
        // Guest bytes per pixel (Xenos colour formats: k_8 2, 16-bit 3-5/10/15/24, 64-bit 26/37, 128-bit 38).
        g_r.resolved[base].guestBpp = depth ? 4
            : destFormat == 2 ? 1
            : (destFormat >= 3 && destFormat <= 5) || destFormat == 10 || destFormat == 15 || destFormat == 24 ? 2
            : destFormat == 26 || destFormat == 37 ? 8
            : destFormat == 38 ? 16 : 4;
        // 16-bit fixed destinations (k_16, k_16_16, k_16_16_16_16: formats 24-26) hold integers: the copy converts
        // each value (after the exponent bias) to a 16-bit integer and saturates, signed or unsigned by the copy's
        // number format (RB_COPY_DEST_INFO bits 13-15: 1 snorm, 3 sint signed). Our texture keeps the value as a
        // float in the same units, so it is held to that range here (from the FM4 port).
        // FM2_NO_FIXED16_RESOLVE_CLAMP=1 leaves them unclamped (A/B).
        static LiveSwitch noFixed16Clamp("FM2_NO_FIXED16_RESOLVE_CLAMP");
        const uint32_t numberFormat = (info >> 13) & 7;
        static constexpr float kSigned16[2] = { -32768.0f, 32767.0f }, kUnsigned16[2] = { 0.0f, 65535.0f };
        const float* destRange = !depth && !noFixed16Clamp && destFormat >= 24 && destFormat <= 26
            ? (numberFormat == 1 || numberFormat == 3 ? kSigned16 : kUnsigned16) : nullptr;
        if (!depth && g_upscale.temporalRan)
            HudlessTrace("resolve to / from colour", base, C().colorBase);
        // Frame generation: the front buffer's surface before its HUD (see Hudless), if no draw followed the composite.
        if (!depth && format == DXGI_FORMAT_R8G8B8A8_UNORM && width == kWidth && height == kHeight && HudlessTracking() && g_hudless.surface &&
            C().colorBase == g_hudless.colorBase)
        {
            if (g_hudless.redrawn)
                SnapHudless();
            g_hudless.redrawn = false;
            if (g_hudless.frame == g_r.frame)
            {
                g_hudless.base = base;
                g_hudless.plain = bias == 0 && !destRange;
            }
        }
        BlitResolve(depth, base, width, height, format, rect, depth ? 1.0f : std::ldexp(1.0f, bias), false, destRange);
        // This frame's first full-screen colour resolve (see Upscale::sceneOk).
        if (!depth && g_upscale.fullResolveBase == ~0u && width >= kWidth && rect.left == 0 && rect.right >= LONG(kWidth) && rect.bottom >= LONG(kHeight))
            g_upscale.fullResolveBase = base;
        // Temporal upscaling: each tile of the main view keeps its depth before it is cleared.
        if (g_temporal && g_scenePhase && !depth)
        {
            g_tstat.resolves++;
            if (width >= kWidth && rect.left == 0 && rect.right >= LONG(kWidth))
                g_tstat.resolveFullWidth++;
        }
        if (g_temporal && g_scenePhase && !depth && width >= kWidth && rect.left == 0 && rect.right >= LONG(kWidth))
            CopySceneDepth(rect);
        // The main view's full image (its last tile reaches the bottom): the scene is done.
        if (g_temporal && g_scenePhase && !depth && width >= kWidth && rect.left == 0 && rect.right >= LONG(kWidth) &&
            rect.bottom >= LONG(kHeight) && !g_upscale.pending)
        {
            g_upscale.pending = true;
            g_upscale.pendingBase = base;
            g_tstat.sceneDone++;
        }
        g_r.resolved[base].swapped = swapRB;
        // The title reads some resolved images back on the CPU (the garage thumbnail it renders, then
        // compresses and saves, and the 1024x1024 livery a race compresses for the car body): our
        // resolves stay on the GPU, so for the sizes listed in FM2_RESOLVE_WRITEBACK ("WxH,WxH",
        // default 256x128,1024x1024) the pixels are also written to memory.
        static const std::vector<std::pair<uint32_t, uint32_t>> writeback = [] {
            std::vector<std::pair<uint32_t, uint32_t>> v;
            const char* e = getenv("FM2_RESOLVE_WRITEBACK");
            for (const char* p = e ? e : "256x128,1024x1024"; p && *p;)
            {
                uint32_t w = 0, h = 0;
                if (sscanf(p, "%ux%u", &w, &h) == 2)
                    v.emplace_back(w, h);
                p = strchr(p, ',');
                if (p)
                    p++;
            }
            return v;
        }();
        // Depth of the 4x scene copied out as 8888 (Photo Mode only, every frame; races copy smaller
        // depth images the same way and must not pay for a readback): the title reads the depth under the
        // reticle on the CPU for its focus point, so these rows also go to memory.
        static LiveSwitch noDepthWriteback("FM2_NO_DEPTH_WRITEBACK");
        if (depth && destFormat == 6 && !noDepthWriteback && width >= kWidth && ((gpureg::Get(RB_SURFACE_INFO) >> 16) & 3) == 2) // 4x scene tiles only
            WriteDepthToGuest(base, width, height, info, rect);
        // Photo Mode's picture (the 4x 8888 image, its last tile): saving locks it and compresses it
        // on the CPU (sub_82293E28), so while the focus readback says Photo Mode is up it goes to memory too.
        if (!depth && destFormat == 6 && !noDepthWriteback && width >= kWidth && rect.left == 0 && rect.bottom >= LONG(kHeight) &&
            ((gpureg::Get(RB_SURFACE_INFO) >> 16) & 3) == 2 && g_r.frame - g_lastFocusFrame <= 2)
            WritePhotoToGuest(base, width, height, info);
        if (!depth && destFormat == 6 && rect.left == 0 && rect.top == 0 &&
            std::find(writeback.begin(), writeback.end(), std::pair<uint32_t, uint32_t>(width, height)) != writeback.end())
            WriteResolveToGuest(base, width, height, info);
    }
    // Clears after a tile's resolve prepare the EDRAM for the next tile, which
    // we draw lower on the same host surface: a full-width clear covers every
    // row from the tile down.
    if ((control >> 8) & 3)
        PassMark("rsv clears%.0u%.0u", 0, 0); // FM2_GPU_PASSES: the clears after a resolve
    D3D12_RECT clearRect = rect;
    const uint32_t surfacePitch = gpureg::Get(RB_SURFACE_INFO) & 0x3FFF;
    static LiveSwitch noClearExtend("FM2_NO_CLEAR_EXTEND");
    if (!noClearExtend && surfacePitch && uint32_t(rect.right - rect.left) >= std::min<uint32_t>(surfacePitch, kWidth) && rect.left == 0)
        clearRect.bottom = PassHeight();
    if ((control >> 8) & 1) // colour clear (ARGB)
    {
        const uint32_t c = gpureg::Get(RB_COLOR_CLEAR);
        const float color[4] = { ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f, (c >> 24) / 255.0f };
        TransitionColor(D3D12_RESOURCE_STATE_RENDER_TARGET);
        const D3D12_RECT hostClear = ToHost(clearRect);
        C().list->ClearRenderTargetView(C().rtv, color, 1, &hostClear);
    }
    if ((control >> 9) & 1) // depth/stencil clear: depth 24 bits | stencil 8
    {
        const uint32_t v = gpureg::Get(RB_DEPTH_CLEAR), d = v >> 8;
        float depth = float(d) / 16777215.0f;
        if ((gpureg::Get(RB_DEPTH_INFO) >> 16) & 1)
        {
            // D24FS8: 20e4 float (4-bit exponent, bias 15, 20-bit mantissa).
            const uint32_t e = d >> 20, m = d & 0xFFFFF;
            depth = e ? std::ldexp(1.0f + float(m) / 1048576.0f, int(e) - 15) : std::ldexp(float(m) / 1048576.0f, -14);
            depth = std::clamp(depth, 0.0f, 1.0f);
        }
        const D3D12_RECT hostClear = ToHost(clearRect);
        C().list->ClearDepthStencilView(C().dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, depth, UINT8(v & 0xFF), 1, &hostClear);
    }
    if ((control >> 8) & 3)
        PassMark("rsv draws after clear%.0u%.0u", 0, 0); // FM2_GPU_PASSES: the clears are done; the next draws follow
}
}

namespace
{
// ---- Lookahead: pipelines the command stream will need, found by GpuLookahead.
struct LookItem
{
    PipelineKey key;
    std::shared_ptr<std::vector<uint32_t>> vsCode, psCode; // only for shaders not translated yet
    std::shared_ptr<PipelineEntry> entry; // set once the build has been started
    bool dropped = false;
};
std::vector<LookItem> g_look;
std::unordered_set<PipelineKey, PipelineKeyHash> g_lookKeys;
uint64_t g_predVs = 0, g_predPs = 0;
const uint32_t *g_predVsCode = nullptr, *g_predPsCode = nullptr;
// Microcode read from guest memory, copied when the prediction is made: the pointer can
// point into memory the guest rewrites before the predicted draw is looked at, and then the
// bytes would no longer match the hash taken at the same moment.
std::shared_ptr<std::vector<uint32_t>> g_predVsOwn, g_predPsOwn;
uint32_t g_predVsDwords = 0, g_predPsDwords = 0;
size_t g_lookNext = 0;
uint32_t g_lookStarted = 0, g_lookFinished = 0;

// Starts what can be started (translating shaders as needed, queueing pipeline builds);
// returns true while anything is unfinished.
bool AdvanceLookahead(double budgetMs)
{
    const auto start = std::chrono::steady_clock::now();
    bool pending = false;
    for (size_t i = 0; i < g_look.size(); i++)
    {
        LookItem& it = g_look[i];
        if (it.dropped)
            continue;
        if (!it.entry)
        {
            if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budgetMs)
            {
                pending = true;
                continue;
            }
            const CompiledShader* vs = nullptr;
            const CompiledShader* ps = nullptr;
            if (auto f = g_r.shaders.find(it.key.vs); f != g_r.shaders.end())
                g_compiler.Promote(*(vs = f->second.get()));
            else
                vs = it.vsCode ? &GetShader(it.key.vs, *it.vsCode, false) : nullptr;
            if (auto f = g_r.shaders.find(it.key.ps); f != g_r.shaders.end())
                g_compiler.Promote(*(ps = f->second.get()));
            else
                ps = it.psCode ? &GetShader(it.key.ps, *it.psCode, true) : nullptr;
            if (!vs || !ps)
            {
                it.dropped = true;
                g_lookFinished++;
                continue;
            }
            if (vs->state.load() == CompiledShader::Failed || ps->state.load() == CompiledShader::Failed)
            {
                it.dropped = true;
                g_lookFinished++;
                continue;
            }
            if (vs->state.load() == CompiledShader::Pending || ps->state.load() == CompiledShader::Pending)
            {
                pending = true;
                continue;
            }
            it.entry = EnsurePipeline(*vs, *ps, it.key);
            g_lookStarted++;
        }
        if (it.entry && it.entry->state.load(std::memory_order_acquire) == 0)
            pending = true;
    }
    // Finished items leave the list so it stays short.
    size_t keep = 0;
    for (size_t i = 0; i < g_look.size(); i++)
    {
        const bool finished = g_look[i].dropped || (g_look[i].entry && g_look[i].entry->state.load(std::memory_order_acquire) != 0);
        if (finished && !g_look[i].dropped)
            g_lookFinished++;
        if (!finished)
            g_look[keep++] = std::move(g_look[i]);
    }
    g_look.resize(keep);
    return pending || !g_look.empty();
}

// Shaders the memory scan found (by renderer hash), to see how much of a race it covers.
std::unordered_set<uint64_t> g_scanKnown;
uint32_t g_scanPrefound = 0, g_scanMissed = 0;

// Hands shaders the scanner found to the compile queue (translation runs here, on the
// command processor thread, so the budget keeps it from eating a frame).
void DrainScan(double budgetMs, std::vector<const CompiledShader*>* queued = nullptr)
{
    const auto start = std::chrono::steady_clock::now();
    std::vector<ScannedShader> found;
    while (true)
    {
        found.clear();
        if (!ShaderScanTake(found, 8))
            return;
        for (ScannedShader& s : found)
        {
            // The scanner accepts a candidate on control flow alone, and some of what it finds in
            // the mesh files is not a shader (ucode::Plausible: an opcode the ISA doesn't define,
            // or instructions past the end). Warming one costs a background compile and logs a
            // translation failure for a hash no draw will ever use.
            if (!ucode::Plausible(ucode::Parse(s.code.data(), uint32_t(s.code.size()), s.pixel)))
                continue;
            const uint64_t hash = Fnv(s.code.data(), s.code.size() * 4) ^ (s.pixel ? 1 : 0);
            g_scanKnown.insert(hash);
            // Speculative (and partly stale memory): compiled when nothing urgent waits,
            // promoted if a draw turns out to need it.
            const CompiledShader& cs = GetShader(hash, s.code, s.pixel, true);
            if (queued && cs.state.load() == CompiledShader::Pending)
                queued->push_back(&cs);
        }
        if (budgetMs > 0 && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > budgetMs)
            return;
    }
}

// ---- Hold: while the command processor waits for a compile it keeps presenting the
// last frame with the overlay on top, so the screen doesn't just freeze.
struct Hold
{
    bool active = false;
    ComPtr<ID3D12Resource> image; // last frame shown (kept alive here)
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> upload;
    uint8_t* uploadCpu = nullptr;
    std::chrono::steady_clock::time_point lastPresent{};
} g_hold;

void HoldPresent();
void SubmitLists(UINT n, ID3D12CommandList* const* lists);

// Spins until done() is true. Presents the overlay roughly 8 times a second once the wait
// has lasted 150 ms.


void WaitHoldingImpl(const std::function<bool()>& done)
{
    if (done())
        return;
    const auto waitStart = std::chrono::steady_clock::now();
    struct CountWait
    {
        std::chrono::steady_clock::time_point start;
        ~CountWait()
        {
            g_frameEvents.waitMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            g_frameEvents.waits++;
        }
    } countWait{ waitStart };
    // A stall: look at everything queued behind this draw and build it all at once
    // (in parallel), then wait for the whole set, not just this draw's pipeline.
    static auto lastLook = std::chrono::steady_clock::time_point{};
    const auto start = std::chrono::steady_clock::now();
    bool announced = false;
    // Not once the game runs: the scan alone takes ~18 ms and the wait is usually shorter.
    if (!g_compiler.park.load())
    {
        ShaderScanNow(std::max(2u, std::thread::hardware_concurrency() / 2));
        DrainScan(0);
    }
    for (;;)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastLook > std::chrono::milliseconds(400))
        {
            lastLook = now;
            GpuLookahead();
        }
        const bool lookPending = AdvanceLookahead(4.0);
        if (done() && !lookPending && g_compiler.jobs.load() == 0)
            break;
        if (now - start > std::chrono::seconds(180))
            break;
        // Nothing legitimate takes this long: say what is still pending and where every
        // thread is, once per wait.
        static std::chrono::steady_clock::time_point reported{};
        if (now - start > std::chrono::seconds(20) && reported != start)
        {
            reported = start;
            int queued = 0, background = 0, parked = 0;
            {
                std::lock_guard lock(g_compiler.mutex);
                queued = int(g_compiler.queue.size());
                background = int(g_compiler.background.size());
                parked = int(g_compiler.parked.size());
            }
            if (!strcmp(g_waitWhat, "shader"))
                for (const CompiledShader* w : g_waitShaders)
                    if (w)
                    {
                        std::lock_guard lock(g_compiler.mutex);
                        const auto in = [&](const std::deque<CompiledShader*>& q) { return std::find(q.begin(), q.end(), w) != q.end(); };
                        Log("hang: %s %016llx state %d, %s", w->pixel ? "ps" : "vs", (unsigned long long)w->hash, int(w->state.load()),
                            g_compiler.parked.count(w) ? "parked" : in(g_compiler.background) ? "in the background queue" : in(g_compiler.queue) ? "queued" : "in no queue");
                    }
            Log("hang: waiting %.0f s on %s: done %d, lookahead pending %d (%zu items), compile jobs %d (queued %d, background %d, parked %d), "
                "pipeline builds in flight %d",
                std::chrono::duration<double>(now - start).count(), g_waitWhat, int(done()), int(lookPending), g_look.size(),
                g_compiler.jobs.load(), queued, background, parked, g_stats.busy.load());
            LogAllHostThreadStacks("renderer wait over 20 s");
        }
        if (now - start > std::chrono::milliseconds(150))
        {
            g_hold.active = true;
            announced = true;
            DrainScan(0);
            if (now - g_hold.lastPresent > std::chrono::milliseconds(33))
                HoldPresent();
        }
        Sleep(1);
    }
    if (announced)
        g_hold.active = false;
    if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2))
        g_lastLongHold = std::chrono::steady_clock::now();
    if (getenv("FM2_PERF"))
    {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (ms > 20)
            Log("perf: stall of %.0f ms on %s (blend %08X, lookahead started %u, finished %u)", ms, g_waitWhat, g_waitBlend, g_lookStarted, g_lookFinished);
    }
}

// Lookahead hooks, called from GpuLookahead on shadow register state.
void PredictBeginImpl()
{
    g_predVs = C().vsHash;
    g_predPs = C().psHash;
    g_predVsCode = C().vsCode->data();
    g_predPsCode = C().psCode->data();
    g_predVsOwn.reset(); // the command list's own copy stays valid
    g_predPsOwn.reset();
    g_predVsDwords = uint32_t(C().vsCode->size());
    g_predPsDwords = uint32_t(C().psCode->size());
}

std::vector<PipelineKey> g_seedLater; // seed pipelines waiting for a shader the game makes at run time

// Seed pipelines whose shaders the game has made since the boot: started in the background (checked
// about once a second, while it sits in menus or loads a race).
void SeedStep()
{
    static auto last = std::chrono::steady_clock::time_point{};
    if (g_seedLater.empty() || std::chrono::steady_clock::now() - last < std::chrono::seconds(1))
        return;
    last = std::chrono::steady_clock::now();
    size_t started = 0;
    std::erase_if(g_seedLater, [&](const PipelineKey& key) {
        if (g_r.pipelines.count(key))
            return true;
        const auto vs = g_r.shaders.find(key.vs), ps = g_r.shaders.find(key.ps);
        if (vs == g_r.shaders.end() || ps == g_r.shaders.end() || !vs->second->IsReady() || !ps->second->IsReady())
            return false;
        EnsurePipeline(*vs->second, *ps->second, key);
        started++;
        return true;
    });
    if (started)
        Log("seed pipelines: %zu started now their shaders exist (%zu still waiting)", started, g_seedLater.size());
}

// ---- Warm-up: rebuilds every shader/pipeline recorded in the manifest in the
// background (on this thread a few ms per frame) while the game boots and sits in menus.
void WarmupStep()
{
    DrainScan(3.0);
    SeedStep();
    static LiveSwitch off("FM2_NO_WARMUP");
    if (off || g_manifest.next >= g_manifest.pending.size())
        return;
    const auto start = std::chrono::steady_clock::now();
    int skipped = 0;
    while (g_manifest.next < g_manifest.pending.size() && g_stats.busy.load() < 12)
    {
        if (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() > 4.0)
            break;
        const PipelineKey key = g_manifest.pending[g_manifest.next];
        if (g_r.pipelines.count(key))
        {
            g_manifest.next++;
            g_stats.warmDone++;
            continue;
        }
        std::vector<uint32_t> vsCode, psCode;
        if (!Manifest::LoadShader(false, key.vs, vsCode) || !Manifest::LoadShader(true, key.ps, psCode))
        {
            g_manifest.next++;
            g_stats.warmDone++;
            continue;
        }
        const CompiledShader& vs = GetShader(key.vs, vsCode, false);
        const CompiledShader& ps = GetShader(key.ps, psCode, true);
        if (vs.state.load() == CompiledShader::Pending || ps.state.load() == CompiledShader::Pending)
        {
            // Still compiling: look further ahead instead of waiting on it.
            std::rotate(g_manifest.pending.begin() + g_manifest.next, g_manifest.pending.begin() + g_manifest.next + 1, g_manifest.pending.end());
            if (++skipped > 64)
                break;
            continue;
        }
        g_manifest.next++;
        g_stats.warmDone++;
        if (vs.IsReady() && ps.IsReady())
            EnsurePipeline(vs, ps, key);
    }
}

// ---- Overlay: shader compilation progress and the optional performance counter.
constexpr UINT kOverlayW = 520, kOverlayH = 216;
struct Overlay
{
    ComPtr<ID3D12Resource> texture;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    std::chrono::steady_clock::time_point lastRender{};
    std::string lastText;
    std::vector<uint32_t> cpuPixels;
    UINT height = kOverlayH;
    bool visible = false;
} g_overlay;

struct FpsOverlay
{
    using Clock = std::chrono::steady_clock;
    struct Sample
    {
        Clock::time_point time;
        float milliseconds;
    };
    std::deque<Sample> samples;
    Clock::time_point last{};
    bool visible = false;
    bool wasDown = false;

    void Toggle()
    {
        visible = !visible;
        samples.clear();
        last = {};
        Log("overlay: performance counter %s", visible ? "shown (10-second window)" : "hidden");
    }

    void Record(Clock::time_point now)
    {
        const bool down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        if (down && !wasDown && pid == GetCurrentProcessId())
            Toggle();
        wasDown = down;
        if (!visible)
            return;
        if (last.time_since_epoch().count())
            samples.push_back({ now, std::chrono::duration<float, std::milli>(now - last).count() });
        last = now;
        while (!samples.empty() && now - samples.front().time > std::chrono::seconds(10))
            samples.pop_front();
    }

    void AppendLines(std::vector<std::string>& lines)
    {
        if (samples.empty())
        {
            lines.push_back("FPS  collecting samples...");
            lines.push_back("1% low  --  (last 10 s, F11 hides)");
            return;
        }
        const auto now = Clock::now();
        double total = 0, currentTotal = 0, slowest = 0;
        size_t currentFrames = 0;
        std::vector<float> sorted;
        sorted.reserve(samples.size());
        for (const Sample& sample : samples)
        {
            total += sample.milliseconds;
            slowest = std::max(slowest, double(sample.milliseconds));
            sorted.push_back(sample.milliseconds);
            if (now - sample.time <= std::chrono::seconds(1))
            {
                currentTotal += sample.milliseconds;
                currentFrames++;
            }
        }
        std::sort(sorted.begin(), sorted.end(), std::greater<float>());
        const size_t lowFrames = std::max<size_t>(1, size_t(sorted.size() * 0.01));
        double lowTotal = 0;
        for (size_t i = 0; i < lowFrames; i++)
            lowTotal += sorted[i];
        char line[160];
        const double currentFps = currentFrames ? 1000.0 * currentFrames / currentTotal : 1000.0 / samples.back().milliseconds;
        snprintf(line, sizeof(line), "FPS  %.1f  Min  %.1f  Avg  %.1f", currentFps,
            1000.0 / slowest, 1000.0 * samples.size() / total);
        lines.push_back(line);
        snprintf(line, sizeof(line), "1%% low  %.1f  (last 10 s, F11 hides)", 1000.0 * lowFrames / lowTotal);
        lines.push_back(line);
    }
} g_fpsOverlay;

bool OverlayWanted(std::vector<std::string>& lines)
{
    // The FPS meter (fps_meter.h, REGPU_FPS_OVERLAY=1) shows on its own; the shader lines follow when busy.
    const bool fps = FpsMeterLines(lines);
    static LiveSwitch disabled("FM2_NO_OVERLAY");
    // (The FPS meter alone: the overlay sized for its lines.)
    auto meterOnly = [&] {
        if (fps)
            g_overlay.height = std::min<UINT>(kOverlayH, UINT(18 + lines.size() * 22));
        return fps;
    };
    if (disabled || GetSettings().hideShaderOverlay)
        return meterOnly();
    const uint64_t nowMs = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const bool recentCold = g_stats.lastColdMs.load() && nowMs - g_stats.lastColdMs.load() < 4000;
    const bool warming = g_stats.warmTotal.load() && g_stats.warmDone.load() < g_stats.warmTotal.load();
    const bool compiling = g_stats.busy.load() != 0 || recentCold || warming || g_hold.active;
    if (!compiling && !g_fpsOverlay.visible)
        return meterOnly();
    char l[160];
    lines.push_back(g_hold.active ? "FM2  preparing shaders - please wait" : compiling ? "FM2  shader compiler" : "FM2  performance");
    if (compiling)
    {
        if (g_stats.busy.load() > 0)
        {
            std::lock_guard lock(g_stats.mutex);
            const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_stats.currentSince).count();
            snprintf(l, sizeof(l), "Compiling %s  (%.1f s, %d in progress)", g_stats.current.c_str(), sec, g_stats.busy.load());
            lines.push_back(l);
        }
        else
            lines.push_back("Idle");
        snprintf(l, sizeof(l), "Shaders    %u compiled, %u from cache", g_stats.shadersBuilt.load(), g_stats.shadersCached.load());
        lines.push_back(l);
        snprintf(l, sizeof(l), "Pipelines  %u built, %u from cache", g_stats.pipelinesBuilt.load(), g_stats.pipelinesLoaded.load());
        lines.push_back(l);
        if (g_hold.active)
        {
            snprintf(l, sizeof(l), "This race  %u pipelines found, %u done, %zu waiting", g_lookStarted + uint32_t(g_look.size()), g_lookFinished, g_look.size());
            lines.push_back(l);
        }
        if (g_stats.warmTotal.load())
        {
            snprintf(l, sizeof(l), "Warm-up    %u / %u pipelines", std::min(g_stats.warmDone.load(), g_stats.warmTotal.load()), g_stats.warmTotal.load());
            lines.push_back(l);
        }
        if (g_stats.staticTotal.load())
        {
            snprintf(l, sizeof(l), "First boot %u / %u game shaders compiled", std::min(g_stats.staticDone.load(), g_stats.staticTotal.load()), g_stats.staticTotal.load());
            lines.push_back(l);
        }
    }
    if (g_fpsOverlay.visible)
        g_fpsOverlay.AppendLines(lines);
    g_overlay.height = std::min<UINT>(kOverlayH, UINT(18 + lines.size() * 22));
    return true;
}

// Renders the lines with GDI into RGBA pixels.
void RenderOverlayPixels(const std::vector<std::string>& lines, std::vector<uint32_t>& pixels)
{
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = kOverlayW;
    bi.bmiHeader.biHeight = -int(kOverlayH);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = CreateCompatibleDC(nullptr);
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    RECT all{ 0, 0, LONG(kOverlayW), LONG(kOverlayH) };
    HBRUSH bg = CreateSolidBrush(RGB(14, 16, 22)), border = CreateSolidBrush(RGB(255, 140, 0));
    FillRect(dc, &all, border);
    RECT inner{ 2, 2, LONG(kOverlayW) - 2, LONG(kOverlayH) - 2 };
    FillRect(dc, &inner, bg);
    HFONT font = CreateFontW(19, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        FIXED_PITCH | FF_MODERN, L"Consolas");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    for (size_t i = 0; i < lines.size(); i++)
    {
        SetTextColor(dc, i == 0 ? RGB(255, 170, 40) : RGB(235, 235, 235));
        TextOutA(dc, 12, 8 + int(i) * 22, lines[i].c_str(), int(lines[i].size()));
    }
    GdiFlush();
    pixels.resize(size_t(kOverlayW) * kOverlayH);
    const uint32_t* src = static_cast<const uint32_t*>(bits);
    for (size_t i = 0; i < pixels.size(); i++)
    {
        const uint32_t p = src[i]; // 0x00RRGGBB
        pixels[i] = 0xFF000000u | ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
    }
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(font);
    DeleteObject(bg);
    DeleteObject(border);
    DeleteObject(bitmap);
    DeleteDC(dc);
}

// Records the overlay upload (when its text changed) and returns the texture to
// copy onto the back buffer, or null when nothing is showing.
struct OverlayUpload
{
    ID3D12Resource* resource = nullptr;
    uint8_t* cpu = nullptr;
    UINT64 offset = 0;
};

// upload(bytes) returns staging space (resource + CPU pointer + offset) or a null resource.
ID3D12Resource* PrepareOverlayOn(ID3D12GraphicsCommandList* list, const std::function<OverlayUpload(UINT64)>& upload, bool force)
{
    std::vector<std::string> lines;
    g_overlay.visible = OverlayWanted(lines);
    if (!g_overlay.visible)
        return nullptr;
    std::string text;
    for (auto& l : lines)
        text += l + "\n";
    const auto now = std::chrono::steady_clock::now();
    const bool stale = !g_overlay.texture || (text != g_overlay.lastText && (force || now - g_overlay.lastRender > std::chrono::milliseconds(200)));
    if (stale)
    {
        if (!g_overlay.texture)
        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td{};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = kOverlayW;
            td.Height = kOverlayH;
            td.DepthOrArraySize = 1;
            td.MipLevels = 1;
            td.SampleDesc.Count = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                    IID_PPV_ARGS(&g_overlay.texture))))
                return nullptr;
            g_overlay.state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        std::vector<uint32_t> pixels;
        RenderOverlayPixels(lines, pixels);
        static LiveSwitch dumpOverlay("FM2_OVERLAY_DUMP");
        if (dumpOverlay)
        {
            std::vector<uint8_t> rgba(pixels.size() * 4);
            memcpy(rgba.data(), pixels.data(), rgba.size());
            WritePng("overlay.png", kOverlayW, kOverlayH, rgba);
        }
        const UINT pitch = kOverlayW * 4;
        const UINT alignedPitch = (pitch + 255) & ~255u;
        const OverlayUpload staging = upload(UINT64(alignedPitch) * kOverlayH);
        if (!staging.resource)
            return nullptr;
        for (UINT y = 0; y < kOverlayH; y++)
            memcpy(staging.cpu + staging.offset + UINT64(y) * alignedPitch, pixels.data() + size_t(y) * kOverlayW, pitch);
        if (g_overlay.state != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = g_overlay.texture.Get();
            b.Transition.Subresource = 0;
            b.Transition.StateBefore = g_overlay.state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = g_overlay.texture.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = staging.resource;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = staging.offset;
        src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, kOverlayW, kOverlayH, 1, alignedPitch };
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = g_overlay.texture.Get();
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        g_overlay.state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_overlay.lastText = text;
        g_overlay.lastRender = now;
    }
    return g_overlay.state == D3D12_RESOURCE_STATE_COPY_SOURCE ? g_overlay.texture.Get() : nullptr;
}

// The frame path stages through the frame's upload ring.
ID3D12Resource* PrepareOverlay()
{
    return PrepareOverlayOn(C().list->Real(), [](UINT64 bytes) {
        OverlayUpload u;
        const UINT64 offset = RingAlloc(bytes, 512);
        if (offset == ~0ull)
            return u;
        u.resource = Frame().ring.Get();
        u.cpu = Frame().ringCpu;
        u.offset = offset;
        return u;
    }, false);
}

// ---- Toast: the in-race music's "now playing" box (audio/music.cpp), bottom centre. Drawn with GDI into
// a texture sized for the largest box (only the used part is uploaded and copied), at the output's scale
// (sized for 720p). It rises in, stays, and drops away.
constexpr UINT kToastMaxW = 2400, kToastMaxH = 320;
struct Toast
{
    ComPtr<ID3D12Resource> texture;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    std::wstring lastText;
    UINT w = 0, h = 0;
} g_toast;

// Title and artist as an opaque box: an orange bar down the left, the title over the artist.
void RenderToastPixels(const std::wstring& title, const std::wstring& artist, float scale, std::vector<uint32_t>& pixels, UINT& w, UINT& h)
{
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT big = CreateFontW(int(26 * scale), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HFONT little = CreateFontW(int(19 * scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    SIZE a{}, b{};
    HGDIOBJ oldFont = SelectObject(dc, big);
    GetTextExtentPoint32W(dc, title.c_str(), int(title.size()), &a);
    SelectObject(dc, little);
    GetTextExtentPoint32W(dc, artist.c_str(), int(artist.size()), &b);
    const int bar = std::max(3, int(5 * scale)), pad = int(16 * scale), gap = int(2 * scale);
    w = std::min<UINT>(kToastMaxW, UINT(bar + pad * 2 + std::max(a.cx, b.cx)));
    h = std::min<UINT>(kToastMaxH, UINT(int(10 * scale) * 2 + a.cy + (artist.empty() ? 0 : gap + b.cy)));
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = LONG(w);
    bi.bmiHeader.biHeight = -LONG(h);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
    RECT all{ 0, 0, LONG(w), LONG(h) }, accent{ 0, 0, bar, LONG(h) };
    HBRUSH bg = CreateSolidBrush(RGB(14, 16, 22)), orange = CreateSolidBrush(RGB(255, 140, 0));
    FillRect(dc, &all, bg);
    FillRect(dc, &accent, orange);
    SetBkMode(dc, TRANSPARENT);
    const int x = bar + pad, y = int(10 * scale);
    SelectObject(dc, big);
    SetTextColor(dc, RGB(245, 245, 245));
    TextOutW(dc, x, y, title.c_str(), int(title.size()));
    SelectObject(dc, little);
    SetTextColor(dc, RGB(170, 175, 185));
    TextOutW(dc, x, y + a.cy + gap, artist.c_str(), int(artist.size()));
    GdiFlush();
    pixels.resize(size_t(w) * h);
    const uint32_t* src = static_cast<const uint32_t*>(bits);
    for (size_t i = 0; i < pixels.size(); i++)
    {
        const uint32_t p = src[i]; // 0x00RRGGBB
        pixels[i] = 0xFF000000u | ((p & 0xFF) << 16) | (p & 0xFF00) | ((p >> 16) & 0xFF);
    }
    SelectObject(dc, oldFont);
    SelectObject(dc, oldBitmap);
    DeleteObject(big);
    DeleteObject(little);
    DeleteObject(bg);
    DeleteObject(orange);
    DeleteObject(bitmap);
    DeleteDC(dc);
}


// The toast texture for this frame (uploaded through the frame's ring when its text changed) with its size and
// how far up it has risen (0..1), or null.
ID3D12Resource* PrepareToast(UINT& w, UINT& h, float& rise)
{
    std::wstring title, artist;
    float age = 0.0f;
    if (!LiveNotice(title, artist, age) && !MusicToast(title, artist, age))
        return nullptr;
    constexpr float kIn = 0.35f, kHold = 4.5f, kOut = 0.35f;
    const float t = age < kIn ? age / kIn : age < kIn + kHold ? 1.0f : 1.0f - (age - kIn - kHold) / kOut;
    if (t <= 0.0f)
        return nullptr;
    rise = 1.0f - (1.0f - t) * (1.0f - t); // eased
    const float scale = std::max(1.0f, float(OutputHeight()) / 720.0f);
    const std::wstring text = title + L"\n" + artist + L"\n" + std::to_wstring(int(scale * 100));
    if (!g_toast.texture)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = kToastMaxW;
        td.Height = kToastMaxH;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.SampleDesc.Count = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (FAILED(g_r.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&g_toast.texture))))
            return nullptr;
        g_toast.state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (text != g_toast.lastText)
    {
        std::vector<uint32_t> pixels;
        UINT tw = 0, th = 0;
        RenderToastPixels(title, artist, scale, pixels, tw, th);
        const UINT pitch = tw * 4, alignedPitch = (pitch + 255) & ~255u;
        const UINT64 offset = RingAlloc(UINT64(alignedPitch) * th, 512);
        if (offset == ~0ull)
            return nullptr;
        for (UINT y = 0; y < th; y++)
            memcpy(Frame().ringCpu + offset + UINT64(y) * alignedPitch, pixels.data() + size_t(y) * tw, pitch);
        ID3D12GraphicsCommandList* list = C().list->Real();
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = g_toast.texture.Get();
        b.Transition.Subresource = 0;
        if (g_toast.state != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            b.Transition.StateBefore = g_toast.state;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            list->ResourceBarrier(1, &b);
        }
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = g_toast.texture.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = Frame().ring.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = offset;
        src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, tw, th, 1, alignedPitch };
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        g_toast.state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_toast.lastText = text;
        g_toast.w = tw;
        g_toast.h = th;
    }
    w = g_toast.w;
    h = g_toast.h;
    return g_toast.state == D3D12_RESOURCE_STATE_COPY_SOURCE ? g_toast.texture.Get() : nullptr;
}

// Presents the last frame again with the overlay on top, on a separate command list
// (the frame's own list is mid-recording while the command processor waits).
void HoldPresent()
{
    g_hold.lastPresent = std::chrono::steady_clock::now();
    if (!g_hold.image || !g_r.device)
        return;
    if (!g_hold.list)
    {
        if (FAILED(g_r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_hold.allocator))) ||
            FAILED(g_r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_hold.allocator.Get(), nullptr, IID_PPV_ARGS(&g_hold.list))))
            return;
        g_hold.list->Close();
        const UINT64 bytes = UINT64((kOverlayW * 4 + 255) & ~255u) * kOverlayH + 1024;
        g_hold.upload = CreateBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        g_hold.upload->Map(0, nullptr, &mapped);
        g_hold.uploadCpu = static_cast<uint8_t*>(mapped);
    }
    // Everything the main queue still runs must be done before this list reuses its allocator.
    g_hold.allocator->Reset();
    g_hold.list->Reset(g_hold.allocator.Get(), nullptr);
    ID3D12Resource* overlay = PrepareOverlayOn(g_hold.list.Get(), [](UINT64) {
        OverlayUpload u;
        u.resource = g_hold.upload.Get();
        u.cpu = g_hold.uploadCpu;
        return u;
    }, true);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_hold.image.Get();
    b.Transition.Subresource = 0;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g_hold.list->ResourceBarrier(1, &b);
    const bool ok = PresenterRecordCopy(g_hold.list.Get(), g_hold.image.Get(), overlay, kOverlayW, g_overlay.height);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g_hold.list->ResourceBarrier(1, &b);
    g_hold.list->Close();
    if (!ok)
        return;
    ID3D12CommandList* lists[] = { g_hold.list.Get() };
    SubmitLists(1, lists);
    PresenterPresent();
    // Wait for it: the allocator and upload buffer are reused at the next hold.
    const UINT64 value = g_r.nextFence++;
    g_r.queue->Signal(g_r.fence.Get(), value);
    if (g_r.fence->GetCompletedValue() < value)
    {
        g_r.fence->SetEventOnCompletion(value, g_r.fenceEvent);
        WaitForSingleObject(g_r.fenceEvent, 500);
    }
}
}

// Puts a full 1280x720 RGBA8 frame (the swap chain size) on screen: the first-boot screen,
// shown before the game has drawn anything that HoldPresent could repeat.
void BootPresent(const std::vector<uint8_t>& rgba)
{
    constexpr uint32_t gw = 1280, gh = 720;
    const uint32_t w = OutputWidth(), h = OutputHeight(); // the swap chain size
    static ComPtr<ID3D12Resource> texture, upload;
    static uint8_t* uploadCpu = nullptr;
    if (!g_r.device || rgba.size() != size_t(gw) * gh * 4)
        return;
    if (!g_hold.list)
    {
        if (FAILED(g_r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_hold.allocator))) ||
            FAILED(g_r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_hold.allocator.Get(), nullptr, IID_PPV_ARGS(&g_hold.list))))
            return;
        g_hold.list->Close();
        const UINT64 bytes = UINT64((kOverlayW * 4 + 255) & ~255u) * kOverlayH + 1024;
        g_hold.upload = CreateBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        g_hold.upload->Map(0, nullptr, &mapped);
        g_hold.uploadCpu = static_cast<uint8_t*>(mapped);
    }
    if (!texture)
    {
        D3D12_HEAP_PROPERTIES heap{ D3D12_HEAP_TYPE_DEFAULT };
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        if (FAILED(g_r.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture))))
            return;
        upload = CreateBuffer(UINT64((w * 4 + 255) & ~255u) * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;
        upload->Map(0, nullptr, &mapped);
        uploadCpu = static_cast<uint8_t*>(mapped);
    }
    // Nearest-neighbour to the output size, centred at 16:9 on wider outputs with the
    // background's edge columns carried out to the sides.
    const uint32_t pitch = (w * 4 + 255) & ~255u;
    const uint32_t contentW = std::min(w, h * gw / gh), left = (w - contentW) / 2;
    for (uint32_t y = 0; y < h; y++)
    {
        const uint32_t* in = reinterpret_cast<const uint32_t*>(rgba.data()) + size_t(y * gh / h) * gw;
        uint32_t* out = reinterpret_cast<uint32_t*>(uploadCpu + size_t(y) * pitch);
        for (uint32_t x = 0; x < w; x++)
        {
            const uint32_t cx = x < left ? 0 : std::min(contentW - 1, x - left);
            out[x] = in[size_t(cx) * gw / contentW];
        }
    }
    g_hold.allocator->Reset();
    g_hold.list->Reset(g_hold.allocator.Get(), nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = texture.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = upload.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, (w * 4 + 255) & ~255u };
    g_hold.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = texture.Get();
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    g_hold.list->ResourceBarrier(1, &b);
    const bool ok = PresenterRecordCopy(g_hold.list.Get(), texture.Get());
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    g_hold.list->ResourceBarrier(1, &b);
    g_hold.list->Close();
    if (!ok)
        return;
    ID3D12CommandList* lists[] = { g_hold.list.Get() };
    SubmitLists(1, lists);
    PresenterPresent();
    const UINT64 value = g_r.nextFence++;
    g_r.queue->Signal(g_r.fence.Get(), value);
    if (g_r.fence->GetCompletedValue() < value)
    {
        g_r.fence->SetEventOnCompletion(value, g_r.fenceEvent);
        WaitForSingleObject(g_r.fenceEvent, 500);
    }
}

void RendererPredictBegin()
{
    // The lookahead only queues Direct3D 12 pipelines: nothing would ever take them off the queue on Vulkan.
    if (VulkanRendererEnabled())
        return;
    PredictBeginImpl();
}

void RendererPredictShader(uint32_t type, const uint32_t* microcodeBE, uint32_t dwords)
{
    if (VulkanRendererEnabled())
        return;
    dwords = ucode::UsedDwords(microcodeBE, dwords);
    auto& hash = type == 0 ? g_predVs : g_predPs;
    auto& code = type == 0 ? g_predVsCode : g_predPsCode;
    auto& own = type == 0 ? g_predVsOwn : g_predPsOwn;
    auto& count = type == 0 ? g_predVsDwords : g_predPsDwords;
    hash = 0;
    count = 0;
    own.reset();
    // The signal can name a shader the command processor has not loaded yet, so the
    // microcode may still be uninitialised or already reused: only predict one that decodes.
    if (!dwords || !ucode::Plausible(ucode::Parse(microcodeBE, dwords, type != 0)))
        return;
    hash = Fnv(microcodeBE, dwords * 4) ^ type;
    own = std::make_shared<std::vector<uint32_t>>(microcodeBE, microcodeBE + dwords);
    code = own->data();
    count = dwords;
}

void RendererPredictDraw(uint32_t initiator)
{
    if (VulkanRendererEnabled())
        return;
    const uint32_t edramMode = gpureg::Get(RB_MODECONTROL) & 7;
    if ((edramMode != 4 && edramMode != 5) || !g_predVs || !g_predPs || !g_predVsDwords || !g_predPsDwords)
        return;
    const uint32_t prim = initiator & 0x3F;
    const PipelineKey key = MakePipelineKey(g_predVs, g_predPs, edramMode == 5, prim != 8 && prim != 1);
    if (g_r.pipelines.count(key) || !g_lookKeys.insert(key).second)
        return;
    LookItem item{ key, nullptr, nullptr, nullptr, false };
    if (!g_r.shaders.count(g_predVs))
        item.vsCode = g_predVsOwn ? g_predVsOwn : std::make_shared<std::vector<uint32_t>>(g_predVsCode, g_predVsCode + g_predVsDwords);
    if (!g_r.shaders.count(g_predPs))
        item.psCode = g_predPsOwn ? g_predPsOwn : std::make_shared<std::vector<uint32_t>>(g_predPsCode, g_predPsCode + g_predPsDwords);
    g_look.push_back(std::move(item));
}

bool RendererCompileIdle()
{
    const uint64_t nowMs = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const bool warming = (g_stats.warmTotal.load() && g_stats.warmDone.load() < g_stats.warmTotal.load()) || g_stats.staticTotal.load();
    return g_stats.busy.load() == 0 && !warming && nowMs - g_stats.lastColdMs.load() > 2000;
}

void RendererSaveCaches()
{
    g_diskWriter.Flush();
    g_pipelineLibrary.MaybeSave(true);
#if defined(FM2_VULKAN)
    // The Vulkan backend's pipeline cache was only ever written by vk::Shutdown, which nothing in the
    // game calls - so every launch rebuilt every pipeline. Save it here, on the normal save path.
    if (VulkanRendererEnabled())
        RendererVkSavePipelineCache();
#endif
}

void RendererSetShader(uint32_t type, const uint32_t* microcodeBE, uint32_t usedDwords, uint64_t hash)
{
    FM2_VK_IF_ENABLED(RendererVkSetShader(type, microcodeBE, usedDwords, hash))
    DrawContext& c = C();
    const std::vector<uint32_t>*& code = type == 0 ? c.vsCode : c.psCode;
    // The title reloads the same shader for nearly every draw. The hash comes from words the caller just
    // compared with this load, and everything downstream goes by the hash: the same hash and size means
    // the code here is already these words. FM2_SHADER_COPY_ALWAYS=1 copies every time (A/B).
    uint64_t& current = type == 0 ? c.vsHash : c.psHash;
    if (current == hash && code->size() == usedDwords && !g_sw_FM2_SHADER_COPY_ALWAYS)
        return;
    // A shader loaded lately is still in its slot (same hash and size, same words: as above). Slots live
    // until a shader with the same index replaces them.
    if (!c.codeCache)
        c.codeCache = std::make_unique<ShaderCodeCache>();
    const bool oneSlot = g_sw_FM2_SHADER_CODE_ONE_SLOT;
    ShaderCodeCache::Slot& slot = c.codeCache->slots[type != 0][oneSlot ? 0 : (hash ^ hash >> 32) & 127];
    const bool copy = slot.hash != hash || slot.code.size() != usedDwords || oneSlot || g_sw_FM2_SHADER_COPY_ALWAYS;
    if (copy)
    {
        slot.code.assign(microcodeBE, microcodeBE + usedDwords);
        slot.hash = hash;
    }
    code = &slot.code;
    current = hash;
    if (g_shaderSetPerf)
    {
        // FM2_PERF: shader changes and the words they copied, every ~2 s (per thread: draw workers too).
        thread_local uint64_t changes = 0, copies = 0, words = 0;
        thread_local auto last = std::chrono::steady_clock::now();
        changes++;
        if (copy)
            copies++, words += usedDwords;
        if ((changes & 1023) == 0 && std::chrono::steady_clock::now() - last > std::chrono::seconds(2))
        {
            Log("perf: shader changes %llu, copied %llu (%llu dwords)", (unsigned long long)changes, (unsigned long long)copies,
                (unsigned long long)words);
            last = std::chrono::steady_clock::now();
            changes = copies = words = 0;
        }
    }
}


void RendererOnShaderLoad(uint32_t type, const uint32_t* microcodeBE, uint32_t dwords)
{
    FM2_VK_IF_ENABLED(RendererVkOnShaderLoad(type, microcodeBE, dwords))
    const uint32_t used = ucode::UsedDwords(microcodeBE, dwords);
    RendererSetShader(type, microcodeBE, used, Fnv(microcodeBE, size_t(used) * 4) ^ type);
}

namespace
{
void TraceSkip(const char* why, uint32_t initiator)
{
    const uint64_t traceFrame = TraceFrame();
    if (traceFrame && g_r.frame + 1 == traceFrame)
        Log("skip draw (%s): prim %u count %u mode %u vs %016llx ps %016llx", why, initiator & 0x3F, initiator >> 16,
            gpureg::Get(RB_MODECONTROL) & 7, (unsigned long long)C().vsHash, (unsigned long long)C().psHash);
}
}

namespace
{
// FM2_TRACE_DIRECT: in-place vertex buffers of depth-only draws, by address (see DrawImpl).
struct DirectTrace
{
    struct Entry
    {
        uint64_t frame = ~0ull, hash = 0, vs = 0;
        uint32_t bytes = 0;
    };
    std::mutex mutex;
    std::unordered_map<uint32_t, Entry> seen;
    uint32_t changed = 0, checked = 0;
} g_directTrace;

// A large vertex buffer the game rewrites from frame to frame (tyre marks): read in place, the
// game's next frame can overwrite it before the host GPU runs this one, and vertices fly off
// for a frame. It is copied while it keeps changing (ReGPU's DynamicBuffer, from PGR4's crowd).
// Checked once per frame with the sampled hash. FM2_DIRECT_DYNAMIC keeps them in place (A/B).
bool DynamicBuffer(uint32_t address, uint32_t bytes)
{
    static LiveSwitch keepDirect("FM2_DIRECT_DYNAMIC");
    if (keepDirect)
        return false;
    struct Seen
    {
        uint64_t hash = 0, frame = ~0ull, dynamicUntil = 0;
    };
    static std::mutex mutex;
    static std::unordered_map<uint64_t, Seen> seen;
    // Only draw pieces get here at once: the renderer thread on its own takes no lock.
    std::unique_lock lock(mutex, std::defer_lock);
    if (C().worker || g_sw_FM2_DYNAMIC_LOCK)
        lock.lock();
    Seen& s = seen[uint64_t(address) << 32 | bytes];
    // Hashing is the cost: a buffer that stopped changing (static geometry, most of them) is
    // checked every 16th frame, one that changes every frame.
    const bool due = s.frame == ~0ull || g_r.frame <= s.dynamicUntil || g_r.frame >= s.frame + 16;
    if (s.frame != g_r.frame && due)
    {
        const uint64_t hash = ContentHash(GuestPtr<uint8_t>(GpuPhysToGuest(address)), bytes);
        if (s.frame != ~0ull && hash != s.hash)
            s.dynamicUntil = g_r.frame + 120;
        s.hash = hash;
        s.frame = g_r.frame;
        // FM2_TRACE_DYNAMIC=1: the buffers being copied, every 600 frames.
        static LiveSwitch trace("FM2_TRACE_DYNAMIC");
        static uint64_t lastLog = 0;
        if (trace && g_r.frame >= lastLog + 600)
        {
            lastLog = g_r.frame;
            uint32_t n = 0, total = 0;
            uint64_t bytesTotal = 0;
            for (const auto& [key, e] : seen)
            {
                total++;
                if (g_r.frame <= e.dynamicUntil)
                {
                    n++;
                    bytesTotal += uint32_t(key);
                    if (n <= 12)
                        Log("dynamic: buffer %08X %u bytes", uint32_t(key >> 32), uint32_t(key));
                }
            }
            Log("dynamic: %u of %u large buffers copied, %llu KB", n, total, (unsigned long long)(bytesTotal >> 10));
        }
    }
    return g_r.frame <= s.dynamicUntil;
}

// Performance counters (FM2_PERF=1 logs them once a second).
struct Perf
{
    std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
    double drawSeconds = 0, swapSeconds = 0;
    double section[8] = {};
    double sub[8] = {}; // the constants section split up (Sub)
    std::chrono::steady_clock::time_point subMark;
    uint64_t tablesBuilt = 0, tablesReused = 0;
    std::chrono::steady_clock::time_point mark;
    uint64_t frames = 0, draws = 0, slowFrames = 0;
    double maxFrame = 0;
} g_perf;
void DrawImpl(uint32_t initiator, uint32_t dmaBase, uint32_t dmaSize);
}


// ---- Parallel draw pieces --------------------------------------------------------------
namespace
{
std::mutex g_poolMutex;

ID3D12GraphicsCommandList* AcquireList()
{
    FrameResources& f = Frame();
    std::lock_guard lock(g_poolMutex);
    if (f.poolUsed == f.pool.size())
    {
        auto& e = f.pool.emplace_back();
        Check(g_r.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&e.first)), "CreateCommandAllocator(piece)");
        Check(g_r.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, e.first.Get(), nullptr, IID_PPV_ARGS(&e.second)),
            "CreateCommandList(piece)");
    }
    else
    {
        auto& e = f.pool[f.poolUsed];
        e.first->Reset();
        e.second->Reset(e.first.Get(), nullptr);
    }
    return f.pool[f.poolUsed++].second.Get();
}

// The state every draw list starts with.
void ListPrologue(RecordedList& list)
{
    ID3D12DescriptorHeap* heaps[] = { g_r.srvHeap.Get(), g_r.samplerHeap.Get() };
    list.SetDescriptorHeaps(2, heaps);
    list.SetGraphicsRootSignature(g_r.rootSignature.Get());
    list.IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}

// Command lists closed but not yet submitted, in order. Parallel segments end the main list and add
// their pieces several dozen times a frame; submitted one segment at a time, each submission left the
// GPU idle a moment (GPU time per frame rose by a third). They are queued here and go with the next
// real submission (the frame's, or one that must reach the GPU now). FM2_NO_DEFER_LISTS=1: at once.
std::mutex g_pendingMutex;
std::vector<ID3D12CommandList*> g_pendingLists;

// Submits the queued lists, then these.
void SubmitLists(UINT n, ID3D12CommandList* const* lists)
{
    FlushAsyncFrameEnd();
    std::lock_guard lock(g_pendingMutex);
    g_pendingLists.insert(g_pendingLists.end(), lists, lists + n);
    if (!g_pendingLists.empty())
        g_r.queue->ExecuteCommandLists(UINT(g_pendingLists.size()), g_pendingLists.data());
    g_pendingLists.clear();
}

// Queues lists for the next submission (or submits them, with FM2_NO_DEFER_LISTS).
void QueueLists(UINT n, ID3D12CommandList* const* lists)
{
    static const bool now = getenv("FM2_NO_DEFER_LISTS") != nullptr;
    if (now)
        return SubmitLists(n, lists);
    FlushAsyncFrameEnd();
    std::lock_guard lock(g_pendingMutex);
    g_pendingLists.insert(g_pendingLists.end(), lists, lists + n);
}

// Ends the main list so far (queued for submission) and continues the frame in a fresh one.
void EndOcclusionQuery();

void SplitMainList()
{
    // A query must end in the list it began in.
    if (g_occlusionOpen)
        EndOcclusionQuery();
    ID3D12GraphicsCommandList* done = g_r.recorder.Real();
    done->Close();
    ID3D12CommandList* lists[] = { done };
    QueueLists(1, lists);
    g_r.recorder.Rebind(AcquireList());
    ListPrologue(g_r.recorder);
    g_drawState.Invalidate();
    SelectSurfaces(true);
}

// Waits until everything submitted to the queue so far has finished.
void WaitForQueueIdle()
{
    SubmitLists(0, nullptr); // (queued lists first: the signal follows them)
    const UINT64 value = g_r.nextFence++;
    g_r.queue->Signal(g_r.fence.Get(), value);
    if (g_r.fence->GetCompletedValue() < value)
    {
        g_r.fence->SetEventOnCompletion(value, g_r.fenceEvent);
        WaitForSingleObject(g_r.fenceEvent, 2000);
    }
}

void EndOcclusionQuery()
{
    g_occlusionOpen = false;
    C().list->EndQuery(g_occlusionHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, g_occlusionIndex);
    C().list->ResolveQueryData(g_occlusionHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, g_occlusionIndex, 1, g_occlusionReadback.Get(), UINT64(g_occlusionIndex) * 8);
    g_occlusionPending[g_r.frameIndex].push_back({ g_occlusionOrder, g_occlusionIndex });
}

// Auto-drive (hooks/autodrive.h): every third presented frame is copied to this slot's readback buffer and
// analysed when the slot comes round again (no stall).
struct DriveReadback
{
    ComPtr<ID3D12Resource> buffer;
    UINT width = 0, height = 0, pitch = 0;
    bool pending = false;
};
DriveReadback g_driveReadback[kFrames];

void FinishDriveReadback(UINT frameIndex)
{
    DriveReadback& d = g_driveReadback[frameIndex];
    if (!d.pending)
        return;
    d.pending = false;
    uint8_t* pixels = nullptr;
    if (FAILED(d.buffer->Map(0, nullptr, reinterpret_cast<void**>(&pixels))) || !pixels)
        return;
    AutodriveAnalyze(pixels, d.width, d.height, d.pitch);
    const D3D12_RANGE none{ 0, 0 };
    d.buffer->Unmap(0, &none);
}

void CaptureDriveFrame(ID3D12Resource* image, UINT width, UINT height)
{
    DriveReadback& d = g_driveReadback[g_r.frameIndex];
    d.width = width;
    d.height = height;
    d.pitch = (width * 4 + 255) & ~255u;
    const UINT64 bytes = UINT64(d.pitch) * height;
    if (!d.buffer || d.buffer->GetDesc().Width < bytes)
        d.buffer = CreateBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = d.buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, d.pitch };
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = image;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    d.pending = true;
}

// The depth around the screen centre (Photo Mode's focus reticle), written to guest memory as the
// console stores a D24FS8 copy: tiled 32-bit words, the 20e4 float depth in the top 24 bits. The
// box is copied to a readback buffer with the frame and written when that frame slot comes round
// again (a frame or two late, no stall: the full image with a wait per tile ran Photo Mode at 20 fps).
constexpr uint32_t kFocusX0 = 512, kFocusX1 = 768, kFocusY0 = 296, kFocusY1 = 424; // game pixels
struct DepthWriteback
{
    ComPtr<ID3D12Resource> buffer;
    UINT pitch = 0, hostX0 = 0, hostY0 = 0, hostW = 0, hostH = 0;
    uint32_t base = 0, width = 0, height = 0, info = 0, y0 = 0, y1 = 0;
    bool pending = false;
};
DepthWriteback g_depthWriteback[kFrames];

void FinishDepthWriteback(UINT frameIndex)
{
    DepthWriteback& w = g_depthWriteback[frameIndex];
    if (!w.pending)
        return;
    w.pending = false;
    const uint8_t* pixels = nullptr;
    if (FAILED(w.buffer->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&pixels)))) || !pixels)
        return;
    auto encode = [](float v) -> uint32_t {
        v = std::clamp(v, 0.0f, 1.0f);
        if (v < std::ldexp(1.0f, -14))
            return std::min<uint32_t>(uint32_t(std::lround(std::ldexp(double(v), 34))), 0xFFFFF); // denormal: m / 2^20 * 2^-14
        int e = 0;
        (void)std::frexp(double(v), &e); // v = f * 2^e, f in [0.5, 1)
        const int exponent = std::clamp(e - 1 + 15, 1, 15);
        const double mantissa = std::ldexp(double(v), 15 - exponent) - 1.0;
        return uint32_t(exponent) << 20 | std::min<uint32_t>(uint32_t(std::lround(mantissa * 1048576.0)), 0xFFFFF);
    };
    const uint32_t endian = w.info & 7, pitchTexels = (w.width + 31) & ~31u;
    uint8_t* guest = GuestPtr<uint8_t>(GpuPhysToGuest(w.base));
    const double sx = double(w.hostW) / double(kFocusX1 - kFocusX0), sy = double(w.hostH) / double(w.y1 - w.y0);
    for (uint32_t y = w.y0; y < w.y1; y++)
    {
        const float* line = reinterpret_cast<const float*>(pixels + size_t(std::min<double>((y - w.y0) * sy, w.hostH - 1)) * w.pitch);
        for (uint32_t x = kFocusX0; x < kFocusX1; x++)
        {
            const uint32_t word = encode(line[std::min<size_t>(size_t((x - kFocusX0) * sx), w.hostW - 1)]) << 8;
            const uint32_t stored = endian == 0 ? word : __builtin_bswap32(word);
            memcpy(guest + TextureTiledOffset(x, y, pitchTexels, 2), &stored, 4);
        }
    }
    const D3D12_RANGE none{ 0, 0 };
    w.buffer->Unmap(0, &none);
    if (auto it = g_r.resolved.find(w.base); it != g_r.resolved.end())
        NoteResolvedMemory(w.base, it->second); // our own write: not a reuse of the memory
}

void WriteDepthToGuest(uint32_t base, uint32_t width, uint32_t height, uint32_t info, const D3D12_RECT& rect)
{
    const auto it = g_r.resolved.find(base);
    if (it == g_r.resolved.end() || !it->second.resource || it->second.format != DXGI_FORMAT_R32_FLOAT || width < kFocusX1 || height < kFocusY1)
        return;
    // Only the tile that holds the box (rows of this resolve).
    const uint32_t y0 = std::max<uint32_t>(kFocusY0, uint32_t(std::max<LONG>(rect.top, 0)));
    const uint32_t y1 = std::min<uint32_t>(kFocusY1, uint32_t(std::max<LONG>(rect.bottom, 0)));
    if (y1 <= y0)
        return;
    ResolvedTexture& r = it->second;
    DepthWriteback& w = g_depthWriteback[g_r.frameIndex];
    w.hostX0 = UINT(uint64_t(kFocusX0) * r.hostWidth / width);
    w.hostW = std::max<UINT>(1, UINT(uint64_t(kFocusX1) * r.hostWidth / width) - w.hostX0);
    w.hostY0 = UINT(uint64_t(y0) * r.hostHeight / height);
    w.hostH = std::max<UINT>(1, std::min<UINT>(UINT(uint64_t(y1) * r.hostHeight / height), r.hostHeight) - w.hostY0);
    w.pitch = (w.hostW * 4 + 255) & ~255u;
    const UINT64 bytes = UINT64(w.pitch) * w.hostH;
    if (!w.buffer || w.buffer->GetDesc().Width < bytes)
        w.buffer = CreateBuffer(std::max<UINT64>(bytes, 1u << 20), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r.resource.Get();
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    C().list->ResourceBarrier(1, &bar);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = w.buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_FLOAT, w.hostW, w.hostH, 1, w.pitch };
    src.pResource = r.resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    const D3D12_BOX box{ w.hostX0, w.hostY0, 0, w.hostX0 + w.hostW, w.hostY0 + w.hostH, 1 };
    C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
    C().list->ResourceBarrier(1, &bar);
    w.base = base;
    w.width = width;
    w.height = height;
    w.info = info;
    w.y0 = y0;
    w.y1 = y1;
    w.pending = true;
    g_lastFocusFrame = g_r.frame;
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        Log("resolve: Photo Mode focus: depth around the centre written back to guest memory at %08X", base);
    }
}

uint64_t g_lastFocusFrame = ~0ull >> 1;

// Photo Mode's picture, copied with its frame and written to memory (tiled A8R8G8B8) when the
// frame slot comes round again: no stall (a wait every frame ran Photo Mode at 20 fps).
struct PhotoWriteback
{
    ComPtr<ID3D12Resource> buffer;
    UINT pitch = 0, hostW = 0, hostH = 0;
    uint32_t base = 0, width = 0, height = 0, info = 0;
    bool pending = false;
};
PhotoWriteback g_photoWriteback[kFrames];

void FinishPhotoWriteback(UINT frameIndex)
{
    PhotoWriteback& w = g_photoWriteback[frameIndex];
    if (!w.pending)
        return;
    w.pending = false;
    uint8_t* pixels = nullptr;
    if (FAILED(w.buffer->Map(0, nullptr, reinterpret_cast<void**>(&pixels))) || !pixels)
        return;
    const uint32_t endian = w.info & 7, pitchTexels = (w.width + 31) & ~31u;
    // The saver byte-swaps the words itself and reads them with no fetch swizzle: with the copy
    // swap bit set, red stays in bits 16-23 (the other way round, photos had red and blue exchanged).
    const bool swapRB = ((w.info >> 24) & 1) == 0;
    uint8_t* guest = GuestPtr<uint8_t>(GpuPhysToGuest(w.base));
    for (uint32_t y = 0; y < w.height; y++)
    {
        const uint8_t* line = pixels + size_t(y * w.hostH / w.height) * w.pitch;
        for (uint32_t x = 0; x < w.width; x++)
        {
            const uint8_t* px = line + size_t(x * w.hostW / w.width) * 4;
            const uint32_t red = swapRB ? px[2] : px[0], green = px[1], blue = swapRB ? px[0] : px[2];
            const uint32_t word = uint32_t(px[3]) << 24 | red << 16 | green << 8 | blue;
            const uint32_t stored = endian == 0 ? word : __builtin_bswap32(word);
            memcpy(guest + TextureTiledOffset(x, y, pitchTexels, 2), &stored, 4);
        }
    }
    const D3D12_RANGE none{ 0, 0 };
    w.buffer->Unmap(0, &none);
    if (auto it = g_r.resolved.find(w.base); it != g_r.resolved.end())
        NoteResolvedMemory(w.base, it->second); // our own write: not a reuse of the memory
}

void WritePhotoToGuest(uint32_t base, uint32_t width, uint32_t height, uint32_t info)
{
    const auto it = g_r.resolved.find(base);
    if (it == g_r.resolved.end() || !it->second.resource || it->second.format != DXGI_FORMAT_R8G8B8A8_UNORM)
        return;
    ResolvedTexture& r = it->second;
    PhotoWriteback& w = g_photoWriteback[g_r.frameIndex];
    w.hostW = r.hostWidth;
    w.hostH = r.hostHeight;
    w.pitch = (w.hostW * 4 + 255) & ~255u;
    const UINT64 bytes = UINT64(w.pitch) * w.hostH;
    if (!w.buffer || w.buffer->GetDesc().Width < bytes)
        w.buffer = CreateBuffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r.resource.Get();
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    C().list->ResourceBarrier(1, &bar);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = w.buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w.hostW, w.hostH, 1, w.pitch };
    src.pResource = r.resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
    C().list->ResourceBarrier(1, &bar);
    w.base = base;
    w.width = width;
    w.height = std::min(height, kHeight);
    w.info = info;
    w.pending = true;
    static bool logged = false;
    if (!logged)
    {
        logged = true;
        Log("resolve: Photo Mode picture written back to guest memory at %08X", base);
    }
}

void WriteResolveToGuest(uint32_t base, uint32_t width, uint32_t height, uint32_t info)
{
    const auto it = g_r.resolved.find(base);
    if (it == g_r.resolved.end() || !it->second.resource || it->second.format != DXGI_FORMAT_R8G8B8A8_UNORM || !width || !height)
        return;
    ResolvedTexture& r = it->second;
    // Run what has been recorded (the resolve's copy included) and let the GPU finish it.
    BeginFrameIfNeeded();
    SplitMainList();
    WaitForQueueIdle();
    const UINT pitch = (r.hostWidth * 4 + 255) & ~255u;
    ComPtr<ID3D12Resource> buffer = CreateBuffer(UINT64(pitch) * r.hostHeight, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList* list = AcquireList();
    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition.pResource = r.resource.Get();
    bar.Transition.Subresource = 0;
    bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &bar);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = buffer.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, r.hostWidth, r.hostHeight, 1, pitch };
    src.pResource = r.resource.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
    list->ResourceBarrier(1, &bar);
    list->Close();
    ID3D12CommandList* lists[] = { list };
    SubmitLists(1, lists);
    WaitForQueueIdle();
    uint8_t* pixels = nullptr;
    buffer->Map(0, nullptr, reinterpret_cast<void**>(&pixels));
    if (!pixels)
        return;
    // The surface in memory: tiled, 32-texel aligned, one A8R8G8B8 word per pixel (red and blue
    // exchanged when the copy has the swap bit; the title's fetch swizzle expects that), in the
    // byte order the copy's endian field names (2: big-endian words, 0: little-endian).
    const uint32_t endian = info & 7;
    // Everything written back here is read on the CPU (the garage thumbnail, the race livery), which
    // takes the words as they are, like the photo saver: red stays in bits 16-23 when the copy swaps
    // (written swapped, the livery's blue came out orange and red thumbnails blue).
    const bool swapRB = ((info >> 24) & 1) == 0;
    const uint32_t pitchTexels = (width + 31) & ~31u, rows = (height + 31) & ~31u;
    uint8_t* guest = GuestPtr<uint8_t>(GpuPhysToGuest(base));
    for (uint32_t y = 0; y < height; y++)
    {
        const uint8_t* line = pixels + size_t(y * r.hostHeight / height) * pitch;
        for (uint32_t x = 0; x < width; x++)
        {
            const uint8_t* px = line + size_t(x * r.hostWidth / width) * 4;
            const uint32_t red = swapRB ? px[2] : px[0], green = px[1], blue = swapRB ? px[0] : px[2], alpha = px[3];
            const uint32_t word = alpha << 24 | red << 16 | green << 8 | blue;
            uint8_t* out = guest + TextureTiledOffset(x, y, pitchTexels, 2);
            if (endian == 0)
                memcpy(out, &word, 4); // little-endian
            else
            {
                const uint32_t be = __builtin_bswap32(word);
                memcpy(out, &be, 4);
            }
        }
    }
    (void)rows;
    buffer->Unmap(0, nullptr);
    NoteResolvedMemory(base, r); // our own write: not a reuse of the memory
    Log("resolve: wrote %ux%u back to guest memory at %08X (endian %u, swap %d)", width, height, base, endian, int(swapRB));
}

struct Workers
{
    bool started = false;
    std::mutex mutex;
    std::condition_variable start, done;
    uint64_t generation = 0;
    const std::function<void(uint32_t)>* job = nullptr;
    uint32_t count = 0;
    std::atomic<uint32_t> next{ 0 }, finished{ 0 };
    std::vector<ID3D12GraphicsCommandList*> lists;
} g_workers;

// One piece on this thread, with a worker context of its own.
std::atomic<uint64_t> g_pieceNs{ 0 }, g_segmentNs{ 0 }, g_pieceCount{ 0 }, g_segmentCount{ 0 };
void TranslatePiece(DrawContext& ctx, uint32_t i)
{
    const auto t0 = std::chrono::steady_clock::now();
    ID3D12GraphicsCommandList* real = AcquireList();
    RecordedList recorder;
    recorder.Init(real, true);
    // The shader code cache survives the reset: shaders recur across pieces, and slots go by hash and size.
    std::unique_ptr<ShaderCodeCache> codeCache = std::move(ctx.codeCache);
    ctx = DrawContext{};
    ctx.codeCache = std::move(codeCache);
    ctx.list = &recorder;
    ctx.worker = true;
    DrawContext* saved = t_context;
    t_context = &ctx;
    ListPrologue(recorder);
    g_drawState.Invalidate();
    (*g_workers.job)(i);
    t_context = saved;
    real->Close();
    g_workers.lists[i] = real;
    g_pieceNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    g_pieceCount++;
}

}
HANDLE g_profiledWorker = nullptr; // FM2_PROFILE=w
namespace
{
void WorkerMain()
{
    SetThreadDescription(GetCurrentThread(), L"gpu draw piece worker");
    if (!g_profiledWorker)
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_profiledWorker, 0, FALSE, DUPLICATE_SAME_ACCESS);
    DrawContext ctx;
    uint64_t seen = 0;
    for (;;)
    {
        {
            std::unique_lock lock(g_workers.mutex);
            g_workers.start.wait(lock, [&] { return g_workers.generation != seen; });
            seen = g_workers.generation;
        }
        for (uint32_t i; (i = g_workers.next.fetch_add(1)) < g_workers.count;)
        {
            TranslatePiece(ctx, i);
            if (g_workers.finished.fetch_add(1) + 1 == g_workers.count)
            {
                std::lock_guard lock(g_workers.mutex);
                g_workers.done.notify_all();
            }
        }
    }
}
}

std::string CurrentHostStack(int maxFrames);
// Exceptions escaping a thread end the process silently: say where.
void InstallTerminateLog()
{
    static std::once_flag once;
    std::call_once(once, [] {
        std::set_terminate([] {
            std::string what = "?";
            if (auto e = std::current_exception())
                try { std::rethrow_exception(e); } catch (const std::exception& x) { what = x.what(); } catch (...) {}
            Log("CRASH: std::terminate (%s): %s", what.c_str(), CurrentHostStack(24).c_str());
            fflush(nullptr);
            std::abort();
        });
    });
}

uint32_t RendererDrawWorkers()
{
    InstallTerminateLog();
    static const uint32_t n = [] {
        const char* v = getenv("FM2_DRAW_WORKERS");
        const uint32_t hw = std::max(2u, std::thread::hardware_concurrency());
        (void)hw;
        // Off by default: measured slower than the serial path so far (per-draw cost roughly
        // doubles across threads and the command processor waits for each segment).
        return v ? std::min<uint32_t>(uint32_t(atoi(v)), hw) : 0u;
    }();
    return n;
}

bool RendererParallelReady()
{
    return RendererDrawWorkers() > 0 && g_r.ok && GameSettled() && GetSettings().upscaler == Settings::Upscaler::Off && !RendererTracing();
}

bool RendererIsResolveDraw()
{
    return (gpureg::Get(RB_MODECONTROL) & 7) == 6;
}

void RendererOcclusionBegin(uint32_t order)
{
    // Not on Vulkan: this started the whole Direct3D 12 renderer next to it (device, upload ring, vertex arena and a
    // rebuild of every pipeline in the manifest, on the CPU for minutes) for a query that never saw a draw.
    // RendererOcclusionEnd then has no result, and the game gets the fixed "visible" answer.
    if (VulkanRendererEnabled())
        return;
    if (!g_r.ok)
        Init();
    BeginFrameIfNeeded();
    if (g_occlusionFrame != g_r.frame)
    {
        g_occlusionFrame = g_r.frame;
        g_occlusionCount = 0;
    }
    if (g_occlusionOpen || g_occlusionCount >= kOcclusionPerFrame || (order != ~0u && order >= kOcclusionPerFrame))
        return;
    if (!g_occlusionHeap)
    {
        D3D12_QUERY_HEAP_DESC qd{};
        qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
        qd.Count = kOcclusionPerFrame * kFrames;
        g_r.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_occlusionHeap));
        g_occlusionReadback = CreateBuffer(8ull * kOcclusionPerFrame * kFrames, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!g_occlusionHeap || !g_occlusionReadback)
            return;
    }
    // (The heap slot is the next free one; the order is the command processor's when it gave one.)
    const UINT slot = g_occlusionCount++;
    g_occlusionOrder = order != ~0u ? order : slot;
    g_occlusionIndex = g_r.frameIndex * kOcclusionPerFrame + slot;
    C().list->BeginQuery(g_occlusionHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, g_occlusionIndex);
    g_occlusionOpen = true;
}

bool RendererOcclusionEnd(uint32_t& samples)
{
    if (!g_occlusionOpen)
        return false;
    const UINT order = g_occlusionOrder;
    EndOcclusionQuery();
    return RendererOcclusionResult(order, samples);
}

void RendererOcclusionEndRecorded()
{
    if (g_occlusionOpen)
        EndOcclusionQuery();
}

bool RendererOcclusionResult(uint32_t order, uint32_t& samples)
{
    int64_t host;
    {
        std::lock_guard lock(g_occlusionResultLock);
        if (order >= g_occlusionResult.size() || g_occlusionResult[order] < 0)
            return false;
        host = g_occlusionResult[order];
    }
    // Host samples to the console's: the output is ScaleX x ScaleY host pixels per game pixel
    // with g_msaa samples each; the guest surface has 1, 2 or 4 samples per pixel.
    const uint32_t guestMsaa = (gpureg::Get(RB_SURFACE_INFO) >> 16) & 3;
    const double perHost = double(1u << guestMsaa) / (double(ScaleX()) * double(ScaleY()) * double(g_msaa));
    samples = uint32_t(std::min(double(host) * perHost + 0.5, 4294967295.0));
    return true;
}

void RendererTrackTile(RendererTile& tile)
{
    const uint32_t mode = gpureg::Get(RB_MODECONTROL) & 7;
    if (mode != 4 && mode != 5)
        return;
    const D3D12_RECT scissor = WindowScissor();
    const uint32_t offsetReg = gpureg::Get(PA_SC_WINDOW_OFFSET);
    const int32_t wy = ((gpureg::Get(PA_SU_SC_MODE_CNTL) >> 16) & 1) ? int32_t((offsetReg >> 16) << 17) >> 17 : 0;
    const bool full = scissor.left <= 0 && scissor.top <= 0 && scissor.right >= LONG(PassWidth()) && scissor.bottom >= LONG(PassHeight());
    if (!full)
    {
        tile.originY = -wy;
        tile.rect[0] = scissor.left;
        tile.rect[1] = scissor.top;
        tile.rect[2] = scissor.right;
        tile.rect[3] = scissor.bottom;
    }
}

void RendererSetTile(const RendererTile& tile)
{
    g_tile.originY = tile.originY;
    g_tile.rect = { tile.rect[0], tile.rect[1], tile.rect[2], tile.rect[3] };
}

void RendererRunPieces(uint32_t n, const std::function<void(uint32_t)>& translate)
{
    if (!n)
        return;
    const auto segmentStart = std::chrono::steady_clock::now();
    struct Done
    {
        std::chrono::steady_clock::time_point start;
        ~Done()
        {
            g_segmentNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
            g_segmentCount++;
            static auto last = std::chrono::steady_clock::now();
            if (getenv("FM2_PERF") && std::chrono::steady_clock::now() - last > std::chrono::seconds(2))
            {
                last = std::chrono::steady_clock::now();
                Log("perf: parallel segments %llu: %.1f ms wall, %.1f ms in %llu pieces (%.2fx)", (unsigned long long)g_segmentCount.load(),
                    g_segmentNs / 1e6, g_pieceNs / 1e6, (unsigned long long)g_pieceCount.load(), double(g_pieceNs) / std::max<uint64_t>(1, g_segmentNs));
                g_segmentNs = g_pieceNs = g_pieceCount = g_segmentCount = 0;
            }
        }
    } done{ segmentStart };
    BeginFrameIfNeeded();
    SplitMainList();
    // Texture uploads of the pieces, executed before them.
    ID3D12GraphicsCommandList* prepReal = AcquireList();
    RecordedList prep;
    prep.Init(prepReal, true);
    g_prepList = &prep;
    {
        std::lock_guard lock(g_workers.mutex);
        if (!g_workers.started)
        {
            g_workers.started = true;
            // 16 MB stacks like the command processor's: shader translation and the HLSL
            // compiler can run on these threads, and they need far more than 1 MB.
            for (uint32_t i = 0; i < RendererDrawWorkers(); i++)
                if (HANDLE h = CreateThread(nullptr, 16u << 20, [](void*) -> DWORD { WorkerMain(); return 0; }, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))
                    CloseHandle(h);
        }
        g_workers.job = &translate;
        g_workers.count = n;
        g_workers.next = 0;
        g_workers.finished = 0;
        g_workers.lists.assign(n, nullptr);
        g_workers.generation++;
    }
    g_workers.start.notify_all();
    // This thread takes pieces too.
    static DrawContext ownContext;
    for (uint32_t i; (i = g_workers.next.fetch_add(1)) < n;)
    {
        TranslatePiece(ownContext, i);
        g_workers.finished.fetch_add(1);
    }
    {
        std::unique_lock lock(g_workers.mutex);
        g_workers.done.wait(lock, [] { return g_workers.finished.load() >= g_workers.count; });
    }
    g_prepList = nullptr;
    prepReal->Close();
    std::vector<ID3D12CommandList*> lists;
    lists.push_back(prepReal);
    for (ID3D12GraphicsCommandList* l : g_workers.lists)
        lists.push_back(l);
    QueueLists(UINT(lists.size()), lists.data());
}

void RendererOnDraw(uint32_t initiator, uint32_t dmaBase, uint32_t dmaSize)
{
    FM2_VK_IF_ENABLED(RendererVkOnDraw(initiator, dmaBase, dmaSize))
    if (g_gpuShaders)
        PassMark("vs %08X ps %08X", uint32_t(C().vsHash), uint32_t(C().psHash));
    if (!g_perfTiming)
    {
        DrawImpl(initiator, dmaBase, dmaSize);
        g_perf.draws++;
        g_passDraws++;
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    DrawImpl(initiator, dmaBase, dmaSize);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    g_perf.drawSeconds += seconds;
    g_frameEvents.worstDrawMs = std::max(g_frameEvents.worstDrawMs, seconds * 1000.0);
    g_perf.draws++;
    g_passDraws++;
}

namespace
{
void Section(int i)
{
    if (!g_perfTiming)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (i > 0)
    {
        const double seconds = std::chrono::duration<double>(now - g_perf.mark).count();
        g_perf.section[i - 1] += seconds;
        g_frameEvents.section[i - 1] += seconds * 1000.0;
    }
    g_perf.mark = now;
}

// The constants section split up: Sub(-1) starts it, Sub(i) adds the time since the last call to part i.
void Sub(int i)
{
    if (!g_perfTiming)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (i >= 0)
        g_perf.sub[i] += std::chrono::duration<double>(now - g_perf.subMark).count();
    g_perf.subMark = now;
}

void DrawImpl(uint32_t initiator, uint32_t dmaBase, uint32_t dmaSize)
{
    Section(0);
    g_drawSamplesResolve = false;
    t_memoOn = g_sw_FM2_CP_MEMO_STATS;
    LiveSwitch &noRender = g_sw_FM2_NO_RENDER;
    if (noRender)
        return;
    // Measurement (Hyper ceilings, not a cut): REGPU_MEASURE_SKIP_PITCH=<pitch>[,<pitch>...] skips draws into surfaces
    // of those widths, to find what a pass costs. Logged in HYPER-CHANGES.md.
    static const std::vector<uint32_t> skipPitches = [] {
        std::vector<uint32_t> v;
        for (const char* s = getenv("REGPU_MEASURE_SKIP_PITCH"); s && *s; s = strchr(s, ',') ? strchr(s, ',') + 1 : nullptr)
            v.push_back(uint32_t(atoi(s)));
        return v;
    }();
    if (!skipPitches.empty() && std::find(skipPitches.begin(), skipPitches.end(), gpureg::Get(0x2000) & 0x3FFF) != skipPitches.end())
        return;
    if (FreezeAfter())
    {
        const uint32_t si = gpureg::Get(0x2000), pitch = si & 0x3FFF;
        // Colour passes only (EDRAM mode 4): depth-only passes are shadow maps, which must follow the cars.
        static const bool freezeShadows = getenv("REGPU_HYPER_FREEZE_SHADOWS") != nullptr;
        const uint32_t mode = gpureg::Get(0x2208) & 7;
        if (pitch && pitch < kWidth / 2 && (gpureg::Get(RB_DEPTHCONTROL) & 2) && (mode == 4 || (freezeShadows && mode == 5)))
        {
            FreezeState& st = g_freeze[si];
            if (st.lastFrame != g_r.frame)
            {
                st.lastFrame = g_r.frame;
                if (++st.frames == FreezeAfter() + 1)
                    Log("hyper freeze: helper surface %08x (pitch %u) frozen", si, pitch);
            }
        }
        if (FrozenSurface(si))
            return;
    }
    // Measurement (overdraw split, breaks the picture): REGPU_MEASURE_SKIP_BLENDED=1 skips blended draws,
    // REGPU_MEASURE_SKIP_BLENDED=2 skips opaque ones (blend from RB_BLENDCONTROL0, as the pipeline key reads it).
    static const int skipBlended = getenv("REGPU_MEASURE_SKIP_BLENDED") ? atoi(getenv("REGPU_MEASURE_SKIP_BLENDED")) : 0;
    if (skipBlended)
    {
        const uint32_t bc = gpureg::Get(RB_BLENDCONTROL0);
        const bool blended = !((bc & 31) == 1 && ((bc >> 8) & 31) == 0 && ((bc >> 5) & 7) == 0);
        // 3: only true transparent effects (blended, depth test on, no depth write), the half-size-layer candidates.
        const uint32_t dcs = gpureg::Get(RB_DEPTHCONTROL);
        if (skipBlended == 3 ? blended && (dcs & 6) == 2 : skipBlended == 4 ? blended && (dcs & 6) == 6 : (skipBlended == 1) == blended)
            return;
    }
    // A draw with PA_SC_VIZ_QUERY.kill_pix_post_hi_z (bit 7) is viz query survey geometry: it only feeds
    // the hierarchical-Z visibility test of its query ID, and the hardware kills its pixels after hi-Z,
    // so it writes no colour, depth or stencil and no ZPD report counts it. Nothing here predicates
    // draws on viz queries, so a survey has nothing to feed and isn't drawn (titles may draw them with
    // debug shaders: solid boxes). From the FM4 port. FM2_VIZ_QUERY_DRAWS=1 draws them (A/B).
    static LiveSwitch vizQueryDraws("FM2_VIZ_QUERY_DRAWS");
    if (!vizQueryDraws && (gpureg::Get(0x2293 /* PA_SC_VIZ_QUERY */) >> 7 & 1))
    {
        TraceSkip("viz query survey", initiator);
        Bump(g_r.skippedThisFrame);
        return;
    }
    if (!g_r.ok)
        Init();
    const uint32_t edramMode = gpureg::Get(RB_MODECONTROL) & 7;
    if (edramMode == 6)
    {
        Resolve();
        return;
    }
    // Colour+depth (4) and depth-only (5) passes draw.
    if ((edramMode != 4 && edramMode != 5) || C().vsCode->empty() || C().psCode->empty())
    {
        TraceSkip("edram mode", initiator);
        Bump(g_r.skippedThisFrame);
        return;
    }
    {
        // A draw reached a shader we have not seen: a new race or car has loaded. Before the
        // static shader set existed this scanned guest memory for all of its shader objects
        // right away; now that set covers the game, and the 512 MB scan (~18 ms on this
        // thread) only showed as a frame spike, so once the game runs the low-priority
        // background scan is enough.
        const bool unseen = !ShaderInMap(C().vsHash) || !ShaderInMap(C().psHash);
        static auto lastScan = std::chrono::steady_clock::time_point{};
        LiveSwitch &noScan = g_sw_FM2_NO_SHADER_SCAN;
        if (unseen && !noScan)
        {
            if (g_scanKnown.count(C().vsHash) || g_scanKnown.count(C().psHash))
                g_scanPrefound++;
            else
                g_scanMissed++;
            if (!g_compiler.park.load() && std::chrono::steady_clock::now() - lastScan > std::chrono::milliseconds(300))
            {
                const auto t0 = std::chrono::steady_clock::now();
                ShaderScanNow(std::max(2u, std::thread::hardware_concurrency() / 2));
                lastScan = std::chrono::steady_clock::now();
                DrainScan(0);
                if (getenv("FM2_PERF"))
                    Log("perf: shader scan took %.0f ms, %llu shaders found in total", std::chrono::duration<double, std::milli>(lastScan - t0).count(),
                        (unsigned long long)ShaderScanTotal());
            }
        }
    }
    // A live edit of this pixel shader (PsEditAlias): this draw uses the alias, the context keeps the real hash.
    struct PsAlias
    {
        uint64_t real, realVs;
        PsAlias() : real(C().psHash), realVs(C().vsHash) { C().psHash = PsEditAlias(real); C().vsHash = PsEditAlias(realVs); }
        ~PsAlias() { C().psHash = real; C().vsHash = realVs; }
    } psAlias;
    // Test (report #92): FM2_TEST_SCAN_FIRST=1 has this thread meet each shader as a scan find first (and, in
    // GetShaderLocked, as one not in the cache, so it is parked), as when DrainScan wins the race against a loading
    // race's first draw. It hung every time before the fix (once in 13 runs without the switch: timing).
    static const bool scanFirst = getenv("FM2_TEST_SCAN_FIRST") != nullptr;
    if (scanFirst && g_compiler.park.load())
    {
        GetShader(C().vsHash, *C().vsCode, false, true);
        GetShader(C().psHash, *C().psCode, true, true);
    }
    const CompiledShader& vs = GetShader(C().vsHash, *C().vsCode, false);
    if (g_drawStats.load(std::memory_order_relaxed) == 2) // the debug server's drawstats: every draw of a frame
    {
        std::lock_guard lock(g_drawStatsMutex);
        g_drawStatsCounts[{ psAlias.realVs, psAlias.real }]++;
    }
    const CompiledShader& ps = GetShader(C().psHash, *C().psCode, true);
    Section(1);
    LiveSwitch &asyncShaders = g_sw_FM2_ASYNC_SHADERS;
    const bool shadersPending = vs.state.load(std::memory_order_acquire) == CompiledShader::Pending || ps.state.load(std::memory_order_acquire) == CompiledShader::Pending;
    g_screenPassDraw = (initiator & 0x3F) == 8 || (initiator >> 16) <= 6; // (before both skip checks)
    if (shadersPending && SkippableDraw(edramMode == 5, gpureg::Get(RB_BLENDCONTROL0)))
    {
        g_skippedPipeline++;
        return; // compiling in the background
    }
    g_waitWhat = "shader";
    g_waitBlend = gpureg::Get(RB_BLENDCONTROL0);
    if (shadersPending)
    {
        g_waitShaders[0] = &vs;
        g_waitShaders[1] = &ps;
    }
    if (!asyncShaders)
        WaitHoldingImpl([&] {
            return vs.state.load(std::memory_order_acquire) != CompiledShader::Pending && ps.state.load(std::memory_order_acquire) != CompiledShader::Pending;
        });
    if (!vs.IsReady() || !ps.IsReady())
    {
        TraceSkip(vs.state == CompiledShader::Failed || ps.state == CompiledShader::Failed ? "shader" : "compiling", initiator);
        Bump(g_r.skippedThisFrame);
        return;
    }
    // A fetch from vertex fetch constant 96 or above (index field past the 96 slots) has no
    // vertex data. With the layout baked in, such shaders failed to compile and their draws
    // were skipped; read from vfl they compile and draw garbage (black shapes on Mugello).
    for (uint32_t k : vs.info.vertexFetchConstants)
        if (k >= 96)
        {
            TraceSkip("invalid vertex fetch constant", initiator);
            Bump(g_r.skippedThisFrame);
            return;
        }
    // Triangle lists and restart-free strips read their indices on the GPU;
    // everything else is expanded here.
    const uint32_t prim = initiator & 0x3F, indexSource = (initiator >> 6) & 3, indexCount = initiator >> 16;
    const bool restartOn = (gpureg::Get(PA_SU_SC_MODE_CNTL) >> 21) & 1;
    LiveSwitch &noDirectIndex = g_sw_FM2_NO_DIRECT_INDEX;
    // With the vertex arena bound as t1 (not guest memory), indices can't be read in place: only
    // real indexed draws (the index arena) and auto-generated indices go to the GPU; the rest is
    // expanded here. (Expanding every indexed draw cost a 35 ms frame when a big mesh came into view.)
    LiveSwitch &noIndexed = g_sw_FM2_NO_INDEXED;
    const bool gpuIndex = (g_r.physical || g_vertexCacheThisFrame) && !noDirectIndex && (indexSource == 0 || indexSource == 2) &&
        (prim == 4 || prim == 13 || (prim == 6 && !restartOn));
    D3D12_INDEX_BUFFER_VIEW indexView{};
    uint32_t indexedCount = 0;
    bool indexedTried = false;
    bool directIndex = gpuIndex && g_r.physical && !g_vertexCacheThisFrame;
    if (gpuIndex && g_vertexCacheThisFrame)
    {
        if (indexSource == 2)
            directIndex = true;
        else if (!noIndexed && (prim == 4 || prim == 6))
        {
            const bool is32 = (initiator >> 11) & 1;
            const uint32_t count = std::min(indexCount, dmaSize & 0xFFFFFF);
            indexedCount = prim == 4 ? count / 3 * 3 : count;
            if (indexedCount < 3 || !GetIndexBuffer(dmaBase & 0x1FFFFFFF & ~(is32 ? 3u : 1u), count, is32, dmaSize >> 30, indexView))
                indexedCount = 0;
            indexedTried = true;
            directIndex = indexedCount != 0;
        }
    }
    const uint32_t directVertices = prim == 4 ? indexCount / 3 * 3 : prim == 13 ? indexCount / 4 * 6 : (indexCount >= 3 ? (indexCount - 2) * 3 : 0);
    IndexListEntry* indexEntry = directIndex ? nullptr : CachedIndexList(initiator, dmaBase, dmaSize);
    static const std::vector<uint32_t> noList;
    const std::vector<uint32_t>& list = indexEntry ? indexEntry->list : noList;
    if (directIndex ? directVertices == 0 : (!indexEntry || list.empty()))
    {
        TraceSkip("primitive", initiator);
        Bump(g_r.skippedThisFrame);
        return;
    }
    Section(2);
    {
        // Debug bisection: FM2_SKIP_DRAWS=a-b drops draws a..b-1 of the FM2_DUMP_FRAME frame.
        static uint32_t skipFrom = 0, skipTo = 0;
        static const bool parsed = [] { if (const char* s = getenv("FM2_SKIP_DRAWS")) sscanf(s, "%u-%u", &skipFrom, &skipTo); return true; }();
        static const uint64_t envDumpFrame = getenv("FM2_DUMP_FRAME") ? strtoull(getenv("FM2_DUMP_FRAME"), nullptr, 10) : 0;
        const uint64_t dumpFrame = g_hotkeyFrame.load(std::memory_order_relaxed) ? g_hotkeyFrame.load(std::memory_order_relaxed) : envDumpFrame; // (F12)
        (void)parsed;
        // FM2_SKIP_VS=h1,h2,...: drop those vertex shaders in the frame after the dump
        // (written to frame2.png), for an A/B pair under the same camera.
        static const std::vector<uint64_t> skipVs = [] {
            std::vector<uint64_t> v;
            for (const char* s = getenv("FM2_SKIP_VS"); s && *s;)
            {
                char* end;
                v.push_back(strtoull(s, &end, 16));
                s = *end == ',' ? end + 1 : end;
                if (end == s && *end != ',') break;
            }
            return v;
        }();
        const bool skipThis = g_r.frame == dumpFrame && std::find(skipVs.begin(), skipVs.end(), C().vsHash) != skipVs.end();
        // FM2_SWEEP="start,step,count" (with FM2_DUMP_FRAME or F12 as the first frame): frame
        // dumpFrame+i drops draws [start+i*step, start+(i+1)*step) and is written to
        // out/sweep/<i>.png, so one run compares many skips on near-identical frames.
        static uint32_t sweepStart = 0, sweepStep = 0, sweepCount = 0;
        static const bool sweepParsed = [] { if (const char* e = getenv("FM2_SWEEP")) sscanf(e, "%u,%u,%u", &sweepStart, &sweepStep, &sweepCount); return true; }();
        (void)sweepParsed;
        bool sweepSkip = false;
        if (sweepCount && dumpFrame && g_r.frame + 1 >= dumpFrame && g_r.frame + 1 < dumpFrame + sweepCount)
        {
            const uint32_t i = uint32_t(g_r.frame + 1 - dumpFrame);
            sweepSkip = g_r.drawsThisFrame >= sweepStart + i * sweepStep && g_r.drawsThisFrame < sweepStart + (i + 1) * sweepStep;
            // FM2_SWEEP_ONLY=1: the opposite: drop every draw in the whole swept range except this frame's chunk.
            if (getenv("FM2_SWEEP_ONLY"))
                sweepSkip = g_r.drawsThisFrame >= sweepStart && g_r.drawsThisFrame < sweepStart + sweepCount * sweepStep && !sweepSkip;
        }
        if (skipThis || sweepSkip || (skipTo && g_r.frame + 1 == dumpFrame && g_r.drawsThisFrame >= skipFrom && g_r.drawsThisFrame < skipTo))
        {
            Bump(g_r.drawsThisFrame);
            return;
        }
    }
    // Measurement: the pipeline section split into frame start, surface selection and the pipeline lookup.
    using SplitClock = std::chrono::steady_clock;
    const bool splitTimed = g_perfTiming && !C().worker; // (FM2_PERF only: a clock read per draw is not free)
    const auto split0 = splitTimed ? SplitClock::now() : SplitClock::time_point{};
    BeginFrameIfNeeded();
    FlushPendingUpscale();
    const auto split1 = splitTimed ? SplitClock::now() : SplitClock::time_point{};
    SelectSurfaces(false);
    const auto split2 = splitTimed ? SplitClock::now() : SplitClock::time_point{};
    if (splitTimed)
    {
        g_pipeSplit[0] += std::chrono::duration<double, std::milli>(split1 - split0).count();
        g_pipeSplit[1] += std::chrono::duration<double, std::milli>(split2 - split1).count();
    }
    // Hyper draw culling (see drawcull), decided here: after the surfaces are selected but before the pipeline lookup,
    // constants and textures, so a culled draw costs none of that CPU work. Main-view depth-tested colour draws (or every
    // pass with REGPU_HYPER_CULL_PASSES=1), outside the game's own occlusion queries. The mesh key uses the guest's
    // index address (decimation and the arena swap the host index buffer later).
    bool cullEligible = false, cullSkipLate = false;
    uint64_t cullKey = 0;
    g_cullProbe = false;
    {
        static const bool cullPasses = getenv("REGPU_HYPER_CULL_PASSES") != nullptr;
        static const bool late = getenv("REGPU_MEASURE_LATE_CULL") != nullptr; // A/B: decide at the draw call, as before
        if (drawcull::Threshold() >= 0 && (cullPasses ? (edramMode == 4 || edramMode == 5) : (edramMode == 4 && WidePass())) &&
            !g_screenPassDraw && !g_occlusionOpen && (gpureg::Get(RB_DEPTHCONTROL) & 2) && C().list == &g_r.recorder &&
            [] {
                const uint32_t bc = gpureg::Get(RB_BLENDCONTROL0);
                return HyperCullAll() || ((gpureg::Get(RB_DEPTHCONTROL) & 4) && (bc & 31) == 1 && ((bc >> 8) & 31) == 0 && ((bc >> 5) & 7) == 0);
            }())
        {
            using namespace drawcull;
            cullEligible = true;
            cullKey = Fnv(&C().vsHash, 8, Fnv(&C().psHash, 8));
            const uint64_t mesh[3] = { directIndex ? 0ull : uint64_t(dmaBase), indexCount, directIndex ? directVertices : UINT(list.size()) };
            cullKey = Fnv(mesh, sizeof(mesh), cullKey);
            if (cullPasses) { const uint32_t pass[2] = { gpureg::Get(0x2000), edramMode }; cullKey = Fnv(pass, sizeof(pass), cullKey); }
            const auto st = g_states.find(cullKey);
            const bool retest = (g_r.frame + (cullKey & 0xFF)) % Retest() == 0;
            // REGPU_HYPER_CULL_HYST=<percent>: hysteresis. A culled draw stays culled until it covers more than the
            // threshold times percent/100, so one hovering at the threshold doesn't flip every few frames.
            static const int hyst = getenv("REGPU_HYPER_CULL_HYST") ? std::max(100, atoi(getenv("REGPU_HYPER_CULL_HYST"))) : 100;
            if (st != g_states.end())
            {
                const uint64_t limit = st->second.culled ? uint64_t(Threshold()) * uint64_t(hyst) / 100 : uint64_t(Threshold());
                bool now = st->second.pixels <= limit;
                // REGPU_HYPER_CULL_PIN (on; 0 = off): a draw that comes back from being culled twice within 64 frames is
                // never culled again. The probe re-measures without depth writes, so a draw whose layers hide each other
                // counts more pixels in the probe than when really drawn: probe says big, real draw says tiny, and the
                // draw blinked 6 frames on, 6 off (Potato, the highlight on the player's car, 16 Nov 2026).
                static const bool pin = !getenv("REGPU_HYPER_CULL_PIN") || atoi(getenv("REGPU_HYPER_CULL_PIN")) != 0;
                if (pin && st->second.pinned)
                    now = false;
                else if (pin && st->second.culled && !now)
                {
                    st->second.flips = g_r.frame - st->second.lastUncull < 64 ? uint8_t(st->second.flips + 1) : uint8_t(1);
                    st->second.lastUncull = g_r.frame;
                    if (st->second.flips >= 2)
                    {
                        st->second.pinned = true;
                        g_pinned++;
                    }
                }
                st->second.culled = now;
            }
            if (!late && st != g_states.end() && st->second.culled && !retest)
            {
                g_skipped++;
                return;
            }
            cullSkipLate = late && st != g_states.end() && st->second.pixels <= uint64_t(Threshold()) && !retest;
            static const bool probe = getenv("REGPU_HYPER_CULL_PROBE") && atoi(getenv("REGPU_HYPER_CULL_PROBE")) != 0;
            g_cullProbe = probe && !late && st != g_states.end() && st->second.culled && retest;
        }
    }
    // Temporal upscaling: the main view's draws in the scene also write motion vectors (their
    // shaders' motion variants, once compiled; until then the draw has no motion).
    const bool cullable = (initiator & 0x3F) != 8 && (initiator & 0x3F) != 1;
    static LiveSwitch noMotion("FM2_NO_MOTION"); // A/B: no motion vectors (the upscaler sees a still scene)
    const bool wantMotion = g_temporal && g_scenePhase && edramMode == 4 && WidePass() && !noMotion;
    if (g_temporal && g_scenePhase)
    {
        Bump(g_tstat.draws);
        if (edramMode == 4)
            Bump(g_tstat.edram4);
        if (WidePass())
            Bump(g_tstat.widePass);
        if (wantMotion)
            Bump(g_tstat.wantMotion);
    }
    const CompiledShader* mvs = wantMotion ? MotionShader(vs) : nullptr;
    const CompiledShader* mps = wantMotion ? MotionShader(ps) : nullptr;
    bool motion = mvs && mps && mvs->IsReady() && mps->IsReady();
    if (wantMotion && !(mvs && mps))
        Bump(g_tstat.shaderMissing);
    else if (wantMotion && !motion)
        Bump(g_tstat.shaderNotReady);
    D3D12_GPU_VIRTUAL_ADDRESS motionPrevious = 0; // last frame's vertex constants of this draw (b2)
    ID3D12PipelineState* pso = motion ? GetPipeline(*mvs, *mps, false, cullable, true) : nullptr;
    if (wantMotion && motion && !pso)
        Bump(g_tstat.noPipeline);
    const CompiledShader* psUsed = nullptr; // the pixel shader drawn with, when not a motion pipeline
    if (!pso)
    {
        motion = false;
        // FM2_SPLIT_ALPHA_TEST: no alpha test for this draw (pinfo.x 7, as set below) and no alpha-to-mask:
        // the pixel shader's variant without the alpha-test kill, once it is compiled.
        psUsed = &ps;
        if (static LiveSwitch noSplit("FM2_NO_SPLIT_ALPHA_TEST"); !noSplit && ps.IsReady() && !IsPsEditAlias(C().psHash))
        {
            const uint32_t cc = gpureg::Get(RB_COLORCONTROL);
            static const bool depthAlphaTestOn = getenv("FM2_NO_DEPTH_ALPHATEST") == nullptr;
            const bool testHere = edramMode != 5 || (depthAlphaTestOn && ps.info.usedTextureSlots != 0);
            if (!(((cc >> 3) & 1) && testHere && (cc & 7) != 7) && !((cc >> 4) & 1))
            {
                const CompiledShader* k = ps.noKill;
                if (!k)
                {
                    std::lock_guard shaderLock(g_shaderMutex);
                    k = NoKillVariantOf(ps);
                }
                if (k->IsReady())
                    psUsed = k;
            }
        }
        // Hyper fetch specialisation (REGPU_HYPER_FETCHSPEC=1): the pixel shader with this draw's sampling modes as constants.
        static const bool fetchSpec = getenv("REGPU_HYPER_FETCHSPEC") && atoi(getenv("REGPU_HYPER_FETCHSPEC")) != 0;
        static const bool tailSpec = getenv("REGPU_HYPER_TAILSPEC") && atoi(getenv("REGPU_HYPER_TAILSPEC")) != 0;
        if ((fetchSpec && ps.info.usedTextureSlots) || tailSpec)
        {
            thread_local std::vector<std::array<uint32_t, 3>> sig;
            thread_local std::vector<std::pair<std::string, std::string>> subs;
            sig.clear();
            subs.clear();
            uint64_t h = 0xCBF29CE484222325ull;
            auto mix = [&](uint64_t v) { h = (h ^ v) * 0x100000001B3ull; };
            for (uint32_t m = ps.info.usedTextureSlots; m; m &= m - 1)
            {
                const uint32_t slot = uint32_t(__builtin_ctz(m));
                const TextureFetch fetch = ReadTextureFetch(slot);
                if (fetchSpec)
                {
                    const uint32_t x = FetchModeBits(fetch), cube = fetch.Dimension() == 3;
                    sig.push_back({ slot, x, cube });
                    mix(uint64_t(slot) << 40 ^ uint64_t(x) << 1 ^ cube);
                }
            }
            if (tailSpec)
            {
                const uint32_t cc = gpureg::Get(RB_COLORCONTROL), colorInfo = gpureg::Get(RB_COLOR_INFO);
                static const bool depthAlphaTestTail = getenv("FM2_NO_DEPTH_ALPHATEST") == nullptr;
                const bool alphaHere = edramMode != 5 || (depthAlphaTestTail && ps.info.usedTextureSlots != 0);
                uint32_t fx = (cc >> 3) & 1 && alphaHere ? (cc & 7) : 7;
                static const bool a2mTail = getenv("REGPU_HYPER_A2M_TEST") != nullptr;
                if (a2mTail && ((cc >> 4) & 1) && fx == 7 && edramMode != 5)
                    fx = 6;
                const uint32_t fy = (gpureg::Get(SQ_PROGRAM_CNTL) >> 18) & 1 ? (gpureg::Get(SQ_CONTEXT_MISC) >> 8) & 0xFF : 0xFF;
                static const bool noExp = getenv("FM2_NO_COLOR_EXP_BIAS") != nullptr;
                const uint32_t fw = noExp ? 0u : uint32_t(int32_t(colorInfo << 6) >> 26);
                const uint32_t fmt = (colorInfo >> 16) & 0xF;
                const uint32_t fz = !noExp && (fmt == 4 || fmt == 5) ? 8u : 0u;
                const bool ceil7e3 = fmt == 3 || fmt == 12;
                subs.emplace_back("pinfo.x", std::to_string(fx) + "u");
                subs.emplace_back("pinfo.y", std::to_string(fy) + "u");
                subs.emplace_back("pinfo.z", std::to_string(fz) + "u");
                subs.emplace_back("pinfo.w", std::to_string(fw) + "u");
                subs.emplace_back("pinfo2.w", ceil7e3 ? "31.875" : "0.0");
                mix(0x7A11ull << 48 ^ uint64_t(fx) << 40 ^ uint64_t(fy) << 24 ^ uint64_t(fz) << 16 ^ uint64_t(fw & 0xFF) << 8 ^ ceil7e3);
            }
            // (Built on the variant chosen above; which one is part of the signature, and the pipeline key's own
            // no-kill flag stays clear so a rebuild never swaps the specialised shader for another variant.)
            mix(psUsed != &ps ? 0x4E4Bull : 0);
            const CompiledShader* spec = nullptr;
            if (psUsed->IsReady() && !IsPsEditAlias(C().psHash))
            {
                std::lock_guard shaderLock(g_shaderMutex); // (the variants' map and the bytecode cache: draw workers)
                spec = FetchSpecShader(*psUsed, h, sig, subs);
            }
            if (spec)
            {
                g_fetchSalt = h | 1;
                pso = GetPipeline(vs, *spec, edramMode == 5, cullable);
                g_fetchSalt = 0;
                if (pso)
                    psUsed = nullptr; // (no plain-fetch variant on top: FM2_FETCH_VARIANTS below)
            }
        }
        if (!pso)
            pso = GetPipeline(vs, *psUsed, edramMode == 5, cullable, false, psUsed != &ps);
    }
    if (!pso)
    {
        // A shader that failed to translate or compile: the draw is lost (logged once per pair).
        if (vs.state.load() == CompiledShader::Failed || ps.state.load() == CompiledShader::Failed)
        {
            static std::mutex failedMutex;
            static std::set<std::pair<uint64_t, uint64_t>> failedSeen;
            std::lock_guard failedLock(failedMutex);
            if (failedSeen.insert({ vs.hash, ps.hash }).second)
                Log("renderer: draw dropped, vs %016llx%s ps %016llx%s", (unsigned long long)vs.hash, vs.state.load() == CompiledShader::Failed ? " (failed)" : "",
                    (unsigned long long)ps.hash, ps.state.load() == CompiledShader::Failed ? " (failed)" : "");
        }
        TraceSkip("pipeline", initiator);
        g_skippedPipeline++;
        return;
    }
    if (splitTimed)
        g_pipeSplit[2] += std::chrono::duration<double, std::milli>(SplitClock::now() - split2).count();
    // Measurement (FM2_PERF): blended main-view draws per frame by blend control, depth control (enables, write,
    // stencil) and colour mask, every 600 frames.
    if (static LiveSwitch perfBlend("FM2_PERF"); perfBlend && !C().worker && edramMode == 4 && WidePass())
    {
        const uint32_t bc = gpureg::Get(RB_BLENDCONTROL0);
        if (!((bc & 31) == 1 && ((bc >> 8) & 31) == 0 && ((bc >> 5) & 7) == 0))
        {
            static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint64_t> blends;
            static uint64_t blendStart = g_r.frame;
            blends[{ bc, gpureg::Get(RB_DEPTHCONTROL) & 0x77, gpureg::Get(RB_COLOR_MASK) & 0xF }]++;
            // Measurement: the pixel shaders of blended draws that write depth (FM2's cars), with fetch count and
            // HLSL size, every 600 frames; REGPU_MEASURE_DUMP_PS=<hash> writes that shader's HLSL to out/ps_<hash>.hlsl.
            if ((gpureg::Get(RB_DEPTHCONTROL) & 6) == 6)
            {
                static std::map<uint64_t, std::tuple<uint64_t, uint32_t, size_t>> shaders;
                static uint64_t shaderStart = g_r.frame;
                auto& e = shaders[ps.hash];
                std::get<0>(e)++;
                std::get<1>(e) = ps.info.textureFetches;
                std::get<2>(e) = ps.info.hlsl.size();
                static const uint64_t dumpPs = getenv("REGPU_MEASURE_DUMP_PS") ? strtoull(getenv("REGPU_MEASURE_DUMP_PS"), nullptr, 16) : 0;
                if (dumpPs == ps.hash)
                {
                    static bool dumped = false;
                    if (!dumped)
                    {
                        dumped = true;
                        char name[64];
                        snprintf(name, sizeof(name), "out/ps_%016llx.hlsl", (unsigned long long)ps.hash);
                        std::ofstream(name) << ps.info.hlsl;
                    }
                }
                if (g_r.frame - shaderStart >= 600)
                {
                    const double fr = double(g_r.frame - shaderStart);
                    for (const auto& [h, v] : shaders)
                        Log("perf: depth-writing blended PS %016llx: %.0f draws per frame, %u texture fetches, %zu bytes HLSL", (unsigned long long)h,
                            std::get<0>(v) / fr, std::get<1>(v), std::get<2>(v));
                    shaders.clear();
                    shaderStart = g_r.frame;
                }
            }
            if (g_r.frame - blendStart >= 600)
            {
                const double fr = double(g_r.frame - blendStart);
                for (const auto& [k, n] : blends)
                    if (n / fr >= 1)
                        Log("perf: blended draws: blend %08x depth %02x mask %x: %.0f per frame", std::get<0>(k), std::get<1>(k), std::get<2>(k), n / fr);
                blends.clear();
                blendStart = g_r.frame;
            }
        }
    }
    FrameResources& f = Frame();

    Section(3);
    Sub(-1);
    // Index list.
    UINT64 listOffset = 0;
    if (!directIndex)
    {
        if (indexEntry->frame != g_r.frame)
        {
            indexEntry->offset = RingAlloc(list.size() * 4, 16);
            if (indexEntry->offset != ~0ull)
            {
                memcpy(f.ringCpu + indexEntry->offset, list.data(), list.size() * 4);
                indexEntry->frame = g_r.frame;
            }
        }
        listOffset = indexEntry->offset;
    }
    if (listOffset == ~0ull)
    {
        TraceSkip("ring full", initiator);
        return;
    }

    // The constant blocks the shaders read (see gpu/constants.h: shared with the Vulkan backend).
    using VSConstants = gpu::VSConstants;
    using PSConstants = gpu::PSConstants;
    Sub(0);
    const UINT64 vsOffset = RingAlloc(sizeof(VSConstants)), psOffset = RingAlloc(sizeof(PSConstants));
    if (vsOffset == ~0ull || psOffset == ~0ull)
    {
        TraceSkip("ring full", initiator);
        return;
    }
    // The draw's constants are built in ordinary memory and copied to the ring in a few sequential
    // blocks just before the draw: the ring is write-combined upload memory, where scattered small
    // writes and any reads back are slow (0.86 -> 0.64 ms a frame on a Ryzen 7 5800X). Not in low
    // performance mode: on an FX-8350 the bigger block copies cost more than they saved (submit
    // 3 -> 13-19 ms). FM2_CONSTANTS_IN_RING=1 writes straight into the ring (A/B).
    LiveSwitch &inRingSwitch = g_sw_FM2_CONSTANTS_IN_RING;
    const bool inRing = inRingSwitch || GetSettings().lowPerformance;
    thread_local std::unique_ptr<VSConstants> vcStage(new VSConstants);
    thread_local std::unique_ptr<PSConstants> pcStage(new PSConstants);
    const bool staged = !inRing;
    auto* vc = staged ? vcStage.get() : reinterpret_cast<VSConstants*>(f.ringCpu + vsOffset);
    auto* pc = staged ? pcStage.get() : reinterpret_cast<PSConstants*>(f.ringCpu + psOffset);
    // The float constants go straight into the ring when nothing reads them back from the stage (from
    // ReGPU 2fd47c3): staged, they were copied a second time at the flush, up to 4 KB a draw. Traced
    // frames (logged from it) keep the stage, and so do car draws while the egg is on or car draws are
    // traced (hooks/dealer.cpp reads all of vc->c). Checked once per draw: the egg can come on mid-frame.
    // FM2_FLOATS_VIA_STAGE=1: always through the stage; FM2_CAR_FLOATS_VIA_STAGE=1: car draws always (A/B).
    LiveSwitch &traceCar = g_sw_FM2_TRACE_CAR_DRAWS;
    LiveSwitch &carViaStage = g_sw_FM2_CAR_FLOATS_VIA_STAGE;
    const bool carDraw = vs.carBody || vs.carPart;
    const bool carTrace = carDraw && traceCar;
    const bool carStage = carDraw && (carTrace || carViaStage || DealerActive());
    const bool floatsDirect = staged && !g_floatsViaStage && !carStage && !RendererTracing();
    // Consecutive draws often have the same pixel constants: a draw whose pixel block would hold the same
    // bytes as this thread's last one binds that block again instead of writing ~0.5 KB of write-combined ring.
    // The compare is in ordinary memory: the floats as the register file holds them, and each range the flush
    // puts. Not with the A/B paths that write more of the block. Only with FM2_PS_REUSE=1 (slower on the FX).
    struct PsReuse
    {
        __m128i c[256];          // the floats last seen (big-endian, register file order), for `mask`
        PSConstants rest;        // the stage's put ranges (b, l, info, info2, tinfo, tbias, forceLod) last written
        std::array<uint64_t, 4> mask{};
        uint32_t key = ~0u;      // slots | readsBools << 6 | readsLoops << 7
        const FrameResources* frame = nullptr;
        uint64_t epoch = 0;
        UINT64 offset = 0;       // the ring block holding exactly those bytes
        bool valid = false;
    };
    thread_local PsReuse* const psReuseState = new PsReuse(); // per thread for good (no unique_ptr check per draw)
    PsReuse& pr = *psReuseState;
    const uint32_t psSlotMask = ps.info.usedTextureSlots | vs.info.usedTextureSlots;
    const uint32_t psSlots = psSlotMask ? 32 - uint32_t(__builtin_clz(psSlotMask)) : 0;
    const uint32_t psReuseKey = psSlots | (ps.info.readsBools ? 64u : 0u) | (ps.info.readsLoops ? 128u : 0u);
    const bool psReuse = floatsDirect && g_sw_FM2_PS_REUSE && !g_sw_FM2_ALL_CONSTANTS && !g_sw_FM2_CONSTANTS_BY_COUNT &&
        !g_sw_FM2_ALL_BOOL_LOOP && !g_sw_FM2_FULL_CONSTANT_BLOCKS;
    const bool reuseStats = g_sw_FM2_CONSTANT_REUSE_STATS;
    bool psFloatsSame = false, psHit = false;
    {
        // Byte-swapped block copy of both constant banks (1024 dwords each).
        const __m128i swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
        // Only the constants each shader reads (the rest of the block is never read).
        const auto* src = reinterpret_cast<const __m128i*>(gpureg::File() + gpureg::AluConstants * 4);
        auto* dv = reinterpret_cast<__m128i*>(floatsDirect ? reinterpret_cast<VSConstants*>(f.ringCpu + vsOffset)->c : vc->c);
        auto* dp = reinterpret_cast<__m128i*>(floatsDirect ? reinterpret_cast<PSConstants*>(f.ringCpu + psOffset)->c : pc->c);
        LiveSwitch &allConstants = g_sw_FM2_ALL_CONSTANTS; // A/B
        const uint32_t nv = allConstants ? 256 : std::min(vs.info.constantsUsed, 256u), np = allConstants ? 256 : std::min(ps.info.constantsUsed, 256u);
        // Only the constants each shader reads, by its mask (from ReGPU 8a8bfa3). Car draws copy them
        // all while the egg is on: hooks/dealer.cpp reads the car's constants itself. FM2_CONSTANTS_BY_COUNT copies all
        // up to the highest one again (A/B).
        LiveSwitch &byCount = g_sw_FM2_CONSTANTS_BY_COUNT;
        auto copy = [&](__m128i* dst, const __m128i* from, const std::array<uint64_t, 4>& mask, uint32_t n, bool all) {
            if (all || byCount)
            {
                for (uint32_t i = 0; i < n; i++)
                    _mm_storeu_si128(dst + i, _mm_shuffle_epi8(_mm_loadu_si128(from + i), swap));
                return;
            }
            for (uint32_t w = 0; w < 4; w++)
                for (uint64_t bits = mask[w]; bits; bits &= bits - 1)
                {
                    const uint32_t i = w * 64 + uint32_t(_tzcnt_u64(bits));
                    _mm_storeu_si128(dst + i, _mm_shuffle_epi8(_mm_loadu_si128(from + i), swap));
                }
        };
        copy(dv, src, vs.info.constantMask, carStage ? 256 : nv, allConstants || carStage);
        if (reuseStats)
        {
            // (Stats only: how often the vertex floats match the last draw with the same mask, what a separate float block could reuse.)
            thread_local __m128i* const vsLast = new __m128i[256]();
            thread_local std::array<uint64_t, 4> vsLastMask{};
            __m128i d = _mm_setzero_si128();
            for (uint32_t w = 0; w < 4; w++)
                for (uint64_t bits = vs.info.constantMask[w]; bits; bits &= bits - 1)
                {
                    const uint32_t i = w * 64 + uint32_t(_tzcnt_u64(bits));
                    const __m128i v = _mm_loadu_si128(src + i);
                    d = _mm_or_si128(d, _mm_xor_si128(v, _mm_loadu_si128(vsLast + i)));
                    _mm_storeu_si128(vsLast + i, v);
                }
            g_constantReuse.draws.fetch_add(1, std::memory_order_relaxed);
            if (vsLastMask == vs.info.constantMask && _mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) == 0xFFFF)
                g_constantReuse.vsFloats.fetch_add(1, std::memory_order_relaxed);
            vsLastMask = vs.info.constantMask;
        }
        if (psReuse)
        {
            // The pixel floats against the last block's, updating the copy (it is not whole again until the flush).
            const bool sameKey = pr.valid && pr.frame == &f && pr.epoch == f.ringEpoch && pr.key == psReuseKey && pr.mask == ps.info.constantMask;
            pr.valid = false;
            __m128i d = _mm_setzero_si128();
            for (uint32_t w = 0; w < 4; w++)
                for (uint64_t bits = ps.info.constantMask[w]; bits; bits &= bits - 1)
                {
                    const uint32_t i = w * 64 + uint32_t(_tzcnt_u64(bits));
                    const __m128i v = _mm_loadu_si128(src + 256 + i);
                    d = _mm_or_si128(d, _mm_xor_si128(v, _mm_loadu_si128(pr.c + i)));
                    _mm_storeu_si128(pr.c + i, v);
                }
            psFloatsSame = sameKey && _mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) == 0xFFFF;
            pr.key = psReuseKey;
            pr.mask = ps.info.constantMask;
            if (reuseStats)
            {
                g_constantReuse.psTried.fetch_add(1, std::memory_order_relaxed);
                if (sameKey)
                    g_constantReuse.psKey.fetch_add(1, std::memory_order_relaxed);
                if (psFloatsSame)
                    g_constantReuse.psFloats.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // (Floats the same as the last block's are written at the flush only if that block can't be reused.)
        if (!psFloatsSame)
            copy(dp, src + 256, ps.info.constantMask, np, allConstants);
        if (motion)
        {
            // This draw's constants for the next frame, and last frame's for its motion. The
            // draw is known by its shaders, vertex and index data and how often it came up.
            uint64_t key = C().vsHash * 0x9E3779B97F4A7C15ull ^ C().psHash ^ (uint64_t(dmaBase) << 20) ^ initiator;
            for (uint32_t k : vs.info.vertexFetchConstants)
            {
                key = (key ^ gpureg::Get(gpureg::FetchConstants + k * 2)) * 0xFF51AFD7ED558CCDull;
                break; // the first vertex buffer is enough to tell draws apart
            }
            key ^= uint64_t(g_upscale.occurrences[key]++) * 0xC2B2AE3D27D4EB4Full;
            // Last frame's constants are still in last frame's ring (it is reused only after
            // kFrames): the draw reads them there (b2).
            auto& entry = g_upscale.constants[key];
            const uint32_t parity = g_upscale.constantsFrame & 1;
            const D3D12_GPU_VIRTUAL_ADDRESS now = f.ring->GetGPUVirtualAddress() + vsOffset;
            const bool known = entry.frame + 1 == g_upscale.constantsFrame && !g_upscale.reset;
            motionPrevious = known ? entry.address[parity ^ 1] : now;
            Bump(g_tstat.motion);
            if (known)
                Bump(g_tstat.known);
            if (g_motionUnknownFrames)
            {
                MotionUnknownStat& u = g_motionUnknown[C().vsHash];
                u.draws++;
                if (!known)
                    u.unknown++;
                u.psHash = C().psHash;
                u.vfetch = uint32_t(vs.info.vertexFetchConstants.size());
                u.dma = dmaBase;
            }
            // Camera cut detection (see Upscale::cut): the frame's first kCutSamples draws with motion.
            constexpr uint32_t kCutSamples = 48;
            if (g_upscale.cutSamples < kCutSamples && nv >= 4)
            {
                float cur[16];
                for (uint32_t i = 0; i < 4; i++)
                    _mm_storeu_ps(cur + i * 4, _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128(src + i), swap)));
                if (known && entry.firstFrame + 1 == g_upscale.constantsFrame)
                {
                    float dot = 0, a2 = 0, b2 = 0;
                    for (uint32_t i = 0; i < 16; i++)
                    {
                        dot += cur[i] * entry.first[i];
                        a2 += cur[i] * cur[i];
                        b2 += entry.first[i] * entry.first[i];
                    }
                    if (a2 > 0 && b2 > 0 && std::isfinite(dot))
                    {
                        g_upscale.cutSamples++;
                        if (dot < 0.9f * std::sqrt(a2 * b2))
                            g_upscale.cutHits++;
                    }
                }
                memcpy(entry.first, cur, sizeof(cur));
                entry.firstFrame = g_upscale.constantsFrame;
            }
            entry.address[parity] = now;
            entry.frame = g_upscale.constantsFrame;
            vc->vjitter[0] = g_upscale.jitterNdc[0];
            vc->vjitter[1] = g_upscale.jitterNdc[1];
            // Reactive scale (Upscale::reactive): draws not found in last frame are dynamic geometry. Not on the
            // first frame after a reset, when nothing is found. FM2_NO_REACTIVE=1 (live): no mask (A/B).
            static LiveSwitch noReactive("FM2_NO_REACTIVE");
            const float reactive = !known && !g_upscale.reset && !noReactive ? 0.9f : 0.0f;
            const uint32_t srcBlend = gpureg::Get(RB_BLENDCONTROL0) & 31; // 6, 7: source alpha and its inverse
            const bool byAlpha = srcBlend == 6 || srcBlend == 7;
            vc->vjitter[2] = byAlpha ? reactive : 0.0f; // by the draw's alpha
            vc->vjitter[3] = byAlpha ? 0.0f : reactive; // by its brightness
        }
    }
    Sub(1);
    // Bool and loop constants only for the shaders that read them (TranslatedShader::readsBools/readsLoops):
    // most read no bools and loops almost never, and each block was 160 bytes a draw into the
    // write-combined ring. What is skipped stays stale and is never read. FM2_ALL_BOOL_LOOP=1 (live): all, as before (A/B).
    const bool allBoolLoop = g_sw_FM2_ALL_BOOL_LOOP || g_sw_FM2_FULL_CONSTANT_BLOCKS;
    const bool vsBools = allBoolLoop || vs.info.readsBools, psBools = allBoolLoop || ps.info.readsBools;
    const bool vsLoops = allBoolLoop || vs.info.readsLoops, psLoops = allBoolLoop || ps.info.readsLoops;
    if (vsBools || psBools)
        for (uint32_t i = 0; i < 8; i++)
        {
            const uint32_t v = gpureg::Get(gpureg::BoolConstants + i);
            if (vsBools)
                vc->b[i] = v;
            if (psBools)
                pc->b[i] = v;
        }
    if (vsLoops || psLoops)
        for (uint32_t i = 0; i < 32; i++)
        {
            const uint32_t v = gpureg::Get(gpureg::LoopConstants + i);
            if (vsLoops)
                vc->l[i] = v;
            if (psLoops)
                pc->l[i] = v;
        }
    // Debug: FM2_FORCE_BOOL=<index>:<0|1> forces one boolean constant for every draw.
    if (static const char* force = getenv("FM2_FORCE_BOOL"); force)
    {
        static uint32_t index = 0, value = 0;
        static const bool parsed = sscanf(force, "%u:%u", &index, &value) == 2 && index < 256;
        if (parsed)
        {
            // Each block from its own words (a block not filled this draw holds stale ones).
            const uint32_t bit = 1u << (index & 31), w = index >> 5;
            if (vsBools)
                vc->b[w] = value ? (vc->b[w] | bit) : (vc->b[w] & ~bit);
            if (psBools)
                pc->b[w] = value ? (pc->b[w] | bit) : (pc->b[w] & ~bit);
        }
    }
    Sub(4);
    // Only the entries this shader reads are written (all four fields): clearing all 96 (1.5 KB of
    // write-combined memory a draw) was most of the vertex fetch time on an FX-8350.
    LiveSwitch &clearFetch = g_sw_FM2_CLEAR_FETCH_TABLE; // A/B
    if (clearFetch)
        memset(vc->vf, 0, sizeof(vc->vf));
    // Stable geometry (stablegeo): this draw's large buffers with a copy in the arena, and how many without.
    uint32_t stableSlots[96], stableOffsets[96], stableCount = 0, inPlaceCount = 0;
    for (uint32_t k : vs.info.vertexFetchConstants)
    {
        const uint32_t d0 = gpureg::Get(gpureg::FetchConstants + k * 2), d1 = gpureg::Get(gpureg::FetchConstants + k * 2 + 1);
        const uint32_t address = d0 & 0xFFFFFFFC, bytes = ((d1 >> 2) & 0xFFFFFF) * 4;
        // Large buffers (static geometry) are read in place; small ones may be
        // rewritten before the GPU runs this frame, so they are copied.
        LiveSwitch &noDirect = g_sw_FM2_NO_DIRECT_FETCH;
        static const uint32_t directBytes = getenv("FM2_DIRECT_FETCH_KB") ? uint32_t(atoi(getenv("FM2_DIRECT_FETCH_KB"))) * 1024u : kDirectFetchBytes;
        uint64_t stableAt = ~0ull;
        stablegeo::Entry* stable = nullptr;
        const bool large = g_r.physical && !g_vertexCacheThisFrame && !noDirect && bytes >= directBytes;
        if (large && stablegeo::g_on && !C().worker)
            stableAt = stablegeo::Find(address, bytes, stable);
        if (large && (stableAt != ~0ull || !DynamicBuffer(address, bytes)))
        {
            if (stableAt != ~0ull && stableCount < 96)
            {
                stableSlots[stableCount] = k;
                stableOffsets[stableCount++] = uint32_t(stableAt);
            }
            else
            {
                inPlaceCount++;
                if (stable)
                    stablegeo::Consider(address, bytes, *stable);
            }
            // FM2_TRACE_DIRECT=1: remember the in-place buffers of depth-only draws and check at the next
            // frame's end whether the game rewrote them (the GPU reads them later than the draw is recorded).
            LiveSwitch &traceDirect = g_sw_FM2_TRACE_DIRECT;
            if (traceDirect && edramMode == 5)
            {
                std::lock_guard lock(g_directTrace.mutex);
                auto& e = g_directTrace.seen[address];
                if (e.frame != g_r.frame)
                {
                    e.frame = g_r.frame;
                    e.bytes = bytes;
                    e.vs = C().vsHash;
                    e.hash = ContentHash(GuestPtr<uint8_t>(GpuPhysToGuest(address)), bytes);
                }
            }
            vc->vf[k][0] = address & 0x1FFFFFFF;
            vc->vf[k][1] = d1 & 3;
            vc->vf[k][2] = 1;
            vc->vf[k][3] = 0;
            continue;
        }
        if (stable)
            stable->stableSince = g_r.frame; // (being rewritten)
        // Not mapped: large buffers from the GPU's vertex arena (see VertexArena), read through t1.
        if (g_vertexCacheThisFrame && !noDirect && bytes >= directBytes)
        {
            bool arenaHit = false;
            if (const uint64_t at = VertexCache(address, bytes, arenaHit); at != ~0ull)
            {
                vc->vf[k][0] = uint32_t(at);
                vc->vf[k][1] = d1 & 3;
                vc->vf[k][2] = arenaHit ? 1 : 0;
                vc->vf[k][3] = 0;
                continue;
            }
        }
        // FM2_TRACE_MIDSIZE=1: log copied buffers of 16-64 KB that change within a frame (they must stay copied)
        LiveSwitch &traceMid = g_sw_FM2_TRACE_MIDSIZE;
        static const uint32_t traceMinBytes = traceMid ? uint32_t(atoi(getenv("FM2_TRACE_MIDSIZE"))) * 1024u : 0;
        if (traceMid && bytes >= traceMinBytes)
        {
            static std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> seen; // address -> frame, hash
            static uint32_t changed = 0, total = 0;
            const uint64_t h = ContentHash(GuestPtr<uint8_t>(GpuPhysToGuest(address)), bytes);
            auto& e = seen[address];
            total++;
            if (e.first == g_r.frame && e.second != h && changed++ < 40)
                Log("midsize: %08X %u bytes changed within frame %llu (vs %016llx)", address, bytes, (unsigned long long)g_r.frame, (unsigned long long)C().vsHash);
            static uint32_t across = 0;
            if (e.first != g_r.frame && e.first + 4 > g_r.frame && e.second != h && across++ < 60)
                Log("midsize: %08X %u bytes changed since frame %llu (vs %016llx ps %016llx)", address, bytes, (unsigned long long)e.first, (unsigned long long)C().vsHash, (unsigned long long)C().psHash);
            e = { g_r.frame, h };
        }
        Sub(2);
        const UINT64 dataOffset = UploadGuest(GpuPhysToGuest(address), bytes);
        Sub(5);
        if (dataOffset == ~0ull)
        {
            TraceSkip("ring full", initiator);
            return;
        }
        vc->vf[k][0] = uint32_t(dataOffset);
        vc->vf[k][1] = d1 & 3;
        vc->vf[k][2] = vc->vf[k][3] = 0;
    }
    Sub(2);
    // Perspective geometry in a wide pass (see ViewExtent): the game's camera already projects
    // at the wider aspect once hooks/camera_aspect.cpp widened it, so only the vertical zoom
    // for FM2_WIDE_FOV < 100 remains; otherwise the view is narrowed here (Hor+ without the
    // game's culling knowing).
    {
        // Menus on an ultrawide output are drawn as at 16:9, stretched across the width, and squeezed back
        // to 16:9 when shown (PillarFrontBuffer): every layer alike, transitions and loading screens too.
        const bool widePass = WidePass();
        if (widePass && (gpureg::Get(0x2200 /* RB_DEPTHCONTROL */) & 2)) // Z_ENABLE
            g_depthThisFrame = true;
        // On an output of exactly 16:9 every vwide below is 1 whatever the race state, so the camera
        // clock (GetTickCount64, 0.4% of the command processor) isn't read then.
        const bool each = g_sw_FM2_PASS_MATH_EACH;
        const float outWide = each ? 0.0f : OutputWide();
        const bool flat = !each && outWide == 1.0f && ViewExtent() == 1.0f;
        const bool wideView = !flat && widePass && RaceView();
        const float wide = wideView ? (each ? OutputWide() : outWide) : 1.0f;
        const float extent = wideView ? ViewExtent() : 1.0f;
        const bool gameWidened = !flat && CameraAspectWidened();
        vc->vwide[0] = gameWidened ? 1.0f : 1.0f / extent;
        // A 3D model on the HUD (the car diagram, report #52): the game scissors it to a part of the screen, unlike the
        // scene. It belongs in the centred 16:9 area with the 2D HUD; left wide it sat off to the side, cut by that scissor.
        {
            const uint32_t tl = gpureg::Get(PA_SC_WINDOW_SCISSOR_TL), br = gpureg::Get(PA_SC_WINDOW_SCISSOR_BR);
            const uint32_t left = tl & 0x7FFF, right = br & 0x7FFF;
            if (wideView && gameWidened && !g_sw_FM2_NO_HUD_SQUEEZE && (left > 0 || right < kWidth))
                vc->vwide[0] = 1.0f / wide;
        }
        vc->vwide[1] = wide / extent;
        LiveSwitch &noSqueeze = g_sw_FM2_NO_HUD_SQUEEZE; // A/B: 2D stretched with the view
        vc->vwide[2] = noSqueeze ? 1.0f : 1.0f / wide;
        vc->vwide[3] = 1; // set after the textures are bound (below)
    }
    if (!vs.info.vertexFetchLayout.empty())
        memcpy(vc->vfl, vs.info.vertexFetchLayout.data(), vs.info.vertexFetchLayout.size() * sizeof(vc->vfl[0]));
    vc->info[0] = uint32_t(listOffset);
    vc->info[1] = (initiator & 0x3F) == 1 ? 2 : 0;
    // Viewport transform in the vertex shader (see hlsl.cpp).
    vc->vscale[0] = RegFloat(PA_CL_VPORT_XSCALE);
    vc->vscale[1] = RegFloat(PA_CL_VPORT_YSCALE);
    vc->vscale[2] = RegFloat(PA_CL_VPORT_ZSCALE);
    vc->vscale[3] = 0;
    vc->voffset[3] = 0;
    // The title clears its (non-MSAA) shadow depth maps through views of the same EDRAM
    // with MSAA on: a pixel of a 4x surface covers 2x2 samples of the linear layout we
    // render in, a pixel of a 2x surface 1x2. Scale those clear rectangles to match.
    LiveSwitch &noMsaaScale = g_sw_FM2_NO_MSAA_SCALE;
    Sub(3);
    if ((initiator & 0x3F) == 8 && !ps.info.usedTextureSlots && !vs.info.usedTextureSlots)
        NoteLiveryClear();
    if (!noMsaaScale && (initiator & 0x3F) == 8 && (gpureg::Get(RB_COLOR_MASK) & 0xF) == 0 && (gpureg::Get(RB_SURFACE_INFO) & 0x3FFF) < 1000)
    {
        const uint32_t msaa = (gpureg::Get(RB_SURFACE_INFO) >> 16) & 3;
        if (msaa == 2)
            vc->vscale[3] = vc->voffset[3] = 2.0f;
        else if (msaa == 1)
        {
            vc->vscale[3] = 1.0f;
            vc->voffset[3] = 2.0f;
        }
    }
    // The same trick between two MSAA views (the paint editor clears its 2x livery composite
    // through a 4x view, 1000 pixels of it plus a 48-pixel 2x strip): texture-less rectangles
    // are scaled from their view's layout to the surface's (see g_nativeMsaa).
    else if (!noMsaaScale)
    {
        const uint32_t surface = gpureg::Get(RB_SURFACE_INFO), msaa = (surface >> 16) & 3;
        if ((initiator & 0x3F) != 8 || ps.info.usedTextureSlots || vs.info.usedTextureSlots)
        {
            SetNativeMsaa(LayoutKey(surface), msaa);
        }
        else if (TallView())
        {
            const uint32_t native = (g_tallInfo >> 16) & 3;
            vc->vscale[3] = float(MsaaAcross(msaa)) / float(MsaaAcross(native));
            vc->voffset[3] = float(MsaaDown(msaa)) / float(MsaaDown(native));
        }
        else if (const int native = ForeignNativeMsaa(); native >= 0)
        {
            vc->vscale[3] = float(MsaaAcross(msaa)) / float(MsaaAcross(uint32_t(native)));
            vc->voffset[3] = float(MsaaDown(msaa)) / float(MsaaDown(uint32_t(native)));
        }
    }
    Sub(6);
    vc->voffset[0] = RegFloat(PA_CL_VPORT_XOFFSET);
    vc->voffset[1] = RegFloat(PA_CL_VPORT_YOFFSET);
    vc->voffset[2] = RegFloat(PA_CL_VPORT_ZOFFSET);
    vc->vte[0] = gpureg::Get(PA_CL_VTE_CNTL);
    // Polygon offset (PA_SU_SC_MODE_CNTL bits 11 front, 12 back, 13 other primitives): a constant depth
    // offset, as Xenia applies it (halved for 24-bit float depth); the slope term is not applied. The
    // showroom's floor shadow is a decal drawn on the floor with an offset and a >= depth test: without
    // it the decal z-fought the floor below, black wedges popping in and out as the car turned.
    // FM2_NO_POLY_OFFSET=1 leaves it out (A/B).
    {
        LiveSwitch &noPolyOffset = g_sw_FM2_NO_POLY_OFFSET;
        const uint32_t sc = gpureg::Get(PA_SU_SC_MODE_CNTL);
        const bool tri = prim == 4 || prim == 5 || prim == 6;
        const bool enabled = tri ? (sc & (3u << 11)) != 0 : ((sc >> 13) & 1) != 0;
        float offset = 0;
        if (enabled && !noPolyOffset)
        {
            offset = (sc >> 11) & 1 ? RegFloat(0x2381) : RegFloat(0x2383);
            if ((gpureg::Get(0x2002) >> 16) & 1)
                offset *= 0.5f;
        }
        vc->vpoly[0] = offset;
        vc->vpoly[1] = vc->vpoly[2] = vc->vpoly[3] = 0;
    }
    // D3D9 pixel centres (PA_SU_VTX_CNTL bit 0 clear): every draw lands half a pixel off D3D12's, as
    // Xenia's half_pixel_offset applies (bit 16 tells the vertex shader). FM2_NO_HALF_PIXEL=1: off (A/B).
    LiveSwitch &noHalfPixel = g_sw_FM2_NO_HALF_PIXEL;
    if (!noHalfPixel && (gpureg::Get(0x2302) & 1) == 0)
        vc->vte[0] |= 1u << 16;
    vc->vte[1] = vc->vte[2] = vc->vte[3] = 0;
    // Triangle lists and restart-free strips from an index buffer: a real indexed draw.
    if (!indexedTried && directIndex && !noIndexed && indexSource == 0 && (prim == 4 || prim == 6))
    {
        const bool is32 = (initiator >> 11) & 1;
        const uint32_t available = dmaSize & 0xFFFFFF;
        const uint32_t count = std::min(indexCount, available);
        indexedCount = prim == 4 ? count / 3 * 3 : count;
        Sub(3);
        if (indexedCount < 3 || !GetIndexBuffer(dmaBase & 0x1FFFFFFF & ~(is32 ? 3u : 1u), count, is32, dmaSize >> 30, indexView))
            indexedCount = 0;
        else if (prim == 4)
            hyperdec::Apply(vs.info, dmaBase & 0x1FFFFFFF & ~(is32 ? 3u : 1u), indexedCount, is32, dmaSize >> 30, indexView, indexedCount);
        // Measurement (FM2_PERF): main-view colour draws per frame by their pixel shader's texture fetch count.
        if (static LiveSwitch perfFetch("FM2_PERF"); perfFetch && !C().worker && edramMode == 4)
        {
            static std::map<uint32_t, uint64_t> fetches;
            static uint64_t fetchStart = g_r.frame;
            fetches[std::min(ps.info.textureFetches, 12u)]++;
            if (g_r.frame - fetchStart >= 600)
            {
                std::string line;
                for (const auto& [k, n] : fetches)
                    line += " " + std::to_string(k) + (k == 12 ? "+" : "") + ":" + std::to_string(uint64_t(n / double(g_r.frame - fetchStart)));
                Log("perf: colour draws per frame by PS texture fetches (fetches:draws):%s", line.c_str());
                fetches.clear();
                fetchStart = g_r.frame;
            }
        }
        // Measurement (FM2_PERF): indexed draws per frame by primitive type and size, and their indices, every 600 frames.
        if (static LiveSwitch perfLog("FM2_PERF"); perfLog && !C().worker && indexedCount)
        {
            static std::map<std::pair<uint32_t, bool>, std::pair<uint64_t, uint64_t>> census;
            static uint64_t censusStart = g_r.frame;
            auto& c = census[{ prim, indexedCount >= 300 }];
            c.first++;
            c.second += indexedCount;
            if (g_r.frame - censusStart >= 600)
            {
                const double fr = double(g_r.frame - censusStart);
                for (const auto& [k, v] : census)
                    Log("perf: indexed draw census prim %u %s: %.0f draws, %.0fk indices per frame", k.first, k.second ? ">=300" : "<300",
                        v.first / fr, v.second / fr / 1000.0);
                census.clear();
                censusStart = g_r.frame;
            }
        }
        Sub(7);
    }
    if (indexedCount)
    {
        vc->vte[1] = 1u | 8u; // the vertex ID is the index
        vc->vte[3] = gpureg::Get(VGT_INDX_OFFSET);
    }
    else if (directIndex)
    {
        const bool is32 = (initiator >> 11) & 1;
        vc->vte[1] = 1u | (prim == 6 ? 2u : 0u) | (prim == 13 ? 64u : 0u) | (is32 ? 4u : 0u) | (indexSource == 2 ? 8u : 0u) | ((dmaSize >> 30) << 4);
        vc->vte[2] = dmaBase & 0x1FFFFFFF & ~(is32 ? 3u : 1u);
        vc->vte[3] = gpureg::Get(VGT_INDX_OFFSET);
    }
    // Every large buffer has a copy in video memory, and the shader reads no indices from guest memory: t1 is the arena.
    const bool stableDraw = stableCount && !inPlaceCount && (indexedCount || !directIndex || indexSource == 2);
    if (stableDraw)
        for (uint32_t i = 0; i < stableCount; i++)
            vc->vf[stableSlots[i]][0] = stableOffsets[i];
    if (stablegeo::g_on && !C().worker && (stableCount || inPlaceCount))
    {
        stablegeo::g_statDraws++;
        stablegeo::g_statHits += stableDraw;
    }
    // The window scissor marks a tall pass (PassHeight); this draw may be its first, so check before the
    // target size is taken (else the vertices are placed for 720 rows in a taller viewport: the career
    // menu's one-off livery downsample came out stretched 1.42x).
    PassGeometry pass = g_sw_FM2_PASS_MATH_EACH ? PassGeometry::Each() : PassGeometry::Measure();
    vc->info[2] = pass.Width();
    vc->info[3] = pass.Height();
    // Point sizes are 12.4 fixed-point radii.
    const uint32_t pointSize = gpureg::Get(PA_SU_POINT_SIZE), pointMinMax = gpureg::Get(PA_SU_POINT_MINMAX);
    vc->point[0] = float(pointSize >> 16) / 8.0f;
    vc->point[1] = float(pointSize & 0xFFFF) / 8.0f;
    vc->point[2] = float(pointMinMax & 0xFFFF) / 8.0f;
    vc->point[3] = float(pointMinMax >> 16) / 8.0f;
    // Car meshes read vsquash as their squash (the "whysthisdealer" easter egg, dealer.cpp). With the egg
    // off it stays zero (DealerCarDraw returns at once then), so only car draws with all constants (carStage) call it.
    memset(vc->vsquash, 0, sizeof(vc->vsquash));
    if (carStage)
    {
        DealerCarDraw(C().vsHash, vc->c, vc->vsquash, vs.carBody, vs.carOriginRow);
        if (carTrace)
            Log("car draw: vs %016llx ps %016llx origin %.3f %.3f %.3f %.3f x %.3f %.3f %.3f squash %d", (unsigned long long)C().vsHash, (unsigned long long)C().psHash,
                vc->c[3][0], vc->c[3][1], vc->c[3][2], vc->c[3][3], vc->c[0][0], vc->c[0][1], vc->c[0][2], int(vc->vsquash[3][3] > 0));
    }
    pc->info[1] = (gpureg::Get(SQ_PROGRAM_CNTL) >> 18) & 1 ? (gpureg::Get(SQ_CONTEXT_MISC) >> 8) & 0xFF : 0xFF;

    const uint32_t colorControl = gpureg::Get(RB_COLORCONTROL);
    // Depth-only passes (EDRAM mode 5) keep the alpha test only when the alpha comes from a texture:
    // the showroom's car shadow map has cut-out geometry that otherwise lands in it as solid blocks.
    // A pass-through alpha (an interpolator, often unwritten) is tested here but not in effect on
    // the console: the race's sun shadow map lost every caster (no car shadows, #4), and the clear
    // rectangles before it, so its depth piled up over frames (a smeared blob that moved).
    // FM2_NO_DEPTH_ALPHATEST=1 skips it in every depth-only pass.
    static const bool depthAlphaTest = getenv("FM2_NO_DEPTH_ALPHATEST") == nullptr;
    const bool alphaTestHere = edramMode != 5 || (depthAlphaTest && ps.info.usedTextureSlots != 0);
    pc->info[0] = (colorControl >> 3) & 1 && alphaTestHere ? (colorControl & 7) : 7;
    static const bool a2mTest = getenv("REGPU_HYPER_A2M_TEST") != nullptr;
    const bool a2mAsTest = a2mTest && ((colorControl >> 4) & 1) && pc->info[0] == 7 && edramMode != 5;
    if (a2mAsTest)
        pc->info[0] = 6; // alpha >= 0.5, what one-sample alpha-to-coverage keeps
    // Colour exponent bias (RB_COLOR_INFO bits 20-25, signed): the hardware scales the colour output by
    // 2^bias before it is stored and blended, in every format; the 16_16 and 16_16_16_16 targets
    // (formats 4, 5) hold -32..32 (pinfo.z bit 3). A title drawing a 16_16 shadow map with bias 5,
    // resolved with copy bias 10 and fetched with exponent -15, got every value 32x too small (from
    // the FM4 port). FM2_NO_COLOR_EXP_BIAS=1: unscaled (A/B).
    {
        static LiveSwitch noColorExpBias("FM2_NO_COLOR_EXP_BIAS");
        const uint32_t colorInfo = gpureg::Get(RB_COLOR_INFO);
        pc->info[3] = noColorExpBias ? 0u : uint32_t(int32_t(colorInfo << 6) >> 26);
        const uint32_t format = (colorInfo >> 16) & 0xF;
        pc->info[2] = !noColorExpBias && (format == 4 || format == 5) ? 8u : 0u;
    }
    pc->info2[0] = a2mAsTest ? 0.5f : RegFloat(RB_ALPHA_REF);
    pc->info2[1] = 1.0f / pass.XScale();
    pc->info2[2] = 1.0f / pass.YScale();
    // Our colour target is half float: a 7e3 surface (formats 3 and 12, the title's HDR scene)
    // saturates at 31.875, so its output is clamped to that, as the hardware does (the bloom
    // reads those values).
    const uint32_t colorFormat = (gpureg::Get(RB_COLOR_INFO) >> 16) & 0xF;
    pc->info2[3] = colorFormat == 3 || colorFormat == 12 ? 31.875f : 0.0f;
    // FM2_FORCE_LOD=<float>: force the pixel shader to sample an absolute mip level, for the
    // RADV distance-noise diagnostic. -1 (default) keeps the implicit LOD.
    static const float forceLod = getenv("FM2_FORCE_LOD") ? float(atof(getenv("FM2_FORCE_LOD"))) : -1.0f;
    pc->forceLod[0] = forceLod;
    pc->forceLod[1] = pc->forceLod[2] = pc->forceLod[3] = 0.0f;
    Sub(3);

    Section(4);
    // Textures are bindless: each one has a permanent descriptor in the heap's
    // bindless region, and the draw passes its index in the constants.
    const uint32_t usedSlots = ps.info.usedTextureSlots | vs.info.usedTextureSlots;
    {
        // Only the slots the flush copies (up to the highest used one); every used slot is written below.
        // FM2_FULL_TEXTURE_CLEAR=1: all 32, as before.
        LiveSwitch& fullClear = g_sw_FM2_FULL_TEXTURE_CLEAR;
        const size_t n = fullClear || g_sw_FM2_FULL_CONSTANT_BLOCKS ? 32 : usedSlots ? 32 - size_t(__builtin_clz(usedSlots)) : 0;
        // A wide, sparse set only clears its gaps: the loop below writes every used slot. A few low slots
        // keep the two memsets, which are cheaper than a loop. FM2_SLOT_CLEAR_ALL=1: always the memsets.
        if (n <= 8 || fullClear || g_sw_FM2_FULL_CONSTANT_BLOCKS || g_sw_FM2_SLOT_CLEAR_ALL)
        {
            memset(pc->tinfo, 0, n * sizeof(pc->tinfo[0]));
            memset(pc->tbias, 0, n * sizeof(pc->tbias[0]));
        }
        else
            for (uint32_t m = ~usedSlots & uint32_t((1ull << n) - 1); m; m &= m - 1)
            {
                const uint32_t s = uint32_t(std::countr_zero(m));
                memset(pc->tinfo[s], 0, sizeof(pc->tinfo[0]));
                memset(pc->tbias[s], 0, sizeof(pc->tbias[0]));
            }
    }
    if (g_bindingsFrame != g_r.frame || g_bindingsEpoch != g_resolveEpoch)
    {
        if (!g_bindings)
            g_bindings = std::make_unique<SlotBinding[]>(kBindingSlots); // (entries carry their frame and epoch)
        g_bindingsFrame = g_r.frame;
        g_bindingsEpoch = g_resolveEpoch;
    }
    for (uint32_t m = usedSlots; m; m &= m - 1)
    {
        const uint32_t slot = uint32_t(__builtin_ctz(m));
        const TextureFetch fetch = ReadTextureFetch(slot);
        uint64_t bindingKey = 0xCBF29CE484222325ull;
        for (uint32_t d : fetch.dwords)
            bindingKey = (bindingKey ^ d) * 0x100000001B3ull;
        SlotBinding& memo = g_bindings[(bindingKey ^ bindingKey >> 29) & (kBindingSlots - 1)];
        static const bool noSlotMemo = getenv("FM2_NO_SLOT_MEMO") != nullptr || getenv("FM2_DUMP_PS_TEXTURES") != nullptr;
        bool reuse = !noSlotMemo && memo.frame == g_r.frame && memcmp(memo.fetch, fetch.dwords, sizeof(memo.fetch)) == 0;
        if (reuse && memo.epoch != g_resolveEpoch)
        {
            // A resolve since. A plain 2D texture's binding came from this frame's GetTexture and BindlessIndex
            // maps, so it still holds unless a resolve now covers its address or the scene's upscale changed the
            // LOD bias; every resolve used to rebuild all of them. ResolvedFor last: it only runs for candidates.
            reuse = memo.resolveFree && !g_sw_FM2_BINDING_EPOCH_STRICT && !RendererTracing() && memo.lodShift == LodShift() && !ResolvedFor(fetch);
            if (reuse)
                memo.epoch = g_resolveEpoch;
            MemoStat(reuse ? t_memoStats.slotRevived : t_memoStats.slotEpochMiss);
        }
        else
            MemoStat(reuse ? t_memoStats.slotHit : t_memoStats.slotMiss);
        if (reuse)
        {
            memcpy(pc->tinfo[slot], memo.tinfo, sizeof(memo.tinfo));
            memcpy(pc->tbias[slot], memo.tbias, sizeof(memo.tbias));
            g_drawSamplesResolve |= memo.samplesResolve;
            continue;
        }
        const bool samplesBefore = g_drawSamplesResolve;
        g_drawSamplesResolve = false;
        const bool cube = fetch.Dimension() == 3;
        static const uint64_t dumpPs = getenv("FM2_DUMP_PS_TEXTURES") ? strtoull(getenv("FM2_DUMP_PS_TEXTURES"), nullptr, 16) : 0;
        if (dumpPs && C().psHash == dumpPs && !cube)
        {
            static std::set<uint32_t> dumped;
            std::vector<uint8_t> rgba;
            if (dumped.insert(fetch.Address()).second && DecodeTexture(fetch, rgba))
            {
                char name[80];
                std::filesystem::create_directories("out/tex");
                snprintf(name, sizeof(name), "out/tex/t%u_%08X_%s_%ux%u_sw%03X.png", slot, fetch.Address(), TextureFormatName(fetch.Format()), fetch.Width(),
                    fetch.Height(), fetch.Swizzle());
                WritePng(name, fetch.Width(), fetch.Height(), rgba);
            }
        }
        DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
        bool native = false;
        g_textureFailure[0] = 0;
        ID3D12Resource* texture = cube ? GetCubeTexture(fetch, format) : GetTexture(fetch, format, native);
        // Debug: FM2_NO_LIVE_CUBE=1 binds the fallback for cubes the title rendered (live reflections).
        if (LiveSwitch &noLiveCube = g_sw_FM2_NO_LIVE_CUBE; noLiveCube && cube && ResolvedFor(fetch))
            texture = nullptr;
        const uint32_t index = texture ? BindlessIndex(texture, format, cube) : (cube ? 1u : 0u);
        if (RendererTracing())
            CaptureTexture(fetch, slot, cube, texture != nullptr, index, native, g_textureFailure);
        // w: dimension (1 2D, 3 cube); bit 31 + bits 8-19: the fetch swizzle, applied in the
        // shader for textures that live on the GPU (resolves). Decoded ones are swizzled already.
        LiveSwitch &noGpuSwizzle = g_sw_FM2_NO_GPU_SWIZZLE;
        const ResolvedTexture* resolvedPtr = ResolvedFor(fetch);
        const bool onGpu = (!noGpuSwizzle && fetch.Type() == 2 && resolvedPtr != nullptr) || native;
        // Our resolved textures keep red and blue in place; when the title
        // resolved with the swap bit, its fetch swizzle expects them exchanged.
        uint32_t swizzle = fetch.Swizzle();
        if (onGpu && resolvedPtr && resolvedPtr->swapped)
            for (uint32_t c = 0; c < 4; c++)
            {
                const uint32_t sel = (swizzle >> (3 * c)) & 7;
                if (sel == 0 || sel == 2)
                    swizzle ^= (sel ^ (2 - sel)) << (3 * c);
            }
        // Built here and written once: the constants live in upload memory, which is slow to read
        // back (from ReGPU e9e5e2c).
        uint32_t ti[4]{};
        float tb[4]{};
        ti[3] = (cube ? 3 : 1) | (onGpu ? (1u << 31) | (swizzle << 8) : 0);
        // Clamp X and Y (dword 0 bits 10-12, 13-15): 0 wrap, 1 mirrored repeat, 2 and up clamp,
        // the odd ones mirrored once first. Filter: dword 3 bits 19-20 (mag): 0 point. With only one
        // axis clamped (kerbs: clamped across, repeating along) the wrapping sampler is used and the
        // shader clamps that axis (bits 18, 19). The shader mirrors first (bits 20, 21 repeat; 22, 23
        // once): the telemetry's car diagram draws its symmetric parts mirrored, which clamped smeared
        // the edge column across the other half (report #26). A mirrored axis is still clamped after
        // the fold: wrapped, the filter blended the opposite edge in, a line down menu images.
        ti[0] = FetchModeBits(fetch);
        // A temporal upscaler's scene (below output resolution): mips biased sharper by log2 of the scale
        // (-0.58 at 67%), as upscalers ask, so the upscaled image keeps the output's texture detail (from
        // ReGPU 5924641 / the FM4 port). FSR 1 is left as shipped. FM2_NO_LOD_BIAS=1 (live): the fetch's bias alone.
        const float lodShift = LodShift();
        tb[0] = fetch.LodBias() + lodShift;
        memcpy(&tb[1], &index, 4);
        // A resolved texture is as wide as the pitch it was resolved with; the fetch
        // constant may declare a narrower image inside it (e.g. 163 of 192 columns):
        // the shader scales UVs so 0..1 spans the declared image, not the padding.
        tb[2] = tb[3] = 1.0f;
        if (onGpu && resolvedPtr && !cube && resolvedPtr->width && resolvedPtr->height && resolvedPtr->resource)
        {
            tb[2] = std::min(1.0f, float(fetch.Width()) / float(resolvedPtr->width));
            tb[3] = std::min(1.0f, float(fetch.Height()) / float(resolvedPtr->height));
        }
        ti[1] = fetch.Width();
        ti[2] = fetch.Height();
        memcpy(memo.fetch, fetch.dwords, sizeof(memo.fetch));
        memo.frame = g_r.frame;
        memo.epoch = g_resolveEpoch;
        memcpy(memo.tinfo, ti, sizeof(memo.tinfo));
        memcpy(memo.tbias, tb, sizeof(memo.tbias));
        memcpy(pc->tinfo[slot], ti, sizeof(ti));
        memcpy(pc->tbias[slot], tb, sizeof(tb));
        memo.samplesResolve = g_drawSamplesResolve;
        // Revivable after a resolve (above) on two assumptions: only Resolve() bumps g_resolveEpoch, and
        // GetTexture's non-resolve path depends only on per-frame state (its FrameMap, the texture checks).
        memo.resolveFree = !cube && texture && !resolvedPtr && !memo.samplesResolve && !RendererTracing();
        memo.lodShift = lodShift;
        g_drawSamplesResolve |= samplesBefore;
    }
    if (t_memoOn && t_memoFlushFrame != g_r.frame)
    {
        // Once a frame each thread adds its counts in; the renderer thread logs the sums.
        t_memoFlushFrame = g_r.frame;
        uint64_t v[kMemoStatCount];
        memcpy(v, &t_memoStats, sizeof(v));
        for (size_t i = 0; i < kMemoStatCount; i++)
            g_memoTotals[i].fetch_add(v[i], std::memory_order_relaxed);
        t_memoStats = {};
        static uint64_t statsFrame = 0; // (renderer thread only)
        if (!C().worker && g_r.frame >= statsFrame + 600)
        {
            statsFrame = g_r.frame;
            uint64_t s[kMemoStatCount];
            for (size_t i = 0; i < kMemoStatCount; i++)
                s[i] = g_memoTotals[i].exchange(0, std::memory_order_relaxed);
            Log("memo: shaders %llu hit %llu missed, pipelines %llu/%llu, fetch variants %llu/%llu, slots %llu hit %llu revived %llu rebuilt "
                "after a resolve %llu new",
                (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3], (unsigned long long)s[4],
                (unsigned long long)s[5], (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[8], (unsigned long long)s[9]);
        }
    }
    // HUD and menus sample ordinary textures; full-screen layers sample resolved targets
    // and must keep spanning the width (squeezing them warped the image outside 16:9).
    vc->vwide[3] = g_drawSamplesResolve ? 0.0f : 1.0f;
    HudlessNoteDraw(g_drawSamplesResolve);

    Section(5);
    // Viewport. The viewport transform happens in the vertex shader; D3D maps 1:1.
    // Tiled passes shift each draw into EDRAM by the window offset. We render in screen
    // space, so tiled draws stay unshifted. The title's rectangle draws (depth resets)
    // reset the window offset to zero and use tile-relative coordinates instead:
    // those land in the current tile, so shift them by the tile's origin.
    D3D12_RECT scissor = pass.Window();
    float shiftY = 0;
    {
        const uint32_t offsetReg = gpureg::Get(PA_SC_WINDOW_OFFSET);
        const int32_t wy = ((gpureg::Get(PA_SU_SC_MODE_CNTL) >> 16) & 1) ? int32_t((offsetReg >> 16) << 17) >> 17 : 0;
        const bool full = scissor.left <= 0 && scissor.top <= 0 && scissor.right >= LONG(pass.Width()) && scissor.bottom >= LONG(pass.Height());
        if (!full)
        {
            g_tile.originY = -wy;
            g_tile.rect = scissor;
            g_tile.surface = gpureg::Get(RB_SURFACE_INFO);
        }
        // Only draws on the tiled pass's own surface are tile-relative: Photo Mode draws its
        // depth-of-field composite once, full-screen, into another view of the same EDRAM after
        // the 4x scene's three tiles, and clipped to the last tile it covered only the bottom
        // third (the rest of the picture was black).
        // Another MSAA view of the tiled surface itself (the paint editor's stencil clears) is still
        // tile-relative.
        else if (g_tile.originY != 0 && (g_tile.surface == ~0u || g_tile.surface == gpureg::Get(RB_SURFACE_INFO) || (!g_noForeignTile && ForeignNativeMsaa() >= 0)))
        {
            shiftY = float(g_tile.originY + wy);
            scissor.left = std::max(scissor.left, g_tile.rect.left);
            scissor.top = std::max(scissor.top, g_tile.rect.top);
            scissor.right = std::min(scissor.right, g_tile.rect.right);
            scissor.bottom = std::min(scissor.bottom, g_tile.rect.bottom);
        }
    }
    const D3D12_VIEWPORT vp{ 0, shiftY * pass.YScale(), float(pass.Width()) * pass.XScale(), float(pass.Height()) * pass.YScale(), 0, 1 };
    if (scissor.right <= scissor.left || scissor.bottom <= scissor.top)
    {
        TraceSkip("empty scissor", initiator);
        Bump(g_r.skippedThisFrame);
        return;
    }
    D3D12_RECT hostScissor = pass.Host(scissor);
    // A scissor narrower than the screen in a wide pass clips 2D content (the track map),
    // which the vertex shader keeps in the centred 16:9 area: map it the same way. Not for
    // screen layers (post-processing done in halves would leave a seam), nor menus (drawn stretched, see vwide).
    if (pass.IsWide() && pass.WideScale() != pass.YScale() && !g_drawSamplesResolve && RaceView() && (scissor.left > 0 || scissor.right < LONG(kWidth)))
    {
        const double centre = kWidth * pass.WideScale() / 2.0, s = pass.YScale();
        hostScissor.left = LONG(std::lround(centre + (scissor.left - double(kWidth) / 2) * s));
        hostScissor.right = LONG(std::lround(centre + (scissor.right - double(kWidth) / 2) * s));
    }
    DrawState& ds = g_drawState;
    if (memcmp(&ds.viewport, &vp, sizeof(vp)) != 0)
    {
        ds.viewport = vp;
        C().list->RSSetViewports(1, &vp);
    }
    if (memcmp(&ds.scissor, &hostScissor, sizeof(hostScissor)) != 0)
    {
        ds.scissor = hostScissor;
        C().list->RSSetScissorRects(1, &hostScissor);
    }
    if (const uint32_t ref = gpureg::Get(RB_STENCILREFMASK) & 0xFF; ref != ds.stencilRef)
    {
        ds.stencilRef = ref;
        C().list->OMSetStencilRef(ref);
    }
    {
        // RB_BLEND_RED..ALPHA: the constant colour for blend factors 12-15.
        const float factor[4] = { RegFloat(0x2105), RegFloat(0x2106), RegFloat(0x2107), RegFloat(0x2108) };
        if (memcmp(ds.blendFactor, factor, sizeof(factor)) != 0)
        {
            memcpy(ds.blendFactor, factor, sizeof(factor));
            C().list->OMSetBlendFactor(factor);
        }
    }
    if (motion != ds.motionRoot)
    {
        // Motion pipelines have their own root signature; switching clears the root arguments.
        ds.motionRoot = motion;
        C().list->SetGraphicsRootSignature(motion ? g_r.motionRootSignature.Get() : g_r.rootSignature.Get());
        ds.table2 = ds.table3 = D3D12_GPU_DESCRIPTOR_HANDLE{};
    }
    if (motion != ds.motionTargets)
    {
        ds.motionTargets = motion;
        const D3D12_CPU_DESCRIPTOR_HANDLE targets[3] = { C().rtv, g_upscale.motionRtv, g_upscale.reactiveRtv };
        C().list->OMSetRenderTargets(motion ? 3 : 1, targets, FALSE, &C().dsv);
    }
    // FM2_FETCH_VARIANTS (FetchVariant): the slots whose fetch constant is plain this draw (pc->tinfo/tbias as just
    // filled in), and the pixel shader's variant for them once it is compiled and its pipeline built.
    if (static LiveSwitch noFetchVariants("FM2_NO_FETCH_VARIANTS"); !noFetchVariants && psUsed && pso && psUsed->IsReady() && !IsPsEditAlias(C().psHash))
    {
        uint32_t plain = 0;
        for (uint32_t m = psUsed->info.usedTextureSlots; m; m &= m - 1)
        {
            const uint32_t slot = uint32_t(std::countr_zero(m));
            const uint32_t* ti = pc->tinfo[slot];
            const float* tb = pc->tbias[slot];
            // 2D; no exponent adjust (x bits 8-13), border/clamp/mirror (16-23); identity or no swizzle; whole image.
            if ((ti[3] & 0xFFu) != 3 && !(ti[0] & 0x00FF3F00u) && (!(ti[3] >> 31) || ((ti[3] >> 8) & 0xFFFu) == 0x688u) && tb[2] == 1.0f && tb[3] == 1.0f)
                plain |= 1u << slot;
        }
        if (plain)
        {
            // (A per-thread memo: the shared map needs g_shaderMutex, which every draw taking cost CPU-bound frames.)
            thread_local std::unordered_map<uint64_t, const CompiledShader*> memo;
            // In front, a direct-mapped copy (memo entries are written once, never changed).
            struct RecentVariant
            {
                uint64_t id = 0;
                const CompiledShader* f = nullptr;
                bool used = false;
            };
            thread_local RecentVariant recentVariants[64];
            const uint64_t id = psUsed->cacheKey * 0x9E3779B97F4A7C15ull ^ plain;
            RecentVariant& hot = recentVariants[size_t(id * 0x9E3779B97F4A7C15ull >> 58)];
            const CompiledShader* f;
            if (hot.used && hot.id == id && !g_sw_FM2_VARIANT_MAP_ONLY)
            {
                MemoStat(t_memoStats.variantHit);
                f = hot.f;
            }
            else
            {
                MemoStat(t_memoStats.variantMiss);
                if (auto it = memo.find(id); it != memo.end())
                    f = it->second;
                else
                {
                    std::lock_guard shaderLock(g_shaderMutex);
                    f = memo[id] = FetchVariantOf(*psUsed, plain);
                }
                hot = { id, f, true };
            }
            if (f && f->IsReady())
                if (ID3D12PipelineState* fp = GetPipeline(vs, *f, edramMode == 5, cullable, false, psUsed != &ps, plain))
                    pso = fp;
        }
    }
    // Hyper REGPU_HYPER_LEAN_FETCH=1 (lossless): when none of the pixel shader's 2D textures mirror, clamp to border,
    // clamp one axis, sit inside a wider resolve, adjust the exponent or swizzle, draw with a variant whose fetch
    // helper leaves those run-time checks out (see LeanFetchAlias). Its pipeline is used once compiled.
    static const int leanMode = !getenv("FM2_FORCE_LOD") ? HyperLeanFetch() : 0;
    if (leanMode >= 2 && !motion && ps.info.usedTextureSlots && edramMode == 4 && WidePass() && GameSettled())
    {
        static uint64_t nAll = 0, nUsed = 0;
        nAll++;
        const uint64_t real = C().psHash;
        if (const uint64_t lean = BakedFetchAlias(real, ps.info.usedTextureSlots, pc->tinfo, pc->tbias, leanMode == 3 && !g_screenPassDraw))
        {
            const CompiledShader& lps = GetShader(lean, *C().psCode, true);
            if (lps.IsReady())
            {
                C().psHash = lean;
                if (ID3D12PipelineState* p = GetPipeline(vs, lps, edramMode == 5, cullable))
                    pso = p, nUsed++;
                C().psHash = real;
            }
        }
        if (nAll % 200000 == 0)
            Log("hyper: baked fetch %llu of %llu textured draws drawn baked, %zu variants", (unsigned long long)nUsed, (unsigned long long)nAll, g_bakedFetch.size());
    }
    if (leanMode == 1 && !motion && ps.info.usedTextureSlots && edramMode == 4 && WidePass() && GameSettled())
    {
        bool plain = true;
        for (uint32_t m = ps.info.usedTextureSlots; m && plain; m &= m - 1)
        {
            const uint32_t slot = uint32_t(std::countr_zero(m));
            const uint32_t* ti = pc->tinfo[slot];
            const float* tb = pc->tbias[slot];
            if ((ti[3] & 0xFFu) == 3)
                continue; // cube maps take their own path, unchanged
            plain = (ti[0] & 0xFFFF00u) == 0 && (!(ti[3] >> 31) || ((ti[3] >> 8) & 0xFFFu) == 0x688u) && tb[2] == 1.0f && tb[3] == 1.0f;
        }
        static uint64_t nAll = 0, nPlain = 0, nUsed = 0, why[4] = {};
        nAll++;
        if (!plain)
            for (uint32_t m = ps.info.usedTextureSlots; m; m &= m - 1)
            {
                const uint32_t* ti = pc->tinfo[std::countr_zero(m)];
                const float* tb = pc->tbias[std::countr_zero(m)];
                if ((ti[3] & 0xFFu) == 3) continue;
                if (ti[0] & 0xFF0000u) why[0]++;
                if (ti[0] & 0x3F00u) why[1]++;
                if ((ti[3] >> 31) && ((ti[3] >> 8) & 0xFFFu) != 0x688u) why[2]++;
                if (tb[2] != 1.0f || tb[3] != 1.0f) why[3]++;
            }
        if (nAll % 200000 == 0)
            Log("hyper: lean fetch %llu of %llu textured draws plain, %llu drawn lean; slots blocked by mode bits %llu, exponent %llu, swizzle %llu, resolve scale %llu",
                (unsigned long long)nPlain, (unsigned long long)nAll, (unsigned long long)nUsed, (unsigned long long)why[0], (unsigned long long)why[1],
                (unsigned long long)why[2], (unsigned long long)why[3]);
        if (plain)
        {
            nPlain++;
            const uint64_t real = C().psHash, lean = LeanFetchAlias(real);
            const CompiledShader& lps = GetShader(lean, *C().psCode, true);
            if (lps.IsReady())
            {
                C().psHash = lean;
                if (ID3D12PipelineState* p = GetPipeline(vs, lps, edramMode == 5, cullable))
                    pso = p, nUsed++;
                C().psHash = real;
            }
        }
    }
    if (pso != ds.pso)
    {
        ds.pso = pso;
        const auto t0 = g_perfTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        C().list->SetPipelineState(pso);
        if (g_perfTiming)
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ms > 1.0)
                Log("perf: SetPipelineState took %.1f ms (vs %016llx ps %016llx)", ms, (unsigned long long)C().vsHash, (unsigned long long)C().psHash);
        }
    }
    if (staged)
    {
        // Float constants up to the highest one the shader reads (all for carStage car draws, which the
        // dealer hook reads), then everything after them, each in one go.
        LiveSwitch &allConstantsFlush = g_sw_FM2_ALL_CONSTANTS;
        const size_t nv = allConstantsFlush || carStage ? 256 : std::min(vs.info.constantsUsed, 256u);
        const size_t np = allConstantsFlush ? 256 : std::min(ps.info.constantsUsed, 256u);
        uint8_t* rv = f.ringCpu + vsOffset;
        uint8_t* rp = f.ringCpu + psOffset;
        if (!floatsDirect)
        {
            memcpy(rv, vc->c, nv * 16);
            memcpy(rp, pc->c, np * 16);
        }
        // Read once: the reuse below and the puts must agree.
        const bool fullBlocks = g_sw_FM2_FULL_CONSTANT_BLOCKS;
        const bool psBlockReuse = psReuse && !fullBlocks && !allBoolLoop;
        if (psBlockReuse)
        {
            // Each range the puts below write, against the last block's (the key fixes which ranges). With
            // different floats no hit is possible, so the ranges are only kept, not compared.
            const auto* stage = reinterpret_cast<const uint8_t*>(pc);
            auto* kept = reinterpret_cast<uint8_t*>(&pr.rest);
            const size_t ranges[6][2] = {
                { offsetof(PSConstants, b), psBools ? offsetof(PSConstants, l) : offsetof(PSConstants, b) },
                { offsetof(PSConstants, l), psLoops ? offsetof(PSConstants, info) : offsetof(PSConstants, l) },
                { offsetof(PSConstants, info), offsetof(PSConstants, tinfo) },
                { offsetof(PSConstants, tinfo), offsetof(PSConstants, tinfo) + psSlots * sizeof(pc->tinfo[0]) },
                { offsetof(PSConstants, tbias), offsetof(PSConstants, tbias) + psSlots * sizeof(pc->tbias[0]) },
                { offsetof(PSConstants, forceLod), sizeof(PSConstants) },
            };
            bool same = psFloatsSame;
            if (same)
                for (const auto& r : ranges)
                    if (memcmp(stage + r[0], kept + r[0], r[1] - r[0]) != 0)
                    {
                        same = false;
                        break;
                    }
            if (!same)
                for (const auto& r : ranges)
                    memcpy(kept + r[0], stage + r[0], r[1] - r[0]);
            psHit = same;
            if (psHit && reuseStats)
            {
                g_constantReuse.psHits.fetch_add(1, std::memory_order_relaxed);
                size_t bytes = 0;
                for (uint32_t w = 0; w < 4; w++)
                    bytes += size_t(__builtin_popcountll(ps.info.constantMask[w])) * 16;
                for (const auto& r : ranges)
                    bytes += r[1] - r[0];
                g_constantReuse.psBytesSaved.fetch_add(bytes, std::memory_order_relaxed);
            }
        }
        if (psFloatsSame && !psHit)
        {
            // Skipped above for a reuse that did not happen: pr.c holds this draw's floats (just compared).
            const __m128i swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
            auto* dp = reinterpret_cast<__m128i*>(reinterpret_cast<PSConstants*>(rp)->c);
            for (uint32_t w = 0; w < 4; w++)
                for (uint64_t bits = ps.info.constantMask[w]; bits; bits &= bits - 1)
                {
                    const uint32_t i = w * 64 + uint32_t(_tzcnt_u64(bits));
                    _mm_storeu_si128(dp + i, _mm_shuffle_epi8(_mm_loadu_si128(pr.c + i), swap));
                }
        }
        // Then only the vertex fetch and texture entries this draw's shaders read: the tables are sized for
        // 96 fetch constants and 32 slots, a draw uses a few, and the rest was ~3 KB of padding copied per
        // draw (the largest single cost on the command processor in a race; from ReGPU 4884e92). The ring
        // bytes skipped are never read. FM2_FULL_CONSTANT_BLOCKS=1 copies the whole blocks (A/B).
        auto put = [](uint8_t* ring, const void* stage, size_t from, size_t to) {
            if (to > from)
                memcpy(ring + from, static_cast<const uint8_t*>(stage) + from, to - from);
        };
        if (fullBlocks)
        {
            put(rv, vc, sizeof(vc->c), sizeof(VSConstants));
            put(rp, pc, sizeof(pc->c), sizeof(PSConstants));
        }
        else
        {
            uint32_t fetches = 0;
            for (uint32_t k : vs.info.vertexFetchConstants)
                fetches = std::max(fetches, k + 1);
            const size_t layouts = std::min<size_t>(vs.info.vertexFetchLayout.size(), 32);
            const uint32_t slotMask = ps.info.usedTextureSlots | vs.info.usedTextureSlots;
            const uint32_t slots = slotMask ? 32 - uint32_t(__builtin_clz(slotMask)) : 0;
            if (allBoolLoop)
                put(rv, vc, offsetof(VSConstants, b), offsetof(VSConstants, vf));
            else
            {
                if (vsBools)
                    put(rv, vc, offsetof(VSConstants, b), offsetof(VSConstants, l));
                if (vsLoops)
                    put(rv, vc, offsetof(VSConstants, l), offsetof(VSConstants, vf));
            }
            // The fetch entries the shader reads, each on its own: FM2 keeps its vertex stream in fetch constant 95,
            // so "up to the highest" was the whole 1.5 KB table on almost every draw (about two thirds of the
            // constant bytes written to the ring, which an FX-8350 pays dearly for). FM2_VF_TABLE_COPY=1: the old range.
            LiveSwitch& tableCopy = g_sw_FM2_VF_TABLE_COPY;
            if (tableCopy || g_sw_FM2_CLEAR_FETCH_TABLE)
                put(rv, vc, offsetof(VSConstants, vf), offsetof(VSConstants, vf) + fetches * sizeof(vc->vf[0]));
            else
                for (uint32_t k : vs.info.vertexFetchConstants)
                    if (k < 96)
                        memcpy(rv + offsetof(VSConstants, vf) + k * sizeof(vc->vf[0]), vc->vf[k], sizeof(vc->vf[0]));
            put(rv, vc, offsetof(VSConstants, info), offsetof(VSConstants, vfl));
            put(rv, vc, offsetof(VSConstants, vfl), offsetof(VSConstants, vfl) + layouts * sizeof(vc->vfl[0]));
            put(rv, vc, offsetof(VSConstants, vsquash), sizeof(VSConstants));
            if (!psHit) // (a reused block already holds these bytes)
            {
                if (allBoolLoop)
                    put(rp, pc, offsetof(PSConstants, b), offsetof(PSConstants, tinfo));
                else
                {
                    if (psBools)
                        put(rp, pc, offsetof(PSConstants, b), offsetof(PSConstants, l));
                    if (psLoops)
                        put(rp, pc, offsetof(PSConstants, l), offsetof(PSConstants, info));
                    put(rp, pc, offsetof(PSConstants, info), offsetof(PSConstants, tinfo)); // pinfo, pinfo2
                }
                put(rp, pc, offsetof(PSConstants, tinfo), offsetof(PSConstants, tinfo) + slots * sizeof(pc->tinfo[0]));
                put(rp, pc, offsetof(PSConstants, tbias), offsetof(PSConstants, tbias) + slots * sizeof(pc->tbias[0]));
                put(rp, pc, offsetof(PSConstants, forceLod), sizeof(PSConstants));
            }
        }
        if (psReuse)
        {
            // This thread's last block from here on: whole only when its ranges were compared and kept
            // (psBlockReuse). valid goes last, after the offset it vouches for.
            if (!psHit)
                pr.offset = psOffset;
            pr.frame = &f;
            pr.epoch = f.ringEpoch;
            pr.valid = psBlockReuse;
        }
    }
    C().list->SetGraphicsRootConstantBufferView(0, f.ring->GetGPUVirtualAddress() + vsOffset);
    C().list->SetGraphicsRootConstantBufferView(1, f.ring->GetGPUVirtualAddress() + (psHit ? pr.offset : psOffset));
    if (motion)
        C().list->SetGraphicsRootConstantBufferView(5, motionPrevious);
    if (const D3D12_GPU_DESCRIPTOR_HANDLE t2 = Gpu(g_r.srvHeap.Get(), f.descriptorBase + (stableDraw ? 2 : 0), g_r.srvStride); t2.ptr != ds.table2.ptr)
    {
        ds.table2 = t2;
        C().list->SetGraphicsRootDescriptorTable(2, t2);
        // (Set with table 2: it is reset whenever the root signature or the heaps change.)
        C().list->SetGraphicsRootDescriptorTable(4, g_r.samplerHeap->GetGPUDescriptorHandleForHeapStart());
    }
    if (const D3D12_GPU_DESCRIPTOR_HANDLE t3 = Gpu(g_r.srvHeap.Get(), kBindlessBase, g_r.srvStride); t3.ptr != ds.table3.ptr)
    {
        ds.table3 = t3;
        C().list->SetGraphicsRootDescriptorTable(3, t3);
    }
    // FM2_CAPTURE_COMPOSITE=<n>: trace (as F12) the n-th frame that draws into the 2048-wide
    // surface (pitch field 0x820: the paint editor's livery composite), from its first such draw on.
    if (static const int compositeN = getenv("FM2_CAPTURE_COMPOSITE") ? atoi(getenv("FM2_CAPTURE_COMPOSITE")) : 0;
        compositeN && (gpureg::Get(RB_SURFACE_INFO) & 0x3FFF) == 0x820)
    {
        static uint64_t lastFrame = ~0ull;
        static int seen = 0;
        if (g_r.frame != lastFrame && ++seen == compositeN)
        {
            g_hotkeyFrame = g_r.frame + 1;
            Log("capture: composite pass %d, tracing frame %llu", seen, (unsigned long long)(g_r.frame + 1));
        }
        lastFrame = g_r.frame;
    }
    const uint64_t traceFrame = TraceFrame();
    if (traceFrame && g_r.frame + 1 == traceFrame)
    {
        std::string tex;
        for (uint32_t slot = 0; slot < 32; slot++)
        {
            if (((ps.info.usedTextureSlots >> slot) & 1) == 0)
                continue;
            const TextureFetch t = ReadTextureFetch(slot);
            char e[160];
            snprintf(e, sizeof(e), " t%u=%s %ux%u@%08X sw%03X sg%02X d%u [%08X %08X %08X %08X %08X %08X]", slot, TextureFormatName(t.Format()), t.Width(), t.Height(), t.Address(), t.Swizzle(),
                (t.dwords[0] >> 2) & 0xFF, t.Dimension(), t.dwords[0], t.dwords[1], t.dwords[2], t.dwords[3], t.dwords[4], t.dwords[5]);
            tex += e;
        }
        Log("    indices (initiator %08X dma %08X offset %u): %u %u %u %u %u %u ... %u", initiator, dmaBase, gpureg::Get(VGT_INDX_OFFSET),
            list.size() > 0 ? list[0] : 0, list.size() > 1 ? list[1] : 0, list.size() > 2 ? list[2] : 0, list.size() > 3 ? list[3] : 0,
            list.size() > 4 ? list[4] : 0, list.size() > 5 ? list[5] : 0, list.empty() ? 0 : list.back());
        Log("draw #%u vs %016llx ps %016llx prim %u n %zu blend %08X mask %X scissor %ld,%ld-%ld,%ld vte %03X wide %d layer %d pitch %u%s", g_r.drawsThisFrame.load(),
            (unsigned long long)C().vsHash, (unsigned long long)C().psHash, initiator & 0x3F, list.size(), gpureg::Get(RB_BLENDCONTROL0),
            gpureg::Get(RB_COLOR_MASK) & 15, scissor.left, scissor.top, scissor.right, scissor.bottom, gpureg::Get(PA_CL_VTE_CNTL) & 0x3FF,
            int(WidePass()), int(g_drawSamplesResolve), gpureg::Get(RB_SURFACE_INFO) & 0x3FFF, tex.c_str());
        uint32_t bools[8];
        for (int i = 0; i < 8; i++)
            bools[i] = gpureg::Get(gpureg::BoolConstants + i);
        Log("    bools %08X %08X %08X %08X %08X %08X %08X %08X", bools[0], bools[1], bools[2], bools[3], bools[4], bools[5], bools[6], bools[7]);
        if (getenv("FM2_TRACE_VC"))
            for (uint32_t i = 0; i < 256; i++)
            {
                const float* c = vc->c[i];
                if (c[0] != 0 || c[1] != 0 || c[2] != 0 || c[3] != 0)
                {
                    uint32_t h[4];
                    memcpy(h, c, 16);
                    Log("    vc%u = %g %g %g %g [%08X %08X %08X %08X]", i, c[0], c[1], c[2], c[3], h[0], h[1], h[2], h[3]);
                }
            }
        for (uint32_t k : vs.info.vertexFetchConstants)
        {
            const uint32_t d0 = gpureg::Get(gpureg::FetchConstants + k * 2), d1 = gpureg::Get(gpureg::FetchConstants + k * 2 + 1);
            const uint32_t* v = GuestPtr<uint32_t>(GpuPhysToGuest(d0 & 0xFFFFFFFC));
            Log("    vf%u: %08X size %u endian %u: %08X %08X %08X %08X %08X %08X %08X %08X", k, d0 & 0xFFFFFFFC, ((d1 >> 2) & 0xFFFFFF) * 4, d1 & 3,
                v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
            if ((initiator & 0x3F) == 8)
            {
                // Rectangle lists: print the corners as floats (big-endian vertex data).
                std::string corners;
                for (uint32_t i = 0; i < 3 && (i * 7 + 1) * 4 < ((d1 >> 2) & 0xFFFFFF) * 4; i++)
                {
                    uint32_t xb = __builtin_bswap32(v[i * 7]), yb = __builtin_bswap32(v[i * 7 + 1]);
                    float x, y;
                    memcpy(&x, &xb, 4);
                    memcpy(&y, &yb, 4);
                    char t[48];
                    snprintf(t, sizeof(t), " (%g,%g)", x, y);
                    corners += t;
                }
                Log("    rect corners:%s", corners.c_str());
            }
            std::string nz;
            for (uint32_t i = 0; i * 8 + 5 < ((d1 >> 2) & 0xFFFFFF) && i < 24; i++)
            {
                char t[16];
                snprintf(t, sizeof(t), " %08X", v[i * 8 + 5]);
                nz += t;
            }
            Log("    vf%u normal z per vertex:%s", k, nz.c_str());
            // FM2_TRACE_VSTAT=<dword>,<stride>: min/max/mean of that big-endian float over the
            // vertices this draw indexes (e.g. 3,15: the per-vertex dirt of the car body).
            if (const char* e = getenv("FM2_TRACE_VSTAT"))
            {
                uint32_t off = 0, stride = 0;
                const uint32_t dwordsInBuffer = (d1 >> 2) & 0xFFFFFF;
                if (sscanf(e, "%u,%u", &off, &stride) == 2 && stride && off < stride && !list.empty())
                {
                    double lo = 1e30, hi = -1e30, sum = 0;
                    uint32_t n = 0, above = 0;
                    for (uint32_t index : list)
                    {
                        const uint64_t at = uint64_t(index) * stride + off;
                        if (at >= dwordsInBuffer)
                            continue;
                        const uint32_t b = __builtin_bswap32(v[at]);
                        float f;
                        memcpy(&f, &b, 4);
                        lo = std::min<double>(lo, f);
                        hi = std::max<double>(hi, f);
                        sum += f;
                        n++;
                        above += f > 0.5f;
                    }
                    if (n)
                        Log("    vf%u dword %u of %u: min %g max %g mean %g, %u of %u above 0.5", k, off, stride, lo, hi, sum / n, above, n);
                }
            }
        }
        Log("    scissors: generic %08X-%08X screen %08X-%08X window %08X-%08X offset %08X vport %g,%g +%g,%g", gpureg::Get(0x2090), gpureg::Get(0x2091),
            gpureg::Get(0x200E), gpureg::Get(0x200F), gpureg::Get(PA_SC_WINDOW_SCISSOR_TL), gpureg::Get(PA_SC_WINDOW_SCISSOR_BR), gpureg::Get(PA_SC_WINDOW_OFFSET),
            RegFloat(PA_CL_VPORT_XOFFSET), RegFloat(PA_CL_VPORT_YOFFSET), RegFloat(PA_CL_VPORT_XSCALE), RegFloat(PA_CL_VPORT_YSCALE));
        Log("    vport z scale %g offset %g, vte %08X, clip %08X, depth clamp/zrange regs %08X %08X", RegFloat(PA_CL_VPORT_ZSCALE), RegFloat(PA_CL_VPORT_ZOFFSET), gpureg::Get(0x2206), gpureg::Get(0x2204), gpureg::Get(0x2280), gpureg::Get(0x2281));
        Log("    alpha ref %g (pinfo.x %u) edram mode %u colormask %X", RegFloat(RB_ALPHA_REF), pc->info[0], edramMode, gpureg::Get(RB_COLOR_MASK));
        Log("    surface %08X color %08X depth %08X depthctl %08X stencil %08X colorctl %08X mode %X", gpureg::Get(0x2000), gpureg::Get(0x2001), gpureg::Get(0x2002),
            gpureg::Get(RB_DEPTHCONTROL), gpureg::Get(RB_STENCILREFMASK), gpureg::Get(RB_COLORCONTROL), gpureg::Get(PA_SU_SC_MODE_CNTL));
        Log("    poly offset front %g x + %g, back %g x + %g (depth info %08X)", RegFloat(0x2380), RegFloat(0x2381), RegFloat(0x2382), RegFloat(0x2383), gpureg::Get(0x2002));
        for (uint32_t c : { 0u, 1u, 5u, 6u, 7u, 14u, 22u, 254u, 255u })
            Log("    pc%u = %g %g %g %g", c, pc->c[c][0], pc->c[c][1], pc->c[c][2], pc->c[c][3]);
    }
    {
        const auto t0 = g_perfTiming ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const D3D_PRIMITIVE_TOPOLOGY topology = indexedCount && prim == 6 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        if (topology != g_drawState.topology)
        {
            g_drawState.topology = topology;
            C().list->IASetPrimitiveTopology(topology);
        }
        // Measurement only (they break the picture; never part of a preset): what the GPU spends where.
        // REGPU_MEASURE_NO_PIXELS=1: an empty scissor on every game draw: vertices are still processed, nothing is
        // rasterised or shaded. REGPU_MEASURE_HALF_VERTS=1: each draw sends only the first half of its triangles
        // (as many draws, half the vertex work).
        static const bool measureNoPixels = getenv("REGPU_MEASURE_NO_PIXELS") != nullptr;
        static const bool measureHalfVerts = getenv("REGPU_MEASURE_HALF_VERTS") != nullptr;
        // REGPU_MEASURE_EMPTY_DRAWS=1: every game draw sent with no vertices (all the CPU work, almost none on the GPU).
        static const bool measureEmptyDraws = getenv("REGPU_MEASURE_EMPTY_DRAWS") != nullptr;
        if (measureNoPixels)
        {
            const D3D12_RECT none{ 0, 0, 0, 0 };
            C().list->RSSetScissorRects(1, &none);
        }
        auto half = [&](uint32_t n) { return measureEmptyDraws ? 0u : measureHalfVerts ? (topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ? std::max(3u, n / 2) : std::max(3u, n / 6 * 3)) : n; };
        // Hyper draw culling (see drawcull): main-view colour draws with depth testing, outside the game's own queries.
        UINT cullQuery = ~0u;
        if (cullEligible)
        {
            using namespace drawcull;
            if (cullSkipLate)
            {
                g_skipped++;
                return;
            }
            const uint64_t key = cullKey;
            g_drawn++;
            if (g_r.frame >= g_logFrame + 600)
            {
                g_logFrame = g_r.frame;
                Log("hyper cull: %llu drawn, %llu skipped (%.1f%%), %llu draws pinned", (unsigned long long)g_drawn, (unsigned long long)g_skipped,
                    100.0 * g_skipped / std::max<uint64_t>(1, g_drawn + g_skipped), (unsigned long long)g_pinned);
            }
            if (!g_heap)
            {
                D3D12_QUERY_HEAP_DESC qd{};
                qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
                qd.Count = kPerFrame * kFrames;
                g_r.device->CreateQueryHeap(&qd, IID_PPV_ARGS(&g_heap));
                g_readback = CreateBuffer(8ull * kPerFrame * kFrames, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            const UINT slot = g_r.frameIndex;
            if (g_heap && g_readback && g_used[slot] < kPerFrame)
            {
                cullQuery = slot * kPerFrame + g_used[slot]++;
                g_pending[slot].push_back({ key, cullQuery });
                C().list->BeginQuery(g_heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, cullQuery);
            }
        }
        if (indexedCount)
        {
            if (memcmp(&indexView, &g_drawState.indexBuffer, sizeof(indexView)) != 0)
            {
                g_drawState.indexBuffer = indexView;
                C().list->IASetIndexBuffer(&indexView);
            }
            C().list->DrawIndexedInstanced(half(indexedCount), 1, 0, 0, 0);
        }
        else
            C().list->DrawInstanced(half(directIndex ? directVertices : UINT(list.size())), 1, 0, 0);
        if (cullQuery != ~0u)
        {
            C().list->EndQuery(drawcull::g_heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, cullQuery);
        }
        g_cullProbe = false;
        // Frame generation: a post-processing composite draw goes a second time into the HUD-less surface.
        if (HudlessBeginRedraw())
        {
            if (indexedCount)
                C().list->DrawIndexedInstanced(indexedCount, 1, 0, 0, 0);
            else
                C().list->DrawInstanced(directIndex ? directVertices : UINT(list.size()), 1, 0, 0);
            HudlessEndRedraw();
        }
        if (g_perfTiming)
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ms > 1.0)
                Log("perf: DrawInstanced took %.1f ms (vs %016llx ps %016llx)", ms, (unsigned long long)C().vsHash, (unsigned long long)C().psHash);
        }
    }
    Section(6);
    Bump(g_r.drawsThisFrame);
}

}

// ---- Benchmark (benchmark.cmd) ------------------------------------------------------
// Frame times while recording (the tour's timed race), and the report written at the end.
std::atomic<bool> g_benchRecording{ false };
std::mutex g_benchMutex;
std::vector<float> g_benchFrames; // ms

// Guest thread CPU over the recording, measured when it stops (" t3:97% t9:95%").
std::chrono::steady_clock::time_point g_benchStart;
std::string g_benchThreads;

void BenchmarkRecord(bool on)
{
    // Called every input poll: act only when recording starts or stops. GuestThreadCpuUsage reports the
    // time since its previous call, so it is called at both ends.
    if (on == g_benchRecording.load(std::memory_order_relaxed))
        ;
    else if (on)
    {
        GuestThreadCpuUsage(1.0);
        g_benchStart = std::chrono::steady_clock::now();
    }
    else
        g_benchThreads = GuestThreadCpuUsage(std::chrono::duration<double>(std::chrono::steady_clock::now() - g_benchStart).count());
    g_benchRecording.store(on, std::memory_order_relaxed);
}

void BenchmarkWriteReport(const char* path)
{
    std::vector<float> frames;
    {
        std::lock_guard lock(g_benchMutex);
        frames = g_benchFrames;
    }
    std::string cpu = "?", gpu = "?";
    {
        char name[256];
        DWORD size = sizeof(name);
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString", RRF_RT_REG_SZ, nullptr,
                name, &size) == ERROR_SUCCESS)
            cpu = name;
        while (!cpu.empty() && cpu.back() == ' ')
            cpu.pop_back();
    }
    uint32_t cores = 0;
    {
        DWORD bytes = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
        std::vector<uint8_t> buffer(bytes);
        if (bytes && GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &bytes))
            for (DWORD at = 0; at < bytes; at += reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + at)->Size)
                cores++;
    }
    MEMORYSTATUSEX memory{ sizeof(memory) };
    GlobalMemoryStatusEx(&memory);
    if (g_r.device)
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumAdapterByLuid(g_r.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc1(&desc)))
        {
            char name[128];
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
            gpu = std::string(name) + " (" + std::to_string(desc.DedicatedVideoMemory >> 20) + " MB)";
        }
    }
    const Settings& st = GetSettings();
    static const char* upscalers[] = { "off", "FSR 1", "FSR 3", "DLSS", "FSR 4" };
    static const char* qualities[] = { "native (AA)", "quality", "balanced", "performance", "ultra performance" };
    std::string upscaler = upscalers[std::min<uint32_t>(uint32_t(st.upscaler), 4)];
    if (st.upscaler != Settings::Upscaler::Off)
        upscaler += std::string(", ") + qualities[std::min<uint32_t>(st.quality, 4)];

    FILE* out = fopen(path, "w");
    if (!out)
        return;
    fprintf(out, "FM2 benchmark (Sunset race, 8 cars, throttle held)\n\n");
    fprintf(out, "CPU:        %s (%u cores, %u threads)\n", cpu.c_str(), cores, GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    fprintf(out, "GPU:        %s\n", gpu.c_str());
    fprintf(out, "RAM:        %.0f GB\n", memory.ullTotalPhys / 1073741824.0);
    fprintf(out, "Resolution: %ux%u%s\n", OutputWidth(), OutputHeight(), st.fullscreen ? " fullscreen" : " windowed");
    fprintf(out, "Upscaler:   %s\n\n", upscaler.c_str());
    if (frames.size() < 100)
    {
        fprintf(out, "Not enough frames recorded (%zu): the run did not reach the race. Start the game once with play.cmd\n"
                     "(the first start compiles shaders), then run the benchmark again.\n", frames.size());
        fclose(out);
        return;
    }
    double total = 0;
    for (float f : frames)
        total += f;
    std::vector<float> sorted = frames;
    std::sort(sorted.begin(), sorted.end());
    // Lows: the average frame rate over the slowest 1% / 0.1% of frames.
    auto low = [&](double fraction) {
        const size_t n = std::max<size_t>(1, size_t(sorted.size() * fraction));
        double sum = 0;
        for (size_t i = sorted.size() - n; i < sorted.size(); i++)
            sum += sorted[i];
        return 1000.0 * double(n) / sum;
    };
    fprintf(out, "Average:    %.1f fps (%zu frames in %.1f s)\n", 1000.0 * double(frames.size()) / total, frames.size(), total / 1000.0);
    fprintf(out, "1%% low:     %.1f fps\n", low(0.01));
    fprintf(out, "0.1%% low:   %.1f fps\n", low(0.001));
    fprintf(out, "Slowest:    %.1f ms\n", double(sorted.back()));
    // Pacing: how much consecutive frames differ (0 for perfectly even frames).
    double jitter = 0;
    for (size_t i = 1; i < frames.size(); i++)
        jitter += std::fabs(double(frames[i]) - double(frames[i - 1]));
    fprintf(out, "Pacing:     %.2f ms average change between frames, median frame %.2f ms\n", jitter / double(frames.size() - 1),
        double(sorted[sorted.size() / 2]));
    fprintf(out, "Shaders:    %u compiled, %u from cache; pipelines %u built, %u from cache\n", g_stats.shadersBuilt.load(), g_stats.shadersCached.load(),
        g_stats.pipelinesBuilt.load(), g_stats.pipelinesLoaded.load());
    // Timeline: average and slowest frame per 5 s (does the first stretch run slower?).
    fprintf(out, "Timeline:  ");
    double windowMs = 0, windowMax = 0;
    size_t windowFrames = 0;
    for (float f : frames)
    {
        windowMs += f;
        windowMax = std::max(windowMax, double(f));
        windowFrames++;
        if (windowMs >= 5000.0)
        {
            fprintf(out, " %.0f fps (max %.1f ms) |", 1000.0 * double(windowFrames) / windowMs, windowMax);
            windowMs = windowMax = 0;
            windowFrames = 0;
        }
    }
    fprintf(out, "\n");
    // Busy share of each guest thread while recording (only with FM2_PERF off is this the game's own cost).
    if (!g_benchThreads.empty())
        fprintf(out, "Threads:   %s\n", g_benchThreads.c_str());
    fclose(out);
    Log("benchmark: report written to %s", path);
}

void RendererOnSwapImpl(uint64_t frameNumber, uint32_t frontBuffer);
void RendererOnSwap(uint64_t frameNumber, uint32_t frontBuffer)
{
    const auto swapStart = std::chrono::steady_clock::now();
    g_fpsOverlay.Record(swapStart);
    static auto benchmarkLastSwap = swapStart;
    const double benchmarkDt = std::chrono::duration<double>(swapStart - benchmarkLastSwap).count() * 1000.0;
    benchmarkLastSwap = swapStart;
    if (g_benchRecording.load(std::memory_order_relaxed))
    {
        std::lock_guard lock(g_benchMutex);
        g_benchFrames.push_back(float(benchmarkDt));
    }
    FM2_VK_IF_ENABLED(RendererVkOnSwap(frameNumber, frontBuffer))
    const auto t0 = std::chrono::steady_clock::now();
    RendererOnSwapImpl(frameNumber, frontBuffer);
    const auto now = std::chrono::steady_clock::now();
    g_perf.swapSeconds += std::chrono::duration<double>(now - t0).count();
    g_perf.frames++;
    static LiveSwitch perf("FM2_PERF");
    static auto lastSwap = now;
    static double frameDraw = 0, lastDrawTotal = 0;
    {
        const double dt = std::chrono::duration<double>(now - lastSwap).count() * 1000.0;
        lastSwap = now;
        g_perf.maxFrame = std::max(g_perf.maxFrame, dt);
        if (dt > 20.0)
            g_perf.slowFrames++;
        const double drawNow = g_perf.drawSeconds * 1000.0;
        static double drawBefore = 0;
        const double frameDrawMs = drawNow >= drawBefore ? drawNow - drawBefore : drawNow;
        drawBefore = drawNow;
        static const double slowMs = getenv("FM2_SLOW_MS") ? atof(getenv("FM2_SLOW_MS")) : 25.0; // slow-frame log threshold
        if (perf && dt > slowMs)
        {
            void SpikeDump(double ms);
            SpikeDump(dt + 2.0);
        }
        const WriteWatchStats watch = WriteWatchTakeStats();
        static uint64_t uploadedBefore = 0;
        const uint64_t uploadedNow = g_vertexArena.uploaded;
        const double frameUploadMB = double(uploadedNow >= uploadedBefore ? uploadedNow - uploadedBefore : uploadedNow) / 1048576.0;
        uploadedBefore = uploadedNow;
        if (perf && dt > slowMs)
            Log("perf: slow frame %llu: %.1f ms | draw %.1f ms (worst draw %.1f; shaders %.1f indices %.1f pipeline %.1f constants %.1f "
                "textures %.1f submit %.1f), waited %.1f ms on %u builds, %u pipelines started, %u resources created | write watch: "
                "%u faults, %u protects %.1f ms, lock wait %.1f ms, arena upload %.2f MB",
                (unsigned long long)frameNumber, dt, frameDrawMs, g_frameEvents.worstDrawMs, g_frameEvents.section[0], g_frameEvents.section[1],
                g_frameEvents.section[2], g_frameEvents.section[3], g_frameEvents.section[4], g_frameEvents.section[5], g_frameEvents.waitMs,
                g_frameEvents.waits, g_frameEvents.pipelines, g_frameEvents.created, watch.faults, watch.protects, watch.protectMs,
                watch.lockWaitMs, frameUploadMB);
        g_frameEvents = {};
    }
    const double window = std::chrono::duration<double>(now - g_perf.windowStart).count();
    if (window >= 1.0)
    {
        if (perf && g_perf.frames)
            Log("perf: %.1f fps, %.2f ms/frame | renderer draw %.2f ms, swap %.2f ms per frame | %.0f draws/frame", g_perf.frames / window,
                window * 1000.0 / g_perf.frames, g_perf.drawSeconds * 1000.0 / g_perf.frames, g_perf.swapSeconds * 1000.0 / g_perf.frames,
                double(g_perf.draws) / g_perf.frames);
        if (perf && g_perf.frames)
            Log("perf:   shaders %.2f | indices %.2f | pipeline %.2f | constants %.2f | textures %.2f | submit %.2f ms/frame",
                g_perf.section[0] * 1000.0 / g_perf.frames, g_perf.section[1] * 1000.0 / g_perf.frames, g_perf.section[2] * 1000.0 / g_perf.frames,
                g_perf.section[3] * 1000.0 / g_perf.frames, g_perf.section[4] * 1000.0 / g_perf.frames, g_perf.section[5] * 1000.0 / g_perf.frames);
        if (perf && g_perf.frames)
        {
            Log("perf:   pipeline split: frame start %.2f | surfaces %.2f | pipeline lookup %.2f ms/frame",
                g_pipeSplit[0] / g_perf.frames, g_pipeSplit[1] / g_perf.frames, g_pipeSplit[2] / g_perf.frames);
            g_pipeSplit[0] = g_pipeSplit[1] = g_pipeSplit[2] = 0;
        }
        if (perf && g_perf.frames)
            Log("perf:   constants split: index list %.2f | constant banks %.2f | vertex fetch %.2f (bools and loops %.2f, uploads %.2f) | the rest %.2f (MSAA scale %.2f, index buffer %.2f) ms/frame",
                g_perf.sub[0] * 1000.0 / g_perf.frames, g_perf.sub[1] * 1000.0 / g_perf.frames, g_perf.sub[2] * 1000.0 / g_perf.frames, g_perf.sub[4] * 1000.0 / g_perf.frames, g_perf.sub[5] * 1000.0 / g_perf.frames, g_perf.sub[3] * 1000.0 / g_perf.frames, g_perf.sub[6] * 1000.0 / g_perf.frames, g_perf.sub[7] * 1000.0 / g_perf.frames);
        if (perf)
            Log("perf:   cpu%s | slowest frame %.1f ms, %llu over 20 ms", GuestThreadCpuUsage(window).c_str(), g_perf.maxFrame,
                (unsigned long long)g_perf.slowFrames);
        if (perf && g_perf.frames)
            Log("perf:   waiting on host GPU %.2f ms/frame | GPU time %.2f ms/frame (worst %.1f)", g_gpuWaitSeconds * 1000.0 / g_perf.frames,
                g_gpuFrames ? g_gpuFrameMs / g_gpuFrames : 0.0, g_gpuFrameMaxMs);
        g_gpuFrameMs = g_gpuFrameMaxMs = 0;
        g_gpuFrames = 0;
        if (perf && g_perf.frames)
            Log("perf:   descriptor tables built %.0f, reused %.0f per frame", double(g_perf.tablesBuilt) / g_perf.frames, double(g_perf.tablesReused) / g_perf.frames);
        if (perf && !g_created.empty())
        {
            std::string s;
            for (auto& [what, n] : g_created)
                s += " " + what + ":" + std::to_string(n);
            Log("perf:   resources created this second:%s", s.c_str());
        }
        if (perf && g_pipelinesCreated)
            Log("perf:   pipelines started %u", g_pipelinesCreated);
        if (perf && (g_scanPrefound || g_scanMissed))
            Log("perf:   new shaders at draw time: %u already found by scan, %u not", g_scanPrefound, g_scanMissed);
        g_scanPrefound = g_scanMissed = 0;
        if (perf && g_skippedPipeline)
            Log("perf:   draws skipped waiting for pipelines: %u", g_skippedPipeline);
        g_skippedPipeline = 0;
        g_pipelineMs = 0;
        g_pipelinesCreated = 0;
        g_pipelineLibrary.MaybeSave();
        g_created.clear();
        g_gpuWaitSeconds = 0;
        g_perf = Perf{};
    }
}

// ---- Precompile (test build): before the game goes on, compile every stored shader and
// build every stored pipeline, with the overlay up. The stored set is whatever earlier
// runs recorded (shadercache/*.ucode and pipelines.manifest), so the more the game has
// been played, the more is covered. FM2_NO_PRECOMPILE=1 turns it off.
bool g_precompileDone = false;

// Boot (precompile, seed pipelines): the variant pixel shaders a pipeline key draws with (flag 8 without the alpha
// test, fetchMask plain fetch), ready before its pipeline is built. Else EnsurePipeline builds it with the base
// shader (no gain) and the draws then compile the variant during a race.
struct VariantPrep
{
    std::unordered_set<const CompiledShader*> seen;
    std::vector<const CompiledShader*> compiling;
    size_t ready = 0;
    const uint32_t seedHitsBefore = g_variantSeedHits.load();
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

    size_t leftForDraws = 0; // seed keys whose variants would need fxc (not built at boot)

    static bool VariantKey(const PipelineKey& key) { return (key.flags & 8) || key.fetchMask; }
    // False also for keys no draw asks for while the variants are switched off (no wait for them then).
    static bool Needs(const PipelineKey& key)
    {
        static LiveSwitch noSplit("FM2_NO_SPLIT_ALPHA_TEST"), noFetch("FM2_NO_FETCH_VARIANTS");
        return VariantKey(key) && !((key.flags & 8) && noSplit) && !(key.fetchMask && noFetch);
    }

    // Looks the variants up as EnsurePipeline will (their compiles start now, urgent: the boot waits for them).
    // A variant still compiling, or nullptr when they're all done. `ps` is a ready base shader.
    // queue = false (seed keys): a variant neither seeded nor cached isn't compiled; `unavailable` is set instead.
    const CompiledShader* Blocking(const CompiledShader& ps, const PipelineKey& key, bool queue = true, bool* unavailable = nullptr)
    {
        std::lock_guard lock(g_shaderMutex);
        const CompiledShader* blocking = nullptr;
        const CompiledShader* use = &ps;
        if ((key.flags & 8) && ps.noKill != &ps)
            if (const CompiledShader* k = NoKillVariantOf(ps, queue); k && k != &ps)
            {
                if (unavailable && IsUnqueued(*k))
                {
                    *unavailable = true;
                    return nullptr;
                }
                if (!Track(*k))
                    blocking = k;
                // Still compiling: its fetch variant compiles alongside (if it fails, the next look takes the base's).
                if (k->state.load(std::memory_order_acquire) != CompiledShader::Failed)
                    use = k;
            }
        // (A base shader from the map never holds TFetchPlain, unlike EnsurePipeline's draw-time input.)
        if (key.fetchMask)
            if (const CompiledShader* f = FetchVariantOf(*use, key.fetchMask, queue))
            {
                if (unavailable && IsUnqueued(*f))
                {
                    *unavailable = true;
                    return nullptr;
                }
                if (!Track(*f))
                    blocking = f;
            }
        return blocking;
    }
    // False while it compiles.
    bool Track(const CompiledShader& v)
    {
        const int state = v.state.load(std::memory_order_acquire);
        if (seen.insert(&v).second)
        {
            if (state == CompiledShader::Ready)
                ready++;
            else if (state == CompiledShader::Pending)
            {
                compiling.push_back(&v);
                g_compiler.Promote(v);
            }
        }
        return state != CompiledShader::Pending;
    }
    uint32_t Compiled() const
    {
        return uint32_t(std::count_if(compiling.begin(), compiling.end(), [](const CompiledShader* cs) { return cs->state.load() != CompiledShader::Pending; }));
    }
    void Report(const char* what) const
    {
        if (seen.empty() && !leftForDraws)
            return;
        const size_t built = size_t(std::count_if(compiling.begin(), compiling.end(), [](const CompiledShader* cs) { return cs->IsReady(); }));
        Log("%s: %zu pixel shader variants, %zu ready (%u from the shader seed), %zu compiled, %zu failed, %.1f s; %zu keys left for draws (variant not seeded or cached)",
            what, seen.size(), ready, g_variantSeedHits.load() - seedHitsBefore, built, seen.size() - ready - built,
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), leftForDraws);
    }
};

// The shipped list of pipelines (gpu/pipeline_seed.h: ours and players' manifests merged): built once,
// on the first boot, so a first race on a track doesn't stop for each new one (report #10). Only those
// whose shaders are in the game data can be built here; built ones join pipelines.manifest, so later
// boots rebuild them with the rest.
void BuildSeedPipelines(std::vector<uint8_t>& bootFrame)
{
    if (getenv("FM2_NO_SEED_PIPELINES"))
        return;
    const auto start = std::chrono::steady_clock::now();
    std::vector<std::pair<PipelineKey, std::pair<const CompiledShader*, const CompiledShader*>>> todo;
    size_t known = 0, missing = 0;
    std::unordered_set<uint64_t> missingShaders;
    for (const SeedPipeline& s : kSeedPipelines)
    {
        const PipelineKey key{ s.vs, s.ps, s.blend, s.depth, s.stencilMaskMode, s.flags, s.fetchMask };
        if (g_manifest.known.count(key) || g_r.pipelines.count(key))
        {
            known++;
            continue;
        }
        const auto vs = g_r.shaders.find(key.vs), ps = g_r.shaders.find(key.ps);
        if (vs == g_r.shaders.end() || ps == g_r.shaders.end())
        {
            // Made by the game at run time: built in the background once it appears (SeedStep).
            missing++;
            missingShaders.insert(vs == g_r.shaders.end() ? key.vs : key.ps);
            g_seedLater.push_back(key);
            continue;
        }
        todo.push_back({ key, { vs->second.get(), ps->second.get() } });
    }
    Log("seed pipelines: %zu listed, %zu already built, %zu to build, %zu need %zu shaders the game makes at run time",
        std::size(kSeedPipelines), known, todo.size(), missing, missingShaders.size());
    if (todo.empty())
        return;
    auto lastShown = std::chrono::steady_clock::time_point{};
    {
        // Their variant shaders first (VariantPrep), all queued at once, behind the boot screen.
        // Only variants the shader seed or the cache has: the list comes from other installs, so one that would
        // need fxc here is left for the draws that ask for it (as before the seed listed variants). Keys no draw
        // asks for (variants switched off) aren't built.
        VariantPrep prep;
        std::vector<bool> drop(todo.size());
        std::vector<std::pair<size_t, const CompiledShader*>> waiting; // (todo index, a variant still compiling)
        for (size_t i = 0; i < todo.size(); i++)
        {
            const auto& [key, shaders] = todo[i];
            if (!VariantPrep::VariantKey(key))
                continue;
            if (!VariantPrep::Needs(key))
            {
                drop[i] = true;
                continue;
            }
            const auto [vs, ps] = shaders;
            while (vs->state.load() == CompiledShader::Pending || ps->state.load() == CompiledShader::Pending)
                Sleep(1);
            if (!vs->IsReady() || !ps->IsReady())
                continue; // (counted as skipped below)
            bool unavailable = false;
            const CompiledShader* b = prep.Blocking(*ps, key, false, &unavailable);
            if (unavailable)
            {
                drop[i] = true;
                prep.leftForDraws++;
            }
            else if (b)
                waiting.push_back({ i, b });
        }
        while (!waiting.empty())
        {
            std::erase_if(waiting, [&](auto& w) {
                if (w.second->state.load(std::memory_order_acquire) == CompiledShader::Pending)
                    return false;
                const auto& [key, shaders] = todo[w.first];
                bool unavailable = false;
                w.second = prep.Blocking(*shaders.second, key, false, &unavailable);
                if (unavailable)
                {
                    drop[w.first] = true;
                    prep.leftForDraws++;
                }
                return w.second == nullptr;
            });
            const auto now = std::chrono::steady_clock::now();
            if (now - lastShown > std::chrono::milliseconds(100))
            {
                lastShown = now;
                if (BootScreenCompose(L"COMPILING SHADERS", prep.Compiled(), uint32_t(prep.compiling.size()), bootFrame))
                    BootPresent(bootFrame);
                else
                {
                    g_hold.active = true;
                    HoldPresent();
                }
            }
            Sleep(5);
        }
        prep.Report("seed pipelines");
        size_t kept = 0;
        for (size_t i = 0; i < todo.size(); i++)
            if (!drop[i])
                todo[kept++] = todo[i];
        todo.resize(kept);
    }
    std::vector<std::shared_ptr<PipelineEntry>> building;
    size_t next = 0, failed = 0;
    for (;;)
    {
        // A few at a time: the pool works through them while the screen updates.
        while (next < todo.size() && building.size() - std::count_if(building.begin(), building.end(),
                   [](const auto& e) { return e->state.load() != 0; }) < 32)
        {
            const auto& [key, shaders] = todo[next++];
            const auto [vs, ps] = shaders;
            while (vs->state.load() == CompiledShader::Pending || ps->state.load() == CompiledShader::Pending)
                Sleep(1);
            if (vs->IsReady() && ps->IsReady())
                building.push_back(EnsurePipeline(*vs, *ps, key));
            else
                failed++;
        }
        const size_t done = size_t(std::count_if(building.begin(), building.end(), [](const auto& e) { return e->state.load() != 0; }));
        if (next >= todo.size() && done == building.size())
            break;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastShown > std::chrono::milliseconds(100))
        {
            lastShown = now;
            if (BootScreenCompose(L"BUILDING PIPELINES", uint32_t(done + failed), uint32_t(todo.size()), bootFrame))
                BootPresent(bootFrame);
            else
            {
                g_hold.active = true;
                HoldPresent();
            }
        }
        Sleep(5);
    }
    g_hold.active = false;
    g_lastLongHold = std::chrono::steady_clock::now();
    Log("seed pipelines: %zu built in %.1f s (%zu skipped: a shader didn't compile)", building.size(),
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), failed);
}

void PrecompileAll()
{
    if (g_precompileDone)
        return;
    g_precompileDone = true;
    // From here on the game runs: speculative finds wait for a draw that needs them.
    struct ParkAfter
    {
        ~ParkAfter() { g_compiler.park = true; }
    } parkAfter;
    if (getenv("FM2_NO_PRECOMPILE"))
        return;
    const auto start = std::chrono::steady_clock::now();
    // Only the shaders stored pipelines use: older caches also hold scan finds that never drew.
    std::vector<PipelineKey> keys = g_manifest.pending;
    std::vector<std::pair<bool, uint64_t>> shaders;
    {
        std::set<std::pair<bool, uint64_t>> used;
        for (const PipelineKey& k : keys)
            for (const auto s : { std::pair{ false, k.vs }, std::pair{ true, k.ps } })
                if (used.insert(s).second)
                    shaders.push_back(s);
    }
    g_stats.warmTotal = uint32_t(keys.size());
    g_stats.warmDone = 0;
    Log("precompile: %zu shaders and %zu pipelines stored", shaders.size(), keys.size());
    size_t nextShader = 0, nextKey = 0;
    size_t shadersInstalled = 0, pipelinesStarted = 0;
    auto lastPresent = std::chrono::steady_clock::time_point{};
    // Keys that draw with a variant pixel shader wait here for it (VariantPrep) while the rest go on.
    VariantPrep prep;
    struct VariantWait
    {
        PipelineKey key;
        const CompiledShader *vs, *ps, *blocking;
    };
    std::vector<VariantWait> variantWait;
    for (;;)
    {
        // Phase 1: load and translate shaders a batch at a time (compiles run on worker threads).
        for (int batch = 0; batch < 64 && nextShader < shaders.size(); batch++, nextShader++)
        {
            const auto [pixel, hash] = shaders[nextShader];
            if (g_r.shaders.count(hash))
                continue;
            std::vector<uint32_t> code;
            if (Manifest::LoadShader(pixel, hash, code))
            {
                GetShader(hash, code, pixel);
                shadersInstalled++;
            }
        }
        // Phase 2: start pipelines whose shaders are ready.
        for (int batch = 0; batch < 256 && nextKey < keys.size(); batch++)
        {
            const PipelineKey key = keys[nextKey];
            const CompiledShader* vs = nullptr;
            const CompiledShader* ps = nullptr;
            if (auto f = g_r.shaders.find(key.vs); f != g_r.shaders.end())
                vs = f->second.get();
            if (auto f = g_r.shaders.find(key.ps); f != g_r.shaders.end())
                ps = f->second.get();
            if (!vs || !ps)
            {
                // Shader not loaded yet: load it now (translation queues the compile).
                std::vector<uint32_t> code;
                if (!vs && Manifest::LoadShader(false, key.vs, code))
                    vs = &GetShader(key.vs, code, false);
                code.clear();
                if (!ps && Manifest::LoadShader(true, key.ps, code))
                    ps = &GetShader(key.ps, code, true);
            }
            if (!vs || !ps)
            {
                // The shader's ucode isn't on disk (cache deleted or copied without it): nothing can ever
                // build this pipeline here, so skip it; the game records it again when it draws. Waiting
                // instead hangs the boot screen forever.
                nextKey++;
                g_stats.warmDone++;
                continue;
            }
            if (vs->state.load() == CompiledShader::Pending || ps->state.load() == CompiledShader::Pending)
                break; // wait for this one to finish compiling before going on
            if (vs->state.load() == CompiledShader::Ready && ps->state.load() == CompiledShader::Ready)
            {
                if (!g_r.pipelines.count(key))
                {
                    if (const CompiledShader* b = VariantPrep::Needs(key) ? prep.Blocking(*ps, key) : nullptr)
                        variantWait.push_back({ key, vs, ps, b });
                    else
                    {
                        EnsurePipeline(*vs, *ps, key);
                        pipelinesStarted++;
                    }
                }
            }
            nextKey++;
            g_stats.warmDone++;
        }
        std::erase_if(variantWait, [&](VariantWait& w) {
            if (w.blocking->state.load(std::memory_order_acquire) == CompiledShader::Pending || (w.blocking = prep.Blocking(*w.ps, w.key)))
                return false;
            if (!g_r.pipelines.count(w.key))
            {
                EnsurePipeline(*w.vs, *w.ps, w.key);
                pipelinesStarted++;
            }
            return true;
        });
        // Done when every shader is loaded and every pipeline is built.
        size_t building = 0;
        for (auto& [k, e] : g_r.pipelines)
            if (e->state.load() == 0)
                building++;
        const bool allSent = nextShader >= shaders.size() && nextKey >= keys.size();
        if (allSent && g_compiler.jobs.load() == 0 && building == 0 && variantWait.empty())
            break;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastPresent > std::chrono::milliseconds(33))
        {
            lastPresent = now;
            // Past a moment the stored set's shaders are compiling (a first boot after a translator change
            // rebuilds them all, minutes on a large cache): the boot screen with this phase's progress, not a
            // held black frame (from ReGPU ff7b878).
            std::vector<uint8_t> bootFrame;
            if (now - start > std::chrono::seconds(2) &&
                BootScreenCompose(L"COMPILING SHADERS", uint32_t(nextKey - variantWait.size()), uint32_t(keys.size()), bootFrame))
                BootPresent(bootFrame);
            else
            {
                g_hold.active = true;
                HoldPresent();
            }
        }
        Sleep(1);
    }
    g_hold.active = false;
    prep.Report("precompile");
    // A warm start never has a long loading hold, so without this settled skipping
    // never arms and each first-time effect in a race stalls for its compile.
    if (!keys.empty())
        g_lastLongHold = std::chrono::steady_clock::now();
    // Input recordings and replays count from here: how long the boot took (shader compiles)
    // varies from run to run, the game's own timing after it doesn't.
    extern std::atomic<int64_t> g_inputEpochNs;
    g_inputEpochNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    Log("precompile: done in %.1f s (%zu shaders loaded, %zu pipelines started)",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), shadersInstalled, pipelinesStarted);

    // Every shader in the game data goes to the compile queue as well. Compiles run on
    // the background workers and the game doesn't wait for them; cached bytecode loads
    // straight away, so only the first boot pays (FM2_NO_STATIC_SHADERS=1 skips this).
    if (getenv("FM2_NO_STATIC_SHADERS"))
        return;
    const auto staticStart = std::chrono::steady_clock::now();
    size_t queued = 0;
    std::vector<const CompiledShader*> compiling;
    // The first boot's search of the game files takes a few seconds: say so on screen.
    std::vector<uint8_t> bootFrame;
    if (!StaticShadersSaved() && BootScreenCompose(L"PREPARING SHADERS", 0, 0, bootFrame))
        BootPresent(bootFrame);
    for (const ScannedShader& s : StaticShaders())
    {
        // The scanner accepts a candidate on control flow alone, and a few of what it finds in
        // the mesh files is not a shader (ucode::Plausible). Translating one fails on an opcode
        // the ISA doesn't define, after paying a translation on every boot.
        if (!ucode::Plausible(ucode::Parse(s.code.data(), uint32_t(s.code.size()), s.pixel)))
            continue;
        const uint64_t hash = Fnv(s.code.data(), s.code.size() * 4) ^ (s.pixel ? 1 : 0);
        if (g_r.shaders.count(hash))
            continue;
        g_scanKnown.insert(hash);
        const CompiledShader& cs = GetShader(hash, s.code, s.pixel, true);
        if (cs.state.load() == CompiledShader::Pending)
            compiling.push_back(&cs);
        queued++;
    }
    // Compiling them while the game runs halves the frame rate for minutes, so the first
    // boot waits here with the overlay up; later boots find the bytecode cached and
    // queue nothing.
    const int toCompile = int(compiling.size());
    Log("static shaders: %zu new, %d to compile (prepared in %.1f s)", queued, toCompile,
        std::chrono::duration<double>(std::chrono::steady_clock::now() - staticStart).count());
    if (!toCompile)
    {
        BuildSeedPipelines(bootFrame);
        return;
    }
    g_stats.staticTotal = uint32_t(toCompile);
    g_stats.staticDone = 0;
    const auto compileStart = std::chrono::steady_clock::now();
    auto lastShown = std::chrono::steady_clock::time_point{}, lastScan = std::chrono::steady_clock::now();
    for (size_t next = 0;;)
    {
        while (next < compiling.size() && compiling[next]->state.load() != CompiledShader::Pending)
            next++;
        if (next == compiling.size())
            break;
        const auto now = std::chrono::steady_clock::now();
        // The game keeps running meanwhile and builds the shaders it makes at runtime (the
        // title's among them): compile those in the same wait.
        if (now - lastScan > std::chrono::milliseconds(1500))
        {
            lastScan = now;
            ShaderScanNow(2);
            const size_t before = compiling.size();
            DrainScan(0, &compiling);
            g_stats.staticTotal += uint32_t(compiling.size() - before);
        }
        if (now - lastShown > std::chrono::milliseconds(100))
        {
            lastShown = now;
            g_stats.staticDone = uint32_t(std::count_if(compiling.begin(), compiling.end(),
                [](const CompiledShader* cs) { return cs->state.load() != CompiledShader::Pending; }));
            if (BootScreenCompose(L"COMPILING SHADERS", g_stats.staticDone.load(), g_stats.staticTotal.load(), bootFrame))
                BootPresent(bootFrame);
            else
            {
                g_hold.active = true;
                HoldPresent();
            }
        }
        Sleep(5);
    }
    g_hold.active = false;
    g_stats.staticTotal = 0;
    g_lastLongHold = std::chrono::steady_clock::now();
    Log("static shaders: %zu compiled in %.1f s (%zu found in memory meanwhile)", compiling.size(), std::chrono::duration<double>(std::chrono::steady_clock::now() - compileStart).count(), compiling.size() - size_t(toCompile));
    BuildSeedPipelines(bootFrame);
}

void RendererOnSwapImpl(uint64_t frameNumber, uint32_t frontBuffer)
{
    {
        // FM2_TRACE_DIRECT: buffers recorded last frame that the game has rewritten since.
        std::lock_guard lock(g_directTrace.mutex);
        for (auto& [address, e] : g_directTrace.seen)
            if (e.frame + 1 == g_r.frame)
            {
                g_directTrace.checked++;
                const uint64_t now = ContentHash(GuestPtr<uint8_t>(GpuPhysToGuest(address)), e.bytes);
                if (now != e.hash && g_directTrace.changed++ < 200)
                    Log("direct: %08X %u bytes (vs %016llx) rewritten after frame %llu's depth-only draw (%u of %u checked)", address, e.bytes,
                        (unsigned long long)e.vs, (unsigned long long)e.frame, g_directTrace.changed, g_directTrace.checked);
            }
    }
    void MemScanOnSwap(uint64_t frame);
    MemScanOnSwap(g_r.frame);
    if (!g_r.ok)
        return;
    PrecompileAll();
    WarmupStep();
    BeginFrameIfNeeded();
    FlushPendingUpscale();
    // A frame that rendered small but never resolved a scene (a menu): upscale what it shows
    // and stay at full size for a while (menus are drawn sharp at full size).
    // FSR 1: the whole frame, HUD included, rendered at the render scale; upscaled and sharpened
    // as it is shown (at 100%: sharpened only). Nothing depends on finding the 3D scene.
    const bool fsr1 = GetSettings().upscaler == Settings::Upscaler::Fsr1;
    if (g_upscale.fullResolveBase != ~0u && g_upscale.fullResolveBase != frontBuffer)
        g_logSceneFrames++;
    // Temporal upscalers: whether this frame had a 3D scene of its own (see Upscale::sceneOk).
    if (GetSettings().TemporalUpscaler())
    {
        const bool sceneOk = g_upscale.fullResolveBase != ~0u && g_upscale.fullResolveBase != frontBuffer;
        if (sceneOk != g_upscale.sceneOk)
        {
            static uint32_t logged = 0;
            if (logged++ < 20)
                Log("temporal: frame %llu %s: the temporal upscaler is %s from the next frame", (unsigned long long)g_r.frame,
                    sceneOk ? "has a 3D scene of its own" : "draws straight into the front buffer (showroom, menus)", sceneOk ? "on" : "off (full size)");
            g_upscale.reset = true; // no usable history across the change
        }
        g_upscale.sceneOk = sceneOk;
    }
    if (fsr1)
    {
        g_sceneScale = 1.0f;
        g_scenePhase = false;
    }
    else if (g_scenePhase && !g_upscale.switchedThisFrame)
    {
        UpscaleResolved(frontBuffer);
        g_sceneScale = 1.0f;
        g_scenePhase = false;
        g_upscale.retryFrame = g_r.frame + 120;
        g_upscale.reset = true; // the next scene has no usable history
    }
    // Show the front buffer the title resolved to; fall back to the render
    // target if it was never resolved.
    ID3D12Resource* image = C().color.Get();
    D3D12_RESOURCE_STATES imageState = D3D12_RESOURCE_STATE_COPY_SOURCE;
    auto it = g_r.resolved.find(frontBuffer);
    const bool fromResolve = it != g_r.resolved.end() && it->second.width == kWidth && it->second.height == kHeight &&
        it->second.format == DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource* graded = nullptr; // the front buffer through the display's gamma table
    if (fromResolve)
    {
        image = it->second.resource.Get();
        // SMAA at the size the frame was rendered, then FSR 1 from SMAA's output.
        ResolvedTexture shownImage = it->second;
        if (ID3D12Resource* smaa = SmaaPresent(it->second))
        {
            image = smaa;
            shownImage.resource = smaa;
        }
        if (fsr1)
            if (ID3D12Resource* fsr = Fsr1Present(shownImage))
                image = fsr;
        graded = GradeFrontBuffer(image);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = image;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        C().list->ResourceBarrier(1, &b);
    }
    // The render target is half float; without an 8-bit resolve there is
    // nothing presentable this frame.
    if (fromResolve)
        g_hold.image = it->second.resource;
    ID3D12Resource* overlay = fromResolve ? PrepareOverlay() : nullptr;
    ID3D12Resource* shown = graded ? graded : image;
    if (fromResolve)
        if (ID3D12Resource* enhanced = EnhanceFrontBuffer(shown))
            shown = enhanced;
    if (fromResolve)
        if (ID3D12Resource* pillared = PillarFrontBuffer(shown))
            shown = pillared;
    if (fromResolve)
        if (ID3D12Resource* view = ViewFrontBuffer(shown))
            shown = view;
    UINT toastW = 0, toastH = 0;
    float toastRise = 0.0f;
    ID3D12Resource* toast = fromResolve ? PrepareToast(toastW, toastH, toastRise) : nullptr;
    // Frame generation: this frame's depth, motion and HUD-less picture, before the present.
    if (ID3D12Resource* hudless = FinishFrameGen(frontBuffer, fromResolve && graded && shown == graded))
        shown = hudless;
    static LiveSwitch syncPresent("FM2_SYNC_PRESENT");
    const bool asyncEnd = !syncPresent;
    struct AsyncEnd
    {
        bool copy = false;
        ID3D12Resource *shown = nullptr, *overlay = nullptr, *toast = nullptr;
        UINT toastW = 0, toastH = 0;
        float toastRise = 0;
        UINT64 fence = 0;
    };
    static AsyncEnd asyncEnds[kFrames];
    AsyncEnd& end = asyncEnds[g_r.frameIndex];
    bool presenting = false;
    if (asyncEnd)
        end = { fromResolve, shown, overlay, toast, toastW, toastH, toastRise, 0 };
    else
        presenting =
            fromResolve && PresenterRecordCopy(C().list->Real(), shown, overlay, kOverlayW, kOverlayH, toast, toastW, toastH, toastRise);
    {
        const uint64_t traceFrame = TraceFrame();
        if (traceFrame && g_r.frame + 1 == traceFrame)
            Log("swap: front buffer %08X, %s", frontBuffer, fromResolve ? "resolved" : "not resolved: showing the render target");
    }

    static uint64_t dumpFrame = getenv("FM2_DUMP_FRAME") ? strtoull(getenv("FM2_DUMP_FRAME"), nullptr, 10) : 0;
    // A capture asked for some other way (fm2ctl capture: RendererRequestCapture) dumps that frame too.
    if (const uint64_t hot = g_hotkeyFrame.load(std::memory_order_relaxed); hot > dumpFrame && hot > g_r.frame)
        dumpFrame = hot;
    {
        // F12 in the game window: capture the next frame (frame.png, the resolves in out\res,
        // and the frame's draws in out/play.log) to report rendering bugs.
        static bool wasDown = false;
        const bool down = (GetAsyncKeyState(VK_F12) & 0x8000) != 0;
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        if (down && !wasDown && pid == GetCurrentProcessId())
        {
            g_hotkeyFrame = g_r.frame + 2;
            dumpFrame = g_r.frame + 2;
            Log("capture: F12 pressed, tracing frame %llu", (unsigned long long)dumpFrame);
        }
        wasDown = down;
    }
    // FM2_CAPTURE_TALL=1: the same capture as F12, once a pass taller than the screen was drawn.
    {
        static LiveSwitch captureTall("FM2_CAPTURE_TALL");
        static bool capturedTall = false;
        if (captureTall && !capturedTall && g_tallSeen)
        {
            capturedTall = true;
            dumpFrame = g_r.frame + 1; // the frame the tall pass was drawn in (already being traced)
            Log("capture: tall pass seen, dumping frame %llu", (unsigned long long)dumpFrame);
        }
    }
    // FM2_CAPTURE_AT=<seconds>: the same capture as F12, that long after the start (for replays).
    {
        static const double captureAt = getenv("FM2_CAPTURE_AT") ? atof(getenv("FM2_CAPTURE_AT")) : 0;
        static const auto captureStart = std::chrono::steady_clock::now();
        static bool captured = false;
        if (captureAt > 0 && !captured && std::chrono::duration<double>(std::chrono::steady_clock::now() - captureStart).count() >= captureAt)
        {
            captured = true;
            g_hotkeyFrame = g_r.frame + 2;
            dumpFrame = g_r.frame + 2;
            Log("capture: FM2_CAPTURE_AT reached, tracing frame %llu", (unsigned long long)dumpFrame);
        }
    }
    ++g_r.frame;
    g_depthLastFrame = std::exchange(g_depthThisFrame, false);
    if (static bool lastRace = false; OutputWide() > 1.001f && RaceView() != lastRace)
    {
        lastRace = RaceView();
        Log("ultrawide: frame %llu %s (camera %d, depth %d)", (unsigned long long)g_r.frame, lastRace ? "race" : "menu", int(CameraAspectWidened()), int(g_depthLastFrame));
    }
    prehash::StartFrame();
    DebugOnSwap(g_r.frame);
    if (int st = g_drawStats.load(); st) // drawstats: arm at one swap, stop at the next
        g_drawStats = st == 1 ? 2 : 0;
    // The debug server's "shot": this frame (when it has a picture), to the file it names.
    std::string shotPath;
    const bool shot = fromResolve && DebugShotPending(shotPath);
    if (shot)
        dumpFrame = g_r.frame;
    // FM2_DUMP_AT=<seconds>: dump the first resolved frame after that long (comparable
    // screenshots whatever the frame rate).
    {
        static const double dumpAt = getenv("FM2_DUMP_AT") ? atof(getenv("FM2_DUMP_AT")) : 0;
        static const auto start = std::chrono::steady_clock::now();
        if (dumpAt > 0 && !dumpFrame && fromResolve && std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() >= dumpAt)
            dumpFrame = g_r.frame;
        // Test tooling: FM2_DUMP_AFTER_RACE=<frames>: the dump (or sweep) starts that many frames after the race view is
        // up (12 frames in a row of over 300 draws: loading and menu screens draw far fewer), so captures of different
        // builds start at the same point of the race whatever their load time.
        static const int afterRace = getenv("FM2_DUMP_AFTER_RACE") ? atoi(getenv("FM2_DUMP_AFTER_RACE")) : -1;
        static uint64_t raceFrame = 0;
        static uint32_t busyRun = 0;
        if (afterRace >= 0 && !dumpFrame && fromResolve)
        {
            busyRun = g_r.drawsThisFrame.load() > 300 ? busyRun + 1 : 0;
            if (!raceFrame && busyRun >= 12)
                raceFrame = g_r.frame;
            if (raceFrame && g_r.frame >= raceFrame + uint64_t(afterRace))
                dumpFrame = g_r.frame;
        }
    }
    g_tile = TileState{};
    static LiveSwitch dumpSecond("FM2_SKIP_VS");
    static const uint64_t dumpEvery = getenv("FM2_DUMP_EVERY") ? strtoull(getenv("FM2_DUMP_EVERY"), nullptr, 10) : 0;
    static uint32_t sweepCountForDump = [] { uint32_t a = 0, b = 0, c = 0; if (const char* e = getenv("FM2_SWEEP")) sscanf(e, "%u,%u,%u", &a, &b, &c); return c; }();
    const bool sweepDump = fromResolve && sweepCountForDump && dumpFrame && g_r.frame >= dumpFrame && g_r.frame < dumpFrame + sweepCountForDump;
    const bool wantDump = sweepDump || (fromResolve && ((dumpFrame && (g_r.frame == dumpFrame || (dumpSecond && g_r.frame == dumpFrame + 1))) || (dumpEvery && g_r.frame % dumpEvery == 0)));
    // FM2_FLASH_WATCH (live): every frame is read back and its brightness and saturation compared with the
    // frames before; a frame that jumps is written to out/flash with its neighbours (slow: a test tool).
    static LiveSwitch flashWatch("FM2_FLASH_WATCH");
    const bool dump = wantDump;
    if (flashWatch && fromResolve && !dump)
    {
        // Copied into this frame slot's own buffer and read when the slot comes round again (FlashWatchRead):
        // no wait for the GPU, so the frame pacing stays as it is without the watch.
        FrameResources& wf = Frame();
        const UINT ww = OutputWidth(), wh = OutputHeight(), pitch = (ww * 4 + 255) & ~255u;
        if (!wf.watch || wf.watchW != ww || wf.watchH != wh)
        {
            wf.watch = CreateBuffer(UINT64(pitch) * wh, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            wf.watchW = ww;
            wf.watchH = wh;
        }
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = wf.watch.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, ww, wh, 1, pitch };
        src.pResource = shown;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        wf.watchFrame = g_r.frame;
        wf.watchPending = true;
    }
    // Auto-drive: the picture it steers by, every third frame, read back when this slot comes round.
    if (fromResolve && !dump && AutodriveOn() && g_r.frame % 3 == 0)
        CaptureDriveFrame(shown, OutputWidth(), OutputHeight());
    if (dump)
    {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = g_r.readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, OutputWidth(), OutputHeight(), 1, (OutputWidth() * 4 + 255) & ~255u };
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = shown;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    // FM2_DUMP_RESOLVES=1 (with FM2_DUMP_FRAME): also write every resolved texture to out/res.
    static std::vector<ResolveDump> resolveDumps;
    resolveDumps.clear();
    if (dump && (getenv("FM2_DUMP_RESOLVES") || (g_hotkeyFrame.load() && g_r.frame == dumpFrame)))
    {
        auto add = [&](uint32_t base, ResolvedTexture& r, int variant) {
            if (!r.resource)
                return;
            ResolveDump d;
            d.base = base;
            d.variant = variant;
            d.width = r.hostWidth; // the texture's own size
            d.height = r.hostHeight;
            d.format = r.format;
            const UINT bpp = r.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
            d.pitch = (d.width * bpp + 255) & ~255u;
            d.buffer = CreateBuffer(UINT64(d.pitch) * d.height, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_RESOURCE_BARRIER bar{};
            bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bar.Transition.pResource = r.resource.Get();
            bar.Transition.Subresource = 0;
            bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            C().list->ResourceBarrier(1, &bar);
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = d.buffer.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = { r.format, d.width, d.height, 1, d.pitch };
            src.pResource = r.resource.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            C().list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            std::swap(bar.Transition.StateBefore, bar.Transition.StateAfter);
            C().list->ResourceBarrier(1, &bar);
            resolveDumps.push_back(std::move(d));
        };
        for (auto& [base, r] : g_r.resolved)
        {
            add(base, r, 0);
            int v = 1;
            for (ResolvedTexture& spare : r.spares)
                add(base, spare, v++);
        }
    }
    if (fromResolve)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = image;
        b.Transition.Subresource = 0;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        C().list->ResourceBarrier(1, &b);
        if (graded)
        {
            b.Transition.pResource = graded;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            C().list->ResourceBarrier(1, &b);
        }
    }

    FlushIndexCopies(); // this frame's index uploads into the arena, after its draws
    FlushVertexCopies();
    if (g_gpuPasses && g_passQueries && !g_passMarks[UINT(&Frame() - g_r.frames)].empty())
    {
        const UINT frameIndex = UINT(&Frame() - g_r.frames);
        PassMark("frame end %u%u", 0, 0);
        const UINT n = UINT(g_passMarks[frameIndex].size());
        C().list->ResolveQueryData(g_passQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * kPassMarks, n, g_passReadback.Get(),
            UINT64(frameIndex) * kPassMarks * 8);
    }
    if (g_gpuStats && g_statsHeap)
    {
        const UINT frameIndex = UINT(&Frame() - g_r.frames);
        C().list->EndQuery(g_statsHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, frameIndex);
        C().list->ResolveQueryData(g_statsHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, frameIndex, 1, g_statsReadback.Get(),
            UINT64(frameIndex) * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        g_statsPending[frameIndex] = true;
    }
    if (g_timestamps)
    {
        const UINT frameIndex = UINT(&Frame() - g_r.frames);
        C().list->EndQuery(g_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 2 + 1);
        C().list->ResolveQueryData(g_timestamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, frameIndex * 2, 2, g_timestampReadback.Get(), UINT64(frameIndex) * 16);
        Frame().timed = true;
    }
    // Hyper draw culling: this frame's pixel counts, copied before the frame is submitted (read when its slot comes back).
    if (const UINT slot = UINT(&Frame() - g_r.frames); drawcull::g_heap && drawcull::g_readback && drawcull::g_used[slot])
        C().list->ResolveQueryData(drawcull::g_heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot * drawcull::kPerFrame, drawcull::g_used[slot],
            drawcull::g_readback.Get(), UINT64(slot) * drawcull::kPerFrame * 8);
    if (asyncEnd)
    {
        // The fence value is taken here, in order with the draw thread's other signals (which flush this first).
        Frame().fence = g_r.nextFence++;
        end.fence = Frame().fence;
        g_asyncEndPending.store(true, std::memory_order_release);
        C().list->Call(
            [](ID3D12GraphicsCommandList* l, void* ctx) {
                const AsyncEnd& e = *static_cast<const AsyncEnd*>(ctx);
                t_inAsyncEnd = true;
                const bool show = e.copy && PresenterRecordCopy(l, e.shown, e.overlay, kOverlayW, kOverlayH, e.toast, e.toastW, e.toastH, e.toastRise);
                l->Close();
                ID3D12CommandList* lists[] = { l };
                SubmitLists(1, lists);
                if (show)
                    PresenterPresentAsync();
                g_r.queue->Signal(g_r.fence.Get(), e.fence);
                t_inAsyncEnd = false;
                g_asyncEndPending.store(false, std::memory_order_release);
            },
            &end);
        g_asyncFrameEnded = true;
    }
    else
    {
        C().list->Close();
        ID3D12CommandList* lists[] = { C().list->Real() };
        SubmitLists(1, lists);
        if (presenting)
            PresenterPresentAsync(); // on the presenter's thread: Present was 4-5% of the command processor
        Frame().fence = g_r.nextFence++;
        g_r.queue->Signal(g_r.fence.Get(), Frame().fence);
    }
    g_r.listOpen = false;

    if (dump)
    {
        g_r.fence->SetEventOnCompletion(Frame().fence, g_r.fenceEvent);
        WaitForSingleObject(g_r.fenceEvent, INFINITE);
        for (ResolveDump& d : resolveDumps)
        {
            uint8_t* mapped = nullptr;
            d.buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
            std::vector<uint8_t> out(size_t(d.width) * d.height * 4);
            for (UINT y = 0; y < d.height; y++)
                for (UINT x = 0; x < d.width; x++)
                {
                    uint8_t* o = &out[(size_t(y) * d.width + x) * 4];
                    if (d.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                    {
                        const uint16_t* h = reinterpret_cast<const uint16_t*>(mapped + size_t(y) * d.pitch) + x * 4;
                        for (int c = 0; c < 4; c++)
                        {
                            const uint32_t e = (h[c] >> 10) & 31, m = h[c] & 1023;
                            float f = e == 0 ? m / 1024.0f * 6.1035e-5f : e == 31 ? 65504.0f : (1.0f + m / 1024.0f) * std::ldexp(1.0f, int(e) - 15);
                            if (h[c] & 0x8000)
                                f = -f;
                            o[c] = uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
                        }
                    }
                    else if (d.format == DXGI_FORMAT_R32_FLOAT)
                    {
                        const float f = reinterpret_cast<const float*>(mapped + size_t(y) * d.pitch)[x];
                        if (x == 0 && y == 0)
                            d.minDepth = d.maxDepth = f;
                        d.minDepth = std::min(d.minDepth, f);
                        d.maxDepth = std::max(d.maxDepth, f);
                        if (f > 0.0f && f < 1.0f)
                            d.midCount++;
                        o[0] = o[1] = o[2] = uint8_t(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
                        o[3] = 255;
                    }
                    else
                        memcpy(o, mapped + size_t(y) * d.pitch + x * 4, 4);
                    o[3] = 255;
                }
            d.buffer->Unmap(0, nullptr);
            if (d.format == DXGI_FORMAT_R32_FLOAT)
                Log("resolve dump: depth %08X %ux%u min %g max %g strictly-inside %llu", d.base, d.width, d.height, d.minDepth, d.maxDepth,
                    (unsigned long long)d.midCount);
            std::filesystem::create_directories("out/res");
            char name[96];
            snprintf(name, sizeof(name), "out/res/%08X_%ux%u_v%d.png", d.base, d.width, d.height, d.variant);
            WritePng(name, d.width, d.height, out);
        }
        resolveDumps.clear();
        uint8_t* data = nullptr;
        g_r.readback->Map(0, nullptr, reinterpret_cast<void**>(&data));
        // Written at the render size; the region probes below work on a 1280x720 copy.
        const uint32_t dw = OutputWidth(), dh = OutputHeight(), dpitch = (dw * 4 + 255) & ~255u;
        std::vector<uint8_t> full(size_t(dw) * dh * 4);
        for (uint32_t y = 0; y < dh; y++)
            memcpy(&full[size_t(y) * dw * 4], data + size_t(y) * dpitch, size_t(dw) * 4);
        g_r.readback->Unmap(0, nullptr);
        for (size_t i = 3; i < full.size(); i += 4)
            full[i] = 255;
        if (wantDump)
        {
        std::vector<uint8_t> rgba(size_t(kWidth) * kHeight * 4);
        for (uint32_t y = 0; y < kHeight; y++)
            for (uint32_t x = 0; x < kWidth; x++)
                memcpy(&rgba[(size_t(y) * kWidth + x) * 4], &full[(size_t(y) * dh / kHeight * dw + size_t(x) * dw / kWidth) * 4], 4);
        static const uint64_t every = getenv("FM2_DUMP_EVERY") ? strtoull(getenv("FM2_DUMP_EVERY"), nullptr, 10) : 0;
        // FM2_REGION_HASH="x,y,w,h" (with FM2_DUMP_EVERY): instead of a PNG, log a hash of the bright
        // pixels in that part of the output, to see how often it changes (text, animations).
        static uint32_t rx = 0, ry = 0, rw = 0, rh = 0;
        static const bool regionHash = [] {
            const char* e = getenv("FM2_REGION_HASH");
            return e && sscanf(e, "%u,%u,%u,%u", &rx, &ry, &rw, &rh) == 4;
        }();
        if (regionHash && every && g_r.frame % every == 0)
        {
            uint64_t h = 0xCBF29CE484222325ull;
            for (uint32_t y = ry; y < ry + rh && y < dh; y++)
                for (uint32_t x = rx; x < rx + rw && x < dw; x++)
                {
                    const uint8_t* px = &full[(size_t(y) * dw + x) * 4];
                    h = (h ^ (std::max({ px[0], px[1], px[2] }) > 90 ? 1u : 0u)) * 0x100000001B3ull;
                }
            Log("region: frame %llu hash %08X", (unsigned long long)g_r.frame, uint32_t(h ^ (h >> 32)));
        }
        else if (every && g_r.frame % every == 0 && g_r.frame != dumpFrame)
        {
            char name[64];
            std::filesystem::create_directories("out/frames");
            snprintf(name, sizeof(name), "out/frames/%05llu.png", (unsigned long long)g_r.frame);
            WritePng(name, dw, dh, full);
        }
        else if (sweepDump && getenv("FM2_SWEEP_STAT"))
        {
            // FM2_SWEEP_STAT="x,y,w,h": log the region's mean colour instead of writing a PNG.
            uint32_t x0 = 0, y0 = 0, w = 1, h = 1;
            sscanf(getenv("FM2_SWEEP_STAT"), "%u,%u,%u,%u", &x0, &y0, &w, &h);
            uint64_t sum[3] = {};
            for (uint32_t y = y0; y < y0 + h && y < kHeight; y++)
                for (uint32_t x = x0; x < x0 + w && x < kWidth; x++)
                    for (int c = 0; c < 3; c++)
                        sum[c] += rgba[(size_t(y) * kWidth + x) * 4 + c];
            Log("sweep %llu: %llu %llu %llu", (unsigned long long)(g_r.frame - dumpFrame), (unsigned long long)(sum[0] / (w * h)),
                (unsigned long long)(sum[1] / (w * h)), (unsigned long long)(sum[2] / (w * h)));
        }
        else if (sweepDump)
        {
            std::filesystem::create_directories("out/sweep");
            char name[64];
            snprintf(name, sizeof(name), "out/sweep/%03llu.png", (unsigned long long)(g_r.frame - dumpFrame));
            // Test tooling: the PNG is encoded on its own thread so a frame sequence isn't slowed by the writes
            // (the game runs on real time: a stalled frame jumps the scene ahead). FM2_SWEEP_SYNC=1: as before.
            if (getenv("FM2_SWEEP_SYNC"))
                WritePng(name, dw, dh, full);
            else
                std::thread([n = std::string(name), dw, dh, px = full]() { WritePng(n.c_str(), dw, dh, px); }).detach();
        }
        else if (shot && g_r.frame == dumpFrame)
        {
            std::error_code ec;
            if (const auto dir = std::filesystem::path(shotPath).parent_path(); !dir.empty())
                std::filesystem::create_directories(dir, ec);
            WritePng(shotPath.c_str(), dw, dh, full);
            DebugShotDone(shotPath);
        }
        else
            WritePng(g_r.frame == dumpFrame ? "frame.png" : "frame2.png", dw, dh, full);
        Log("renderer: wrote frame.png (frame %llu: %u draws, %u skipped)", (unsigned long long)frameNumber, g_r.drawsThisFrame.load(),
            g_r.skippedThisFrame.load());
        RendererMarkCaptureComplete();
        }
    }
    // Frame times since the last line: the average, the slowest 1% and the GPU's share.
    static std::vector<float> frameMs;
    static auto lastFrameAt = std::chrono::steady_clock::now();
    const auto frameAt = std::chrono::steady_clock::now();
    frameMs.push_back(std::chrono::duration<float, std::milli>(frameAt - lastFrameAt).count());
    FpsMeterFrame(frameMs.back());
    lastFrameAt = frameAt;
    if (frameNumber % 600 == 0)
    {
        Log("renderer: frame %llu: %u draws, %u skipped, %zu shaders, %zu pipelines, %zu textures (%llu MB, %zu heaps)", (unsigned long long)frameNumber,
            g_r.drawsThisFrame.load(), g_r.skippedThisFrame.load(), g_r.shaders.size(), g_r.pipelines.size(), g_r.textures.size(),
            (unsigned long long)(g_texturePool.liveBytes >> 20), g_texturePool.heaps.size());
        double sum = 0;
        for (float ms : frameMs)
            sum += ms;
        const size_t worst = frameMs.size() / 100;
        std::nth_element(frameMs.begin(), frameMs.begin() + worst, frameMs.end(), std::greater<float>());
        Log("renderer: frames %.2f ms average, %.2f ms 1%% slowest, GPU %.2f ms", frameMs.empty() ? 0.0 : sum / frameMs.size(),
            frameMs.empty() ? 0.0 : double(frameMs[worst]), g_logGpuFrames ? g_logGpuMs / g_logGpuFrames : 0.0);
        // The same frames as one line for bug reports: the frame rate, what held it there (the frame rate cap,
        // vsync, the graphics card or the processor) and the upscaling settings in use, so reports from players
        // trying FSR 3 and frame generation can be compared with and without them. The GPU's time is our own
        // command list's (start to end); AMD's frame generation work runs after it and is not in it.
        if (!frameMs.empty())
        {
            const Settings& st = GetSettings();
            const double avg = sum / frameMs.size(), gpu = g_logGpuFrames ? g_logGpuMs / g_logGpuFrames : 0.0;
            const double cap = st.maxFps ? 1000.0 / st.maxFps : 0.0, refresh = 1000.0 / DisplayRefreshHz();
            const char* limit = avg <= 0 ? "unknown"
                : cap > 0 && avg > cap * 0.97 && avg < cap * 1.03 ? "the frame rate cap"
                : st.vsync && avg > refresh * 0.97 && avg < refresh * 1.03 ? "vsync"
                : gpu >= avg * 0.85 ? "the graphics card (GPU-bound)"
                : gpu <= avg * 0.60 ? "the processor (CPU-bound)" : "both (GPU busy most of the frame)";
            static const char* const upscalers[] = { "off", "FSR 1", "FSR 3", "DLSS", "FSR 4" };
            static uint64_t madeBefore = 0;
            const uint64_t made = FsrFgMade() - madeBefore;
            madeBefore = FsrFgMade();
            char generated[96] = "off";
            if (FsrFgHasSwapChain())
                snprintf(generated, sizeof(generated), "ON, %llu frames made (about %.0f fps shown)", (unsigned long long)made,
                    1000.0 / avg * (1.0 + double(made) / frameMs.size()));
            else if (st.frameGen)
                snprintf(generated, sizeof(generated), "set but not running (needs FSR 3 / 4 at the start)");
            Log("performance: %.1f fps rendered, limited by %s (frame %.2f ms, GPU %.2f ms = %.0f%%); %zu of %zu frames in a race; "
                "%ux%u, upscaling %s at %u%%, frame generation %s, MSAA %ux, SMAA %u, cap %u, vsync %s",
                1000.0 / avg, limit, avg, gpu, avg > 0 ? 100.0 * gpu / avg : 0.0, size_t(std::min<size_t>(g_logSceneFrames, frameMs.size())), frameMs.size(),
                st.width, st.height, upscalers[std::min<uint32_t>(uint32_t(st.upscaler), 4)], st.upscaler == Settings::Upscaler::Off ? 100u : st.renderScale,
                generated, st.msaa, st.smaa, st.maxFps, st.vsync ? "on" : "off");
        }
        g_logSceneFrames = 0;
        if (stablegeo::g_on)
        {
            Log("stable geometry: %.0f%% of draws with large buffers read video memory; %.1f MB of copies in use, %llu dropped after a change, %llu stale (checked with FM2_VERTEX_VERIFY only)",
                100.0 * double(stablegeo::g_statHits) / double(std::max<uint64_t>(stablegeo::g_statDraws, 1)), double(stablegeo::g_statResident) / 1048576.0,
                (unsigned long long)stablegeo::g_statDropped, (unsigned long long)stablegeo::g_statStale);
            stablegeo::g_statHits = stablegeo::g_statDraws = stablegeo::g_statDropped = stablegeo::g_statStale = 0;
        }
        if (g_vertexArena.buffer && !frameMs.empty())
            Log("vertex arena: %.1f MB hashed, %.2f MB uploaded a frame, %llu MB of %llu used", double(g_vertexArena.hashed) / frameMs.size() / 1048576.0,
                double(g_vertexArena.uploaded) / frameMs.size() / 1048576.0, (unsigned long long)(g_vertexArena.used >> 20),
                (unsigned long long)(VertexArena::kBytes >> 20));
        g_vertexArena.hashed = g_vertexArena.uploaded = 0;
        frameMs.clear();
        g_logGpuMs = 0;
        g_logGpuFrames = 0;
    }
    g_r.drawsThisFrame = g_r.skippedThisFrame = 0;
    g_r.frameIndex = (g_r.frameIndex + 1) % kFrames;
}

bool RendererTracing()
{
    const uint64_t traceFrame = TraceFrame();
    return traceFrame && g_r.frame + 1 == traceFrame;
}

// The camera aspect the game is given (hooks/camera_aspect.cpp): 16/9 widened by the view
// extent, so its projection and frustum culling cover the wider view.
float GameAspect()
{
    return 16.0f / 9.0f * ViewExtent();
}

void RendererSetGammaEntry(uint32_t index, uint32_t rgb10)
{
    if (index < 256)
    {
        g_gammaTable[index].store(rgb10, std::memory_order_relaxed);
        g_gammaSet.store(true, std::memory_order_relaxed);
    }
}

bool RendererDisplayGamma(float points[17])
{
    if (!g_gammaSet.load(std::memory_order_relaxed))
        return false;
    bool identity = true;
    for (uint32_t k = 0; k <= 16; k++)
    {
        const float at = k * 255.0f / 16.0f;
        const uint32_t i = std::min(uint32_t(at), 254u);
        const float t = at - float(i);
        const float a = float((g_gammaTable[i].load(std::memory_order_relaxed) >> 10) & 0x3FF) / 1023.0f;
        const float b = float((g_gammaTable[i + 1].load(std::memory_order_relaxed) >> 10) & 0x3FF) / 1023.0f;
        points[k] = a + (b - a) * t;
        identity &= std::fabs(points[k] - k / 16.0f) < 0.002f;
    }
    return !identity;
}

// The debug server's "capture": what F12 does.
void RendererRequestCapture()
{
    g_captureComplete.store(false, std::memory_order_release);
    if (VulkanRendererEnabled())
    {
        std::filesystem::create_directories("out");
        std::ofstream("out/capture.request").put('\n');
        return;
    }
    g_hotkeyFrame = g_r.frame + 2; // two ahead, as F12: the next frame may already be part drawn
}

bool RendererCaptureComplete()
{
    return g_captureComplete.load(std::memory_order_acquire);
}

void RendererMarkCaptureComplete()
{
    g_captureComplete.store(true, std::memory_order_release);
}

// The debug server's "ps HASH [EXPR]": an empty expression drops the edit. Returns the alias (0 if dropped).
uint64_t RendererEditPixelShader(uint64_t hash, const std::string& expr)
{
    static std::atomic<uint64_t> serial{ 0 };
    std::lock_guard lock(g_psEditMutex);
    if (auto it = g_psEditAlias.find(hash); it != g_psEditAlias.end())
    {
        g_psEditExpr.erase(it->second);
        g_psEditAlias.erase(it);
    }
    uint64_t alias = 0;
    if (!expr.empty())
    {
        alias = hash ^ (0x9E3779B97F4A7C15ull * ++serial) ^ 0xD3B6000000000000ull;
        g_psEditAlias[hash] = alias;
        g_psEditExpr[alias] = expr;
        g_psEditEver.insert(alias);
        g_psEditMade.store(true, std::memory_order_relaxed);
    }
    g_psEdits = !g_psEditAlias.empty();
    return alias;
}

// The debug server's "hlsl HASH": the shader's translated source ("" if it hasn't been seen).
std::string RendererShaderHlsl(uint64_t hash)
{
    std::lock_guard lock(g_shaderMutex);
    auto it = g_r.shaders.find(hash);
    if (it == g_r.shaders.end())
        return {};
    const CompiledShader* cs = it->second.get();
    return cs->hlslSource ? cs->hlslSource->info.hlsl : cs->info.hlsl;
}

// Whether a live edit's alias is drawing: its shader compiled and a pipeline with it built.
bool RendererPsEditReady(uint64_t alias)
{
    std::lock_guard lock(g_shaderMutex);
    auto it = g_r.shaders.find(alias);
    if (it == g_r.shaders.end() || !it->second->IsReady())
        return false;
    for (const auto& [key, entry] : g_r.pipelines)
        if ((key.ps == alias || key.vs == alias) && entry->state.load(std::memory_order_acquire) == 1)
            return true;
    return false;
}

// drawstats: counts the next whole frame's draws by shader pair (blocks until it's done).
std::string RendererDrawStats()
{
    {
        std::lock_guard lock(g_drawStatsMutex);
        g_drawStatsCounts.clear();
    }
    g_drawStats = 1;
    for (int i = 0; i < 400 && g_drawStats.load() != 0; i++)
        Sleep(5);
    std::lock_guard lock(g_drawStatsMutex);
    std::string out;
    char buf[96];
    for (const auto& [k, n] : g_drawStatsCounts)
    {
        snprintf(buf, sizeof(buf), "%s{\"vs\":\"%016llx\",\"ps\":\"%016llx\",\"draws\":%u}", out.empty() ? "" : ",", (unsigned long long)k.first,
            (unsigned long long)k.second, n);
        out += buf;
    }
    return out;
}

bool RendererOverlayPixels(const uint8_t*& rgba, uint32_t& width, uint32_t& height, uint32_t& visibleHeight, uint64_t& version)
{
    std::vector<std::string> lines;
    g_overlay.visible = OverlayWanted(lines);
    if (!g_overlay.visible)
        return false;
    std::string text;
    for (const auto& line : lines)
        text += line + "\n";
    const auto now = std::chrono::steady_clock::now();
    static uint64_t rendered = 0;
    if (g_overlay.cpuPixels.empty() || (text != g_overlay.lastText && now - g_overlay.lastRender > std::chrono::milliseconds(200)))
    {
        RenderOverlayPixels(lines, g_overlay.cpuPixels);
        g_overlay.lastText = text;
        g_overlay.lastRender = now;
        rendered++;
    }
    rgba = reinterpret_cast<const uint8_t*>(g_overlay.cpuPixels.data());
    width = kOverlayW;
    height = kOverlayH;
    visibleHeight = g_overlay.height;
    version = rendered;
    return g_overlay.cpuPixels.size() == size_t(kOverlayW) * kOverlayH;
}

void RendererOverlayImage(uint32_t width, uint32_t height, std::vector<uint8_t>& rgba)
{
    if (rgba.size() != size_t(width) * height * 4)
        return;
    const uint8_t* source = nullptr;
    uint32_t overlayWidth = 0, overlayHeight = 0, visibleHeight = 0;
    uint64_t version = 0;
    if (!RendererOverlayPixels(source, overlayWidth, overlayHeight, visibleHeight, version))
        return;
    const uint32_t copyWidth = std::min(overlayWidth, width > 24 ? width - 24 : 0);
    const uint32_t copyHeight = std::min(visibleHeight, height > 24 ? height - 24 : 0);
    for (uint32_t y = 0; y < copyHeight; y++)
        memcpy(rgba.data() + (size_t(y + 24) * width + 24) * 4, source + size_t(y) * overlayWidth * 4, size_t(copyWidth) * 4);
}

// The graphics options screen (hooks/graphics_menu.cpp): `change` edits the settings at the next frame start.
void RendererChangeSettings(std::function<void(Settings&)> change)
{
    std::lock_guard lock(g_settingsChangeMutex);
    g_settingsChange = std::move(change);
}

// The Vulkan renderer's compile activity, once a frame, in the counters the overlay reads: it compiles on its own
// threads and never touched these, so the pop-up stayed hidden on that path. Totals so far; `running` compiles in
// progress, described by `what`; `waited` when a draw this frame had to wait for a compile (the overlay then stays up
// for a few seconds); the pipeline warm-up and the first-boot shader compile as done / total (total 0: none).
void RendererReportCompiles(const RendererCompileReport& r)
{
    g_stats.shadersBuilt = r.shadersBuilt;
    g_stats.shadersCached = r.shadersCached;
    g_stats.pipelinesBuilt = r.pipelinesBuilt;
    g_stats.pipelinesLoaded = r.pipelinesCached;
    {
        std::lock_guard lock(g_stats.mutex);
        if (r.running && !g_stats.busy.load())
            g_stats.currentSince = std::chrono::steady_clock::now();
        g_stats.current = r.what ? r.what : "";
        g_stats.busy = int(r.running);
    }
    if (r.waited)
        g_stats.lastColdMs = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    g_stats.warmDone = r.warmDone;
    g_stats.warmTotal = r.warmTotal;
    g_stats.staticDone = r.staticDone;
    g_stats.staticTotal = r.staticTotal;
}

// The window was closed: the process exits right after this. The Vulkan pipeline cache is otherwise only written
// by the periodic save in renderer_vk.cpp, so a short session would lose what it built.
void RendererSaveOnClose()
{
#if defined(FM2_VULKAN)
    if (VulkanRendererEnabled())
        RendererVkSavePipelineCache();
#endif
}
