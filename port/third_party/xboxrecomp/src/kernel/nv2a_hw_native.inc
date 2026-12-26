/* RE-SoT: explicit GPU encoder shared by SDL GPU's native D3D12 and Vulkan
 * drivers. No D3D11 device, command context, 11On12 or DXVK is used here.
 * RE-SoT: supported vertex programs use vs_uber, with CPU fallback; triangles,
 * register combiners, blending, depth tests and render targets run on the GPU.
 * SDL owns native resource barriers, command submission and resource retirement.
 * Included after the common NV2A/D3D11 helpers, not a standalone translation unit. */
#include <SDL3/SDL.h>
#include "nv2a_native_shaders.h"
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h> /* reWW: CRC32C for the resident hashes */
#endif
#include "nv2a_native_scale.h" /* RE-SoT: Android percentage scales. */
#include "nv2a_native_simple.h" /* RE-SoT: exact mobile combiner whitelist. */
#include "nv2a_native_device.h" /* RE-SoT: shared tested feature contract. */
#include "nv2a_native_compat.h" /* RE-SoT: bounded device workaround; environment override for A/B. */
#include "nv2a_texture_probe.h" /* RE-SoT: separate source/upload/mip corruption using readbacks. */
#include "resot_geometry_cache.h" /* RE-SoT: reuse immutable input geometry, keep per-draw constants live. */
#include "nv2a_hw_native_visibility.inc"
static NgVisibility s_ng_visibility; /* RE-SoT: retail-only counting, shared native drivers. */
static int s_ng_compat; /* RE-SoT: reference GPU shaders, not the CPU vertex interpreter. */
static int s_ng_compact_pipelines; /* RE-SoT: Mali must not compile the large reference PSO just to wait for a compact one. */
#if (defined(__ANDROID__) || defined(__SWITCH__))
/* RE-SoT: Android links the patched SDL directly; the query table is not
 * looked up in a DLL that may be absent (port/third_party/sdl-gpu-query). */
extern const ResotGpuQueryAPI *SDLCALL RESOT_GetVulkanQueryAPI(Uint32 version);
extern void SDLCALL RESOT_SetVulkanPipelineCachePath(const char *path);
extern bool SDLCALL RESOT_SaveVulkanPipelineCache(SDL_GPUDevice *device);
#endif
/* RE-SoT: persistent Vulkan pipeline cache (resot_pipeline_cache_vulkan.inc).
 * Optional on Windows, where an older SDL3.dll lacks the exports. */
static void (SDLCALL *s_ng_cache_path)(const char *);
static bool (SDLCALL *s_ng_cache_save)(SDL_GPUDevice *);

#include "resot_native_vsh.h" /* RE-SoT: exact small-register program admission. */
#include "shader_compiler.h" /* RE-SoT: shared Windows/Android native compiler. */
#include "resot_native_translate.h" /* RE-SoT: immutable vertex translation. */
#include "resot_native_specialize.h" /* RE-SoT: constant Vulkan combiner programs. */
#if defined(__SWITCH__)
#include "reww_ps_glsl.h" /* reWW: the same programs, written short */
/* RESOT_PS_SHORT=0: the specialized template and the shared one-stage programs, as before. */
static int ng_ps_short(void)
{
    static int on=-1;
    if(on<0) { const char *e=getenv("RESOT_PS_SHORT"); on=!(e && *e=='0'); }
    return on;
}
#define NG_PS_TEXT 12288
extern SDL_GPUShader *resot_dk_shader_from_glsl(const char *glsl,uint32_t flat_slots,uint32_t cube_slots);
extern int resot_dk_prep_glsl(const char *glsl,uint64_t key,uint32_t flat_slots,uint32_t cube_slots);
#endif
#if defined(__SWITCH__)
static int s_ng_host_ring; /* reWW: the geometry rings are CPU-written (RESOT_RingWrite) */
#endif
/* RE-SoT: the specialization key reads only these immutable program words. */
_Static_assert(sizeof(HwPsConst)==200*4 && offsetof(HwPsConst,ctl)==96*4 &&
               offsetof(HwPsConst,tscale)==116*4 && offsetof(HwPsConst,misc)==132*4 &&
               offsetof(HwPsConst,border_info)==152*4,"Native fragment constant ABI changed");

typedef struct {
    SDL_GPUTexture *color, *depth;
    uint32_t offset, w, h, sc, frame;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    SDL_GPUTexture *feedback; /* RE-WW: pre-draw snapshot for self sampling. */
    uint64_t feedback_draw;
    uint64_t written, feedback_written; /* RE-WW: s_ng_write_clock at the last write / snapshot */
#endif
    /* RE-SoT: guest RAM under the target when the GPU last drew it (see
     * ng_surface_stale); the host image lives only on the host. */
    uint32_t bytes, ram_hash, ram_frame, ram_checked;
    int ram_stale; /* RE-SoT: RAM alias validity is independent of the displayed GPU image. */
    int clear_pending; /* RE-SoT: a full clear waiting for the next pass's load op (ng_clear). */
    SDL_FColor clear_color;
    int zonly; /* reT2T: stands in for "no colour target" (ng_shadows_on) */
} NgSurface;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
static uint64_t s_ng_feedback_draw; /* RE-WW: one snapshot per surface and draw. */
/* reWW: set when ng_texture_lookup answers with a render target's picture (its
 * image, a rectangle copy or a feedback snapshot). Those change with every
 * draw into the target, so ng_texture_body must not remember them for the
 * frame: WW's bloom add read the attack flash chain's earlier copy of
 * 0x0086E000 (the whole scene, not the glow) and added it 3x: white screen. */
static int s_ng_tex_from_rt;
static uint32_t s_ng_memo_why[5]; /* reWW diag: stale by frame, epoch, target, rt mark, other field */
static uint32_t s_ng_memo_stat[4]; /* reWW diag: hits, stale (epoch/frame), other key, RT answers */
/* RE-WW (speed): every write to a surface's colour (a queued draw, a clear)
 * takes the next value of this clock, so a snapshot (feedback or subrect) whose
 * source was not written since the last copy is still exact: no flush, no copy.
 * Console run 1 had ~40 copy passes and ~26 queue flushes a frame, mostly these
 * snapshots repeated draw after draw. RESOT_WW_SNAP_REUSE=0: copy every draw. */
static uint64_t s_ng_write_clock;
static uint64_t s_ng_snap_copies, s_ng_snap_reused;
static uint64_t s_ng_inplace_count; /* reWW: rectangles read in place (ng_subrect_texture) */
static uint64_t s_ng_rt_copy_gen; /* reWW: render-target copies so far (ng_dirty) */
static uint64_t s_ng_snap_why[9]; /* reWW diag: 0 feedback, 1 other, 2 mode, 3 addr, 5 shadow/cube, 6 overlaps the draw */
static uint32_t s_ng_inplace_why; /* reWW diag: why the current stage may not read in place */
static uint32_t s_ng_inplace_dbg[4]; /* reWW diag: stage, mode, addr u, addr v */
static int ng_snap_reuse(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RESOT_WW_SNAP_REUSE");
        on = !(e && *e == '0');
        fprintf(stderr, "[RE-WW] render-target snapshots reused while their source is unchanged: %s\n", on ? "on" : "off");
    }
    return on;
}
static void ng_snap_report(void)
{
    static uint32_t last_frame;
    if (s_hw.frame - last_frame < 600) return;
    last_frame = s_hw.frame;
    fprintf(stderr, "[RE-WW] snapshots over 600 frames: %llu copied, %llu reused, %llu read in place\n",
            (unsigned long long)s_ng_snap_copies, (unsigned long long)s_ng_snap_reused,
            (unsigned long long)s_ng_inplace_count);
    fprintf(stderr, "[RE-WW] copies by kind: feedback %llu, rectangle (in place refused: other %llu, mode %llu, addressing %llu, shadow/cube %llu, overlaps the draw %llu, own image %llu, drawn this pass %llu)\n",
            (unsigned long long)s_ng_snap_why[0], (unsigned long long)s_ng_snap_why[1], (unsigned long long)s_ng_snap_why[2],
            (unsigned long long)s_ng_snap_why[3], (unsigned long long)s_ng_snap_why[5], (unsigned long long)s_ng_snap_why[6], (unsigned long long)s_ng_snap_why[7], (unsigned long long)s_ng_snap_why[8]);
    memset(s_ng_snap_why, 0, sizeof s_ng_snap_why);
    s_ng_snap_copies = s_ng_snap_reused = s_ng_inplace_count = 0;
}
#define NG_WRITTEN(sp) ((sp)->written = ++s_ng_write_clock)
#define NG_RELEASE_FEEDBACK(sp) do { if ((sp)->feedback) SDL_ReleaseGPUTexture(s_ng.device, (sp)->feedback); } while (0)
#else
#define NG_WRITTEN(sp) ((void)0)
#define NG_RELEASE_FEEDBACK(sp) ((void)0)
#endif
#if defined(REWW_RUNTIME) && REWW_RUNTIME
#include "reww_rt_subrect.h" /* RE-WW: linear textures inside render targets. */
#endif
typedef struct {
    SDL_GPUTexture *image;
    uint32_t offset, w, h;
    uint32_t clear_mask; /* RE-SoT: bit 0 depth, bit 1 stencil, as ng_clear's param. */
    float clear_depth;
    Uint8 clear_stencil;
    int sampled; /* reT2T: a shadow map, which draws read (ng_shadow_map) */
} NgDepth;
/* RE-SoT: a visibility method in guest order: applied before draw number
 * `draw` of the queue, so its draws can share a render pass. */
typedef struct {
    uint32_t draw, method, value;
    uint64_t stamp;
} NgVisEvent;
typedef struct {
    SDL_GPUTexture *image;
    Texture guest;
    uint32_t hash, checked, used;
    uint32_t probe; /* RE-SoT (run 43): ng_tex_probe of the content last hashed in full */
    uint32_t changed; /* RE-SoT: s_hw.frame of its last (re)upload: content new or changed */
    int hd; /* RE-SoT: the HD menu font in place of the guest sheet (resot_hd_font.h). */
    uint32_t bc, bc_levels; /* RE-SoT (run 37): a compressed image (ng_texture_bc): its format, levels */
    int blank; /* reWW: decoded plain white by format (hw_decode_texture): content never matters */
    uint32_t bytes; /* reT2T: of the content last hashed in full (ng_texture_ahead) */
} NgTexture;
/* RE-SoT: stable, collision-checked program entries. Workers only read the
 * immutable source/key; shader publication is protected by each entry's lock.
 * No arbitrary 256-program limit returns later levels to generic shaders. */
typedef struct NgTranslatedVertex {
    struct NgTranslatedVertex *next;
    uint32_t count, words[NV2A_VSH_SLOTS*4];
    char *source;
    SDL_Mutex *lock;
    SDL_GPUShader *shader;
    int attempted;
    int variant; /* RE-SoT (Switch): translation variant (A/B diagnosis, input_switch.c) */
#if defined(__SWITCH__)
    uint64_t word_key; /* reWW: source-cache key of the program's words (ng_vs_word_key) */
#endif
    uint32_t dense; uint8_t map[NV2A_VSH_CONSTANTS]; /* reT2T: the constants it reads (ng_dense_on); 0: laid out as the registers are */
} NgTranslatedVertex;
typedef struct NgTranslatedFragment {
    struct NgTranslatedFragment *next;
    uint32_t key[RESOT_PS_KEY_WORDS];
    SDL_Mutex *lock;
    SDL_GPUShader *shader;
    int attempted;
} NgTranslatedFragment;
typedef struct {
    uint32_t shader, mask, blend, src, dst, op, depth, write, cmp, cull, ccw;
    uint32_t vertex_stride; /* RE-SoT: compact native program inputs, zero for HwVertex. */
    uint32_t small_vsh; /* RE-SoT: no reads of temporary registers R4..R11. */
    uint32_t clear_stencil; /* RE-SoT: scissored depth/stencil clears preserve other pixels. */
    NgTranslatedFragment *specialized_ps; /* RE-SoT: stable program identity. */
    NgTranslatedVertex *translated_vs; /* RE-SoT: direct Vulkan vertex program. */
    SDL_GPUTextureFormat format;
    float poly_scale, poly_bias; /* RE-SoT (run 32): the guest's polygon offset, 0 when off */
    /* RE-SoT (run 32): raw guest vertex layout (ng_raw_vertices), 0 streams when
     * the vertices are converted float4 slots. raw_attr[location]: offset in
     * the vertex (11 bits) | format << 11 (12 bits, sdl_gpu_deko3d.cpp's
     * VertexFormat 0x10000 form) | stream << 23. */
    uint32_t raw_streams, raw_stride[4], raw_attr[8];
    uint32_t stencil, stencil_masks; /* reT2T: 0 = off, else 1 | func << 1 | fail << 4 | depth fail << 8 | pass << 12; function mask | write mask << 8 */
} NgPipelineKey;
_Static_assert(sizeof(HwVertex) == 128, "Native vertex ring alignment requires 128-byte HwVertex"); /* RE-SoT: compact pitches divide this alignment. */
typedef struct NgPipeline {
    NgPipelineKey key;
    SDL_GPUGraphicsPipeline *gpu;
    struct NgPipeline *next;
    struct NgPipeline *bucket_next; /* RE-SoT: indexed lookup, retain list for destruction. */
    /* RE-SoT: background compilation (ng_pipeline). NG_PSO_PENDING until a
     * compiler thread publishes gpu; the executor reads gpu only after
     * reading NG_PSO_READY. */
    SDL_AtomicInt state;
    struct NgPipeline *job_next;
    int reported; /* RE-SoT: a driver rejection has been logged (executor only). */
} NgPipeline;
enum { NG_PSO_READY, NG_PSO_PENDING, NG_PSO_FAILED };
#define NG_DRAW_QUEUE 1024
/* RE-SoT: immutable state snapshots keep deferred native draws in guest order. */
typedef struct {
    /* RE-SoT: native vs_main consumes only this header. Avoid copying the
     * unused 3 KB of D3D11 program constants for every queued native draw. */
    float vp[4], fogp[4], ws[4], pad[4];
} NgVsConst;
typedef struct {
    NgPipelineKey key;
    SDL_GPUTexture *color,*depth;
    SDL_GPUTextureSamplerBinding textures[8];
    NgVsConst vc;
    SDL_GPUViewport vp;
    SDL_Rect sc;
    SDL_FColor blend;
    uint32_t stencil_ref; /* reT2T */
    uint32_t offset,count;
    uint32_t reused_geometry; /* RE-SoT: offsets already refer to the current GPU ring generation. */
    uint32_t resident; /* RE-SoT: the offsets are in the resident buffers (nv2a_direct.h). */
    /* RE-SoT: vs_uber draws: an index run over the batch's distinct vertices,
     * and the constant/program snapshots (s_ng.cpool/ppool) they run with. */
    uint32_t first_index,index_count,cslot,pslot,pcount;
    uint32_t cbytes; /* RE-SoT: constant bytes a translated program reads */
    uint32_t cdense; /* reT2T: the snapshot holds the constants of key.translated_vs->map alone, this many */
    uint32_t raw_off[4]; /* RE-SoT (run 32): raw vertex streams' places in the queued vertices */
    uint32_t reused_bytes; /* reWW: a mesh drawn again from the ring: its vertices' bytes there (RESOT_RingRead) */
    double pixel_scale; /* RE-SoT: guest pixel count normalization. */
    /* reT2T: the fragment constants (800 bytes) are kept once for neighbours that share them: fslot is their place in the queue's
     * fpool. pc points at them only while the draw is being made (ng_pc_begin, ng_pc_keep). */
    uint32_t fslot;
    HwPsConst *pc;
} NgDraw;
#define NG_PSLOT_OWN 0xFFFFFFFFu /* reT2T: a translated program carries its words (NgTranslatedVertex): no snapshot of them */
static void ng_flush_draws(void);
static void ng_resident_init(void);
static void ng_resident_flush(void);
/* RE-SoT: geometry of direct draws lives outside the append ring, so a wrap of
 * the ring (three a second in the demo's Entree) does not send it up again. */
#if defined(__SWITCH__) /* RE-SoT: room for the larger resident store (nv2a_direct.h) */
#define NG_RES_VB_BYTES (128u<<20)
#define NG_RES_IB_BYTES (32u<<20)
#else
#define NG_RES_VB_BYTES (64u<<20)
#define NG_RES_IB_BYTES (16u<<20)
#endif
#define NG_RES_UPLOADS 1024
/* reT2T: the store is filled in a circle of parts. Until now it was one piece: full, about every 90 s in a tour of the game, it started again
 * from nothing, and the next frame made and sent up every mesh of the scene (300 to 500 of them, 4 to 7 MB). Now only the meshes in the part
 * that is written next are lost, and those still drawn move to the front before that, a few a frame (ng_res_renew).
 * RESOT_RES_PARTS=1: one piece, as before; RESOT_RES_MB=<n>: size of the vertex store, for tests. */
#define NG_RES_PARTS 8u
typedef struct { uint32_t staged,vertex_offset,vertex_bytes,index_offset,index_bytes; } NgResidentUpload;
static uint16_t ng_resident_iout[NV_MAX_INDICES*3]; /* a strip's triangles */
static struct {
    SDL_Window *window;
#if (defined(__ANDROID__) || defined(__SWITCH__))
    unsigned resume_generation; /* RE-SoT: Android replaces the native presentation surface on resume. */
#endif
    SDL_GPUDevice *device;
    SDL_GPUCommandBuffer *cmd;
    SDL_GPUShader *vs, *blit_vs, *ps, *blit_ps, *solid_ps, *panel_ps;
    SDL_GPUShader *simple_ps, *simple_alpha_ps; /* RE-SoT: opaque one-stage combiner, no discard. */
    uint64_t simple_draws, guest_draws; /* RE-SoT: observe fast-path coverage on-device. */
    uint64_t small_vsh_draws; /* RE-SoT: measure actual program admission. */
    SDL_GPUShader *small_vs; /* RE-SoT: fewer live temporary vectors on mobile GPUs. */
    /* RE-SoT: bounded variants; retain failed entries to avoid retrying every draw. */
    NgTranslatedFragment *spec_ps[256];
    NgTranslatedVertex *translated_vs[256];
    /* RE-SoT: packed-program generation changes on every guest upload/start
     * change. Repeated draws need neither rehash nor compare the whole program. */
    NgTranslatedVertex *last_translated_vs;
    uint32_t last_translated_generation;
    uint64_t translated_vsh_draws; /* RE-SoT: admitted direct-program coverage. */
    uint64_t reference_draws; /* RE-SoT: reference draws while translation pipelines compile. */
    uint64_t rejected_draws; /* RE-SoT: draws skipped because the driver rejected every program. */
    /* RE-SoT: tile GPUs pay a pass over the tiles for each render pass that
     * loads and stores its targets (Pinyon Shift's fh1_fold_clears and open
     * rendering, ideas only). RESOT_NATIVE_FOLD_CLEARS=0 and
     * RESOT_NATIVE_VIS_SAME_PASS=0 restore the former passes for A/B. */
    int fold_clears, vis_same_pass;
    int vis_queue_enabled; /* RE-SoT: guest state at queue time; s_ng_visibility.enabled follows encoding. */
    NgVisEvent *vis_events; /* reWW: the current set's (s_enc) */
    uint32_t vis_event_count;
    uint64_t stat_passes, stat_flushes, stat_submits, stat_folded_clears;
    uint64_t pipeline_waits, pipeline_wait_ticks; /* RE-SoT: measure cold stalls while preserving geometry. */
    Uint64 last_query_submit; /* RE-SoT: visibility submissions are batched. */
    Uint64 last_flip_counter; /* RE-SoT: frame spikes, which a 5 s average hides. */
    double worst_frame_ms;
    uint32_t frames_over_33ms, frames_over_100ms;
    uint64_t flare_depth_draws; /* RE-SoT: observe the retail light-halo correction separately from queries. */
    uint32_t spec_ps_count;
    uint64_t spec_ps_draws; /* RE-SoT: measure specialization coverage. */
    uint64_t poly_offset_draws; /* RE-SoT (run 32): draws with the guest's polygon offset */
    uint64_t raw_vertex_draws, raw_vertices; /* RE-SoT (run 32): ng_raw_vertices */
    uint64_t geometry_probe_missed; /* RE-SoT (run 35): changes the geometry probes passed */
    uint64_t bc_textures; /* RE-SoT (run 37): textures uploaded compressed */
    uint64_t raw_refused[10];
    SDL_GPUBuffer *vertices;
    SDL_GPUTexture *white, *white_cube, *composed;
    uint32_t compose_w, compose_h, vertex_offset;
    SDL_GPUSampler *samplers[6][6][2], *linear;
    NgSurface surfaces[HW_MAX_SURFACES], *front, *largest;
    NgDepth depths[HW_MAX_DEPTHS];
    NgTexture textures[HW_MAX_TEXTURES];
    NgPipeline *pipelines;
    NgPipeline *pipeline_buckets[256]; /* RE-SoT: avoid scanning all PSOs per draw. */
    SDL_GPUTextureFormat depth_format;
    uint8_t *queued_vertices;
    NgDraw *queued;
    uint32_t queued_count,queued_bytes,command_samplers;
    /* RE-SoT: one persistent upload buffer, cycled by SDL while in flight,
     * instead of creating and releasing one for every flush. */
    SDL_GPUTransferBuffer *vertex_transfer;
    uint32_t vertex_transfer_size; /* RE-SoT: allocate staging for the run, not the whole GPU ring. */
    /* RE-SoT: reuse texture staging storage on Vulkan/D3D12; SDL cycling
     * preserves earlier uploads still referenced by submitted commands. */
    SDL_GPUTransferBuffer *texture_transfer;
    uint32_t texture_transfer_size;
    /* RE-SoT: uniform data persists for the rest of a command buffer; the
     * last pushed copies skip identical pushes. Cleared at each submission. */
    NgVsConst last_vc;
    int vc_valid, pc_valid;
    /* RE-SoT: overlay and F5/F6 panel images, kept while their size holds. */
    SDL_GPUTexture *overlay, *panel, *label, *lines; /* RE-SoT: label: the F8 mode's name; lines: its volumes. */
    uint32_t overlay_w, overlay_h, overlay_serial, panel_w, panel_h;
    DWORD movie_log;
    uint32_t movie_composes; /* RE-SoT: distinguish movie repaint cadence from guest flips. */
    int active, present_mode;
    /* RE-SoT: vertex programs on the GPU (vs_uber). The CPU interpreter cost
     * 20-50 ms a frame on Android. Constants and programs are snapshotted
     * once per change into pools that live as long as the queued run. */
    SDL_GPUShader *uber_vs;
    SDL_GPUBuffer *indices;
    uint8_t *queued_indices;
    uint32_t index_offset, queued_index_bytes;
    float (*cpool)[NV2A_VSH_CONSTANTS][4];
    uint32_t (*ppool)[NV2A_VSH_SLOTS][4];
    uint64_t res_print; /* reT2T: ng_resident_print of the draw being stored */
    uint32_t ccount, pcount, c_gen, p_gen; /* reT2T: ccount and cslot count constants (16 bytes), not snapshots of all 192 */
    uint32_t c_at; const NgTranslatedVertex *c_dense; /* reT2T: where the newest snapshot starts, and whose constants it holds (NULL: c[0] on) */
    int last_cfull;
    uint32_t p_small; /* RE-SoT: original and remapped programs cannot share a snapshot. */
    HwPsConst *fpool; uint32_t fcount; int last_fslot; /* reT2T: NgDraw.fslot */
    int last_cslot, last_pslot, gpu_vsh;
    uint32_t last_clen; /* RE-SoT: bytes pushed for last_cslot */
    uint32_t cpool_len; /* RE-SoT (run 35): bytes valid in the newest constants snapshot */
    ResotGeometryCache geometry; /* RE-SoT: bounded exact source snapshots. */
    uint32_t geometry_generation;
    uint32_t geometry_late; /* reWW: this lap of the ring is in its last quarter (ng_queue_reserve) */
    int geometry_enabled;
    uint32_t boot_trace; /* RE-SoT: first-frame Mali checkpoints, never per-frame logging. */
    int texture_probe; /* RE-SoT: automatic Adreno 640 diagnostic, bounded per format. */
    uint8_t texture_probe_formats[256],texture_probe_count;
    SDL_GPUBuffer *res_vertices,*res_indices; /* RE-SoT: nv2a_direct.h */
    SDL_GPUTransferBuffer *res_transfer;
    uint32_t res_transfer_size,res_generation,res_vertex_used,res_index_used;
    uint32_t res_parts,res_vpart,res_ipart; /* reT2T: parts of the store and their sizes; part = res_generation % res_parts */
    uint8_t *res_upload;
    uint32_t res_upload_bytes,res_upload_cap,res_upload_count;
    NgResidentUpload res_uploads[NG_RES_UPLOADS];
} s_ng;
/* RE-SoT: pipeline compiler threads. On Adreno a new pipeline with the
 * NV2A combiner shader took 0.15-1.8 s inside vkCreateGraphicsPipelines;
 * eight new state combinations on entering an area froze one retail run for
 * 12 s in total (2026-10-20 device logs, "[HW native] pipeline N created in").
 * RE-SoT: translated jobs use reference PSOs while compiling; cold reference
 * jobs wait without dropping geometry. Cache saves also run off the executor. */
/* RE-SoT: the first worker takes only reference jobs. fxc spends 30-180 ms on a
 * translated D3D12 vertex program; with two shared workers a cold reference
 * draw waited for those, 556 ms within one 5 s window of the 2026-10-31 retail
 * log (executor 24.7 ms/frame there, 3 ms before). */
#define NG_COMPILERS 3
static struct {
    SDL_Mutex *lock;
    SDL_Condition *cond;
    SDL_Thread *thread[NG_COMPILERS];
    NgPipeline *head, *tail;
    int quit, save, running, async;
    SDL_AtomicInt compiled, skipped;
} s_ngc;
static void ng_compiler_start(void);
static void ng_compiler_stop(void);
/* reWW: the encoder thread. Turning queued draws into GPU commands (ng_encode_job)
 * was 3.2 ms of the executor's 16.5 ms a frame in the deck fight and 4.5 of ~23 in the
 * fall (console run 18), all at the end of a run. Now every s_enc.batch draws the
 * executor hands the queue over and goes on with another set of buffers.
 * Rules that keep the guest order exact:
 *  - jobs run strictly one after another, on one context (NgEncCtx: the open pass);
 *  - everything else that records, submits, maps or releases goes through ng_cmd(),
 *    ng_submit_encoded(), ng_pipeline() or the SDL_Release/Map wrappers below, which
 *    first finish every job and close the pass (ng_enc_sync);
 *  - ng_flush_draws() still returns with all draws recorded and no open pass;
 *  - what a job reads is its own set, plus objects only changed after a sync.
 * The executor runs jobs nobody started instead of waiting for them.
 * RESOT_ENCODER=0 = off; RESOT_ENCODER_BATCH=n; RESOT_ENCODER_AB=1 flips it per report. */
#define NG_ENC_SETS 3
#define NG_ENC_CLEARS (HW_MAX_SURFACES+HW_MAX_DEPTHS)
typedef struct { uint32_t draw; SDL_GPUColorTargetInfo ct; SDL_GPUDepthStencilTargetInfo ds; } NgPassClear;
typedef struct {
    NgDraw *queued;
    uint8_t *queued_vertices, *queued_indices;
    float (*cpool)[NV2A_VSH_CONSTANTS][4];
    uint32_t (*ppool)[NV2A_VSH_SLOTS][4];
    HwPsConst *fpool;
    NgVisEvent *vis_events;
    uint32_t queued_count, queued_bytes, queued_index_bytes, vis_event_count, vertex_offset, index_offset;
    int resident;               /* a flush: the waiting resident uploads go first */
    uint32_t nclears;
    NgPassClear clears[NG_ENC_CLEARS];
} NgJob;
typedef struct {                /* carried from job to job while the pass stays open */
    SDL_GPURenderPass *pass;
    NgVisSegment *query;
    SDL_GPUTexture *last_color, *last_depth;
    SDL_GPUGraphicsPipeline *bound_pipeline;
    SDL_GPUBuffer *bound_vb, *bound_ib;
    void *ended_queries[2*NG_VIS_EVENTS+2];
    uint32_t ended_count;
} NgEncCtx;
static struct {
    NgJob jobs[NG_ENC_SETS], flush;
    NgVisEvent vis[NG_ENC_SETS][NG_VIS_EVENTS];
    NgEncCtx ctx;
    SDL_GPUTexture *kick_color, *kick_depth;   /* the targets of the last draw handed over */
    SDL_Mutex *lock;
    SDL_Condition *work, *done;
    SDL_Thread *thread;
    uint32_t head, tail;        /* jobs finished / handed over; tail: executor side only */
    int running, quit, on, allowed, ab;
    uint32_t batch;
    uint64_t n_worker, n_inline, n_draws, n_wait, wait_ticks, busy_ticks, n_full; /* log */
} s_enc;
static void ng_enc_sync(void);
static int ng_enc_busy(void) { return __atomic_load_n(&s_enc.head,__ATOMIC_ACQUIRE) != s_enc.tail; }
/* The only calls on shared GPU objects the executor makes outside ng_cmd(). */
#define SDL_ReleaseGPUTexture(d,t) (ng_enc_sync(), SDL_ReleaseGPUTexture(d,t))
#define SDL_ReleaseGPUBuffer(d,b) (ng_enc_sync(), SDL_ReleaseGPUBuffer(d,b))
#define SDL_CreateGPUTexture(d,c) (ng_enc_sync(), SDL_CreateGPUTexture(d,c))
#define SDL_MapGPUTransferBuffer(d,t,c) (ng_enc_sync(), SDL_MapGPUTransferBuffer(d,t,c))
/* RE-SoT: SDL 3.4.18's D3D12 sampler heap (see ng_flush_draws). Vulkan
 * allocates its descriptor sets from growing pools and needs no budget. */
#define NG_D3D12_SAMPLER_BUDGET 1536
static int ng_sampler_budget(uint32_t samplers)
{
    return s_ng.active == 12 && s_ng.command_samplers + samplers > NG_D3D12_SAMPLER_BUDGET;
}

static int ng_active(void) { return s_ng.active != 0 && s_ng.device != NULL; }
/* RE-SoT: distinguish the Samsung's first draw/resource/compile/submit stalls.
 * These callers already hold the shared renderer lock. */
static void ng_boot_stage(uint32_t bit,const char *stage)
{
    if(!s_ng_compact_pipelines || (s_ng.boot_trace&bit)) return;
    s_ng.boot_trace|=bit;
    fprintf(stderr,"[HW native] startup: %s\n",stage); fflush(stderr);
}
static void SDLCALL ng_log(void *data, int category, SDL_LogPriority priority, const char *message)
{
    (void)data; (void)category; (void)priority;
    fprintf(stderr,"[SDL GPU] %s\n",message); fflush(stderr);
}

static void ng_fail(const char *where)
{
    fprintf(stderr, "[HW native] fatal %s: %s\n", where, SDL_GetError());
    abort(); /* RE-SoT: never silently lose submitted guest draws. */
}
static SDL_GPUCommandBuffer *ng_cmd_raw(void) /* reWW: the job's, or after ng_enc_sync */
{
    if (!s_ng.cmd) s_ng.cmd = SDL_AcquireGPUCommandBuffer(s_ng.device);
    if (!s_ng.cmd) ng_fail("acquire command buffer");
    return s_ng.cmd;
}
static SDL_GPUCommandBuffer *ng_cmd(void)
{
    ng_enc_sync(); /* reWW */
#if (defined(__ANDROID__) || defined(__SWITCH__))
    /* RE-SoT: Android's hidden surface must not keep encoding frames and
     * burning CPU/GPU. Its separate SDL event loop wakes this condition. */
    extern void resot_android_wait_foreground(void);
    resot_android_wait_foreground();
#endif
    if (!s_ng.cmd) s_ng.cmd = SDL_AcquireGPUCommandBuffer(s_ng.device);
    if (!s_ng.cmd) ng_fail("acquire command buffer");
    return s_ng.cmd;
}
static void ng_submit_encoded(void)
{
    ng_enc_sync(); /* reWW */
    if (s_ng.cmd) {
        s_ng.stat_submits++;
        if(s_ng.boot_trace&64) ng_boot_stage(128,"guest command submission begin"); /* RE-SoT */
        if (s_ng_visibility.pending) {
            SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(s_ng.cmd);
            if (!fence || !ng_vis_submitted(&s_ng_visibility,fence)) ng_fail("visibility submission fence");
        } else if (!SDL_SubmitGPUCommandBuffer(s_ng.cmd)) ng_fail("submit");
        if(s_ng.boot_trace&64) ng_boot_stage(256,"guest command submission complete"); /* RE-SoT */
    }
    s_ng.cmd = NULL;
    /* RE-SoT: retain the append position across submissions; cycle only
     * when the vertex ring wraps, preserving resources used by prior draws. */
    s_ng.command_samplers = 0;
    s_ng.vc_valid = s_ng.pc_valid = 0;
    s_ng.last_cslot = s_ng.last_pslot = -1; /* RE-SoT: uniforms live per command buffer. */
}
static void ng_submit(void)
{
    ng_flush_draws();
    ng_submit_encoded();
}
/* RE-SoT: both hosts use the same internal scale, independent of the window. */
static int s_applied_render_percent;
#if defined(_WIN32)
/* RE-SoT: SDL subclasses the adopted HWND. Its WM_NCCALCSIZE handler uses
 * cached BORDERLESS/RESIZABLE flags, so changing GWL_STYLE alone cannot
 * restore a caption or resize frame on Vulkan/D3D12 after F11. The host
 * window thread calls this before applying its saved Win32 placement. */
void nv2a_hw_set_window_frame(int bordered)
{
    if(!s_ng.window)return;
    if(!SDL_SetWindowBordered(s_ng.window,bordered!=0))
        fprintf(stderr,"[WINDOW] border change failed: %s\n",SDL_GetError());
    if(!SDL_SetWindowResizable(s_ng.window,true))
        fprintf(stderr,"[WINDOW] resize frame change failed: %s\n",SDL_GetError());
}
#endif
static uint32_t ng_px(uint32_t x,uint32_t scale) { return hw_px(x,scale); }
static uint32_t ng_py(uint32_t y,uint32_t scale) { return hw_py(y,scale); }
/* reWW (left-edge light on attacks, Ryujinx beach runs fxskip/glowsnap): a guest clip
 * edge became a host scissor edge through ng_px, which rounds twice (widen, then
 * scale): guest x 320 -> 641 of 1280 at 150%, 278 of 1131 at 65%. The draw itself
 * maps x to x * (image width / guest width), so the scissor cut off the first host
 * column of a rectangle the draw covers. WW's glow builds its levels in rectangles
 * of 8078D000 (x 0 and x 320); the level at x 320 kept that column from before:
 * black normally, but the sword trail first copies the screen into 8078D000, so a
 * bright column, blurred into the x 0 level and stretched over the screen's left
 * edge by the bloom. A host pixel belongs to the clip when its centre is inside,
 * as the rasterizer decides for the draw (and as ng_subrect_texture copies it):
 * edge e -> ceil(e * f - 0.5). Game-wide. RESOT_SCISSOR_ROUND=1 = old rounding. */
static int ng_scissor_old(void)
{
    static int old = -1;
    if (old < 0) { const char *e = getenv("RESOT_SCISSOR_ROUND"); old = e && *e == '1'; }
    return old;
}
static uint32_t ng_edge(uint32_t e, uint32_t guest, uint32_t host)
{
    double v;
    if (!guest) return 0;
    v = ceil((double)e * host / guest - 0.5);
    if (v < 0) v = 0;
    if (v > host) v = host;
    return (uint32_t)v;
}
static void ng_scissor_rect(const NgSurface *s, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, SDL_Rect *sc)
{
    if (ng_scissor_old()) {
        sc->x = ng_px(x0, s->sc); sc->y = ng_py(y0, s->sc);
        sc->w = ng_px(x1, s->sc) - sc->x; sc->h = ng_py(y1, s->sc) - sc->y;
    } else {
        uint32_t hw = ng_px(s->w, s->sc), hh = ng_py(s->h, s->sc);
        uint32_t a = ng_edge(x0, s->w, hw), b = ng_edge(x1, s->w, hw);
        uint32_t c = ng_edge(y0, s->h, hh), d = ng_edge(y1, s->h, hh);
        sc->x = (int)a; sc->y = (int)c; sc->w = (int)(b > a ? b - a : 0); sc->h = (int)(d > c ? d - c : 0);
    }
}
/* RE-SoT: caller holds s_hw.lock. GPU polling never blocks or submits. */
static void ng_visibility_complete(void *opaque, uint32_t at, uint64_t stamp, uint32_t count)
{
#if RESOT_RUNTIME_RETAIL
    static uint32_t logged;
    hw_visibility_complete(opaque,at,stamp,count);
    if (logged++ < 8 || s_ftrace == 2) /* RE-SoT: correlate actual light-query results in a one-frame trace. */
        fprintf(stderr,"[HW native] visibility report addr=%08X pixels=%u stamp=%llu\n",
                at,count,(unsigned long long)stamp);
#else
    (void)opaque; (void)at; (void)stamp; (void)count;
#endif
}
static void ng_visibility_poll(void)
{
    if (ng_enc_busy()) return; /* reWW: a job may be adding segments; the next poll does it */
    if (!ng_vis_poll(&s_ng_visibility,ng_visibility_complete,NULL)) ng_fail("native visibility polling");
}
/* Caller holds s_hw.lock. Submits queries waiting for one, at most every 8 ms
 * unless forced. Earlier queued draws go first, so guest order holds. */
static void ng_visibility_kick(int force)
{
    Uint64 now;
    if (!ng_enc_busy() && !s_ng_visibility.pending && !s_ng.vis_event_count) return; /* RE-SoT: reports still queued count. */
    now = SDL_GetPerformanceCounter();
    if (!force && now-s_ng.last_query_submit < SDL_GetPerformanceFrequency()/125) return;
    ng_flush_draws();
    ng_submit_encoded();
    s_ng.last_query_submit = now;
}
void nv2a_hw_native_visibility_kick(void)
{
    EnterCriticalSection(&s_hw.lock);
    if (ng_active()) { ng_visibility_kick(1); ng_visibility_poll(); }
    LeaveCriticalSection(&s_hw.lock);
}
/* Caller is encoding: every draw before this method has been recorded. */
static void ng_visibility_apply(uint32_t method, uint32_t value, uint64_t stamp)
{
    if (method == 0x17C8) ng_vis_clear(&s_ng_visibility);
    else if (method == 0x17CC) s_ng_visibility.enabled = value != 0;
    else {
        if (s_ftrace == 2) fprintf(stderr,"[FTRACE native] report addr=%08X stamp=%llu segments=%u\n",
            value,(unsigned long long)stamp,s_ng_visibility.count); /* RE-SoT: no fabricated light visibility. */
        if (!ng_vis_report(&s_ng_visibility,value,stamp)) ng_fail("native visibility report");
    }
}
static void ng_visibility_method(uint32_t method, uint32_t value, uint64_t stamp)
{
    if (method == 0x17CC) s_ng.vis_queue_enabled = value != 0;
    /* RE-SoT: retail changes segment dozens of times a frame. A flush for each
     * meant a copy pass, and a render pass loading and storing the whole target;
     * in the queue, those draws stay in one pass (ng_flush_draws). */
    if (s_ng.vis_same_pass) {
        NgVisEvent *e;
        if (s_ng.vis_event_count == NG_VIS_EVENTS) ng_flush_draws();
        if (!s_ng.vis_events) s_ng.vis_events = s_enc.vis[s_enc.tail%NG_ENC_SETS]; /* reWW */
        e = &s_ng.vis_events[s_ng.vis_event_count++];
        e->draw = s_ng.queued_count; e->method = method; e->value = value; e->stamp = stamp;
    } else {
        ng_flush_draws(); /* State transitions follow preceding queued draws. */
        ng_visibility_apply(method,value,stamp);
    }
    /* RE-SoT: retail issues dozens of reports a frame (9414 queries in 5 s at
     * 70 fps), and a submission each dominated the executor. A report only needs
     * its queries to reach the GPU soon: ng_vis_poll completes it after the
     * fence of whichever submission carries them, and nothing waits for it
     * (ng_visibility_kick covers a title polling without drawing). */
    if (method != 0x17C8 && method != 0x17CC) ng_visibility_kick(0);
    ng_visibility_poll();
}
static SDL_GPUTexture *ng_image(uint32_t w, uint32_t h, int cube, uint32_t levels,
                                SDL_GPUTextureUsageFlags usage, SDL_GPUTextureFormat format)
{
    SDL_GPUTextureCreateInfo ci = {0};
    SDL_GPUTexture *image;
    ci.type = cube ? SDL_GPU_TEXTURETYPE_CUBE : SDL_GPU_TEXTURETYPE_2D;
    ci.format = format; ci.usage = usage;
    ci.width = w; ci.height = h; ci.layer_count_or_depth = cube ? 6 : 1;
    ci.num_levels = levels; ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
    image = SDL_CreateGPUTexture(s_ng.device, &ci);
    if (!image) ng_fail("create image");
    return image;
}
static void ng_upload_cycle(SDL_GPUTexture *image, const uint32_t *pixels,
                            uint32_t w, uint32_t h, uint32_t layers, int mips, int cycle);
static void ng_upload(SDL_GPUTexture *image, const uint32_t *pixels,
                       uint32_t w, uint32_t h, uint32_t layers, int mips)
{
    ng_upload_cycle(image, pixels, w, h, layers, mips, 0);
}
/* RE-SoT: cycle only for a whole single-layer image rewritten every frame
 * (overlay, panel): SDL then gives it fresh storage if the GPU still reads
 * the previous contents, instead of a new texture each frame. */
static void ng_upload_cycle(SDL_GPUTexture *image, const uint32_t *pixels,
                            uint32_t w, uint32_t h, uint32_t layers, int mips, int cycle)
{
    SDL_GPUTransferBufferCreateInfo ci = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, w*h*layers*4, 0};
    SDL_GPUTransferBuffer *transfer;
    SDL_GPUCopyPass *copy;
    uint32_t layer;
    void *mapped;
    /* RE-SoT: avoid a driver allocation/release for every texture or video
     * upload. Grow only when necessary, and cycle before overwriting. */
    if (!s_ng.texture_transfer || s_ng.texture_transfer_size < ci.size) {
        transfer = SDL_CreateGPUTransferBuffer(s_ng.device, &ci);
        if (!transfer) ng_fail("texture transfer buffer");
        if (s_ng.texture_transfer)
            SDL_ReleaseGPUTransferBuffer(s_ng.device, s_ng.texture_transfer);
        s_ng.texture_transfer = transfer;
        s_ng.texture_transfer_size = ci.size;
    }
    transfer = s_ng.texture_transfer;
    mapped = SDL_MapGPUTransferBuffer(s_ng.device, transfer, true);
    if (!mapped) ng_fail("map texture transfer");
    memcpy(mapped, pixels, ci.size);
    SDL_UnmapGPUTransferBuffer(s_ng.device, transfer);
    copy = SDL_BeginGPUCopyPass(ng_cmd());
    for (layer = 0; layer < layers; layer++) {
        SDL_GPUTextureTransferInfo src = {transfer, w*h*4*layer, w, h};
        SDL_GPUTextureRegion dst = {0};
        dst.texture = image; dst.layer = layer; dst.w = w; dst.h = h; dst.d = 1;
        /* Do not cycle between faces: all faces belong to the same image. */
        SDL_UploadToGPUTexture(copy, &src, &dst, cycle && layers == 1);
    }
    SDL_EndGPUCopyPass(copy);
    if (mips) SDL_GenerateMipmapsForGPUTexture(ng_cmd(), image);
    s_hw.tex_uploads++;
}
static SDL_GPUShader *ng_shader(const unsigned char *dxbc, size_t dxbc_size,
                                const unsigned char *spirv, size_t spirv_size,
                                const char *entry, int vertex, uint32_t samplers, uint32_t uniforms)
{
    SDL_GPUShaderCreateInfo ci = {0};
    ci.format = s_ng.active == 12 ? SDL_GPU_SHADERFORMAT_DXBC : SDL_GPU_SHADERFORMAT_SPIRV;
    ci.code = s_ng.active == 12 ? dxbc : spirv;
    ci.code_size = s_ng.active == 12 ? dxbc_size : spirv_size;
    ci.entrypoint = entry;
    ci.stage = vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    ci.num_samplers = samplers; ci.num_uniform_buffers = uniforms;
    return SDL_CreateGPUShader(s_ng.device, &ci);
}
#define NG_SHADER(entry, vertex, samplers, uniforms) ng_shader(ng_##entry##_dxbc, sizeof ng_##entry##_dxbc, \
    ng_##entry##_spirv, sizeof ng_##entry##_spirv, #entry, vertex, samplers, uniforms)

/* RE-SoT: fxc output for D3D12; hw_compile_src's disk cache covers it. Failure
 * leaves the entry on its reference program, as on Vulkan. */
#if RESOT_HW_D3D11
static SDL_GPUShader *ng_shader_hlsl(const char *body,size_t body_bytes,const char *entry,const char *profile,
                                     int vertex,uint32_t samplers,uint32_t uniforms)
{
    SDL_GPUShaderCreateInfo ci = {0};
    SDL_GPUShader *shader;
    ID3DBlob *code = hw_compile_src(body,body_bytes,entry,profile);
    if (!code) return NULL;
    ci.format = SDL_GPU_SHADERFORMAT_DXBC;
    ci.code = (const Uint8 *)ID3D10Blob_GetBufferPointer(code);
    ci.code_size = ID3D10Blob_GetBufferSize(code);
    ci.entrypoint = entry;
    ci.stage = vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    ci.num_samplers = samplers; ci.num_uniform_buffers = uniforms;
    shader = SDL_CreateGPUShader(s_ng.device,&ci);
    ID3D10Blob_Release(code);
    return shader;
}
#endif
/* RE-SoT: the generic combiner path gets its own program on Vulkan and D3D12;
 * existing simple shaders remain cheaper. Full-key equality prevents hash
 * collisions changing math. Constants, texture scales/borders and alpha
 * reference remain uniforms. */
static uint32_t ng_program_bucket(const uint32_t *words,uint32_t count)
{
    uint32_t hash=2166136261u;
    for(uint32_t i=0;i<count;i++) hash=(hash^words[i])*16777619u;
    return hash&255;
}
/* reWW (perf): resot_ps_key without its 672-byte copy of the constants and the
 * library memset calls (console run 13 slow windows: ~1% of the executor between
 * them, at every draw). Same words out; RESOT_PS_KEY_CHECK=1 verifies. */
static NgTranslatedFragment *s_ng_spec_last;
static uint32_t s_ng_spec_last_key[RESOT_PS_KEY_WORDS]; /* before resot_ps_drop_unread */
static struct { uint32_t key[RESOT_PS_KEY_WORDS]; NgTranslatedFragment *entry; } s_ng_spec_known[256]; /* reT2T: the same, by the key's checksum */
static inline void ng_ps_key_fast(uint32_t key[RESOT_PS_KEY_WORDS], const HwPsConst *pc)
{
    uint32_t i, s, flags = 0, stages, program, clip = 0, uv = 1;
    for (i = 0; i < 8; i++) {
        key[i*4] = pc->cw[i][0]; key[i*4+1] = pc->cw[i][1];
        key[i*4+2] = pc->cw[i][2]; key[i*4+3] = pc->cw[i][3];
    }
    key[32] = pc->ctl[0]; key[33] = pc->ctl[1]; key[34] = pc->ctl[2]; key[35] = pc->ctl[3];
    key[36] = pc->atest[0]; key[37] = pc->atest[1]; key[38] = pc->atest[3]; key[39] = pc->misc[0];
    for (s = 0; s < 4; s++) {
        if (pc->tscale[s][2] > 0.5f) flags |= 1u << (RESOT_PS_BOUND + s);
        if (pc->tscale[s][3] > 0.5f) flags |= 1u << (RESOT_PS_CUBE + s);
        if (pc->border_info[s][2] != 0 || pc->border_info[s][3] != 0) {
            flags |= 1u << (RESOT_PS_BORDER + s);
            if (!(pc->border_info[s][2] > 0 && pc->border_info[s][3] > 0)) uv = 0;
        }
    }
    if (uv && (flags & (15u << RESOT_PS_BORDER))) flags |= 1u << REWW_PS_BORDER_UV;
    flags |= (pc->misc[2] & 15) << RESOT_PS_ALPHA1;
    flags |= (pc->misc[1] & 15) << RESOT_PS_SHADOW;
    flags |= ((pc->misc[1] >> 4) & 15) << RESOT_PS_SUBRECT; /* reWW: stage_uv */
    flags |= ((pc->misc[1] >> 8) & 15) << RESOT_PS_DEPTHCMP; /* reT2T */
    key[RESOT_PS_FLAGS] = flags;
    /* resot_ps_canonical, inline */
    stages = key[32] & 255; program = key[33];
    if (stages < 8) for (i = stages * 4; i < 32; i++) key[i] = 0;
    if (!key[36]) key[37] = 0;
    for (s = 0; s < 4; s++) if (((program >> (s * 5)) & 31) == 5) clip = 1;
    if (!clip) key[38] = 0;
    if (!key[39]) {
        for (i = 0; i < 32; i++) key[i] = 0;
        key[32] = key[34] = key[35] = 0;
    }
    /* the caller finishes with resot_ps_drop_unread after its one-entry memo */
}
static NgTranslatedFragment *ng_specialized_ps_for(const HwPsConst *pc, uint32_t extra);
static NgTranslatedFragment *ng_specialized_ps(const HwPsConst *pc) { return ng_specialized_ps_for(pc,0); }
/* reWW: a one-stage ("simple") draw's own program; NULL: the shared one draws it. */
static NgTranslatedFragment *ng_short_simple_ps(const HwPsConst *pc)
{
#if defined(__SWITCH__)
    /* alpha alone (WW draws its flames a second time like that, for the glow) */
    if(ng_ps_short()) return ng_specialized_ps_for(pc,(s_gpu.color_mask&0x01010101u)==0x01000000u ? 1u<<REWW_PS_ALPHA_ONLY : 0);
#endif
    (void)pc; return NULL;
}
static NgTranslatedFragment *ng_specialized_ps_for(const HwPsConst *pc, uint32_t extra)
{
    uint32_t key[RESOT_PS_KEY_WORDS],raw[RESOT_PS_KEY_WORDS],bucket;
    NgTranslatedFragment *entry;
    static int enabled=-1;
    if(enabled<0) { const char *e=getenv("RESOT_NATIVE_SPECIALIZE"); enabled=!(e && *e=='0'); }
    if(!enabled || s_ng_compat || pc->misc[3]) return NULL; /* RE-SoT: driver workaround; F8 views run in ps_main. */
#if defined(__SWITCH__)
    { extern volatile int g_resot_ab_specialize_off; if (g_resot_ab_specialize_off) return NULL; } /* RE-SoT: A/B, Minus+ZR */
#endif
    ng_ps_key_fast(key,pc);
    key[RESOT_PS_FLAGS]|=extra;
    {   /* reWW (perf): RESOT_PS_KEY_CHECK=1 compares with the shared builder. */
        static int check=-1; static unsigned bad, checked;
        if(check<0) { const char *e=getenv("RESOT_PS_KEY_CHECK"); check=e && *e=='1'; }
        if(check) {
            uint32_t ref[RESOT_PS_KEY_WORDS], mine[RESOT_PS_KEY_WORDS];
            resot_ps_key(ref,pc); ref[RESOT_PS_FLAGS]|=extra; checked++;
            memcpy(mine,key,sizeof mine); resot_ps_drop_unread(mine);
            if(memcmp(ref,mine,sizeof mine) && bad++ < 8)
                fprintf(stderr,"[PSKEY] fast key differs (%u of %u)\n",bad,checked);
            if(checked==100000) fprintf(stderr,"[PSKEY] %u of %u keys differ\n",bad,checked);
        }
    }
    /* reWW (perf): consecutive draws mostly share one combiner state; the
     * previous answer is reused without hashing or walking the bucket. */
    if(s_ng_spec_last && !memcmp(key,s_ng_spec_last_key,sizeof key)) return s_ng_spec_last;
#if defined(__SWITCH__)
    /* reT2T: ~420 changes of state a frame come back to a few dozen states: known by the key as it came in (compared in full), without
     * dropping its unread settings and hashing it word by word again */
    uint32_t place=0; { uint64_t v; for(uint32_t i=0;i+2<=RESOT_PS_KEY_WORDS;i+=2) { memcpy(&v,key+i,8); place=__crc32cd(place,v); } }
    place=__crc32cw(place,key[RESOT_PS_KEY_WORDS-1]); place=(place^place>>16)&255u;
    if(s_ng_spec_known[place].entry && !memcmp(s_ng_spec_known[place].key,key,sizeof key)) {
        memcpy(s_ng_spec_last_key,key,sizeof key); s_ng_spec_last=s_ng_spec_known[place].entry;
        return s_ng_spec_last;
    }
#endif
    memcpy(raw,key,sizeof raw);
    resot_ps_drop_unread(key); /* reWW: settings no pixel depends on */
    /* RE-SoT: RESOT_PS_FLAGS is SpecId 40 in the SPIR-V too (big hall, 2026-12-03). */
    bucket=ng_program_bucket(key,RESOT_PS_KEY_WORDS);
    for(entry=s_ng.spec_ps[bucket];entry;entry=entry->next)
        if(!memcmp(key,entry->key,sizeof key)) {
            memcpy(s_ng_spec_last_key,raw,sizeof raw); s_ng_spec_last=entry;
#if defined(__SWITCH__)
            memcpy(s_ng_spec_known[place].key,raw,sizeof raw); s_ng_spec_known[place].entry=entry;
#endif
            return entry;
        }
    entry=(NgTranslatedFragment*)calloc(1,sizeof *entry);
    if(!entry) return NULL;
    entry->lock=SDL_CreateMutex();
    if(!entry->lock) { free(entry); return NULL; }
    memcpy(entry->key,key,sizeof key);
    entry->next=s_ng.spec_ps[bucket]; s_ng.spec_ps[bucket]=entry; s_ng.spec_ps_count++;
    memcpy(s_ng_spec_last_key,raw,sizeof raw); s_ng_spec_last=entry;
    return entry;
}
/* RE-SoT (big hall, 2026-12-03): which fragment program draws the small,
 * depth-test-off batches (full-screen effects). One line per distinct
 * combiner state, at most 32. */
static void ng_fs_diag(const NgDraw *d,uint32_t vertices,const char *path)
{
    static uint32_t seen[32][4]; static int n;
    uint32_t sig[4];
    if(n>=32 || vertices>6 || s_gpu.depth_test) return;
    sig[0]=d->key.shader|(d->key.specialized_ps?0x100u:0); sig[1]=s_gpu.rc.final0;
    sig[2]=s_gpu.rc.final1; sig[3]=s_gpu.rc.control;
    for(int i=0;i<n;i++) if(!memcmp(seen[i],sig,sizeof sig)) return;
    memcpy(seen[n++],sig,sizeof sig);
    fprintf(stderr,"[FSDIAG] %s draw: shader %u specialized %d misc3 %u rc_seen %d control %08X stages %u "
            "final %08X/%08X tex0 %ux%u valid %d tex1 %ux%u valid %d blend %d\n",
            path,d->key.shader,d->key.specialized_ps!=NULL,d->pc->misc[3],s_gpu.rc_seen,s_gpu.rc.control,
            s_gpu.rc.control&0xF,s_gpu.rc.final0,s_gpu.rc.final1,
            s_gpu.texs[0].width,s_gpu.texs[0].height,s_gpu.texs[0].valid,
            s_gpu.texs[1].width,s_gpu.texs[1].height,s_gpu.texs[1].valid,s_gpu.blend_enable);
}
#if defined(__SWITCH__)
/* RE-SoT (run 30): the source-keyed shader cache (sdl_gpu_deko3d.cpp,
 * resot_dk_shader_from_src_cache): a hit skips glslang, spirv-opt and
 * SPIRV-Cross. Bump RESOT_SRC_CACHE_VERSION whenever what a key compiles to
 * changes without the key itself changing (uam, its flags, ToGlsl, the
 * translators' code paths). */
#define RESOT_SRC_CACHE_VERSION 1u
extern __thread uint64_t g_resot_src_key;
extern SDL_GPUShader *resot_dk_shader_from_src_cache(uint64_t key,int vertex);
extern int resot_dk_src_cache_known(uint64_t key,int vertex);
static uint64_t ng_src_hash(uint64_t h,const void *data,size_t bytes)
{
    const unsigned char *p=(const unsigned char*)data;
    if(!h) h=14695981039346656037ull^((uint64_t)RESOT_SRC_CACHE_VERSION<<32);
    for(size_t i=0;i<bytes;i++) h=(h^p[i])*1099511628211ull;
    return h|1u;   /* never 0: 0 means no key */
}
/* The Switch's translation of packed words (malloc'd GLSL): variant 5 plain,
 * the others with the vsh_x barriers (see ng_translated_vs). */
/* reT2T: a program's constants are a snapshot in every draw that changed one. The game's sit from c[96] up, so "c[0] to the last one
 * read" was 1.5 to 3 KB a draw, copied by the drawing thread and again into the command memory, for a program that reads 15 to 30 of
 * them. Programs that do not index their constants (variant 5) now find just those, side by side. RESOT_DENSE_CONSTANTS=0: as before. */
static int ng_dense_on(void)
{
    static int on=-1;
    if(on<0) { const char *e=getenv("RESOT_DENSE_CONSTANTS"); on=!(e && *e=='0'); }
    return on;
}
static char *ng_vs_source(const uint32_t *words,uint32_t count,int variant)
{
    if(variant==5 && ng_dense_on()) {
        uint8_t map[192],slot[192];
        uint32_t n=resot_vsh_const_map(words,count,map,slot);
        return resot_translate_vertex_dialect_d(ng_translated_vertex_head,words,count,0,0,1,n ? slot : NULL);
    }
    return variant==5 ? resot_translate_vertex_dialect_x(ng_translated_vertex_head,words,count,0,0,1)
                      : resot_translate_vertex_exact(ng_translated_vertex_head,words,count,1);
}
/* reWW: the compiled program is looked up by the packed words themselves, so a
 * prepared one (prepare_switch.c) needs no GLSL text at all: writing 40-80
 * instructions of it took the executor a millisecond or more at each program's
 * first draw. The key covers the translator through the source it makes of one
 * fixed program; bump the version below if the translator changes in a way that
 * program cannot show. */
#define RESOT_VS_WORD_KEY_VERSION 1u
static uint64_t ng_vs_word_key(const uint32_t *words,uint32_t count,int variant)
{
    static uint64_t seed[6];
    uint64_t h;
    if(variant<0 || variant>5) return 0;
    h=seed[variant];
    if(!h) {
        /* mad oPos/R1 with a relative constant, paired rsq, arl, dp4 + final */
        static const uint32_t probe[12]={0x2000000u|4u|4u<<4|15u<<7|8u<<11|1u<<15|15u<<19|1u<<24, 5u<<8, 2u|0x1Bu<<6|(3u|0xE4u<<6)<<16, 1u|1u<<2|0xE4u<<6,
                                           13u|1u<<15, 0u, 1u|0xE4u<<6, 1u|0xE4u<<6};
        uint32_t w[12]; char *s; uint32_t version=RESOT_VS_WORD_KEY_VERSION+(uint32_t)ng_dense_on(); /* reT2T: the fixed program indexes its constants */
        memcpy(w,probe,sizeof w);
        w[8]=7u|15u<<19|1u<<24|1u<<26; w[9]=9u|7u<<8; w[10]=2u|0xE4u<<6|(3u|0xE4u<<6)<<16; w[11]=1u|0xE4u<<6;
        s=ng_vs_source(w,3,variant);
        h=ng_src_hash(0,"reWW vs words",13);
        h=ng_src_hash(h,&version,sizeof version);
        h=ng_src_hash(h,&variant,sizeof variant);
        if(s) h=ng_src_hash(h,s,strlen(s));
        free(s);
        seed[variant]=h;
    }
    return ng_src_hash(ng_src_hash(h,&count,sizeof count),words,(size_t)count*16);
}
/* The key the cache used before, of the GLSL text (src1-v-*.bin files). */
static uint64_t ng_vs_source_key(const char *source,int variant)
{
    return ng_src_hash(ng_src_hash(0,source,strlen(source)),&variant,sizeof variant); /* variant 4: banjo flags 0 */
}
#endif
/* RE-SoT: only immutable packed words enter the cache: uniforms, game target
 * addresses and the live viewport never enter a translated program's key. */
static NgTranslatedVertex *ng_translated_vs(const uint32_t *words,uint32_t count)
{
    uint32_t bucket, generation;
    NgTranslatedVertex *entry;
    static int enabled=-1;
    if(enabled<0) { const char *e=getenv("RESOT_NATIVE_TRANSLATE"); enabled=!(e && *e=='0'); }
    if(!enabled || s_ng_compat) return NULL; /* RE-SoT: driver workaround. */
#if defined(__SWITCH__)
    /* RE-SoT: A/B, Minus+ZL cycles (input_switch.c). Skinned programs (they
     * index constants by a0: the characters' bone matrices) get the mode:
     *   0 nofog: exact translation (vsh_x rounding barriers, fog output 1.0);
     *   1 skin-interp: on vs_uber;
     *   2 skin-slow: as 0 plus a dummy loop costing about what vs_uber costs;
     *   3 interp: everything, skinned or not, on vs_uber;
     *   4 skin-noopt (default, console run 27: no clothes glitch at full
     *     speed): as 0, compiled with uam's banjo passes off.
     * Every other program is translated plainly (variant 5) in all modes but 3. */
    extern volatile int g_resot_ab_vs_variant;
    int variant=g_resot_ab_vs_variant;
    if (variant<0 || variant>4) variant=4;
    if (variant==3) return NULL;
    {
        /* reWW: kept per program (memo slot 6: 1 = not relative, 2 = relative). */
        void **memo=nv2a_vsh_program_memo();
        int relative;
        if(!memo[6]) {
            relative=0;
            for(uint32_t k=0;k<count;k++) if(words[k*4]&0x2000000u) { relative=1; break; }
            memo[6]=(void*)(uintptr_t)(relative+1);
        }
        relative=(int)(uintptr_t)memo[6]-1;
        if(!relative) variant=5;
        else if(variant==1) return NULL;
    }
    if (s_ng.last_translated_vs && s_ng.last_translated_vs->variant!=variant) s_ng.last_translated_vs=NULL;
#else
    int variant=0;
#endif
    generation=nv2a_vsh_program_generation(); /* RE-SoT: same identity used by the immutable draw pool. */
    if(s_ng.last_translated_vs && s_ng.last_translated_generation==generation)
        return s_ng.last_translated_vs;
    /* reWW: the program cache's memo slot for this variant (0-5). */
    {
        void **memo=nv2a_vsh_program_memo();
        if(variant>=0 && variant<6 && memo[variant]) {
            entry=(NgTranslatedVertex*)memo[variant];
            s_ng.last_translated_generation=generation; s_ng.last_translated_vs=entry;
            return entry;
        }
    }
    bucket=ng_program_bucket(words,count*4);
    for(entry=s_ng.translated_vs[bucket];entry;entry=entry->next)
        if(entry->count==count && entry->variant==variant && !memcmp(entry->words,words,count*16)) break;
    if(entry) {
        s_ng.last_translated_generation=generation; s_ng.last_translated_vs=entry; /* RE-SoT */
        if(variant>=0 && variant<6) nv2a_vsh_program_memo()[variant]=entry; /* reWW */
        return entry;
    }
    entry=(NgTranslatedVertex*)calloc(1,sizeof *entry);
    if(!entry) return NULL;
    entry->lock=SDL_CreateMutex();
#if RESOT_HW_D3D11
    if(s_ng.active==12) {
        entry->source=resot_translate_vertex_dialect(ng_d3d12_vertex_hlsl,words,count,1);
    } else
#endif
    /* RE-SoT (run 28): vsh_x rounding barriers only on skinned programs (the
     * console-tested skin-noopt build); the rest translate plainly -- the
     * barriers cost ~30-40% more vertex instructions and did not matter for
     * them. Variant 5 = those plain translations, shared by every mode. */
#if defined(__SWITCH__)
    entry->word_key=variant==2 ? 0 : ng_vs_word_key(words,count,variant); /* reWW */
    if(!entry->word_key || resot_dk_src_cache_known(entry->word_key,1)!=1)
        entry->source=ng_vs_source(words,count,variant);
#else
    entry->source=variant==5 ? resot_translate_vertex_dialect_x(ng_translated_vertex_head,words,count,0,0,1)
                             : resot_translate_vertex_exact(ng_translated_vertex_head,words,count,1); /* RE-SoT: no fog */
#endif
#if defined(__SWITCH__)
    if(entry->source && variant==2) { /* RE-SoT: skin-slow, see above */
        static const char top[]="void main() {\nint a0=0;\n";
        static const char burn[]="float resot_burn=vin0.x;\n"
            "for(int resot_i=0;resot_i<6000+int(vpad.y);resot_i++) resot_burn=resot_burn*0.999+0.5;\n";
        static const char tail[]="\nout_fog.y=resot_burn*vpad.z;\n}\n";
        char *at=strstr(entry->source,top);
        size_t n=strlen(entry->source);
        char *out=at && n>2 ? (char*)malloc(n+sizeof burn+sizeof tail) : NULL;
        if(out) {
            size_t head_len=(size_t)(at-entry->source)+sizeof top-1;
            memcpy(out,entry->source,head_len);
            memcpy(out+head_len,burn,sizeof burn-1);
            /* the source ends "...O12);\n}\n": drop its "}\n", close after the loop's use */
            memcpy(out+head_len+sizeof burn-1,entry->source+head_len,n-head_len-2);
            memcpy(out+head_len+sizeof burn-1+n-head_len-2,tail,sizeof tail);
            free(entry->source); entry->source=out;
        }
    }
#endif
    entry->variant=variant;
    if(!entry->lock || (!entry->source
#if defined(__SWITCH__)
                        && !entry->word_key /* reWW: a prepared program has no text */
#endif
                        )) {
        if(entry->lock) SDL_DestroyMutex(entry->lock);
        free(entry->source); free(entry); return NULL;
    }
    entry->count=count; memcpy(entry->words,words,count*16);
#if defined(__SWITCH__)
    if(variant==5 && ng_dense_on()) { uint8_t slot[192]; entry->dense=resot_vsh_const_map(words,count,entry->map,slot); } /* reT2T */
#endif
    entry->next=s_ng.translated_vs[bucket]; s_ng.translated_vs[bucket]=entry;
    s_ng.last_translated_generation=generation; s_ng.last_translated_vs=entry; /* RE-SoT */
    if(variant>=0 && variant<6) nv2a_vsh_program_memo()[variant]=entry; /* reWW */
    return entry;
}
#if defined(__SWITCH__)
/* reWW: a vertex program compiled while playing is appended to this console's
 * own shadercache/vertex.txt ("v1", then its packed words), so that a later boot
 * prepares it too (after an update, say). Programs of the game's shaders.bin are
 * prepared from that file; this holds the few made elsewhere. */
void nv2a_ng_log_vertex(const uint32_t *words,uint32_t count)
{
    FILE *f=fopen("shadercache/vertex.txt","a");
    if(!f) return;
    fputs("v1",f);
    for(uint32_t i=0;i<count*4;i++) fprintf(f," %x",(unsigned)words[i]);
    fputc('\n',f);
    fclose(f);
}
/* Would building this program's shader now mean compiling it? */
static int ng_vertex_cold(NgTranslatedVertex *entry)
{
    if(entry->attempted) return 0;
    if(entry->word_key && resot_dk_src_cache_known(entry->word_key,1)==1) return 0;
    return !(entry->source && resot_dk_src_cache_known(ng_vs_source_key(entry->source,entry->variant),1)==1);
}
#endif
/* RE-SoT: called on the existing pipeline workers, not on every draw.
 * Compilation failure keeps a reference shader; the entry is not retried. */
static SDL_GPUShader *ng_vertex_compile(NgTranslatedVertex *entry)
{
    SDL_LockMutex(entry->lock);
    if(!entry->attempted) {
        size_t bytes=0;
#if RESOT_HW_D3D11
        if(s_ng.active==12) {
            bytes=strlen(entry->source);
            entry->shader=ng_shader_hlsl(entry->source,bytes,"vs_tr","vs_5_1",1,0,2);
        } else
#endif
        {
#if defined(__SWITCH__)
          int cached=0;
          if(entry->word_key && resot_dk_src_cache_known(entry->word_key,1)!=0)
              entry->shader=resot_dk_shader_from_src_cache(entry->word_key,1);
          if(!entry->shader) {
              uint64_t key;
              if(!entry->source) entry->source=ng_vs_source(entry->words,entry->count,entry->variant);
              key=entry->source?ng_vs_source_key(entry->source,entry->variant):0;
              if(key) entry->shader=resot_dk_shader_from_src_cache(key,1);
              g_resot_src_key=entry->shader?0:entry->word_key?entry->word_key:key;
          }
          cached=entry->shader!=NULL;
          if(cached) bytes=1;
#endif
          uint32_t *code=entry->shader || !entry->source?NULL:resot_compile_vertex(entry->source,&bytes);
          if(code) {
#if defined(__SWITCH__)
              nv2a_ng_log_vertex(entry->words,entry->count); /* reWW: for the next boot's preparation */
#endif
#if defined(__SWITCH__)
              extern __thread int g_resot_uam_banjo; /* sdl_gpu_deko3d.cpp: skin-noopt */
              if(entry->variant==4) g_resot_uam_banjo=0;
#endif
              entry->shader=ng_shader(NULL,0,(const unsigned char*)code,bytes,"main",1,0,2);
#if defined(__SWITCH__)
              g_resot_uam_banjo=-1;
#endif
              free(code); }
#if defined(__SWITCH__)
          g_resot_src_key=0;
          if(cached) bytes=0;
#endif
        }
        if(entry->shader && bytes) fprintf(stderr,"[HW native] translated vertex: %u instructions, %zu source/SPIR-V bytes\n",entry->count,bytes);
        if(!entry->shader) fprintf(stderr,"[HW native] vertex translation failed; using reference interpreter\n");
        entry->attempted=1;
    }
    SDL_GPUShader *shader=entry->shader;
    SDL_UnlockMutex(entry->lock); return shader;
}
#if defined(__SWITCH__)
/* reWW: first-run shader preparation (port/switch/src/prepare_switch.c).
 * Every specialized combiner compiled from scratch is appended to
 * shadercache/combiners.txt: its key is register-combiner settings (numbers),
 * from which the program is generated from our own template. At boot, the keys
 * in that file and in the built-in list (combiner_list.c) that the source cache
 * lacks are compiled before the game starts. */
static void ng_log_combiner(const uint32_t key[RESOT_PS_KEY_WORDS])
{
    FILE *f=fopen("shadercache/combiners.txt","a");
    if(!f) return;
    fputs("c1",f);
    for(int i=0;i<RESOT_PS_KEY_WORDS;i++) fprintf(f," %08x",(unsigned)key[i]);
    fputc('\n',f);
    fclose(f);
}
/* The template it specializes is hashed once per size, not per program: 3400
 * programs are looked up at every boot. */
static uint64_t ng_combiner_src_key(const uint32_t key[RESOT_PS_KEY_WORDS],const unsigned char **source,size_t *bytes)
{
    static uint64_t memo[10];
    uint32_t n=key[32]&255; uint64_t h;
    if(n>9) n=9;
    *source=ng_ps_specialized_source(key[32]&255,bytes);
#if defined(__SWITCH__)
    if(ng_ps_short()) {
        static uint64_t seed;
        if(!seed) { uint32_t v=REWW_PS_GLSL_VERSION; seed=ng_src_hash(ng_src_hash(0,"reWW short ps",13),&v,sizeof v); }
        return ng_src_hash(seed,key,RESOT_PS_KEY_WORDS*sizeof(uint32_t));
    }
#endif
    h=memo[n];
    if(!h) { h=ng_src_hash(0,"reWW ps template",16); if(*source) h=ng_src_hash(h,*source,*bytes); memo[n]=h; }
    return ng_src_hash(h,key,RESOT_PS_KEY_WORDS*sizeof(uint32_t));
}
static uint64_t ng_combiner_old_key(const uint32_t key[RESOT_PS_KEY_WORDS],const unsigned char *source,size_t bytes)
{
    uint64_t k=ng_src_hash(0,key,RESOT_PS_KEY_WORDS*sizeof(uint32_t)); /* builds up to enc27 */
    return source?ng_src_hash(k,source,bytes):k;
}
extern int resot_dk_src_cache_alias(uint64_t key,uint64_t from,int vertex);
extern int resot_dk_prep_spirv(const uint32_t *code,size_t bytes,int vertex,uint64_t key,int banjo);
/* 1 when the combiner's compiled program is already in the source cache. */
void nv2a_ng_combiner_canonical(uint32_t key[RESOT_PS_KEY_WORDS]) { resot_ps_canonical(key); }
int nv2a_ng_combiner_cached(const uint32_t key[RESOT_PS_KEY_WORDS])
{
    const unsigned char *source; size_t bytes=0;
    return resot_dk_src_cache_known(ng_combiner_src_key(key,&source,&bytes),0)==1;
}
/* Hands one combiner to the source cache's compiler thread (sdl_gpu_deko3d.cpp)
 * as ng_fragment_compile would build it. 1 queued, 0 failed. */
int nv2a_ng_prepare_combiner(const uint32_t key[RESOT_PS_KEY_WORDS])
{
    const unsigned char *source; size_t bytes=0, optimized_bytes=0;
    uint64_t k=ng_combiner_src_key(key,&source,&bytes);
    uint32_t *code, *optimized;
    int ok=0;
#if defined(__SWITCH__)
    if(ng_ps_short()) {
        char *text=(char*)malloc(NG_PS_TEXT); uint32_t flat,cube;
        if(text && reww_ps_glsl(text,NG_PS_TEXT,key,&flat,&cube)) ok=resot_dk_prep_glsl(text,k,flat,cube);
        free(text);
        if(ok) return 1;
    } else
#endif
    if(source && resot_dk_src_cache_alias(k,ng_combiner_old_key(key,source,bytes),0)) return 1;
    if(!source) return 0;
    code=resot_ps_specialize(source,bytes,key);
    if(!code) return 0;
    optimized=resot_optimize_fragment(code,bytes,&optimized_bytes);
    if(optimized) { ok=resot_dk_prep_spirv(optimized,optimized_bytes,0,k,-1); free(optimized); }
    if(!ok) ok=resot_dk_prep_spirv(code,bytes,0,k,-1);
    free(code);
    return ok;
}
/* reWW (test aid): RESOT_PSDEF_SCAN=1 lists the pixel shader definitions the game
 * has made (D3DPIXELSHADERDEF, 60 words: the combiner settings of each effect,
 * drawn or not), found in guest memory by their shape, to complete the built-in
 * combiner list (tools/make_combiner_list.py --psdefs). */
static void ng_psdef_scan(void)
{
    static int on=-1; static uint32_t seen[512]; static int n;
    const uint32_t *w; uint32_t count=(64u<<20)/4-64;
    if(on<0) { const char *e=getenv("RESOT_PSDEF_SCAN"); on=e && *e=='1'; }
    if(!on) return;
    w=(const uint32_t*)(uintptr_t)xbox_GetMemoryOffset()+0x10000/4; count-=0x10000/4;
    for(uint32_t i=0;i<count;i++) {
        const uint32_t *d=w+i; uint32_t cc=d[53], stages=cc&255, s, h=2166136261u; int ok=1;
        if((cc&~0x111FFu) || !(cc&0x100u) || !stages || stages>8 || (d[54]>>20) || (d[9]&0x1Fu)) continue;
        for(s=0;s<8 && ok;s++) {
            uint32_t in=d[s]|d[34+s], out=d[26+s]|d[45+s];
            if(s<stages ? (!in || !out || (d[26+s]>>18) || (d[45+s]>>20)) : (in || out)) ok=0;
        }
        for(s=0;s<4 && ok;s++) if(((d[54]>>(s*5))&31)>0x12) ok=0;
        if(!ok) continue;
        for(s=0;s<60;s++) if(s<10 || s>=26) h=(h^d[s])*16777619u;
        for(s=0;s<(uint32_t)n;s++) if(seen[s]==h) break;
        if(s<(uint32_t)n || n>=512) continue;
        seen[n++]=h;
        fprintf(stderr,"[PSDEF]");
        for(s=0;s<60;s++) fprintf(stderr," %x",d[s]);
        fputc('\n',stderr);
    }
    fprintf(stderr,"[PSDEF] %d definitions so far\n",n);
}
/* reWW: the same for vertex programs, from the game's shaders.bin on this SD card
 * (raw: NV2A instructions as uploaded) or from shadercache/vertex.txt (packed).
 * The default translation modes only (variant 5, or 4 with relative constants). */
static int ng_prep_variant(const uint32_t *packed,uint32_t count)
{
    for(uint32_t k=0;k<count;k++) if(packed[k*4]&0x2000000u) return 4;
    return 5;
}
extern void resot_prep_nv2a_vsh_set_load_slot(uint32_t slot);
extern void resot_prep_nv2a_vsh_set_start_slot(uint32_t slot);
extern void resot_prep_nv2a_vsh_set_cxt_write(uint32_t enable);
extern void resot_prep_nv2a_vsh_program_words(const uint32_t *words,uint32_t count);
extern void resot_prep_nv2a_vsh_set_instruction(uint32_t slot,const uint32_t words[4]);
extern uint32_t resot_prep_nv2a_vsh_pack_gpu(const uint32_t **words,const uint8_t **inputs,uint32_t *ninputs);
/* In the packer's private copy (nv2a_vsh_prep.c): any thread, one at a time. */
uint32_t nv2a_ng_pack_vertex(const uint32_t *raw,uint32_t count,uint32_t *packed)
{
    const uint32_t *words; const uint8_t *inputs; uint32_t ninputs=0,n;
    static const uint32_t none[4];
    if(!count || count>NV2A_VSH_SLOTS) return 0;
    resot_prep_nv2a_vsh_set_load_slot(0); resot_prep_nv2a_vsh_program_words(raw,count*4);
    resot_prep_nv2a_vsh_set_start_slot(0); resot_prep_nv2a_vsh_set_cxt_write(0);
    n=resot_prep_nv2a_vsh_pack_gpu(&words,&inputs,&ninputs);
    if(n) memcpy(packed,words,(size_t)n*16);
    for(uint32_t i=0;i<count;i++) resot_prep_nv2a_vsh_set_instruction(i,none);
    resot_prep_nv2a_vsh_set_load_slot(0);
    return n;
}
uint64_t nv2a_ng_vertex_key(const uint32_t *packed,uint32_t count)
{
    return ng_vs_word_key(packed,count,ng_prep_variant(packed,count));
}
int nv2a_ng_vertex_cached(uint64_t key) { return resot_dk_src_cache_known(key,1)==1; }
int nv2a_ng_prepare_vertex(const uint32_t *packed,uint32_t count)
{
    int variant=ng_prep_variant(packed,count), ok=0;
    uint64_t key=ng_vs_word_key(packed,count,variant);
    char *source=ng_vs_source(packed,count,variant);
    if(!source) return 0;
    /* compiled while playing with an earlier build: same program, old key */
    ok=resot_dk_src_cache_alias(key,ng_vs_source_key(source,variant),1);
    if(!ok) {
        size_t bytes=0;
        uint32_t *code=resot_compile_vertex(source,&bytes);
        if(code) { ok=resot_dk_prep_spirv(code,bytes,1,key,variant==4?0:-1); free(code); }
    }
    free(source);
    return ok;
}
#endif
static SDL_GPUShader *ng_fragment_compile(NgTranslatedFragment *entry)
{
    SDL_LockMutex(entry->lock);
#if RESOT_HW_D3D11
    if(!entry->attempted && s_ng.active==12) {
        /* RE-SoT: straight-line HLSL; cube slots have their own samplers here. */
        size_t head=strlen(ng_d3d12_hlsl), cap=head+65536, body;
        char *text=(char*)malloc(cap);
        if(text) {
            memcpy(text,ng_d3d12_hlsl,head);
            body=resot_ps_emit(text+head,cap-head,"ps_tr",entry->key,4);
            if(body) entry->shader=ng_shader_hlsl(text,head+body,"ps_tr","ps_5_1",0,8,1);
            free(text);
        }
        if(!entry->shader) fprintf(stderr,"[HW native] fragment translation failed; using reference combiner\n");
        entry->attempted=1;
    }
#endif
    if(!entry->attempted) {
        size_t bytes,optimized_bytes=0;
        const unsigned char *source=ng_ps_specialized_source(entry->key[32]&255,&bytes);
        uint32_t *code=NULL;
#if defined(__SWITCH__)
        uint64_t key=ng_combiner_src_key(entry->key,&source,&bytes);
        entry->shader=resot_dk_shader_from_src_cache(key,0);
        g_resot_src_key=entry->shader?0:key;
        if(!entry->shader && ng_ps_short()) {
            char *text=(char*)malloc(NG_PS_TEXT); uint32_t flat,cube;
            if(text && reww_ps_glsl(text,NG_PS_TEXT,entry->key,&flat,&cube)) entry->shader=resot_dk_shader_from_glsl(text,flat,cube);
            free(text);
            if(entry->shader) ng_log_combiner(entry->key);
        }
        if(!entry->shader)
#endif
        code=resot_ps_specialize(source,bytes,entry->key);
        if(code) {
            uint32_t *optimized=resot_optimize_fragment(code,bytes,&optimized_bytes);
            if(optimized) {
                entry->shader=ng_shader(NULL,0,(const unsigned char*)optimized,optimized_bytes,"ps_main",0,8,1);
                free(optimized);
            }
            if(!entry->shader) entry->shader=ng_shader(NULL,0,(const unsigned char*)code,bytes,"ps_main",0,8,1);
            free(code);
#if defined(__SWITCH__)
            if(entry->shader) ng_log_combiner(entry->key); /* reWW: for the next boot's preparation */
#endif
        }
#if defined(__SWITCH__)
        g_resot_src_key=0;
#endif
        if(!entry->shader) fprintf(stderr,"[HW native] fragment translation failed; using reference combiner\n");
        entry->attempted=1;
    }
    SDL_GPUShader *shader=entry->shader;
    SDL_UnlockMutex(entry->lock); return shader;
}

#if defined(__SWITCH__)
/* reWW (console run 4): a specialized combiner whose compiled program is not in
 * the source cache compiles on the executor when its pipeline is built there
 * (glslang + spirv-opt + SPIRV-Cross + uam, ~0.1-0.5 s each on the console):
 * 3.6 s of one 20 s gameplay window, the freezes on entering new areas. Such a
 * pipeline now goes to the compiler thread like a translated vertex program;
 * its draws use the reference combiner until it is ready. Cached or already
 * compiled programs are still built at once. RESOT_PS_SYNC=1: old behaviour. */
static int ng_fragment_cold(NgTranslatedFragment *entry)
{
    static int sync=-1;
    size_t bytes=0;
    const unsigned char *source;
    uint64_t key;
    if(sync<0) { const char *e=getenv("RESOT_PS_SYNC"); sync=e && *e=='1'; }
    if(sync || entry->attempted) return 0;
    key=ng_combiner_src_key(entry->key,&source,&bytes);
    if(resot_dk_src_cache_known(key,0)!=0) return 0; /* cached, or not known yet */
    {
        static unsigned told;
        if(told++<32) fprintf(stderr,"[HW native] combiner %016llx not cached: compiled in the background\n",
                              (unsigned long long)key);
    }
    return 1;
}
#endif

static void ng_enc_stop(void);
static void ng_shutdown(void)
{
    uint32_t i,u,v,l;
    NgPipeline *pipeline;
    ng_enc_stop(); /* reWW */
    if (s_ng.cmd) { SDL_CancelGPUCommandBuffer(s_ng.cmd); s_ng.cmd = NULL; }
    if (s_ng.device) {
        SDL_WaitForGPUIdle(s_ng.device);
        ng_compiler_stop(); /* RE-SoT: no background creation past this point. */
        if (s_ng_cache_save) s_ng_cache_save(s_ng.device);
        ng_vis_destroy(&s_ng_visibility); /* RE-SoT: release native counters only after idle. */
        for (i = 0; i < HW_MAX_SURFACES; i++)
            if (s_ng.surfaces[i].color) SDL_ReleaseGPUTexture(s_ng.device,s_ng.surfaces[i].color);
            NG_RELEASE_FEEDBACK(&s_ng.surfaces[i]); /* RE-WW */
        for (i = 0; i < HW_MAX_DEPTHS; i++)
            if (s_ng.depths[i].image) SDL_ReleaseGPUTexture(s_ng.device,s_ng.depths[i].image);
        for (i = 0; i < HW_MAX_TEXTURES; i++)
            if (s_ng.textures[i].image) SDL_ReleaseGPUTexture(s_ng.device,s_ng.textures[i].image);
        for (u = 0; u < 6; u++) for (v = 0; v < 6; v++) for (l = 0; l < 2; l++)
            if (s_ng.samplers[u][v][l]) SDL_ReleaseGPUSampler(s_ng.device,s_ng.samplers[u][v][l]);
        while ((pipeline = s_ng.pipelines) != NULL) {
            s_ng.pipelines = pipeline->next;
            if (pipeline->gpu) SDL_ReleaseGPUGraphicsPipeline(s_ng.device,pipeline->gpu);
            free(pipeline);
        }
        if (s_ng.vertices) SDL_ReleaseGPUBuffer(s_ng.device,s_ng.vertices);
        if (s_ng.vertex_transfer) SDL_ReleaseGPUTransferBuffer(s_ng.device,s_ng.vertex_transfer);
        if (s_ng.texture_transfer) SDL_ReleaseGPUTransferBuffer(s_ng.device,s_ng.texture_transfer);
        if (s_ng.overlay) SDL_ReleaseGPUTexture(s_ng.device,s_ng.overlay);
        if (s_ng.panel) SDL_ReleaseGPUTexture(s_ng.device,s_ng.panel);
        if (s_ng.white) SDL_ReleaseGPUTexture(s_ng.device,s_ng.white);
        if (s_ng.white_cube) SDL_ReleaseGPUTexture(s_ng.device,s_ng.white_cube);
        if (s_ng.composed) SDL_ReleaseGPUTexture(s_ng.device,s_ng.composed);
        if (s_ng.linear) SDL_ReleaseGPUSampler(s_ng.device,s_ng.linear);
        if (s_ng.vs) SDL_ReleaseGPUShader(s_ng.device,s_ng.vs);
        if (s_ng.blit_vs) SDL_ReleaseGPUShader(s_ng.device,s_ng.blit_vs);
        if (s_ng.ps) SDL_ReleaseGPUShader(s_ng.device,s_ng.ps);
        if (s_ng.simple_ps) SDL_ReleaseGPUShader(s_ng.device,s_ng.simple_ps); /* RE-SoT */
        if (s_ng.simple_alpha_ps) SDL_ReleaseGPUShader(s_ng.device,s_ng.simple_alpha_ps); /* RE-SoT */
        if (s_ng.blit_ps) SDL_ReleaseGPUShader(s_ng.device,s_ng.blit_ps);
        if (s_ng.solid_ps) SDL_ReleaseGPUShader(s_ng.device,s_ng.solid_ps);
        if (s_ng.panel_ps) SDL_ReleaseGPUShader(s_ng.device,s_ng.panel_ps);
        if (s_ng.uber_vs) SDL_ReleaseGPUShader(s_ng.device,s_ng.uber_vs);
        if (s_ng.small_vs) SDL_ReleaseGPUShader(s_ng.device,s_ng.small_vs); /* RE-SoT */
        /* RE-SoT: workers stopped and pipelines released before program entries. */
        for(i=0;i<256;i++) {
            NgTranslatedVertex *vertex;
            NgTranslatedFragment *fragment;
            while((vertex=s_ng.translated_vs[i])!=NULL) {
                s_ng.translated_vs[i]=vertex->next;
                if(vertex->shader) SDL_ReleaseGPUShader(s_ng.device,vertex->shader);
                SDL_DestroyMutex(vertex->lock); free(vertex->source); free(vertex);
            }
            s_ng_spec_last=NULL; memset(s_ng_spec_known,0,sizeof s_ng_spec_known); /* reWW: the memo above */
            while((fragment=s_ng.spec_ps[i])!=NULL) {
                s_ng.spec_ps[i]=fragment->next;
                if(fragment->shader) SDL_ReleaseGPUShader(s_ng.device,fragment->shader);
                SDL_DestroyMutex(fragment->lock); free(fragment);
            }
        }
        if (s_ng.indices) SDL_ReleaseGPUBuffer(s_ng.device,s_ng.indices);
        if (s_ng.window) SDL_ReleaseWindowFromGPUDevice(s_ng.device, s_ng.window);
        SDL_DestroyGPUDevice(s_ng.device);
    }
#if !(defined(__ANDROID__) || defined(__SWITCH__))
    if (s_ng.window) SDL_DestroyWindow(s_ng.window);   /* RE-SoT: Android: the host's */
#endif
    for (i = 0; i < NG_ENC_SETS; i++) { /* reWW: the current set is one of them */
        NgJob *j = &s_enc.jobs[i];
        free(j->queued_vertices); free(j->queued); free(j->queued_indices); free(j->cpool); free(j->ppool); free(j->fpool);
    }
    memset(&s_enc, 0, sizeof s_enc);
    resot_geometry_destroy(&s_ng.geometry); /* RE-SoT: no source snapshots survive device recreation. */
    memset(&s_ng, 0, sizeof s_ng);
}
static int ng_init(const char *backend)
{
    /* RE-SoT: both native APIs; D3D11 reuse stays as-is. */
    const char *geometry=getenv("RESOT_NATIVE_GEOMETRY_CACHE");
    s_ng.geometry_enabled=!(geometry && *geometry=='0');
    s_ng.geometry_generation=1;
    {
        const char *fold=getenv("RESOT_NATIVE_FOLD_CLEARS"), *same=getenv("RESOT_NATIVE_VIS_SAME_PASS");
        s_ng.fold_clears=!(fold && *fold=='0');
        s_ng.vis_same_pass=!(same && *same=='0');
    }
    /* RE-SoT: Android's CWD is the writable app files directory; Windows'
     * is the executable directory. Source equality versions cache entries. */
    resot_shader_cache_init("shadercache");
#if defined(_WIN32)
    char dll_path[MAX_PATH];
    HMODULE module;
#endif
#if defined(_WIN32)
    SDL_PropertiesID props; /* RE-SoT: adopted Windows window properties. */
#endif
    SDL_GPUBufferCreateInfo vb = {SDL_GPU_BUFFERUSAGE_VERTEX, HW_VB_BYTES, 0};
    SDL_GPUSamplerCreateInfo sampler = {0};
    uint32_t white[6] = {~0u,~0u,~0u,~0u,~0u,~0u};
#if defined(_WIN32)
    /* RE-SoT: load only the SDK DLL beside this executable. Delay loading
     * keeps the D3D11 fallback usable in portable folders without SDL. */
    if (!GetModuleFileNameA(NULL, dll_path, sizeof dll_path) || !strrchr(dll_path, '\\') ||
        (size_t)(strrchr(dll_path, '\\')-dll_path)+sizeof("\\SDL3.dll") > sizeof dll_path) return 0;
    strcpy(strrchr(dll_path, '\\')+1, "SDL3.dll");
    module = LoadLibraryExA(dll_path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) {
        fprintf(stderr,"[HW native] missing %s; falling back to D3D11\n",dll_path);
        return 0;
    }
    SDL_SetLogOutputFunction(ng_log,NULL);
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) goto fail;
    props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_WINDOW_CREATE_WIN32_HWND_POINTER, s_hw.hwnd);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_EXTERNAL_GRAPHICS_CONTEXT_BOOLEAN, true);
    s_ng.window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
#else
    /* RE-SoT (Android): the host created the full-screen SDL window on its
     * own thread before the game started (port/android/src/main_android.c). */
    SDL_SetLogOutputFunction(ng_log,NULL);
    s_ng.window = (SDL_Window *)s_hw.hwnd;
#endif
    if (!s_ng.window) goto fail;
    s_ng.active = !_stricmp(backend, "d3d12") ? 12 : 100;
    if (s_ng.active == 100) {
        char cache[MAX_PATH + 64];
#if defined(_WIN32)
        s_ng_cache_path = (void (SDLCALL *)(const char *))GetProcAddress(module, "RESOT_SetVulkanPipelineCachePath");
        s_ng_cache_save = (bool (SDLCALL *)(SDL_GPUDevice *))GetProcAddress(module, "RESOT_SaveVulkanPipelineCache");
        /* Beside the executable, as the D3D11 shader cache. */
        strcpy(cache, dll_path);
        strcpy(strrchr(cache, '\\') + 1, "shadercache");
        CreateDirectoryA(cache, NULL);
        strcat(cache, "\\vulkan-pipelines.bin");
#else
        s_ng_cache_path = RESOT_SetVulkanPipelineCachePath;
        s_ng_cache_save = RESOT_SaveVulkanPipelineCache;
        /* The host's working directory is the game's writable data folder.
         * Absolute: SDL on Android reads relative paths from the APK assets. */
        if (!getcwd(cache, MAX_PATH)) cache[0] = 0;
        if (cache[0]) strcat(cache, "/vulkan-pipelines.bin");
#endif
        if (s_ng_cache_path && s_ng_cache_save && cache[0]) s_ng_cache_path(cache);
        else s_ng_cache_save = NULL;
    }
    /* RE-SoT: SDL enables optional Vulkan features by default. We use no
     * clip distances, depth clamping, anisotropy or indirect draws. Requiring
     * those features excludes otherwise usable mobile devices (including
     * Mali). Keep hardware homogeneous depth clipping enabled in pipelines. */
    s_ng.device = resot_native_device(s_ng.active == 12 ? "direct3d12" : "vulkan",
                                      getenv("RESOT_GPU_DEBUG") != NULL);
    if (!s_ng.device || !SDL_ClaimWindowForGPUDevice(s_ng.device, s_ng.window)) goto fail;
    fprintf(stderr,"[HW native] GPU: %s (%s)\n",
        SDL_GetStringProperty(SDL_GetGPUDeviceProperties(s_ng.device), SDL_PROP_GPU_DEVICE_NAME_STRING,"unknown"),
        SDL_GetGPUDeviceDriver(s_ng.device)); /* RE-SoT: remote reports need the actual GPU identity. */
    /* RE-SoT: distinguish API support from driver revision in remote reports;
     * DEVICE_LOST alone cannot establish that a driver is old. */
    {
        SDL_PropertiesID device_props=SDL_GetGPUDeviceProperties(s_ng.device);
        uint32_t api=(uint32_t)SDL_GetNumberProperty(device_props,"resot.vulkan.api_version",0);
        fprintf(stderr,"[HW native] driver: %s; version=%s; info=%s\n",
            SDL_GetStringProperty(device_props,SDL_PROP_GPU_DEVICE_DRIVER_NAME_STRING,"not reported"),
            SDL_GetStringProperty(device_props,SDL_PROP_GPU_DEVICE_DRIVER_VERSION_STRING,"not reported"),
            SDL_GetStringProperty(device_props,SDL_PROP_GPU_DEVICE_DRIVER_INFO_STRING,"not reported"));
        if(api) fprintf(stderr,"[HW native] physical-device Vulkan API: %u.%u.%u (raw %u)\n",
            (api>>22)&127,(api>>12)&1023,api&4095,api);
    }
    s_ng_compat = s_ng.active == 100 && resot_native_compat(
        SDL_GetStringProperty(SDL_GetGPUDeviceProperties(s_ng.device), SDL_PROP_GPU_DEVICE_NAME_STRING,""),
        getenv("RESOT_NATIVE_COMPAT")); /* RE-SoT: includes Windows Vulkan for reproducible A/B. */
    fprintf(stderr,"[HW native] reference shader compatibility: %s (geometry cache retained)\n",
        s_ng_compat ? "on" : "off");
    s_ng_compact_pipelines = s_ng.active == 100 && resot_native_compact_pipelines(
        SDL_GetStringProperty(SDL_GetGPUDeviceProperties(s_ng.device), SDL_PROP_GPU_DEVICE_NAME_STRING,""),s_ng_compat);
    fprintf(stderr,"[HW native] cold pipeline policy: %s\n",s_ng_compact_pipelines ?
        "wait for compact shaders (mobile); no duplicate reference compilation" : "reference fallback");
    {
        const char *probe=getenv("RESOT_TEXTURE_PROBE");
        /* RE-SoT: handset fix confirmed; keep startup readbacks opt-in for diagnostics. */
        s_ng.texture_probe=s_ng.active==100 && probe && *probe=='1';
        if(s_ng.texture_probe) fprintf(stderr,"[HW native] texture verification: first two images per format, maximum 12, checksum-only logs\n");
    } /* RE-SoT: no changes to texture content or sampling policy. */
    if (strcmp(SDL_GetGPUDeviceDriver(s_ng.device), s_ng.active == 12 ? "direct3d12" : "vulkan")) goto fail;
#if RESOT_RUNTIME_RETAIL
    /* RE-SoT: retail XBE 0x000CE32E/0x000CE366 requires actual occlusion
     * counts. ABI lookup rejects an old/unmodified SDL DLL before GPU draws. */
    {
#if defined(_WIN32)
        ResotGetGpuQueryAPI get_api = (ResotGetGpuQueryAPI)GetProcAddress(module,
            s_ng.active == 12 ? "RESOT_GetD3D12QueryAPI" : "RESOT_GetVulkanQueryAPI");
#else
        ResotGetGpuQueryAPI get_api = RESOT_GetVulkanQueryAPI;
#endif
        void *probe;
        const ResotGpuQueryAPI *api = get_api ? get_api(RESOT_GPU_QUERY_ABI) : NULL;
        if (!api || api->version != RESOT_GPU_QUERY_ABI || api->size != sizeof *api ||
            strcmp(api->driver,SDL_GetGPUDeviceDriver(s_ng.device))) {
            SDL_SetError("retail requires reSOT native queries; run tools/setup-native-gpu.ps1"); goto fail;
        }
        s_ng_visibility.device = s_ng.device; s_ng_visibility.api = api;
        /* RE-SoT: the same-scene A/B found no reproducible pool win or loss,
         * while the only two NVIDIA driver faults (nvoglv64+0xED6415, 2026-10-30)
         * came with one VkQueryPool created and destroyed per query, ~2400/s.
         * Not proven the cause: reuse removes that churn from the driver, and
         * the developer control below still selects the old policy (bit 1). */
        s_ng_visibility.pool_disabled = 0;
        probe = api->create(s_ng.device);
        if (!probe) goto fail;
        api->destroy(s_ng.device,probe);
        fprintf(stderr,"[HW native] retail native occlusion queries ready: %s ABI %u\n",api->driver,api->version);
    }
#endif
    s_ng.depth_format = SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    if (!SDL_GPUTextureSupportsFormat(s_ng.device, s_ng.depth_format, SDL_GPU_TEXTURETYPE_2D,
                                       SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET))
        s_ng.depth_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    s_ng.vs = NG_SHADER(vs_main, 1, 0, 1);
    s_ng.blit_vs = NG_SHADER(vs_blit, 1, 0, 0);
    s_ng.ps = NG_SHADER(ps_main, 0, 8, 1);
    s_ng.simple_alpha_ps = NG_SHADER(ps_simple_alpha, 0, 1, 1); /* RE-SoT: foliage specialization. */
    s_ng.simple_ps = NG_SHADER(ps_simple, 0, 1, 1); /* RE-SoT: native mobile specialization. */
    s_ng.blit_ps = NG_SHADER(ps_blit, 0, 1, 0);
    s_ng.solid_ps = NG_SHADER(ps_solid, 0, 0, 1);
    s_ng.panel_ps = NG_SHADER(ps_debug, 0, 1, 0);
#if defined(__SWITCH__)
    {   /* reWW: CPU-written rings (RESOT_RingWrite); NULL when RESOT_HOST_RING=0 */
        extern SDL_GPUBuffer *RESOT_CreateGPUBufferHost(Uint32 size);
        s_ng.vertices = RESOT_CreateGPUBufferHost(HW_VB_BYTES);
        s_ng_host_ring = s_ng.vertices != NULL;
    }
    if (!s_ng.vertices)
#endif
    s_ng.vertices = SDL_CreateGPUBuffer(s_ng.device, &vb);
    /* RE-SoT: GPU vertex programs. RESOT_NATIVE_CPU_VSH=1 keeps the CPU
     * interpreter (the previous behaviour), for comparison and fallback.
     * Both hosts: an Android build with the CPU interpreter on worker
     * threads stalled its executor (2026-10-19 logs). */
    {
        SDL_GPUBufferCreateInfo ib = {SDL_GPU_BUFFERUSAGE_INDEX, HW_IB_BYTES, 0};
        const char *cpu = getenv("RESOT_NATIVE_CPU_VSH");
        int want_gpu = !resot_native_cpu_vertices(s_ng_compact_pipelines,cpu); /* RE-SoT: isolate Mali vertex execution after device loss. */
        s_ng.last_cslot = s_ng.last_pslot = -1;
        if (want_gpu) {
            s_ng.uber_vs = NG_SHADER(vs_uber, 1, 0, 3);
#if RESOT_RUNTIME_RETAIL
            /* RE-SoT: retail-only until demo device validation. */
            s_ng.small_vs = NG_SHADER(vs_uber_small, 1, 0, 3);
#endif
#if defined(__SWITCH__)
            {
                extern SDL_GPUBuffer *RESOT_CreateGPUBufferHost(Uint32 size);
                s_ng.indices = RESOT_CreateGPUBufferHost(HW_IB_BYTES);
                if (s_ng.indices) s_ng_host_ring = 1;
            }
            if (!s_ng.indices)
#endif
            s_ng.indices = SDL_CreateGPUBuffer(s_ng.device, &ib);
            s_ng.gpu_vsh = s_ng.uber_vs && s_ng.indices;
            if (s_ng.gpu_vsh && nv2a_direct_mode()) ng_resident_init(); /* RE-SoT */
            if (!s_ng.gpu_vsh)
                fprintf(stderr,"[HW native] GPU vertex programs unavailable (%s); CPU interpreter\n",SDL_GetError());
        }
        fprintf(stderr,"[HW native] vertex execution: %s; fragment shaders remain on the GPU\n",
            s_ng.gpu_vsh ? "GPU" : "CPU interpreter"); /* RE-SoT: make the actual fallback explicit. */
    }
    {
        SDL_GPUTransferBufferCreateInfo ti = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, 65536, 0};
        s_ng.vertex_transfer = SDL_CreateGPUTransferBuffer(s_ng.device, &ti);
        s_ng.vertex_transfer_size = ti.size;
    }
    sampler.min_filter = sampler.mag_filter = SDL_GPU_FILTER_LINEAR;
    sampler.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler.address_mode_u = sampler.address_mode_v = sampler.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler.max_lod = 1000;
    s_ng.linear = SDL_CreateGPUSampler(s_ng.device, &sampler);
    if (!s_ng.vs || !s_ng.blit_vs || !s_ng.ps || !s_ng.blit_ps || !s_ng.solid_ps ||
        !s_ng.panel_ps || !s_ng.vertices || !s_ng.vertex_transfer || !s_ng.linear) goto fail;
    s_ng.white = ng_image(1, 1, 0, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    s_ng.white_cube = ng_image(1, 1, 1, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    ng_upload(s_ng.white, white, 1, 1, 1, 0);
    ng_upload(s_ng.white_cube, white, 1, 1, 6, 0);
    ng_submit();
    s_hw.verts = (HwVertex *)malloc(sizeof(HwVertex) * HW_MAX_VERTS);
    if (!s_hw.verts) goto fail;
    s_hw.cpu_vsh = 1;
    s_hw.cull_face = 0x405; s_hw.front_face = 0x900;
    s_ng.present_mode = -1;
    ng_compiler_start(); /* RE-SoT: background pipelines and cache saves. */
    InterlockedExchange(&s_hw_backend, s_ng.active);
    xbox_FramebufferWindowHwMode(1);
    fprintf(stderr, "[HW] active renderer: %s native (SDL GPU %s; NV2A vertex programs on the %s)\n",
            backend, SDL_GetGPUDeviceDriver(s_ng.device), s_ng.gpu_vsh ? "GPU" : "CPU");
    return 1;
fail:
    fprintf(stderr, "[HW native] %s initialization failed: %s; falling back to %s\n", backend, SDL_GetError(),
            RESOT_HW_D3D11 ? "D3D11" : "the software rasteriser");
    ng_shutdown();
    return 0;
}

/* RE-SoT (Switch run 37, fights ~700 draws): every texture lookup scanned all
 * HW_MAX_SURFACES targets (one cache line each) for one at the texture's
 * address; most textures are not targets. The targets' addresses, kept
 * together and rebuilt whenever a target is made or the set is dropped
 * (s_ng_surf_gen), answer "none" from two cache lines. */
static uint32_t s_ng_surf_gen = 1, s_ng_surf_filter_gen, s_ng_surf_offsets[HW_MAX_SURFACES], s_ng_surf_span[HW_MAX_SURFACES];
/* reWW (perf): bumped by ng_mark instead of s_ng_tex_epoch (RESOT_TEX_MEMO_RT=0: old way). */
static uint32_t s_ng_rt_mark_epoch = 1;
static uint32_t s_ng_epoch_site[5];
static uint32_t s_ng_hash_stat[8]; /* reWW diag: full texture hashes by reason, lines read, changed */ /* reWW: memo resets by site, per stats window */
static int ng_tex_memo_rt(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_TEX_MEMO_RT"); on = !(e && *e == '0'); }
    return on;
}
static void ng_surface_filter(void)
{
    for (uint32_t i = 0; i < HW_MAX_SURFACES; i++) {
        const NgSurface *rs = &s_ng.surfaces[i];
        uint64_t span = (uint64_t)rs->w * 4u * rs->h;
        if (rs->bytes > span) span = rs->bytes;
        s_ng_surf_offsets[i] = rs->color ? rs->offset : 0xFFFFFFFFu;
        s_ng_surf_span[i] = !rs->color ? 0 : !span ? 1 : span > 0x7FFFFFFFu ? 0x7FFFFFFFu : (uint32_t)span;
    }
    s_ng_surf_filter_gen = s_ng_surf_gen;
}
/* reT2T: does any render target's memory hold this address (anywhere, not only at its start)? Asked for each texture of each frame. */
static int ng_surface_covers(uint32_t offset)
{
    uint32_t i, in = 0;
    if (s_ng_surf_filter_gen != s_ng_surf_gen) ng_surface_filter();
    for (i = 0; i < HW_MAX_SURFACES; i++) in |= offset - s_ng_surf_offsets[i] < s_ng_surf_span[i];
    return (int)in;
}
static int ng_surface_may_hold(uint32_t offset)
{
    uint32_t i;
    if (s_ng_surf_filter_gen != s_ng_surf_gen) ng_surface_filter();
#if defined(__aarch64__)
    {   /* reT2T: ~700 questions a frame, nearly always answered "no" at the end of the list */
        typedef char eight_fit[HW_MAX_SURFACES % 8 == 0 ? 1 : -1];
        const uint32x4_t o = vdupq_n_u32(offset);
        uint32x4_t a = vdupq_n_u32(0), b = a;
        (void)sizeof(eight_fit);
        for (i = 0; i < HW_MAX_SURFACES; i += 8) {
            a = vorrq_u32(a, vceqq_u32(vld1q_u32(&s_ng_surf_offsets[i]), o));
            b = vorrq_u32(b, vceqq_u32(vld1q_u32(&s_ng_surf_offsets[i + 4]), o));
        }
        return vmaxvq_u32(vorrq_u32(a, b)) != 0;
    }
#endif
    for (i = 0; i < HW_MAX_SURFACES; i++)
        if (s_ng_surf_offsets[i] == offset) return 1;
    return 0;
}
static void ng_settle_color(NgSurface *s); /* RE-WW: grown targets settle first */
static NgSurface *ng_surface_find(void);
static void ng_mark(NgSurface *s);
#if defined(REWW_RUNTIME) && REWW_RUNTIME
/* reWW (left-edge light, console runs 7-10): WW's glow chain starts each frame by
 * drawing its first level (clip 0,0 320x240) into 8078D000, and its composites
 * then sample that target whole (640x480). Normally the host image is the glow
 * chain's own (made 640x472, cleared black, only the levels ever drawn). But a
 * full-screen pass into the same address (a 640x480 target: console glow dumps
 * were all 720 host lines, Ryujinx's 708) leaves a scene picture around the
 * levels, and the chain keeps drawing into that image from then on: a bright
 * band smeared over the screen's left edge that switched on at a camera cut in
 * the fight and never went away. The first level now starts from black, as on
 * a target the glow chain made itself. RESOT_GLOW_CLEAR=0: as before. */
static uint32_t s_glow_start_frame = ~0u;   /* reWW diag: frame of the glow chain's last start */
/* reWW diag (console run 11: the left-edge light when the Prince is attacked):
 * RESOT_GLOW_LOG=3 keeps, per frame, every draw or clear into 8078D000 (any pitch)
 * and every read of 8078D000..808C0000 in order, and prints a frame's list when it
 * read the target whole (640x448 or 640x480) or wrote it outside the glow levels.
 * At most 40 frames. */
static int s_glowev_on = -1;
static uint32_t s_glowev_frame = ~0u, s_glowev_n, s_glowev_flag, s_glowev_printed;
#define GLOWEV_MAX 640
static char s_glowev[GLOWEV_MAX][150];
static void glowev_add(int flag, const char *fmt, ...);
/* reWW (console run 13): a Minus+L press (input_switch.c counts them) prints the 16
 * frames before it and the 16 after, each with its title frame number: the captured
 * pictures lag the title by up to its lead, so the band frames are among them. At most
 * 6 presses. The old burst-index hook never fired: Minus+L captures do not set it. */
#define GLOWEV_RING 16
static char s_glowring[GLOWEV_RING][GLOWEV_MAX][150];
static uint32_t s_glowring_frame[GLOWEV_RING], s_glowring_n[GLOWEV_RING], s_glowring_start[GLOWEV_RING];
static unsigned s_glowring_head, s_glowring_count;
extern volatile unsigned g_resot_dump_presses __attribute__((weak));   /* input_switch.c (Switch only) */
/* Methods for the other subchannels (the 2D engine: surface-to-surface blits), which the
 * executor otherwise drops; shown in the same per-frame list. */
void reww_glowev_2d(uint32_t subch, uint32_t method, uint32_t param)
{
    glowev_add(0, "2D subch %u method %04X = %08X", subch, method, param);
}
static void glowev_print(const char *tag, uint32_t frame, uint32_t start, uint32_t n, char (*lines)[150])
{
    uint32_t i;
    fprintf(stderr, "[GLOWEV] frame %u %s, glow chain start f%u, %u events:\n", frame, tag, start, n);
    for (i = 0; i < n && i < GLOWEV_MAX; i++) fprintf(stderr, "[GLOWEV]  %2u %s\n", i, lines[i]);
}
static void glowev_add(int flag, const char *fmt, ...)
{
    va_list ap;
    static unsigned press_seen, press_printed, after_left;
    if (s_glowev_on < 0) {
        const char *e = getenv("RESOT_GLOW_LOG"); s_glowev_on = e && *e == '3';
        press_seen = &g_resot_dump_presses ? g_resot_dump_presses : 0;
    }
    {   static uint32_t from = ~0u;   /* reWW diag: RESOT_GLOW_LOG_FROM=title frame to start at */
        if (from == ~0u) { const char *e = getenv("RESOT_GLOW_LOG_FROM"); from = e ? (uint32_t)strtoul(e, NULL, 0) : 600u; }
        if (!s_glowev_on || s_hw.frame < from) return; }
    if (s_glowev_printed >= 8 && press_printed >= 6 && !after_left) return;
    if (s_glowev_frame != s_hw.frame) {
        unsigned presses = &g_resot_dump_presses ? g_resot_dump_presses : 0;
        if (presses != press_seen && press_printed < 6) {          /* the frames before the press */
            unsigned k, c = s_glowring_count < GLOWEV_RING ? s_glowring_count : GLOWEV_RING;
            press_seen = presses; press_printed++;
            fprintf(stderr, "[GLOWEV] Minus+L press %u at title frame %u: %u frames before, then 16 after\n",
                    press_printed, s_hw.frame, c);
            for (k = 0; k < c; k++) {
                unsigned r = (s_glowring_head + GLOWEV_RING - c + k) % GLOWEV_RING;
                glowev_print("(before press)", s_glowring_frame[r], s_glowring_start[r], s_glowring_n[r], s_glowring[r]);
            }
            s_glowring_count = 0;
            after_left = 16;
        }
        if (s_glowev_n) {
            if (after_left) {
                after_left--;
                glowev_print("(after press)", s_glowev_frame, s_glow_start_frame, s_glowev_n, s_glowev);
            } else if (s_glowev_flag && s_glowev_printed < 8) {
                s_glowev_printed++;
                glowev_print("flagged", s_glowev_frame, s_glow_start_frame, s_glowev_n, s_glowev);
            } else if (press_printed < 6) {
                unsigned r = s_glowring_head;
                s_glowring_head = (s_glowring_head + 1) % GLOWEV_RING; s_glowring_count++;
                s_glowring_frame[r] = s_glowev_frame; s_glowring_start[r] = s_glow_start_frame;
                s_glowring_n[r] = s_glowev_n;
                memcpy(s_glowring[r], s_glowev, (s_glowev_n < GLOWEV_MAX ? s_glowev_n : GLOWEV_MAX) * sizeof s_glowev[0]);
            }
        }
        s_glowev_frame = s_hw.frame; s_glowev_n = 0; s_glowev_flag = 0;
    }
    s_glowev_flag |= flag;
    if (s_glowev_n < GLOWEV_MAX) {
        va_start(ap, fmt); vsnprintf(s_glowev[s_glowev_n], sizeof s_glowev[0], fmt, ap); va_end(ap);
    }
    s_glowev_n++;
}
static void ng_glow_fresh(NgSurface *s)
{
    static int on = -1;
    static uint32_t last_frame = ~0u;
    static unsigned told;
    if (on < 0) { const char *e = getenv("RESOT_GLOW_CLEAR"); on = !(e && *e == '0'); }
    if (!on || !s || (s->offset & 0x0FFFFFFFu) != REWW_GLOW_BASE || s->w != 640) return;
    if (s_gpu.clip_x || s_gpu.clip_y || s_gpu.clip_w != 320 || s_gpu.clip_h != 240) return;
    if (last_frame == s_hw.frame) return;
    last_frame = s_hw.frame;
    s_glow_start_frame = s_hw.frame;
    if (s->h > 472 && told++ < 4)
        fprintf(stderr, "[RE-WW] glow target %08X %ux%u held another pass's picture: started from black\n",
                s->offset, s->w, s->h);
    ng_flush_draws();   /* queued draws into it land first */
    glowev_add(0, "GLOW START: clear surface %ux%u host %p", s->w, s->h, (void *)s->color); /* diag */
    s->clear_color.r = s->clear_color.g = s->clear_color.b = 0; s->clear_color.a = 1;
    s->clear_pending = 1;
    s_ng_tex_epoch++;
    ng_mark(s);
}
#endif
static NgSurface *ng_surface(void)
{
    NgSurface *s = ng_surface_find();
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    ng_glow_fresh(s);
    if (s && (s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE)
        glowev_add(s->w == 640 && (s_gpu.clip_w > 320 || s_gpu.clip_y + s_gpu.clip_h > 472),
                   "W %ux%u clip %u,%u %ux%u prim %u idx %u blend %d %x/%x t0 %08X %ux%u%s",
                   s->w, s->h, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h, s_gpu.prim, s_gpu.idx_count,
                   s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor,
                   s_gpu.texs[0].valid ? dma_resolve(s_gpu.texs[0].offset) : 0u, s_gpu.texs[0].width, s_gpu.texs[0].height,
                   s_glow_start_frame == s_hw.frame ? "" : " (glow not started)");
    {   /* reWW diag (console run 11: the left-edge light back when the Prince is hit):
         * RESOT_GLOW_LOG=2 logs writes into the glow target 8078D000 (w 640) that are not
         * the glow chain's levels -- clip wider than 320 or reaching past line 472. */
        static int on = -1; static unsigned n; static uint32_t seen[64]; static unsigned nseen;
        if (on < 0) { const char *e = getenv("RESOT_GLOW_LOG"); on = e && *e == '2'; }
        if (on && s && (s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE && s->w == 640 &&
            (s_gpu.clip_w > 320 || s_gpu.clip_y + s_gpu.clip_h > 472) && n < 400) {
            uint32_t sig = (s_gpu.clip_x * 31u + s_gpu.clip_y) * 131u + s_gpu.clip_w * 7u + s_gpu.clip_h +
                           (s_gpu.texs[0].valid ? dma_resolve(s_gpu.texs[0].offset) * 3u : 0u) + s_gpu.prim * 977u;
            unsigned j;
            for (j = 0; j < nseen && seen[j] != sig; j++) {}
            if (j == nseen || (n & 15) == 0) {
                if (j == nseen && nseen < 64) seen[nseen++] = sig;
                fprintf(stderr, "[GLOWW] f%u into %08X %ux%u clip %u,%u %ux%u prim %u idx %u blend %d %x/%x t0 %08X %ux%u p%u a%u/%u (#%u)\n",
                    s_hw.frame, s->offset, s->w, s->h, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                    s_gpu.prim, s_gpu.idx_count, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor,
                    s_gpu.texs[0].valid ? dma_resolve(s_gpu.texs[0].offset) : 0u, s_gpu.texs[0].width,
                    s_gpu.texs[0].height, s_gpu.texs[0].pitch, s_gpu.texs[0].addr_u, s_gpu.texs[0].addr_v, n);
            }
            n++;
        }
    }
#endif
    return s;
}
/* reT2T: T2T's real-time shadows. Several times a frame the game sets no colour target,
 * clears a 1024x512 Z16 surface and draws the Prince into it as the light sees him, then
 * draws the ground again (multiplied into the picture) with that depth surface as texture 1
 * in mode 2 (3D projective), which on a depth format is a comparison: 1 where the stored
 * depth is greater than r/q, else 0, filtered. Draws without a colour target were dropped
 * and the depth texture was plain white: nobody had a shadow. Now such a pass gets a
 * stand-in colour surface (never read, nothing is written to it) at an address no texture
 * has, at the map's own size whatever the internal resolution. RESOT_SHADOWS=0: as before. */
/* reT2T diag, RESOT_SEEN_LOG=1: draws of the rarely used effects, told every 300 frames when there were any:
 * lamps on bumpy surfaces, stencil, points or lines, shadow maps read. */
static uint32_t s_ng_seen[4];
/* reT2T: lamps on bumpy surfaces (reww_ps_glsl.h). RESOT_LAMPS=0: without them, as before. */
static int ng_lamps_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_LAMPS"); on = !(e && *e == '0'); }
    return on;
}
static int ng_shadows_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RESOT_SHADOWS");
#if defined(__SWITCH__)
        on = !(e && *e == '0');
#else
        (void)e; on = 0; /* the comparison is written for reww_ps_glsl.h only */
#endif
        fprintf(stderr, "[RE-T2T] real-time shadows: %s\n", on ? "on" : "off");
    }
    return on;
}
static NgSurface *ng_surface_find(void)
{
    uint32_t bpp = surface_bpp(), w, h, off, i, sc;
    int zonly = 0;
    NgSurface *out = NULL, *old = &s_ng.surfaces[0];
    /* RE-SoT: retire old targets only after their queued draws are submitted.
     * SDL retains in-flight resources; the independent composed frame remains
     * available while the guest begins drawing at its new internal size. */
    /* RE-SoT (run 39): only the user's own scale setting drops every target.
     * Console run 38 did this at each dynamic-resolution step too, 16 times:
     * targets the title draws once and samples for many frames (wall and
     * light-shaft textures, the smoke's) were lost and read back from guest
     * memory, which never had them -- the noise on walls, the white
     * rectangles, the purple smoke. A dynamic step now goes through the
     * per-target rebuild below (scale mismatch): only display-sized targets,
     * each one when the title next draws into it; the rest keep their
     * contents (sampling follows each image's own size). */
    int percent = (int)InterlockedCompareExchange(&s_render_percent,0,0);
#if defined(__SWITCH__)
    /* RE-SoT (Switch): a change from the settings menu (menu_switch.c) is
     * applied like a dynamic resolution step: each display-sized target is
     * rebuilt when the title next draws into it (scale mismatch below), the
     * other targets keep their contents. */
    if (percent != s_applied_render_percent) {
        if (s_applied_render_percent)
            fprintf(stderr,"[HW native] Internal resolution: %d%%\n",percent);
        s_applied_render_percent=percent;
    }
#endif
    if (percent != s_applied_render_percent) {
        ng_submit();
        for (i=0;i<HW_MAX_SURFACES;i++) {
            if (s_ng.surfaces[i].color) SDL_ReleaseGPUTexture(s_ng.device,s_ng.surfaces[i].color);
            NG_RELEASE_FEEDBACK(&s_ng.surfaces[i]); /* RE-WW */
        }
        for (i=0;i<HW_MAX_DEPTHS;i++) {
            if (s_ng.depths[i].image) SDL_ReleaseGPUTexture(s_ng.device,s_ng.depths[i].image);
        }
        memset(s_ng.surfaces,0,sizeof s_ng.surfaces);
        s_ng_surf_gen++;
        memset(s_ng.depths,0,sizeof s_ng.depths);
        s_ng.front=s_ng.largest=NULL;
        s_applied_render_percent=percent;
        {
            static unsigned told;
            if (told++ < 200)
                fprintf(stderr,"[HW native] Internal resolution: %d%% (%dp for 480-line guest)\n",percent,480*percent/100);
        }
    }
    if (!s_gpu.color_offset && s_gpu.zeta_offset && s_gpu.zeta_pitch && ng_shadows_on()) {
        zonly = 1; off = 0xE0000000u | (s_gpu.zeta_offset & 0x0FFFFFFFu);
        w = s_gpu.zeta_pitch / (hw_zmax_bits() == 0xFFFFu ? 2 : 4);
        sc = HW_PERCENT_SCALE | 100u;
    } else {
        if (!s_gpu.color_offset || !bpp || !s_gpu.pitch) return NULL;
        off = dma_resolve(s_gpu.color_offset); w = s_gpu.pitch / bpp;
        s_hw_scale_offset = off; /* reWW: hw_drs_exempt */
        sc = hw_surface_scale(w);
    }
    h = s_gpu.clip_y + s_gpu.clip_h;
    if (!w || !h || w > 4096 || h > 4096) return NULL;
    static uint32_t last; /* reT2T: the slot found last, looked at first: most draws go where the one before went (a slot per address and width, so no other can match) */
    {
        NgSurface *s = &s_ng.surfaces[last];
        if (s->color && s->offset == off && s->w == w && s->h >= h && s->sc == sc) return s;
    }
    for (i = 0; i < HW_MAX_SURFACES; i++) {
        NgSurface *s = &s_ng.surfaces[i];
        if (s->color && s->offset == off && s->w == w) {
            /* RE-SoT: rebuild a learned effect target when its quality changes. */
            last = i;
            if (s->h >= h && s->sc == sc) return s;
            out = s; break;
        }
        if (!s->color || (old->color && s->frame < old->frame)) old = s;
    }
    if (!out) out = old;
    if (out->color) ng_flush_draws(); /* RE-SoT: queued draws still own this image. */
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    /* RE-WW: the same target drawn further down (WW's glow target 8078D000 grows
     * 360 -> 420 -> 450 -> 465 -> 472 lines within one frame as its clip moves
     * down the levels) was rebuilt EMPTY each time, losing the levels already
     * drawn: a broken glow whenever the target is (re)made, e.g. after an
     * eviction in a busy fight. Grown targets keep their contents. */
    SDL_GPUTexture *grow_from = NULL;
    uint32_t grow_h = 0;
    if (out->color && out->offset == off && out->w == w && out->h < h && out->sc == sc) {
        static unsigned told;
        if (out->clear_pending) ng_settle_color(out);
        grow_from = out->color; grow_h = out->h; out->color = NULL;
        if (told++ < 8) fprintf(stderr, "[RE-WW] target %08X %ux%u grown to %u lines, contents kept\n", off, w, grow_h, h);
    }
#endif
    if (out->color) SDL_ReleaseGPUTexture(s_ng.device, out->color);
    NG_RELEASE_FEEDBACK(out); /* RE-WW */
    /* The memset below also drops a clear of this image that no pass consumed. */
    if (s_ng.front == out) s_ng.front = NULL;
    if (s_ng.largest == out) s_ng.largest = NULL;
    memset(out, 0, sizeof *out);
    s_ng_tex_epoch++; s_ng_epoch_site[0]++; /* RE-SoT: ng_texture_body's memo */
    out->offset = off; out->w = w; out->h = h; out->sc = sc; out->zonly = zonly;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    if ((off & 0x0FFFFFFFu) == REWW_GLOW_BASE) glowev_add(0, "surface MADE %ux%u (grow from %u lines)", w, h, grow_h); /* diag */
#endif
    s_ng_surf_gen++;
    out->bytes = zonly ? 0 : s_gpu.pitch * h; /* RE-SoT: footprint for ng_surface_stale */

    out->color = ng_image(ng_px(w, out->sc), ng_py(h,out->sc), 0, 1,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    {
        SDL_GPUColorTargetInfo target = {0};
        SDL_GPURenderPass *pass;
        target.texture = out->color; target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = SDL_GPU_STOREOP_STORE; target.clear_color.a = 1;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        {   /* reWW test (left-edge light): RESOT_GLOW_DIRTY=1 starts the glow target grey,
             * as a console image that another pass drew a picture into. */
            static int dirty = -1;
            if (dirty < 0) { const char *e = getenv("RESOT_GLOW_DIRTY"); dirty = e && *e == '1'; }
            if (dirty && (off & 0x0FFFFFFFu) == REWW_GLOW_BASE && w == 640)
                target.clear_color.r = target.clear_color.g = target.clear_color.b = 0.6f;
        }
#endif
        pass = SDL_BeginGPURenderPass(ng_cmd(), &target, 1, NULL);
        if (!pass) ng_fail("initialize surface");
        SDL_EndGPURenderPass(pass);
    }
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    if (grow_from && out->color) {
        SDL_GPUTextureLocation from = {0}, to = {0};
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(ng_cmd());
        if (!copy) ng_fail("grow target copy"); s_ng_rt_copy_gen++; /* reWW: ng_dirty */
        from.texture = grow_from; to.texture = out->color;
        SDL_CopyGPUTextureToTexture(copy, &from, &to, ng_px(w, out->sc), ng_py(grow_h, out->sc), 1, false);
        SDL_EndGPUCopyPass(copy);
        SDL_ReleaseGPUTexture(s_ng.device, grow_from);
        NG_WRITTEN(out);
    } else if (grow_from) SDL_ReleaseGPUTexture(s_ng.device, grow_from);
#endif
    return out;
}
#if defined(REWW_RUNTIME) && REWW_RUNTIME
/* reWW: counted by the movie-frame hook sub_0003DB90 (target_hooks.c). */
volatile uint32_t g_reww_movie_calls;
#endif
#if RESOT_RUNTIME_RETAIL
/* RE-SoT: a cheap fingerprint of the guest RAM a render target covers, as
 * hw_tex_hash samples a texture: at most 2048 words. */
static uint32_t ng_surface_ram_hash(const NgSurface *s)
{
    const uint32_t *p = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + s->offset);
    /* RE-SoT: 256 samples (was 2048). Each is a cache miss on a different
     * line, several surfaces a frame: 1.5% of the executor's samples on the
     * console (run 18). A map load rewrites the whole area, which 256 find. */
    uint32_t n = s->bytes / 4, step = n > 256 ? n / 256 : 1, i, h = 2166136261u;
    if (!n || !hw_mem_ok(s->offset, s->bytes)) return 0;
    for (i = 0; i < n; i += step) { __builtin_prefetch(p + i + 10 * step); h = (h ^ p[i]) * 16777619u; }   /* a line each, too far apart for the processor to see the pattern */
    return h;
}
/* RE-SoT: a texture at a render target's address is sampled from the host
 * target, which never reaches guest RAM. That is right only while the CPU has
 * not written there since the GPU drew it. Retail frees and reuses that
 * memory when a map is loaded (user reports, 2026-10-28: textures flicker,
 * then stay missing in the dagger area and after Special Load Map until the
 * app restarts), and the 32 targets were never retired for that: the new
 * map's texture at the old target's address showed the old host image.
 * Last writer wins, at frame granularity: the RAM is fingerprinted the
 * first time the GPU draws the target in a frame, and compared once a frame
 * when it is sampled. A changed fingerprint retires only the sampling alias:
 * the completed GPU image can still be the scanout source. */
static int ng_surface_stale(NgSurface *s)
{
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    /* reWW: the WHITE SCREEN ON ATTACKS. WW's glow target 8078D000 (drawn every
     * frame, also sampled whole as 640x448) was judged rewritten by the CPU in
     * the fights ("[HW native] render target 8078D000 640x472 rewritten by the
     * CPU", Ryujinx flash5) and that frame's glow came from guest RAM, which the
     * GPU never writes. With the check off, 0 of 40 fight frames were white
     * (stale0b); with it on, most bursts had some. The check is for memory a
     * map load reuses (a SoT bug). A 30-frame grace was not enough (fix1: the
     * game skips drawing the glow target for 30+ frames in fights and still
     * samples it, 7 of 50 frames white), so for WW the check is OFF by default.
     * RESOT_RT_STALE=1: on, but not for targets drawn in the last 30 frames;
     * =2: the original rule. Watch for wrong textures after level loads. */
    static int s_stale_on = -1;
    /* reWW (2026-12-10, console run 4: "the cutscenes stay black"): Bink writes
     * each movie picture into guest RAM at 8078D000, the glow render target's
     * address, and the movie quad samples it as a 640x480 texture. With the
     * check off, the quad got the old host glow image (black). While a movie
     * plays (sub_0003DB90 ran in the last 10 frames) the original rule applies:
     * a target the GPU did not draw this frame whose RAM changed comes from
     * guest RAM. The glow target is not drawn during movies, so fights are
     * untouched. RESOT_MOVIE_RT=0 turns this off. */
    static int s_movie_rt = -1;
    static uint32_t s_movie_seen, s_movie_frame;
    int movie;
    if (s_stale_on < 0) { const char *e = getenv("RESOT_RT_STALE"); s_stale_on = e ? atoi(e) : 0; }
    if (s_movie_rt < 0) { const char *e = getenv("RESOT_MOVIE_RT"); s_movie_rt = !(e && *e == '0'); }
    {
        uint32_t m = g_reww_movie_calls;
        if (m != s_movie_seen) { s_movie_seen = m; s_movie_frame = s_hw.frame; }
        movie = s_movie_rt && m && s_hw.frame - s_movie_frame < 10u;
    }
    if (!s_stale_on && !movie) return 0;
    if (s_stale_on == 1 && !movie && s_hw.frame - s->frame < 30u) return 0;
#endif
    /* RE-SoT: current-frame GPU work is the producer for render-to-texture
     * effects. Guest RAM can already be prepared for a later submission.
     * The 2026-10-30 retail Vulkan log repeatedly invalidated 80104000,
     * including the front image, causing alternating black presentations. */
    if (s->frame == s_hw.frame) return 0;
    if (s->ram_checked == s_hw.frame + 1) return s->ram_stale;
    s->ram_checked = s_hw.frame + 1;
    if (s->ram_stale) return 1;
    if (ng_surface_ram_hash(s) == s->ram_hash) return 0;
    s->ram_stale = 1;
    s_ng_tex_epoch++; s_ng_epoch_site[1]++;
    {
        static unsigned told;
        if (told++ < 16)
            fprintf(stderr, "[HW native] render target %08X %ux%u rewritten by the CPU:"
                    " sampled from guest RAM\n", s->offset, s->w, s->h);
    }
    /* RE-SoT: ng_texture now decodes the guest image at this address, but
     * queued draws and presentation retain their completed GPU resource.
     * ng_surface reuses/evicts it normally; a new GPU write restores its
     * sampling alias in ng_mark. Never clear front/largest here. */
    return 1;
}
#endif
static void ng_mark(NgSurface *s)
{
#if RESOT_RUNTIME_RETAIL
    if (s->ram_frame != s_hw.frame + 1) {
        s->ram_frame = s_hw.frame + 1;
        s->ram_hash = ng_surface_ram_hash(s);
        s->ram_checked = 0;
        s->ram_stale = 0; /* RE-SoT: this GPU producer owns the alias again. */
    }
#endif
    if (s->frame != s_hw.frame) {
        /* reWW (perf): the first draw into a target each frame (~20 targets a
         * frame in WW) wiped every remembered texture lookup: ~165 "stale"
         * lookups a frame on the console. Only lookups of addresses inside a
         * render target can change when a target is marked (ng_texture_body). */
        if (ng_tex_memo_rt()) s_ng_rt_mark_epoch++; else s_ng_tex_epoch++;
        s_ng_epoch_site[4]++;
    }
    NG_WRITTEN(s); /* RE-WW: snapshots of s are out of date */
    s->frame = s_hw.frame;
    if (s->zonly) return; /* reT2T: never the picture to show */
    if (!s_ng.largest || s->w*s->h >= s_ng.largest->w*s_ng.largest->h) s_ng.largest = s;
}
/* RE-SoT: the glow chain's 160x120 source, drawn this frame
 * (hw_postprocess_candidate's test on the D3D11 surfaces). */
/* RE-SoT: distinguish render-to-texture effects from static UI textures. */
static int ng_effect_source(uint32_t offset,uint32_t w,uint32_t h)
{
    unsigned i;
    for(i=0;i<HW_MAX_SURFACES;i++)if(s_ng.surfaces[i].color
        && s_ng.surfaces[i].offset==offset && s_ng.surfaces[i].w==w
        && s_ng.surfaces[i].h==h)return 1;
    return 0;
}
static int ng_postprocess_source(uint32_t offset)
{
    uint32_t i;
    for (i = 0; i < HW_MAX_SURFACES; i++) {
        const NgSurface *s = &s_ng.surfaces[i];
        if (s->color && s->offset == offset && s->w == 160 && s->h == 120 && s->frame == s_hw.frame)
            return 1;
    }
    return 0;
}
/* RE-SoT: a full clear is held until the target's next render pass, as its load
 * op (ng_take_clears). Anything else that reads the target first calls these,
 * in guest order: queued draws, which may consume the clear, then the clear. */
static void ng_settle_color(NgSurface *s)
{
    if (!s->clear_pending) return;
    ng_flush_draws();
    if (s->clear_pending) {
        SDL_GPUColorTargetInfo target = {0};
        SDL_GPURenderPass *pass;
        target.texture = s->color; target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = SDL_GPU_STOREOP_STORE; target.clear_color = s->clear_color;
        s->clear_pending = 0;
        NG_WRITTEN(s);
        pass = SDL_BeginGPURenderPass(ng_cmd(),&target,1,NULL);
        if (!pass) ng_fail("settle color clear");
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        if ((s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE) glowev_add(0, "clear SETTLED %ux%u host %p", s->w, s->h, (void *)s->color); /* diag */
#endif
        SDL_EndGPURenderPass(pass);
        s_ng.stat_passes++;
    }
}
static NgDepth *ng_depth_entry(SDL_GPUTexture *image)
{
    uint32_t i;
    for (i = 0; i < HW_MAX_DEPTHS; i++)
        if (image && s_ng.depths[i].image == image) return &s_ng.depths[i];
    return NULL;
}
static void ng_settle_depth(SDL_GPUTexture *image)
{
    NgDepth *d = ng_depth_entry(image);
    if (!d || !d->clear_mask) return;
    ng_flush_draws();
    if (d->clear_mask) {
        SDL_GPUDepthStencilTargetInfo ds = {0};
        SDL_GPURenderPass *pass;
        ds.texture = image; ds.clear_depth = d->clear_depth; ds.clear_stencil = d->clear_stencil;
        ds.load_op = (d->clear_mask&1) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        ds.stencil_load_op = (d->clear_mask&2) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        ds.store_op = ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
        d->clear_mask = 0;
        pass = SDL_BeginGPURenderPass(ng_cmd(),NULL,0,&ds);
        if (!pass) ng_fail("settle depth clear");
        SDL_EndGPURenderPass(pass);
        s_ng.stat_passes++;
    }
}
/* Load ops of a draw pass: its targets' waiting clears, else their contents. */
static void ng_take_clears(SDL_GPUColorTargetInfo *ct, SDL_GPUDepthStencilTargetInfo *ds)
{
    uint32_t i;
    NgDepth *d = ng_depth_entry(ds->texture);
    for (i = 0; i < HW_MAX_SURFACES; i++) {
        NgSurface *s = &s_ng.surfaces[i];
        if (s->color == ct->texture && s->clear_pending) {
            ct->load_op = SDL_GPU_LOADOP_CLEAR; ct->clear_color = s->clear_color;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
            if ((s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE) glowev_add(0, "clear TAKEN by pass %ux%u host %p", s->w, s->h, (void *)s->color); /* diag */
#endif
            s->clear_pending = 0;
            break;
        }
    }
    if (d && d->clear_mask) {
        ds->clear_depth = d->clear_depth; ds->clear_stencil = d->clear_stencil;
        if (d->clear_mask&1) ds->load_op = SDL_GPU_LOADOP_CLEAR;
        if (d->clear_mask&2) ds->stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        d->clear_mask = 0;
    }
}
static uint32_t s_ng_depth_gen = 1; /* reT2T: a depth image made or dropped: every remembered slot is asked again */
static SDL_GPUTexture *ng_depth(NgSurface *s)
{
    NgDepth *depth = NULL;
    uint32_t i, w = ng_px(s->w,s->sc), h = ng_py(s->h,s->sc);
    static uint32_t next;
    if (!s_gpu.zeta_offset) return NULL;
    /* RE-SoT: color targets can share one guest zeta allocation. Key depth
     * independently, as the D3D11 path does, rather than losing its contents. */
    static uint32_t first[HW_MAX_SURFACES]; /* reT2T: the slot each target found last (the first match, as the search below finds it) */
    static uint32_t gen_seen;
    const uint32_t at = (uint32_t)(s - s_ng.surfaces);
    if (gen_seen != s_ng_depth_gen + s_ng_surf_gen) { memset(first, 0, sizeof first); gen_seen = s_ng_depth_gen + s_ng_surf_gen; } /* both only grow */
    if (at < HW_MAX_SURFACES && first[at]) {
        NgDepth *d = &s_ng.depths[first[at] - 1];
        if (d->image && d->offset == s_gpu.zeta_offset && d->w == w && d->h == h && (d->sampled || !s->zonly)) {
            s->depth = d->image; return d->image;
        }
    }
    for (i = 0; i < HW_MAX_DEPTHS; i++) {
        NgDepth *d = &s_ng.depths[i];
        if (d->image && d->offset == s_gpu.zeta_offset && d->w == w && d->h == h && (d->sampled || !s->zonly)) {
            if (at < HW_MAX_SURFACES) first[at] = i + 1;
            s->depth = d->image; return d->image;
        }
        if (!d->image) depth = d;
    }
    if (!depth) depth = &s_ng.depths[next++ % HW_MAX_DEPTHS];
    if (depth->image) ng_flush_draws(); /* RE-SoT: preserve queued depth users. */
    if (depth->image) SDL_ReleaseGPUTexture(s_ng.device,depth->image);
    depth->clear_mask = 0; /* RE-SoT: a clear no pass consumed went with the old image. */
    s_ng_depth_gen++;
    {
        SDL_GPUDepthStencilTargetInfo ds = {0};
        SDL_GPURenderPass *pass;
        s->depth = depth->image = ng_image(w, h, 0, 1,
                           SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET | (s->zonly ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0), s_ng.depth_format);
        ds.texture = s->depth; ds.clear_depth = 1;
        ds.load_op = ds.stencil_load_op = SDL_GPU_LOADOP_CLEAR;
        ds.store_op = ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
        pass = SDL_BeginGPURenderPass(ng_cmd(), NULL, 0, &ds);
        if (!pass) ng_fail("initialize depth");
        SDL_EndGPURenderPass(pass);
    }
    depth->offset = s_gpu.zeta_offset; depth->w = w; depth->h = h; depth->sampled = s->zonly;
    return s->depth;
}
/* reT2T: the shadow map a depth texture reads (formats 2A-31: linear and swizzled Z24/Z16), or NULL. */
static NgDepth *ng_shadow_map(const Texture *t)
{
    uint32_t i;
    if (t->cube || t->color < 0x2A || t->color > 0x31 || !ng_shadows_on()) return NULL;
    for (i = 0; i < HW_MAX_DEPTHS; i++) {
        NgDepth *d = &s_ng.depths[i];
        if (!d->image || !d->sampled || (d->offset & 0x0FFFFFFFu) != (t->offset & 0x0FFFFFFFu)) continue;
        if (d->clear_mask) ng_settle_depth(d->image);
        return d;
    }
    return NULL;
}
static SDL_GPUTexture *ng_texture_body(int stage, NgSurface *target);
#if defined(REWW_RUNTIME) && REWW_RUNTIME
/* RE-WW (from upstream reWW 8c738de): WW's final colour adjustment samples the
 * target it draws into. Copy the target once per draw and sample the copy;
 * returning no texture there turned the whole 3D world white upstream. */
static SDL_GPUTexture *ng_feedback_texture(NgSurface *s)
{
    uint32_t w = ng_px(s->w, s->sc), h = ng_py(s->h, s->sc);
    if (!s->feedback)
        s->feedback = ng_image(w,h,0,1,SDL_GPU_TEXTUREUSAGE_SAMPLER,
                              SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    ng_snap_report();
    if (s->feedback_draw != s_ng_feedback_draw && s->written && s->feedback_written == s->written &&
        !s->clear_pending && ng_snap_reuse()) {
        s->feedback_draw = s_ng_feedback_draw; s_ng_snap_reused++; /* RE-WW: unchanged since the copy */
    }
    if (s->feedback_draw != s_ng_feedback_draw) {
        SDL_GPUTextureLocation from={0}, to={0};
        SDL_GPUCopyPass *copy;
        ng_flush_draws();
        if (s->clear_pending) ng_settle_color(s);
        s->feedback_written = s->written; s_ng_snap_copies++; s_ng_snap_why[0]++;
        {   /* reWW diag: RESOT_SNAP_TRACE=N logs the first N feedback snapshots */
            static int trace = -1, logged;
            if (trace < 0) { const char *e = getenv("RESOT_SNAP_TRACE"); trace = e ? atoi(e) : 0; }
            if (logged < trace) {
                logged++;
                fprintf(stderr, "[SNAP-TRACE] frame %u: target %08X %ux%u (copy %ux%u) prim %u verts %u depth %d/%d blend %d src %X dst %X tex0 %08X %ux%u fmt %02X\n",
                        s_hw.frame, s->offset, s->w, s->h, w, h, s_gpu.prim, s_gpu.idx_count ? s_gpu.idx_count : s_gpu.inline_count,
                        s_gpu.depth_test, s_gpu.depth_mask, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor,
                        s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height, s_gpu.texs[0].color);
            }
        }
        from.texture = s->color; to.texture = s->feedback;
        copy = SDL_BeginGPUCopyPass(ng_cmd());
        if (!copy) ng_fail("feedback snapshot"); s_ng_rt_copy_gen++; /* reWW: ng_dirty */
        SDL_CopyGPUTextureToTexture(copy,&from,&to,w,h,1,true);
        SDL_EndGPUCopyPass(copy);
        s->feedback_draw = s_ng_feedback_draw;
    }
    return s->feedback;
}
/* RE-WW (from upstream reWW 8c738de): a linear texture naming a rectangle
 * inside a render target. Copy that host rectangle into a small cached image
 * once per draw, as the feedback snapshot does. */
typedef struct {
    const NgSurface *s;
    uint32_t x, y, w, h, hw, hh, used;
    SDL_GPUTexture *image;
    uint64_t draw, written; /* RE-WW: the source's write clock at the copy */
} NgSubrect;
static NgSubrect s_ng_subrect[16];
/* reWW (speed, 2026-12-19): WW's glow chain reads ~20 rectangles of 8078D000 a
 * frame while drawing other rectangles of it. Each used to cost a snapshot copy:
 * end the render pass (a queue flush), a copy pass with its full barriers, a new
 * pass (console run 16: ~22 copy passes and ~38 full barriers a frame, the GPU
 * idle ~3-4 ms between them; executor "draw flushes" ~4 ms a frame). When the
 * stage reads a plain 2D texture with clamp-to-edge addressing (ng_constants
 * sets s_ng_inplace_ok), the draw now samples the target itself: stage_uv maps
 * the rectangle's 0..1 onto it and clamps to the rectangle's edge texels, which
 * is what the copy's clamp-to-edge gave. The backend puts a texture barrier
 * before draws that read a target they render into (sdl_gpu_deko3d.cpp).
 * RESOT_INPLACE_SUBRECT=0: copies as before. */
/* reWW (in-place glow, Ryujinx deck runs): a draw may read a rectangle of the
 * image it draws into only where nothing in the same pass drew. A pass that
 * keeps its render target sees its own earlier pixels only after a texture
 * barrier, which Ryujinx does not honour inside a pass: the glow chain's
 * second blur read the previous picture there (black on most frames, a
 * slightly dim glow; the sword trail's scene on others, a white screen).
 * ng_dirty keeps the rectangles drawn into the current target since it was
 * bound or a copy split the pass (s_ng_rt_copy_gen); a read that meets one
 * takes the copy, as before. A waiting clear counts as all of it. */
static SDL_GPUTexture *s_ng_dirty_color;
static uint64_t s_ng_dirty_gen;
static uint32_t s_ng_dirty_n; static int s_ng_dirty_all;
static SDL_Rect s_ng_dirty_r[16];
static void ng_dirty_sync(SDL_GPUTexture *color)
{
    if (color == s_ng_dirty_color && s_ng_dirty_gen == s_ng_rt_copy_gen) return;
    s_ng_dirty_color = color; s_ng_dirty_gen = s_ng_rt_copy_gen;
    s_ng_dirty_n = 0; s_ng_dirty_all = 0;
}
static int ng_dirty_hits(SDL_GPUTexture *color, int x0, int y0, int x1, int y1)
{
    uint32_t i;
    if (color != s_ng_dirty_color || s_ng_dirty_gen != s_ng_rt_copy_gen) return 0;
    if (s_ng_dirty_all) return 1;
    for (i = 0; i < s_ng_dirty_n; i++) {   /* one pixel of margin: bilinear taps */
        const SDL_Rect *r = &s_ng_dirty_r[i];
        if (x0 < r->x + r->w + 1 && r->x < x1 + 1 && y0 < r->y + r->h + 1 && r->y < y1 + 1) return 1;
    }
    return 0;
}
static void ng_dirty_add(NgSurface *s)
{
    SDL_Rect wr;
    ng_dirty_sync(s->color);
    if (s_ng_dirty_all) return; /* reT2T */
    if (s->clear_pending) { s_ng_dirty_all = 1; return; }
    ng_scissor_rect(s, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_x + s_gpu.clip_w, s_gpu.clip_y + s_gpu.clip_h, &wr);
    if (s_ng_dirty_n < 16) s_ng_dirty_r[s_ng_dirty_n++] = wr; else s_ng_dirty_all = 1;
}
static int s_ng_inplace_ok;        /* set by ng_constants around one stage's lookup */
static NgSurface *s_ng_inplace_target; /* the draw's target (ng_constants) */
static struct { int valid; float m[4], h[2]; } s_ng_inplace; /* the answer for that stage */
static int ng_inplace_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RESOT_INPLACE_SUBRECT");
        on = !(e && *e == '0');
        fprintf(stderr, "[RE-WW] render-target rectangles read in place (no copy): %s\n", on ? "on" : "off");
    }
    return on;
}
static SDL_GPUTexture *ng_subrect_texture(NgSurface *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    NgSubrect *e = NULL, *victim = &s_ng_subrect[0];
    uint32_t i, sw = ng_px(s->w, s->sc), sh = ng_py(s->h, s->sc);
    uint32_t x0, x1, y0, y1;
    static int old_round = -1;
    if (old_round < 0) { const char *e = getenv("RESOT_SUBRECT_ROUND"); old_round = e && *e == '1'; }
    if (old_round) {
        x0 = ng_px(x, s->sc); x1 = ng_px(x + w, s->sc);
        y0 = ng_py(y, s->sc); y1 = ng_py(y + h, s->sc);
    } else {
        /* reWW (console run 5): the rectangle the draws covered. The viewport maps
         * guest x to x * sw / s->w; ng_px(x) rounds twice (widen, then scale), so at
         * most dynamic-resolution steps it took one column (or row) more than was
         * drawn: last frame's pixels there, which the glow stretches into a soft
         * bright band along the screen's right or bottom edge. A pixel is drawn when
         * its centre is inside: edge e covers pixels below ceil(e - 0.5). */
        double fx = (double)sw / s->w, fy = (double)sh / s->h;
        x0 = (uint32_t)ceil(x * fx - 0.5); x1 = (uint32_t)ceil((x + w) * fx - 0.5);
        y0 = (uint32_t)ceil(y * fy - 0.5); y1 = (uint32_t)ceil((y + h) * fy - 0.5);
    }
    if (x1 > sw) x1 = sw;
    if (y1 > sh) y1 = sh;
    if (x1 <= x0 || y1 <= y0) return NULL;
    {   /* reWW diag: RESOT_INPLACE_SELF=0 keeps copies for reads of the draw's own image */
        static int self = -1;
        if (self < 0) { const char *e = getenv("RESOT_INPLACE_SELF"); self = !(e && *e == '0'); }
        if (!self && s_ng_inplace_ok && s_ng_inplace_target && s_ng_inplace_target->color == s->color) {
            s_ng_inplace_ok = 0; s_ng_inplace_why = 7;
        }
        {   static int other = -1;   /* reWW diag: RESOT_INPLACE_OTHER=0 keeps copies for reads of another image */
            if (other < 0) { const char *e = getenv("RESOT_INPLACE_OTHER"); other = !(e && *e == '0'); }
            if (!other && s_ng_inplace_ok && s_ng_inplace_target && s_ng_inplace_target->color != s->color) {
                s_ng_inplace_ok = 0; s_ng_inplace_why = 7;
            }
        }
    }
    if (s_ng_inplace_ok && s_ng_inplace_target && s_ng_inplace_target->color == s->color &&
        (s->clear_pending || ng_dirty_hits(s->color, (int)x0, (int)y0, (int)x1, (int)y1))) {
        s_ng_inplace_ok = 0; s_ng_inplace_why = 8;   /* drawn earlier in this pass: see ng_dirty */
    }
    if (s_ng_inplace_ok && ng_inplace_enabled() && s_ng_inplace_target &&
        s_ng_inplace_target->color == s->color) {
        /* Reading the image the draw renders into: only a rectangle outside the
         * draw's clip (its writes) is exact; an overlap keeps the copy, which
         * gave the pixels from before the draw. One pixel of margin. */
        SDL_Rect wr;
        ng_scissor_rect(s_ng_inplace_target, s_gpu.clip_x, s_gpu.clip_y,
                        s_gpu.clip_x + s_gpu.clip_w, s_gpu.clip_y + s_gpu.clip_h, &wr);
        if ((int)x0 < wr.x + wr.w + 1 && wr.x < (int)x1 + 1 && (int)y0 < wr.y + wr.h + 1 && wr.y < (int)y1 + 1) {
            s_ng_inplace_ok = 0; s_ng_inplace_why = 6;
        }
    }
    if (s_ng_inplace_ok && ng_inplace_enabled()) {
        if (s->clear_pending) ng_settle_color(s); /* the read must see the clear */
        s_ng_inplace.valid = 1;
        s_ng_inplace.m[0] = (float)(x1 - x0) / (float)sw; s_ng_inplace.m[1] = (float)(y1 - y0) / (float)sh;
        s_ng_inplace.m[2] = (float)x0 / (float)sw;        s_ng_inplace.m[3] = (float)y0 / (float)sh;
        s_ng_inplace.h[0] = 0.5f / (float)sw;             s_ng_inplace.h[1] = 0.5f / (float)sh;
        s_ng_inplace_count++;
        ng_snap_report();
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        if ((s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE)
            glowev_add(0, "INPLACE read %ux%u+%u+%u of %ux%u host %p (target %p)", x1 - x0, y1 - y0, x0, y0,
                       s->w, s->h, (void *)s->color, s_ng_inplace_target ? (void *)s_ng_inplace_target->color : NULL);
#endif
        return s->color;
    }
    for (i = 0; i < 16 && !e; i++) {
        NgSubrect *c = &s_ng_subrect[i];
        if (c->image && c->s == s && c->x == x && c->y == y && c->w == w && c->h == h &&
            c->hw == x1 - x0 && c->hh == y1 - y0) e = c;
        else if (!c->image || c->used < victim->used) victim = c;
    }
    if (!e) {
        e = victim;
        if (e->image) { ng_flush_draws(); SDL_ReleaseGPUTexture(s_ng.device, e->image); }
        memset(e, 0, sizeof *e);
        e->image = ng_image(x1 - x0, y1 - y0, 0, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER,
                            SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
        e->s = s; e->x = x; e->y = y; e->w = w; e->h = h;
        e->hw = x1 - x0; e->hh = y1 - y0; e->draw = UINT64_MAX;
    }
    e->used = s_hw.frame;
    if (e->draw != s_ng_feedback_draw && e->draw != UINT64_MAX && s->written && e->written == s->written &&
        !s->clear_pending && ng_snap_reuse()) {
        e->draw = s_ng_feedback_draw; s_ng_snap_reused++; /* RE-WW: unchanged since the copy */
    }
    if (e->draw != s_ng_feedback_draw) {
        SDL_GPUTextureLocation from = {0}, to = {0};
        SDL_GPUCopyPass *copy;
        static unsigned told;
        ng_flush_draws();
        if (s->clear_pending) ng_settle_color(s);
        e->written = s->written; s_ng_snap_copies++; s_ng_snap_why[s_ng_inplace_why < 9 ? s_ng_inplace_why : 1]++;
        { static int told; if (told < 24 && s_hw.frame > 3000) { told++;
            fprintf(stderr, "[RE-WW inplace] refused (%u): stage %u mode %u addr %u/%u rect %ux%u+%u+%u of %08X\n",
                    s_ng_inplace_why, s_ng_inplace_dbg[0], s_ng_inplace_dbg[1], s_ng_inplace_dbg[2], s_ng_inplace_dbg[3],
                    w, h, x, y, s->offset); } }
        from.texture = s->color; from.x = x0; from.y = y0;
        to.texture = e->image;
        copy = SDL_BeginGPUCopyPass(ng_cmd());
        if (!copy) ng_fail("subrect snapshot"); s_ng_rt_copy_gen++; /* reWW: ng_dirty */
        SDL_CopyGPUTextureToTexture(copy, &from, &to, x1 - x0, y1 - y0, 1, true);
        SDL_EndGPUCopyPass(copy);
        e->draw = s_ng_feedback_draw;
        if (told++ < 8)
            fprintf(stderr, "[RE-WW subrect] %08X %ux%u+%u+%u of %ux%u\n", s->offset, w, h, x, y, s->w, s->h);
    }
    return e->image;
}
#endif
static SDL_GPUTexture *ng_texture(int stage, NgSurface *target)
{
    SDL_GPUTexture *image;
    NG_SECT_BEGIN(NG_SECT_TEX);
    image = ng_texture_body(stage, target);
    NG_SECT_END(NG_SECT_TEX);
    return image;
}
/* RE-SoT: the last result per stage, for the same texture state, target and
 * frame, while nothing about surfaces or cached textures changed since
 * (s_ng_tex_epoch). Consecutive draws mostly bind the same textures, and each
 * lookup scanned the 32 surfaces and probed the cache (ng_texture_body: 6% of
 * the executor's samples, console run 20). */
#if defined(__SWITCH__)
/* RE-SoT (run 37): the guest's DXT1/DXT3/DXT5 textures as BC1/BC2/BC3 images,
 * its compressed blocks and its own mip levels uploaded as they are. Decoded
 * to B8G8R8A8 they took 4-8x the texture bandwidth; console run 36 was
 * GPU-bound in the heavy scenes (17-19 ms), one effect pass sampling a
 * 2048x512 DXT texture took 6.5-7.7 ms. Cube maps, the HD font sheet and logo
 * sizes (replaced from decoded pixels) and sizes that are not multiples of 4
 * keep the decoding path.
 * Run 41: OFF by default (RESOT_BC_TEXTURES=1 turns it on). Console run 40's
 * menu showed lit windows green and the distant city's windows as yellow-green
 * dots (smaller mips), console only: Ryujinx keeps its own copy of uploaded
 * images, so a layout or small-mip copy problem in the real GPU memory never
 * shows there. With it on, levels stop at 4x4 (whole blocks only). */
static int ng_texture_bc(NgTexture *c, const Texture *t, int reuse_image)
{
    static int enabled = -1;
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color), levels, l, total = 0, w, h;
    SDL_GPUTextureFormat fmt;
    const uint8_t *src;
    void *mapped;
    SDL_GPUCopyPass *copy;
    if (enabled < 0) {
        const char *e = getenv("RESOT_BC_TEXTURES");
        enabled = e && *e == '1';
        fprintf(stderr, "[HW native] DXT textures kept compressed (BC1/2/3): %s\n", enabled ? "on" : "off");
    }
    if (!enabled || !bb || t->cube || (t->width & 3) || (t->height & 3)) return 0;
    if ((t->width == 512 && t->height == 128) || (t->width == 256 && t->height == 64)
        || (t->width == 512 && t->height == 256)) return 0; /* HD font, logo, Switch button icons */
    fmt = t->color == 0x0C ? SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM :
          t->color == 0x0E ? SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM : SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
    levels = t->levels ? t->levels : 1;
    for (l = 0, w = t->width, h = t->height; l < levels; l++) {
        if (w < 4 || h < 4) { levels = l; break; }   /* run 41: whole 4x4 blocks only */
        total += ((w + 3) / 4) * ((h + 3) / 4) * bb;
        w = w > 1 ? w >> 1 : 1; h = h > 1 ? h >> 1 : 1;
    }
    if (!hw_mem_ok(t->offset, total)) return 0;
    if (c->image && !(reuse_image && c->bc == (uint32_t)fmt && c->bc_levels == levels)) {
        SDL_ReleaseGPUTexture(s_ng.device, c->image);
        c->image = NULL;
    }
    if (!c->image) {
        c->image = ng_image(t->width, t->height, 0, levels, SDL_GPU_TEXTUREUSAGE_SAMPLER, fmt);
        reuse_image = 0;
    }
    c->bc = (uint32_t)fmt; c->bc_levels = levels; c->hd = 0;
    if (!s_ng.texture_transfer || s_ng.texture_transfer_size < total) {
        SDL_GPUTransferBufferCreateInfo ci = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, total, 0};
        SDL_GPUTransferBuffer *transfer = SDL_CreateGPUTransferBuffer(s_ng.device, &ci);
        if (!transfer) ng_fail("texture transfer buffer");
        if (s_ng.texture_transfer) SDL_ReleaseGPUTransferBuffer(s_ng.device, s_ng.texture_transfer);
        s_ng.texture_transfer = transfer; s_ng.texture_transfer_size = total;
    }
    src = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    mapped = SDL_MapGPUTransferBuffer(s_ng.device, s_ng.texture_transfer, true);
    if (!mapped) ng_fail("map texture transfer");
    memcpy(mapped, src, total);
    SDL_UnmapGPUTransferBuffer(s_ng.device, s_ng.texture_transfer);
    copy = SDL_BeginGPUCopyPass(ng_cmd());
    for (l = 0, w = t->width, h = t->height, total = 0; l < levels; l++) {
        SDL_GPUTextureTransferInfo from = {s_ng.texture_transfer, total, w, h};
        SDL_GPUTextureRegion to = {0};
        to.texture = c->image; to.mip_level = l; to.w = w; to.h = h; to.d = 1;
        SDL_UploadToGPUTexture(copy, &from, &to, reuse_image && l == 0);
        total += ((w + 3) / 4) * ((h + 3) / 4) * bb;
        w = w > 1 ? w >> 1 : 1; h = h > 1 ? h >> 1 : 1;
    }
    SDL_EndGPUCopyPass(copy);
    s_hw.tex_uploads++;
    s_ng.bc_textures++;
    return 1;
}
#endif
static SDL_GPUTexture *ng_texture_lookup(int stage, NgSurface *target);
static SDL_GPUTexture *ng_texture_body(int stage, NgSurface *target)
{
    /* RE-SoT (safe cut 7): 64 remembered lookups by texture, not one per stage.
     * Stages alternate between textures from draw to draw, so the per-stage memo
     * missed and each miss walked the cache (texture lookups 2.6-2.8 ms/frame,
     * ~900 a frame, console big hall). Same validity: this frame, this target,
     * no texture or target change since (s_ng_tex_epoch). The result depends on
     * the stage only through its Texture, which is the key. */
    static struct {
        uint32_t offset, color, width, height, pitch, palette, levels, cube, valid;
        NgSurface *target; uint32_t frame, epoch, rt_epoch, rt_sens; SDL_GPUTexture *image;
    } memo[512]; /* reWW: was 64. WW fights bind ~150 textures a frame; 64 direct-mapped
                  * slots kept evicting each other (957 lookups/frame, 3.6 ms in Ryujinx). */
    const Texture *t = &s_gpu.texs[stage];
    uint32_t e0;
    SDL_GPUTexture *image;
    int k = (int)(((t->offset >> 6) ^ (t->offset >> 14) ^ t->width ^ (t->color << 3)) * 2654435761u >> 23);
    /* reWW (perf): the target matters only for addresses a render target holds
     * (ng_texture_lookup compares it with the surface it finds); keyed by target,
     * a texture used in ~20 passes a frame missed in each: ~136 "stale" a frame. */
    if (memo[k].epoch == s_ng_tex_epoch && memo[k].frame == s_hw.frame &&
        (memo[k].target == target || (!memo[k].rt_sens && ng_tex_memo_rt())) &&
        memo[k].offset == t->offset && memo[k].color == t->color && memo[k].width == t->width &&
        memo[k].height == t->height && memo[k].pitch == t->pitch && memo[k].palette == t->palette &&
        memo[k].levels == t->levels && memo[k].cube == (uint32_t)t->cube && memo[k].valid == (uint32_t)t->valid &&
        (!memo[k].rt_sens || memo[k].rt_epoch == s_ng_rt_mark_epoch))
    { s_ng_memo_stat[0]++; return memo[k].image; }
    s_ng_memo_stat[memo[k].offset == t->offset && memo[k].width == t->width ? 1 : 2]++;
    if (memo[k].offset == t->offset && memo[k].width == t->width) {   /* reWW diag: why stale */
        if (memo[k].frame != s_hw.frame) s_ng_memo_why[0]++;
        else if (memo[k].epoch != s_ng_tex_epoch) s_ng_memo_why[1]++;
        else if (!(memo[k].target == target || (!memo[k].rt_sens && ng_tex_memo_rt()))) s_ng_memo_why[2]++;
        else if (memo[k].rt_sens && memo[k].rt_epoch != s_ng_rt_mark_epoch) s_ng_memo_why[3]++;
        else s_ng_memo_why[4]++;
    }
    e0 = s_ng_tex_epoch;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    s_ng_tex_from_rt = 0;
#endif
    image = ng_texture_lookup(stage, target);
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    if (s_ng_tex_from_rt) { s_ng_memo_stat[3]++; return image; } /* reWW: see s_ng_tex_from_rt */
#endif
    if (s_ng_tex_epoch == e0) {
        memo[k].offset = t->offset; memo[k].color = t->color; memo[k].width = t->width;
        memo[k].height = t->height; memo[k].pitch = t->pitch; memo[k].palette = t->palette;
        memo[k].levels = t->levels; memo[k].cube = (uint32_t)t->cube; memo[k].valid = (uint32_t)t->valid;
        memo[k].target = target; memo[k].frame = s_hw.frame; memo[k].epoch = s_ng_tex_epoch;
        memo[k].image = image;
        memo[k].rt_epoch = s_ng_rt_mark_epoch;
        memo[k].rt_sens = (uint32_t)ng_surface_covers(t->offset);   /* reWW: does any render target's memory hold this address? */
    }
    return image;
}
#if defined(__SWITCH__)
/* RE-SoT (run 43): console run 42's fights hashed ~120 textures a frame
 * (hw_tex_hash: up to 512 lines each), 1.3-1.6 ms of the executor's ~20.
 * A texture's full hash is now taken every RESOT_TEX_HASH_EVERY (default 4)
 * frames, staggered by cache slot; in the frames between, 8 whole 64-byte
 * lines spread over it (first and last among them) and its palette's first
 * line must still match what they were at the last full hash. Content that
 * changes without touching those lines shows up to 3 frames late; anything
 * that rewrites a texture's start, end or spread (new level data, streamed
 * images) is seen at once. Textures up to 4 KB are always hashed in full.
 * RESOT_TEX_HASH_EVERY=1 restores a full hash every frame.
 * Run 44: default 1 (off). Console run 43 showed a thin dark line across the
 * floor in 0102_Rempart_Couloir's fight, in about one sampled frame in four,
 * never in run 42's videos: a constant-depth contour, as a stale texel of a
 * texture the title rewrites each frame would give. The executor waits for
 * the title ~30% of the time in fights (run 43 profile), so the full hash
 * costs no frame rate there. RESOT_TEX_HASH_EVERY=4 brings the probes back. */
#define NG_TEX_SETTLE 120u /* RE-SoT: see ng_tex_probe_ok */
static uint32_t ng_tex_every(void)
{
    static int every = -1;
    if (every < 0) {
        const char *e = getenv("RESOT_TEX_HASH_EVERY");
        every = e ? atoi(e) : 8; /* RE-SoT (safe cut 2): settled textures only */
        if (every < 1) every = 1;
        if (every > 16) every = 16;
        fprintf(stderr, "[HW native] texture contents hashed in full every %d frames (probes between) once unchanged for %u frames\n", every, NG_TEX_SETTLE);
    }
    return (uint32_t)every;
}
static uint32_t ng_tex_probe(const Texture *t)
{
    const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    uint32_t bytes = t->cube ? 6 * tex_face_stride(t) : hw_tex_bytes(t);
    uint32_t lines = bytes / 64, h = 2166136261u, k, j;
    for (k = 0; k < 8; k++) /* RE-SoT (safe cut 6): overlap the eight lines' misses */
        __builtin_prefetch(p + (size_t)(lines > 1 ? (uint32_t)((uint64_t)k * (lines - 1) / 7) : 0) * 64);
    if (t->palette) __builtin_prefetch((const uint8_t *)xbox_GetMemoryOffset() + t->palette);
#if defined(__ARM_FEATURE_CRC32)
    if (bytes >= 64) { /* reT2T: four lanes of CRC32C instead of 128 multiplies one after the other */
        uint32_t c[4] = {0x9E3779B9u, 0x85EBCA6Bu, 0xC2B2AE35u, 0x27D4EB2Fu};
        uint64_t w[8];
        for (k = 0; k < 8; k++) {
            memcpy(w, p + (size_t)(lines > 1 ? (uint32_t)((uint64_t)k * (lines - 1) / 7) : 0) * 64, 64);
            for (j = 0; j < 4; j++) c[j] = __crc32cd(c[j], w[j]);
            for (j = 0; j < 4; j++) c[j] = __crc32cd(c[j], w[4 + j]);
        }
        if (t->palette) {
            memcpy(w, (const uint8_t *)xbox_GetMemoryOffset() + t->palette, 64);
            for (j = 0; j < 4; j++) c[j] = __crc32cd(__crc32cd(c[j], w[j]), w[4 + j]);
        }
        h = c[0] ^ c[1] * 0x9E3779B1u ^ c[2] * 0x85EBCA77u ^ c[3] * 0xC2B2AE3Du;
        return h ^ resot_ui_texture_variant(t->width, t->height);
    }
#endif
    for (k = 0; k < 8; k++) {
        uint32_t l = lines > 1 ? (uint32_t)((uint64_t)k * (lines - 1) / 7) : 0;
        const uint32_t *w = (const uint32_t *)(p + (size_t)l * 64);
        for (j = 0; j < 16 && (size_t)l * 64 + j * 4 + 4 <= bytes; j++) h = (h ^ w[j]) * 16777619u;
    }
    if (t->palette) {
        const uint32_t *pal = (const uint32_t *)((const uint8_t *)xbox_GetMemoryOffset() + t->palette);
        for (j = 0; j < 16; j++) h = (h ^ pal[j]) * 16777619u;
    }
    return h ^ resot_ui_texture_variant(t->width, t->height);
}
/* RE-SoT (safe cut 2): probes only for settled textures. A texture uploaded
 * (new or changed) in the last NG_TEX_SETTLE frames is hashed in full every
 * frame, so one the title rewrites each frame -- run 43's dark floor line --
 * never takes the probes; the rest are hashed in full every
 * RESOT_TEX_HASH_EVERY frames (default 8 now), staggered, probes between.
 * Hall profile: texture hashing ~7% of the executor (ng_texture_lookup). */
static int ng_tex_probe_ok(const NgTexture *c, const Texture *t)
{
    uint32_t every = ng_tex_every(), idx = (uint32_t)(c - s_ng.textures);
    if (every <= 1 || (!t->cube && hw_tex_bytes(t) <= 4096)) return 0;
    if (s_hw.frame - c->changed < NG_TEX_SETTLE) return 0;
    if (every < 16 && s_hw.frame - c->changed >= 600u) every *= 2; /* reT2T: unchanged for ten seconds */
    if ((s_hw.frame + idx) % every == 0) return 0;
    return ng_tex_probe(t) == c->probe;
}
#endif
/* reT2T: a frame looks its textures up in the last one's order (Order): the entry expected is tried first, where the walk below read
 * eight entries on average, a cache miss each; two textures ahead the entry is asked for, one ahead the bytes its check reads. */
static Order s_order_tex;
static uint32_t s_ahead_tex;               /* the place up to which entries were asked for */
static inline int ng_texture_is(const NgTexture *e, const Texture *t)
{
    const Texture *g = &e->guest;
    return e->image && g->offset == t->offset && g->color == t->color && g->width == t->width && g->height == t->height &&
           g->pitch == t->pitch && g->palette == t->palette && g->cube == t->cube && g->levels == t->levels;
}
static void ng_texture_ahead(uint32_t id)
{
    order_use(&s_order_tex, id);
    const uint32_t at = s_order_tex.at, a = order_next(&s_order_tex, 0), b = order_next(&s_order_tex, 1);
    if (a < HW_MAX_TEXTURES && s_ahead_tex > at) {
        const NgTexture *e = &s_ng.textures[a];
        if (e->image && !e->blank && e->bytes) {
            const uint8_t *p = (const uint8_t *)xbox_GetMemoryOffset() + e->guest.offset;
            const uint32_t lines = e->bytes / 64;
#if defined(__SWITCH__)
            if (e->bytes > 4096 && s_hw.frame - e->changed >= NG_TEX_SETTLE)
                for (uint32_t k = 0; k < 8; k++) ahead_push(p + (size_t)((uint64_t)k * (lines - 1) / 7) * 64);      /* ng_tex_probe */
            else
#endif
                for (uint32_t k = 0; k < 6 && k <= lines; k++) ahead_push(p + (size_t)k * 64);
            if (e->guest.palette) ahead_push((const uint8_t *)xbox_GetMemoryOffset() + e->guest.palette);
        }
    } else if (a < HW_MAX_TEXTURES) { ahead_push(&s_ng.textures[a]); ahead_push((const char *)&s_ng.textures[a + 1] - 1); }
    if (b < HW_MAX_TEXTURES) { ahead_push(&s_ng.textures[b]); ahead_push((const char *)&s_ng.textures[b + 1] - 1); }
    s_ahead_tex = at + 2;
}
static SDL_GPUTexture *ng_texture_lookup(int stage, NgSurface *target)
{
    const Texture *t = &s_gpu.texs[stage];
    NgSurface *best = NULL;
    NgTexture *c = NULL, *victim = NULL;
    uint32_t i, slot, hash, layers, face, *px, levels = 1, w, h;
    int reuse_image = 0; /* RE-SoT: SDL cycling preserves earlier sampled versions. */
    if (!t->valid || !t->width || !t->height || t->width > 4096 || t->height > 4096) return NULL;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    /* RE-WW: a linear 32-bit texture takes the render target whose row pitch it
     * declares, including a rectangle inside it (upstream reWW; the newest
     * drawn surface wins here instead of upstream's write log). */
    if (!t->cube && !tex_size_from_format(t->color) && tex_texel_bytes(t->color) == 4 &&
        reww_rt_subrect_enabled()) {
        NgSurface *host = NULL;
        uint32_t sx = 0, sy = 0, cx, cy;
        for (i = 0; i < HW_MAX_SURFACES; i++) {
            NgSurface *s = &s_ng.surfaces[i];
            if (!s->color || !reww_rt_subrect(s->offset, s->w, s->h, t->offset, t->pitch,
                                               t->width, t->height, &cx, &cy))
                continue;
            /* reWW: the latest writer wins, as in RAM (upstream's write log).
             * WW draws 0x00823000/0x0086E000 as their own targets and, later in
             * the same frame, as rectangles of 0x0078D000: by frame number the
             * two tied and slot order picked one. */
            if (!host || s->written > host->written) { host = s; sx = cx; sy = cy; }
        }
        /* reWW (Switch): a rectangle drawn in an earlier frame is still the
         * GPU's (upstream takes the newest GPU-owned writer whatever its frame).
         * Requiring the current frame sent WW's glow levels read a frame later
         * to guest RAM, which the GPU never writes: the white screen on attacks
         * (console run 1, Ryujinx hud1). Only a CPU rewrite since the last draw
         * (ng_surface_stale) hands the rectangle to guest RAM. */
        if (host && host->frame != s_hw.frame && ng_surface_stale(host)) {
            static unsigned told;
            if (told++ < 40)
                fprintf(stderr, "[RE-WW subrect] %08X %ux%u: host %08X (frame %u, now %u) CPU-stale -> guest RAM\n",
                        t->offset, t->width, t->height, host->offset, host->frame, s_hw.frame);
            host = NULL;
        }
        if (!host && s_hw.frame > 600 && (t->offset & 0x0FFFFFFFu) >= REWW_GLOW_BASE && (t->offset & 0x0FFFFFFFu) < REWW_GLOW_END) {
            static unsigned told;  /* reWW: the glow levels inside 8078D000 should always find it */
            if (told++ < 60)
                fprintf(stderr, "[RE-WW subrect] %08X %ux%u pitch %u: no render target holds it (frame %u)\n",
                        t->offset, t->width, t->height, t->pitch, s_hw.frame);
        }
        if ((t->offset & 0x0FFFFFFFu) >= REWW_GLOW_BASE && (t->offset & 0x0FFFFFFFu) < REWW_GLOW_END)
            glowev_add((t->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE && t->width == 640 && t->height >= 448 &&
                       (host || s_gpu.prim != NV_PRIM_QUADS || s_gpu.idx_count != 4),   /* not the movie */
                       "R %08X %ux%u p%u a%u/%u from %s %ux%u+%u+%u into %08X %ux%u prim %u idx %u blend %d %x/%x",
                       dma_resolve(t->offset), t->width, t->height, t->pitch, t->addr_u, t->addr_v,
                       host ? "host" : "RAM", host ? host->w : 0, host ? host->h : 0, sx, sy,
                       s_gpu.color_offset ? dma_resolve(s_gpu.color_offset) : 0u, s_gpu.pitch / 4,
                       s_gpu.clip_y + s_gpu.clip_h, s_gpu.prim, s_gpu.idx_count, s_gpu.blend_enable,
                       s_gpu.blend_sfactor, s_gpu.blend_dfactor);
        {   /* reWW diag: RESOT_GLOW_LOG=2 also logs reads of the glow target's area (8078D000..
             * 808C0000) by frame: which rectangle, from which host target, and whether the
             * glow chain started this frame. */
            static int on = -1; static unsigned n; static uint32_t last_f = ~0u, last_sig;
            if (on < 0) { const char *e = getenv("RESOT_GLOW_LOG"); on = e && *e == '2'; }
            uint32_t o = t->offset & 0x0FFFFFFFu;
            if (on && n < 600 && o >= REWW_GLOW_BASE && o < REWW_GLOW_END && s_hw.frame > 600) {
                uint32_t sig = o ^ (t->width << 20) ^ (t->height << 8) ^ (host ? host->h : 0);
                if (s_hw.frame != last_f || sig != last_sig) {
                    n++; last_sig = sig;
                    if (s_hw.frame != last_f && (n & 31) == 1)
                        fprintf(stderr, "[GLOWR] f%u (glow start f%u) target %08X %ux%u\n", s_hw.frame,
                                s_glow_start_frame, s_gpu.color_offset ? dma_resolve(s_gpu.color_offset) : 0u,
                                s_gpu.pitch / 4, s_gpu.clip_y + s_gpu.clip_h);
                    last_f = s_hw.frame;
                    if (t->width > 80 || s_glow_start_frame != s_hw.frame)
                        fprintf(stderr, "[GLOWR] f%u read %08X %ux%u a%u/%u from %s %ux%u+%u+%u glow %s\n", s_hw.frame,
                                t->offset, t->width, t->height, t->addr_u, t->addr_v, host ? "host" : "RAM",
                                host ? host->w : 0, host ? host->h : 0, sx, sy,
                                s_glow_start_frame == s_hw.frame ? "ran" : "SKIPPED");
                }
            }
        }
        if (host &&
            !reww_rt_subrect_is_whole(sx, sy, t->width, t->height, host->w, host->h)) {
            SDL_GPUTexture *image = ng_subrect_texture(host, sx, sy, t->width, t->height);
            if (image) { s_ng_tex_from_rt = 1; return image; }
        }
    }
#endif
    for (i = (t->cube || !ng_surface_may_hold(t->offset)) ? HW_MAX_SURFACES : 0; i < HW_MAX_SURFACES; i++) {
        NgSurface *s = &s_ng.surfaces[i];
        if (s->color && s->offset == t->offset && (!best ||
            (s->w == t->width && best->w != t->width) ||
            ((s->w == t->width) == (best->w == t->width) && s->frame > best->frame))) best = s;
    }
#if RESOT_RUNTIME_RETAIL
    if (best && best != target) {
        int stale;
        NG_SECT_BEGIN(NG_SECT_RTCHK);
        stale = ng_surface_stale(best);
        NG_SECT_END(NG_SECT_RTCHK);
        if (stale) best = NULL;
    }
#endif
    if (best) {
        hw_trace_effect_source(stage,best->offset,best->w,best->h,best->frame); /* RE-SoT */
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        if (best == target) {
            if (best->clear_pending) ng_settle_color(best); /* the copy must see the clear */
            s_ng_tex_from_rt = 1;
            return ng_feedback_texture(best); /* RE-WW */
        }
#else
        if (best == target) return NULL;
#endif
        if (best->clear_pending) {
            NG_SECT_BEGIN(NG_SECT_TEXFLUSH);
            ng_settle_color(best); /* RE-SoT: sampled, so its clear cannot wait for a pass. */
            NG_SECT_END(NG_SECT_TEXFLUSH);
        }
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        s_ng_tex_from_rt = 1;
#endif
        return best->color;
    }
    if (!hw_mem_ok(t->offset, t->cube ? 6*tex_face_stride(t) : hw_tex_bytes(t))
            || !hw_palette_ok(t)) return NULL; /* RE-SoT: bounded palette, see hw_palette_ok. */
    slot = (t->offset >> 6)*2654435761u >> 22;
    order_frame(&s_order_tex, s_hw.frame);
    i = order_next(&s_order_tex, 0);
    if (i < HW_MAX_TEXTURES && ng_texture_is(&s_ng.textures[i], t)) c = &s_ng.textures[i];
    else for (i = 0; i < 16; i++) {
        NgTexture *e = &s_ng.textures[(slot+i) & (HW_MAX_TEXTURES-1)];
        if (ng_texture_is(e, t)) { c = e; break; }
        if (!victim || !e->image || (victim->image && e->used < victim->used)) victim = e;
    }
    if (c && c->checked == s_hw.frame) { c->used = s_hw.frame; return c->image; }
    if (c) ng_texture_ahead((uint32_t)(c - s_ng.textures));
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    if (c && c->blank) { c->checked = c->used = s_hw.frame; return c->image; } /* reWW: see NgTexture.blank */
#endif
    {
        int probed = 0;
        NG_SECT_BEGIN(NG_SECT_HASH);
#if defined(__SWITCH__)
        probed = c && ng_tex_probe_ok(c, t);
#endif
        if (!probed) {
            hash = hw_tex_hash(t);
#if defined(__SWITCH__)
            {   /* reWW diag: why a full hash, and how many 64-byte lines it read */
                uint32_t b = t->cube ? 6 * tex_face_stride(t) : hw_tex_bytes(t), n = b / 4;
                uint32_t lines = n > 32768 ? 512 : n > 2048 ? 2048 : (b + 63) / 64;
                int why = !c ? 0 : (!t->cube && b <= 4096) ? 1 : (s_hw.frame - c->changed < NG_TEX_SETTLE) ? 2 :
                          ((s_hw.frame + (uint32_t)(c - s_ng.textures)) % ng_tex_every() == 0) ? 3 : 4;
                s_ng_hash_stat[why]++; s_ng_hash_stat[5] += lines;
            }
#endif
        }
        NG_SECT_END(NG_SECT_HASH);
        if (probed) { c->checked = c->used = s_hw.frame; return c->image; }
    }
    if (c && c->hash != hash) {
        s_ng_hash_stat[6]++; /* reWW diag: content changed */
#if defined(__SWITCH__)
        if (c->bytes > 4096 && s_hw.frame - c->changed >= NG_TEX_SETTLE && c->checked == s_hw.frame - 1 && ng_tex_probe(t) == c->probe) s_ng_hash_stat[7]++; /* reT2T: the eight lines did not see it */
#endif
    }
    if (c && c->hash == hash) {
        c->bytes = t->cube ? 6 * tex_face_stride(t) : hw_tex_bytes(t);
#if defined(__SWITCH__)
        c->probe = ng_tex_probe(t);
#endif
        c->checked = c->used = s_hw.frame; return c->image;
    }
    s_ng_tex_epoch++; s_ng_epoch_site[2]++; /* RE-SoT: a cached texture is (re)made below */
#if RESOT_RUNTIME_RETAIL || RESOT_RUNTIME_DEMO
    /* RE-SoT: content changes do not require a new 2D resource. Flush its
     * readers, then cycle storage on upload; SDL retires the old backing
     * allocation after those draws. Demo menu independently has repeated
     * uploads (android-demo-simple-trace.txt); both native backends pass
     * test_texture_cycle's earlier-image readback. Keep cube faces on the
     * existing path; the cache match above checks dimensions and format. */
    reuse_image = c && !t->cube;
#endif
    if (!c) c = victim;
    /* RE-SoT: flush readers before cycling or recreating. SDL retires the
     * old backing image after its last encoded GPU use. */
    if (c->image) {
        NG_SECT_BEGIN(NG_SECT_TEXFLUSH);
        ng_flush_draws(); /* RE-SoT: retire a sampled version only after encoding its draws. */
        NG_SECT_END(NG_SECT_TEXFLUSH);
    }
#if defined(__SWITCH__)
    if (ng_texture_bc(c, t, reuse_image)) {
        c->guest = *t; c->hash = hash; c->checked = c->used = s_hw.frame;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        c->blank = 0;
#endif
#if defined(__SWITCH__)
        c->probe = ng_tex_probe(t); /* RE-SoT (run 43) */
        c->changed = s_hw.frame;
#endif

        return c->image;
    }
#endif
    NG_SECT_BEGIN(NG_SECT_DECODE);
    layers = t->cube ? 6 : 1;
    px = (uint32_t *)malloc((size_t)t->width*t->height*layers*4);
    if (!px) ng_fail("decode texture allocation");
    /* RE-SoT: same bulk P8/ARGB conversion as D3D11, including Android. */
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    s_hw_decode_blank = 0;
#endif
    for (face = 0; face < layers; face++)
        hw_decode_texture(t, t->cube ? face*tex_face_stride(t) : 0,
            px + (size_t)face*t->width*t->height);
    /* RE-SoT: same HD font and original menu-logo policy as D3D11. */
    {
        int hd;
        w = t->width; h = t->height;
        px = resot_ui_texture_pixels(px, &w, &h, t->cube, &hd);
#if defined(REWW_RUNTIME) && REWW_RUNTIME
        c->blank = s_hw_decode_blank && !hd; /* reWW */
#endif
        if (reuse_image && c->hd != hd) reuse_image = 0;
        c->hd = hd;
    }
    if (c->image && !reuse_image) SDL_ReleaseGPUTexture(s_ng.device, c->image);
    c->bc = 0; /* RE-SoT (run 37) */
    if (t->levels > 1 && tex_size_from_format(t->color)) {
        uint32_t extent = w > h ? w : h;
        while ((extent >>= 1) != 0) levels++;
    }
    if (!reuse_image) c->image = ng_image(w, h, t->cube, levels,
        SDL_GPU_TEXTUREUSAGE_SAMPLER | (levels > 1 ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0),
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    ng_upload_cycle(c->image, px, w, h, layers, levels > 1, reuse_image);
    NG_SECT_END(NG_SECT_DECODE);
    if(s_ng.texture_probe && !c->hd && !t->cube && t->color<256 && s_ng.texture_probe_count<12 &&
       s_ng.texture_probe_formats[t->color]<2 && (uint64_t)t->width*t->height<=1024*1024) {
        ResotTextureProbe probes[RESOT_PROBE_MIPS];
        const uint8_t *raw=(const uint8_t *)xbox_GetMemoryOffset()+t->offset;
        uint32_t hash=2166136261u,bytes=hw_tex_bytes(t);
        for(uint32_t b=0;b<bytes;b++) hash=(hash^raw[b])*16777619u;
        s_ng.texture_probe_count++; s_ng.texture_probe_formats[t->color]++;
        /* RE-SoT: drain existing query/draw ownership before the independent
         * readback submission. Keep decoded pixels alive until comparison. */
        ng_submit();
        fprintf(stderr,"[TEXCHECK] begin offset=%08X fmt=%02X size=%ux%u levels=%u raw=%08X\n",
            t->offset,t->color,t->width,t->height,levels,hash); fflush(stderr);
        if(resot_probe_texture(s_ng.device,c->image,px,t->width,t->height,levels,probes)) {
            for(uint32_t level=0;level<levels;level++) fprintf(stderr,
                "[TEXCHECK] mip=%u pixels=%u mismatches=%u maxdelta=%u cpu=%08X gpu=%08X\n",
                level,probes[level].pixels,probes[level].mismatches,probes[level].max_delta,
                probes[level].cpu_hash,probes[level].gpu_hash);
        } else fprintf(stderr,"[TEXCHECK] unavailable: %s\n",SDL_GetError());
        fflush(stderr);
    } /* RE-SoT: checks only; no texture/fence error is hidden or substituted. */
    free(px); c->guest = *t; c->hash = hash; c->checked = c->used = s_hw.frame;
#if defined(__SWITCH__)
        c->probe = ng_tex_probe(t); /* RE-SoT (run 43) */
        c->changed = s_hw.frame;
#endif

    return c->image;
}
static SDL_GPUSampler *ng_sampler(const Texture *t)
{
    static const SDL_GPUSamplerAddressMode addr[6] = {
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE};
    uint32_t u = t->addr_u < 6 ? t->addr_u : 3, v = t->addr_v < 6 ? t->addr_v : 3;
    uint32_t mag = (t->filter >> 24)&15, min = (t->filter >> 16)&255;
    /* reWW: RESOT_LINEAR_CLAMP=1 samples linear (pitch) textures clamped where the title
     * asked for wrap or mirror. Tried for the left-edge light (2026-12-15), which it
     * did not fix (the cause was the glow target's leftover picture: ng_glow_fresh). */
    static int linear_clamp = -1;
    if (linear_clamp < 0) { const char *e = getenv("RESOT_LINEAR_CLAMP"); linear_clamp = e && *e == '1'; }
    if (linear_clamp && t->valid && !t->cube && !tex_size_from_format(t->color)) {
        if (u == 1 || u == 2) u = 3;
        if (v == 1 || v == 2) v = 3;
    }
    int linear = mag == 2 || (min >= 2 && min <= 6);
    if (!s_ng.samplers[u][v][linear]) {
        SDL_GPUSamplerCreateInfo ci = {0};
        ci.min_filter = ci.mag_filter = linear ? SDL_GPU_FILTER_LINEAR : SDL_GPU_FILTER_NEAREST;
        ci.mipmap_mode = linear ? SDL_GPU_SAMPLERMIPMAPMODE_LINEAR : SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        ci.address_mode_u = addr[u]; ci.address_mode_v = addr[v]; ci.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        ci.max_lod = 1000;
        s_ng.samplers[u][v][linear] = SDL_CreateGPUSampler(s_ng.device, &ci);
        if (!s_ng.samplers[u][v][linear]) ng_fail("create sampler");
    }
    return s_ng.samplers[u][v][linear];
}
/* reT2T: 1 where the stored depth is greater than the pixel's (all four texels, filtered), as the game
 * asks: its only comparison is 0x204 (0x000CE1C5, 0x000D5CE8), switched off with 0x200 (0x000D5F51). */
static SDL_GPUSampler *ng_shadow_sampler(void)
{
    static SDL_GPUSampler *sampler;
    if (!sampler) {
        SDL_GPUSamplerCreateInfo ci = {0};
        ci.min_filter = ci.mag_filter = SDL_GPU_FILTER_LINEAR; ci.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
        ci.address_mode_u = ci.address_mode_v = ci.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
        ci.max_lod = 1000; ci.enable_compare = true; ci.compare_op = SDL_GPU_COMPAREOP_LESS;
        sampler = SDL_CreateGPUSampler(s_ng.device, &ci);
        if (!sampler) ng_fail("create shadow sampler");
    }
    return sampler;
}
static SDL_GPUBlendFactor ng_factor(uint32_t f, int alpha)
{
    switch (f) {
    case 0: return SDL_GPU_BLENDFACTOR_ZERO;
    case 1: return SDL_GPU_BLENDFACTOR_ONE;
    case 0x300: return alpha ? SDL_GPU_BLENDFACTOR_SRC_ALPHA : SDL_GPU_BLENDFACTOR_SRC_COLOR;
    case 0x301: return alpha ? SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA : SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return SDL_GPU_BLENDFACTOR_SRC_ALPHA;
    case 0x303: return SDL_GPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return SDL_GPU_BLENDFACTOR_DST_ALPHA;
    case 0x305: return SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return alpha ? SDL_GPU_BLENDFACTOR_DST_ALPHA : SDL_GPU_BLENDFACTOR_DST_COLOR;
    case 0x307: return alpha ? SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA : SDL_GPU_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return alpha ? SDL_GPU_BLENDFACTOR_ONE : SDL_GPU_BLENDFACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: case 0x8003: return SDL_GPU_BLENDFACTOR_CONSTANT_COLOR;
    case 0x8002: case 0x8004: return SDL_GPU_BLENDFACTOR_ONE_MINUS_CONSTANT_COLOR;
    default: return SDL_GPU_BLENDFACTOR_ONE;
    }
}
/* Builds the pipeline for key; called by the executor or a compiler thread.
 * Reads only the key and shaders created before the key existed. */
static SDL_GPUGraphicsPipeline *ng_pipeline_build(const NgPipelineKey *key, int background)
{
    /* RE-SoT: Samsung logs previously recorded only completed compilations,
     * leaving a stalled first guest pipeline invisible. Correlate translator
     * entry, driver entry and completion without changing guest work. */
    static SDL_AtomicInt attempted;
    int compile_id = SDL_AddAtomicInt(&attempted,1)+1;
    int log_begin = compile_id<=16 || s_ng_compact_pipelines;
    if(log_begin) {
        fprintf(stderr,"[HW native] pipeline %d begin shader=%u directVS=%u specializedPS=%u background=%d\n",
            compile_id,key->shader,key->translated_vs!=NULL,key->specialized_ps!=NULL,background);
        fflush(stderr);
    }
    SDL_GPUGraphicsPipeline *gpu;
    SDL_GPUGraphicsPipelineCreateInfo ci = {0};
    SDL_GPUColorTargetDescription color = {0};
    SDL_GPUVertexAttribute attrs[8] = {0};
    SDL_GPUVertexBufferDescription vb = {0};
    uint32_t i;
    /* RE-SoT: vs_uber uses only its packed program's referenced inputs. */
    ci.vertex_shader = key->shader == 0 || key->shader == 6 || key->shader == 8 ? s_ng.vs : key->shader == 4 || key->shader == 5 || key->shader == 7 ? s_ng.uber_vs : s_ng.blit_vs;
    if (key->small_vsh) ci.vertex_shader = s_ng.small_vs; /* RE-SoT: selector already proved absent high-temp reads. */
    ci.fragment_shader = key->shader == 7 || key->shader == 8 ? s_ng.simple_alpha_ps : key->shader == 5 || key->shader == 6 ? s_ng.simple_ps : key->shader == 0 || key->shader == 4 ? s_ng.ps : key->shader == 1 ? s_ng.blit_ps :
                         key->shader == 2 ? s_ng.solid_ps : s_ng.panel_ps;
    /* RE-SoT: compile immutable programs once; reference shaders survive failures. */
    if(key->translated_vs) {
        SDL_GPUShader *translated=ng_vertex_compile(key->translated_vs);
        if(translated) ci.vertex_shader=translated;
    }
    if(key->specialized_ps) {
        SDL_GPUShader *translated=ng_fragment_compile(key->specialized_ps);
        if(translated) ci.fragment_shader=translated;
    }
    SDL_GPUVertexBufferDescription raw_vb[4];
    if (key->raw_streams && (!key->shader || key->shader >= 4)) {
        /* RE-SoT (run 32): the guest's own vertex layout (ng_raw_vertices). */
        memset(raw_vb, 0, sizeof raw_vb);
        for (i = 0; i < key->raw_streams; i++) {
            raw_vb[i].slot = i; raw_vb[i].pitch = key->raw_stride[i];
            raw_vb[i].input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        }
        ci.vertex_input_state.vertex_buffer_descriptions = raw_vb;
        ci.vertex_input_state.num_vertex_buffers = key->raw_streams;
        for (i = 0; i < 8; i++) {
            attrs[i].location = i;
            attrs[i].buffer_slot = (key->raw_attr[i] >> 23) & 3u;
            attrs[i].offset = key->raw_attr[i] & 0x7FFu;
            attrs[i].format = (SDL_GPUVertexElementFormat)(0x10000u | ((key->raw_attr[i] >> 11) & 0xFFFu));
        }
        ci.vertex_input_state.vertex_attributes = attrs; ci.vertex_input_state.num_vertex_attributes = 8;
    } else
    if (!key->shader || key->shader >= 4) { /* RE-SoT: guest shader input layout, including simple variants. */
        vb.pitch = key->vertex_stride ? key->vertex_stride : sizeof(HwVertex);
        vb.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
        ci.vertex_input_state.vertex_buffer_descriptions = &vb; ci.vertex_input_state.num_vertex_buffers = 1;
        /* RE-SoT: unused shader locations alias slot zero; the packed program
         * cannot reference them. Keep all declared locations valid in Vulkan. */
        for (i = 0; i < 8; i++) { attrs[i].location = i; attrs[i].format = SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4; attrs[i].offset = i*16 < vb.pitch ? i*16 : 0; }
        ci.vertex_input_state.vertex_attributes = attrs; ci.vertex_input_state.num_vertex_attributes = 8;
    }
    ci.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    ci.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    ci.rasterizer_state.cull_mode = key->cull == 1 ? SDL_GPU_CULLMODE_BACK : key->cull == 2 ? SDL_GPU_CULLMODE_FRONT : SDL_GPU_CULLMODE_NONE;
    ci.rasterizer_state.front_face = key->ccw ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE : SDL_GPU_FRONTFACE_CLOCKWISE;
    ci.rasterizer_state.enable_depth_clip = true;
    ci.multisample_state.sample_count = SDL_GPU_SAMPLECOUNT_1;
    ci.depth_stencil_state.enable_depth_test = (key->depth & 1) != 0;
    ci.depth_stencil_state.enable_depth_write = key->write != 0;
    /* RE-SoT: only the explicit rectangle-clear pipeline replaces stencil. */
    if (key->clear_stencil) {
        ci.depth_stencil_state.enable_stencil_test = true;
        ci.depth_stencil_state.compare_mask = ci.depth_stencil_state.write_mask = 255;
        ci.depth_stencil_state.front_stencil_state.compare_op = SDL_GPU_COMPAREOP_ALWAYS;
        ci.depth_stencil_state.front_stencil_state.fail_op = SDL_GPU_STENCILOP_KEEP;
        ci.depth_stencil_state.front_stencil_state.depth_fail_op = SDL_GPU_STENCILOP_KEEP;
        ci.depth_stencil_state.front_stencil_state.pass_op = SDL_GPU_STENCILOP_REPLACE;
        ci.depth_stencil_state.back_stencil_state = ci.depth_stencil_state.front_stencil_state;
    } else if (key->stencil) { /* reT2T */
        SDL_GPUStencilOpState *st = &ci.depth_stencil_state.front_stencil_state;
        ci.depth_stencil_state.enable_stencil_test = true;
        ci.depth_stencil_state.compare_mask = (Uint8)key->stencil_masks; ci.depth_stencil_state.write_mask = (Uint8)(key->stencil_masks >> 8);
        st->compare_op = (SDL_GPUCompareOp)(SDL_GPU_COMPAREOP_NEVER + (key->stencil >> 1 & 7));
        st->fail_op = (SDL_GPUStencilOp)(key->stencil >> 4 & 15); st->depth_fail_op = (SDL_GPUStencilOp)(key->stencil >> 8 & 15);
        st->pass_op = (SDL_GPUStencilOp)(key->stencil >> 12 & 15);
        ci.depth_stencil_state.back_stencil_state = *st;
    }
    /* NV compare encodings: NEVER=0x200, LESS=0x201, ..., ALWAYS=0x207. */
    ci.depth_stencil_state.compare_op = (SDL_GPUCompareOp)(SDL_GPU_COMPAREOP_NEVER + (key->cmp&7));
#if defined(__SWITCH__)
    /* RE-SoT: passes that draw over geometry already in the depth buffer
     * (depth test on, no depth write, EQUAL or LEQUAL: a character's lighting
     * and detail passes) must land on exactly the depth of the first pass.
     * Each pass's vertex program is a separate shader, and the GLSL ->
     * SPIR-V -> GLSL -> Mesa chain does not keep its positions bit-identical:
     * on the console parts of those passes failed the test from frame to
     * frame -- jagged dark patches on the Prince's sleeves and a sheen that
     * switched on and off (user's recordings, runs 19-20). Such passes now
     * pass at LEQUAL, a few depth units toward the camera.
     * RESOT_EXACT_DEPTH=1: the exact comparison. */
    {
        static int exact = -1;
        int cmp = key->cmp & 7;
        if (exact < 0) exact = getenv("RESOT_EXACT_DEPTH") != NULL;
        if (getenv("RESOT_PIPE_LOG")) {
            static int logged;
            if (logged++ < 200)
                fprintf(stderr, "[PIPE] depth %u write %u cmp %u blend %u src %X dst %X shader %u mask %X cull %u\n",
                        key->depth, key->write, cmp, key->blend, key->src, key->dst, key->shader, key->mask, key->cull);
        }
        /* RE-SoT (run 32): the guest's own polygon offset (NV2A
         * POLYGON_OFFSET_*: the same units as the host's, the minimum
         * resolvable depth step and the slope factor). */
        if (key->poly_scale != 0.0f || key->poly_bias != 0.0f) {
            static int told_offset;
            ci.rasterizer_state.enable_depth_bias = true;
            ci.rasterizer_state.depth_bias_constant_factor = key->poly_bias;
            ci.rasterizer_state.depth_bias_slope_factor = key->poly_scale;
            ci.rasterizer_state.depth_bias_clamp = 0.0f;
            if (told_offset++ < 8)
                fprintf(stderr, "[HW native] polygon offset: scale %g bias %g (depth cmp %u, write %u)\n",
                        key->poly_scale, key->poly_bias, cmp, key->write);
        }
        else if (!exact && (key->depth & 1) && !key->write && (cmp == 2 || cmp == 3)) {
            static int told;
            ci.depth_stencil_state.compare_op = SDL_GPU_COMPAREOP_LESS_OR_EQUAL;
            ci.rasterizer_state.enable_depth_bias = true;
            ci.rasterizer_state.depth_bias_constant_factor = -4.0f;
            ci.rasterizer_state.depth_bias_slope_factor = -1.0f;
            ci.rasterizer_state.depth_bias_clamp = 0.0f;
            if (told++ < 4)
                fprintf(stderr, "[HW native] overlay pass (depth %s, no depth write): LEQUAL with a small bias\n",
                        cmp == 2 ? "EQUAL" : "LEQUAL");
        }
    }
#endif
    color.format = key->format;
    color.blend_state.enable_blend = key->blend != 0;
    color.blend_state.src_color_blendfactor = ng_factor(key->src, 0);
    color.blend_state.dst_color_blendfactor = ng_factor(key->dst, 0);
    color.blend_state.src_alpha_blendfactor = ng_factor(key->src, 1);
    color.blend_state.dst_alpha_blendfactor = ng_factor(key->dst, 1);
    color.blend_state.color_blend_op = key->op == 0x800A ? SDL_GPU_BLENDOP_REVERSE_SUBTRACT :
        key->op == 0x800B ? SDL_GPU_BLENDOP_SUBTRACT : key->op == 0x8007 ? SDL_GPU_BLENDOP_MIN :
        key->op == 0x8008 ? SDL_GPU_BLENDOP_MAX : SDL_GPU_BLENDOP_ADD;
    color.blend_state.alpha_blend_op = color.blend_state.color_blend_op;
    color.blend_state.enable_color_write_mask = true; color.blend_state.color_write_mask = (Uint8)key->mask;
    ci.target_info.color_target_descriptions = &color; ci.target_info.num_color_targets = 1;
    ci.target_info.has_depth_stencil_target = (key->depth & 2) != 0;
    ci.target_info.depth_stencil_format = s_ng.depth_format;
    {
        /* RE-SoT: driver shader compilation happens here; log slow or early
         * creations (Android first-frame stalls) and which thread paid. */
        LARGE_INTEGER t0, t1, f;
        double ms;
        int n=compile_id;
        if(log_begin) { fprintf(stderr,"[HW native] pipeline %d driver compile begin\n",n); fflush(stderr); }
        QueryPerformanceCounter(&t0);
        gpu = SDL_CreateGPUGraphicsPipeline(s_ng.device, &ci);
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
        ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
        if (log_begin || ms >= 50.0)
            fprintf(stderr, "[HW native] pipeline %d (shader %u) created in %.1f ms%s\n",
                    n, key->shader, ms, background ? " (background)" : "");
    }
    return gpu;
}

static int ng_compiler_ready(int reference_only)
{
    /* References enter at the head, so a translated head means no reference waits. */
    return s_ngc.head && (!reference_only || (!s_ngc.head->key.translated_vs && !s_ngc.head->key.specialized_ps));
}
static int SDLCALL ng_compiler(void *reserved)
{
    int reference_only = reserved != NULL;
#if (defined(__ANDROID__) || defined(__SWITCH__))
    extern void resot_android_thread_cores(int);
    resot_android_thread_cores(0); /* RE-SoT: compiles may use any core, not the executor's. */
#endif
    SDL_LockMutex(s_ngc.lock);
    for (;;) {
        NgPipeline *p;
        while (!s_ngc.quit && !ng_compiler_ready(reference_only) && (reference_only || !s_ngc.save))
            SDL_WaitCondition(s_ngc.cond, s_ngc.lock);
        if (s_ngc.quit) break;
        if (ng_compiler_ready(reference_only)) {
            p = s_ngc.head;
            s_ngc.head = p->job_next;
            if (!s_ngc.head) s_ngc.tail = NULL;
            SDL_UnlockMutex(s_ngc.lock);
            p->gpu = ng_pipeline_build(&p->key, 1);
            /* Release order: gpu is visible before READY. */
            SDL_SetAtomicInt(&p->state, p->gpu ? NG_PSO_READY : NG_PSO_FAILED);
            SDL_AddAtomicInt(&s_ngc.compiled, 1);
            SDL_LockMutex(s_ngc.lock);
            /* RE-SoT: wake all reference waiters after publication, under the
             * same mutex as their predicate check (no lost completion wakeup).
             * A signal could wake only an idle compiler instead of a waiter. */
            SDL_BroadcastCondition(s_ngc.cond);
        } else {
            s_ngc.save = 0;
            SDL_UnlockMutex(s_ngc.lock);
            if (!s_ng_cache_save(s_ng.device))
                fprintf(stderr, "[HW native] pipeline cache save failed: %s\n", SDL_GetError());
            SDL_LockMutex(s_ngc.lock);
        }
    }
    SDL_UnlockMutex(s_ngc.lock);
    return 0;
}

/* RE-SoT: RESOT_ASYNC_PIPELINES=0 compiles on the executor. Default on for
 * every native API: fxc takes tens of milliseconds per translated D3D12 program
 * (see hw_vsp_worker), and dedicated program compilation must not stall the
 * executor. */
static void ng_compiler_start(void)
{
    const char *e = getenv("RESOT_ASYNC_PIPELINES");
    int i;
#if (defined(__ANDROID__) || defined(__SWITCH__))
    s_ngc.async = !(e && *e == '0');
#else
    s_ngc.async = !(e && *e == '0');
    (void)hw_shader_cache_dir(); /* RE-SoT: settled before the workers read it. */
#endif
    if (!s_ngc.async && !s_ng_cache_save) return;
    s_ngc.lock = SDL_CreateMutex();
    s_ngc.cond = SDL_CreateCondition();
    if (!s_ngc.lock || !s_ngc.cond) { s_ngc.async = 0; return; }
    s_ngc.quit = 0;
#if defined(__SWITCH__)
    /* RE-SoT (Switch): one compiler thread. glslang's per-thread state is
     * not kept per thread on Horizon (its TLS layer has no Switch port), and
     * the first level's vertex programs, compiled on three threads at once,
     * corrupted its heap (free() fault in TIntermediate::postProcess). uam
     * is serialised anyway (port/switch/src/sdl_gpu_deko3d.cpp), so a second
     * thread bought nothing.
     * That one thread must not be reference-only (thread 0 elsewhere): with
     * it so, no translated vertex program or specialized combiner was ever
     * compiled, every draw ran the uber interpreter, and the console's GPU
     * took ~110 ms a frame (3-5 fps). References enter the queue at its head,
     * so they still come first. */
    for (i = 0; i < 1; i++) {
        s_ngc.thread[i] = SDL_CreateThread(ng_compiler, "resot-pso", NULL);
        if (s_ngc.thread[i]) s_ngc.running++;
    }
    if (0)
    for (i = 0; i < 1; i++) {
#else
    for (i = 0; i < (s_ngc.async ? NG_COMPILERS : 1); i++) {
#endif
        /* RE-SoT: Mali waits for compact keys, not references: nothing to reserve. */
        s_ngc.thread[i] = SDL_CreateThread(ng_compiler, "resot-pso",
            s_ngc.async && i == 0 && !s_ng_compact_pipelines ? (void *)&s_ngc : NULL);
        if (s_ngc.thread[i]) s_ngc.running++;
    }
    if (!s_ngc.running) s_ngc.async = 0;
    fprintf(stderr, "[HW native] pipeline compilation: %s (%d thread%s)\n",
            s_ngc.async ? "background, cold reference draws wait" : "on the executor", /* RE-SoT: report the actual fallback policy. */
            s_ngc.running, s_ngc.running == 1 ? "" : "s");
}

static void ng_compiler_stop(void)
{
    int i;
    if (s_ngc.lock) {
        SDL_LockMutex(s_ngc.lock);
        s_ngc.quit = 1;
        SDL_BroadcastCondition(s_ngc.cond);
        SDL_UnlockMutex(s_ngc.lock);
    }
    for (i = 0; i < NG_COMPILERS; i++)
        if (s_ngc.thread[i]) { SDL_WaitThread(s_ngc.thread[i], NULL); s_ngc.thread[i] = NULL; }
    /* Jobs nobody took stay PENDING; their gpu is NULL and is not released. */
    s_ngc.head = s_ngc.tail = NULL;
    s_ngc.running = s_ngc.async = 0;
    if (s_ngc.cond) { SDL_DestroyCondition(s_ngc.cond); s_ngc.cond = NULL; }
    if (s_ngc.lock) { SDL_DestroyMutex(s_ngc.lock); s_ngc.lock = NULL; }
}

/* RE-SoT: NULL while compiling lets the caller try the reference program.
 * Cold reference draws, blits and presentation wait instead of dropping work. */
static SDL_GPUGraphicsPipeline *ng_pipeline_body(const NgPipelineKey *key, int may_defer);
static SDL_GPUGraphicsPipeline *ng_pipeline_raw(const NgPipelineKey *key, int may_defer)
{
    SDL_GPUGraphicsPipeline *pipeline;
    NG_SECT_BEGIN(NG_SECT_PIPE);
    pipeline = ng_pipeline_body(key, may_defer);
    NG_SECT_END(NG_SECT_PIPE);
    return pipeline;
}
static SDL_GPUGraphicsPipeline *ng_pipeline(const NgPipelineKey *key, int may_defer)
{
    ng_enc_sync(); /* reWW: the jobs look pipelines up (and add them) too */
    return ng_pipeline_raw(key, may_defer);
}
static SDL_GPUGraphicsPipeline *ng_pipeline_body(const NgPipelineKey *key, int may_defer)
{
    /* RE-SoT: inactive state cannot change pixels. Avoid duplicate PSOs from
     * stale guest registers during room transitions, on both native drivers. */
    NgPipelineKey canonical = *key;
    if (!canonical.blend) { canonical.src=1; canonical.dst=0; canonical.op=0x8006; }
    if (!(canonical.depth & 1)) { canonical.write=0; canonical.cmp=0x207; }
    if (!canonical.cull) canonical.ccw=0;
    key = &canonical;
    NgPipeline *p;
    uint32_t i, bucket = 2166136261u;
    int state;
    /* RE-SoT: retail scenes issue hundreds/thousands of draws and accumulate
     * many pipelines. Hash the entire initialized key, retaining full-key
     * comparison so collisions never substitute a different pipeline. */
    /* reWW: by 8-byte words (it was byte by byte, a multiply each, per draw) */
    _Static_assert(sizeof(NgPipelineKey)%8 == 0, "pipeline key hashed by words");
    {
        uint64_t h = 1469598103934665603ull, w;
        for (i = 0; i < sizeof *key; i += 8) {
            memcpy(&w, (const uint8_t *)key + i, 8);
            h = (h ^ w)*1099511628211ull; h ^= h >> 32;
        }
        bucket = (uint32_t)(h ^ (h >> 29));
    }
    bucket &= 255;
    for (p = s_ng.pipeline_buckets[bucket]; p; p = p->bucket_next)
        if (!memcmp(&p->key, key, sizeof *key)) break;
    if (!p) {
        p = (NgPipeline *)calloc(1, sizeof *p);
        if (!p) ng_fail("pipeline allocation");
        p->key = *key;
        p->next = s_ng.pipelines; s_ng.pipelines = p;
        p->bucket_next = s_ng.pipeline_buckets[bucket]; s_ng.pipeline_buckets[bucket] = p;
#if defined(__SWITCH__)
        /* RE-SoT (Switch): a reference pipeline is only state on deko3d (its
         * shaders exist from start-up), so it is built here at once. Queued, it
         * waited behind the one compiler thread's translations: "cold
         * reference waits: 265, 4273 ms" on the console, the 6-7 fps drops. */
        /* RE-SoT (Switch, run 26): nor is one whose only translated part is
         * its specialized fragment program: that program is small and nearly
         * always in the DKSH disk cache, so it is built here too. Deferred,
         * its draws ran the reference combiner (ps_main: 56 KB of code, 138
         * registers) until the job came up -- ~30 ms per full-screen quad,
         * the camera-change blur's 90-370 ms frames (console run 25 GPU-SLOW:
         * 14 reference draws while one new combiner variant compiled). */
        if (may_defer && s_ngc.async &&
            /* reWW: the same for a vertex program whose compiled code is in memory
             * (all of the game's, after prepare_switch.c): copying it is cheaper
             * than one interpreter draw (it waited behind the compiler thread
             * while its first frames drew vs_uber + ps_main). */
            ((key->translated_vs && ng_vertex_cold(key->translated_vs)) ||
             (key->specialized_ps && ng_fragment_cold(key->specialized_ps)))) {
#else
        if (may_defer && s_ngc.async) {
#endif
            SDL_SetAtomicInt(&p->state, NG_PSO_PENDING);
            SDL_LockMutex(s_ngc.lock);
            /* RE-SoT: prioritize reference pipelines so a cold translation
             * cannot leave geometry absent throughout shader optimization. */
            if (!key->translated_vs && !key->specialized_ps) {
                p->job_next=s_ngc.head; s_ngc.head=p;
                if(!s_ngc.tail) s_ngc.tail=p;
            } else {
                if (s_ngc.tail) s_ngc.tail->job_next = p; else s_ngc.head = p;
                s_ngc.tail = p;
            }
            /* RE-SoT: a signal could wake only the reserved worker for a translated job. */
            SDL_BroadcastCondition(s_ngc.cond);
            SDL_UnlockMutex(s_ngc.lock);
        } else {
            p->gpu = ng_pipeline_build(key, 0);
            SDL_SetAtomicInt(&p->state, p->gpu ? NG_PSO_READY : NG_PSO_FAILED);
        }
    }
    state = SDL_GetAtomicInt(&p->state);
    if (state == NG_PSO_PENDING) {
        if (may_defer) return NULL; /* RE-SoT: caller obtains a ready reference pipeline. */
        /* RE-SoT: cold reference completion is an event, not a 1 ms poll.
         * Release the queue mutex while sleeping so workers can publish and
         * take jobs. Recheck after locking to cover completion before wait. */
        SDL_LockMutex(s_ngc.lock);
        while (SDL_GetAtomicInt(&p->state) == NG_PSO_PENDING) {
            /* RE-SoT: a bounded diagnostic wait retains every guest draw;
             * it never times out the pipeline or substitutes blank frames. */
            if(!SDL_WaitConditionTimeout(s_ngc.cond,s_ngc.lock,5000) &&
               SDL_GetAtomicInt(&p->state) == NG_PSO_PENDING) {
                fprintf(stderr,"[HW native] still waiting for pipeline shader=%u directVS=%u specializedPS=%u\n",
                    p->key.shader,p->key.translated_vs!=NULL,p->key.specialized_ps!=NULL);
                fflush(stderr);
            }
        }
        SDL_UnlockMutex(s_ngc.lock);
        state = SDL_GetAtomicInt(&p->state);
    }
    /* RE-SoT: a pipeline the driver rejects is no longer fatal here. Mali
     * reports (GitHub #8, #9: Exynos 2100 Mali-G78, Helio G96 Mali-G57) end in
     * SIGABRT about a second after Start Game, the shape of this abort on the
     * first scene's pipelines. Guest draws retry their reference program and
     * are skipped only when that fails too (ng_flush_draws); host blits and
     * clears still require theirs. Logged once per failed key. */
    if (state == NG_PSO_FAILED) {
        if (!p->reported) {
            static int shown;
            p->reported = 1;
            if (shown++ < 32)
                fprintf(stderr, "[HW native] pipeline rejected by the driver: shader=%u directVS=%u specializedPS=%u format=%u\n",
                        p->key.shader, p->key.translated_vs != NULL, p->key.specialized_ps != NULL, (unsigned)p->key.format);
        }
        return NULL;
    }
    return p->gpu;
}

/* reT2T: one texture stage's part of the constants and its two bindings (ng_constants; ng_same_draw redoes changed stages alone). */
static void ng_constants_stage(NgSurface *s, HwPsConst *pc, SDL_GPUTextureSamplerBinding tex[8], uint32_t i)
{
    const Texture *t = &s_gpu.texs[i];
    uint32_t mode = (s_gpu.rc.stage_program >> (5*i))&31;
    if (s_gpu.rc_seen && !mode) {
        /* reT2T: a stage switched off (half of all). No program or key reads what its leftover settings say (resot_ps_drop_unread), so
         * they are not asked: always the same words, which also lets more draws share constants and bindings. */
        static const Texture none;
        pc->tscale[i][0] = pc->tscale[i][1] = 1; pc->tscale[i][2] = pc->tscale[i][3] = 0;
        tex[i].texture = s_ng.white; tex[i+4].texture = s_ng.white_cube;
        tex[i].sampler = tex[i+4].sampler = ng_sampler(&none);
        return;
    }
    hw_border_constants(pc, i, t); /* RE-SoT: same guest border as D3D11. */
    SDL_GPUTexture *image = NULL;
    NgDepth *map = s_gpu.rc_seen && mode == 2 && t->valid && !s_hw.batch_debug ? ng_shadow_map(t) : NULL; /* reT2T */
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    /* RE-WW: dependent AR/GB stages (15/16) sample a texture too. reT2T: and 6 (heat haze). */
    if (s_gpu.rc_seen && mode == 6 && i) {
        memcpy(pc->subr[2*i], t->bump, sizeof t->bump);   /* free: only mode 1 reads in place */
        static unsigned shown; static uint32_t last[7];
        const Texture *r = &s_gpu.texs[i-1];
        uint32_t now[7] = {r->color, r->filter>>28, r->width<<16|r->height, t->color, t->width<<16|t->height, t->bump[0], t->bump[2]};
        if (shown < 12 && memcmp(now, last, sizeof now)) {
            float m[4]; memcpy(m, t->bump, sizeof m); memcpy(last, now, sizeof now); shown++;
            fprintf(stderr, "[BUMP] stage %u: ripple format %02X signs %X %ux%u levels %u, picture %02X %ux%u, matrix %g %g %g %g\n", i,
                    r->color, r->filter>>28, r->width, r->height, r->levels, t->color, t->width, t->height, m[0], m[1], m[2], m[3]);
        }
    }
    if (map) s_ng_seen[3]++;
    if (s_gpu.rc_seen && resot_ps_dot_table(i, mode)) {   /* reT2T: a lamp on a bumpy surface (reww_ps_glsl.h) */
        static unsigned said;
        s_ng_seen[0]++;
        const Texture *n = &s_gpu.texs[1];
        uint32_t known = (s_gpu.rc.dot_mapping & 0xFF0) == 0x110 && (s_gpu.rc.stage_input & 0xFF0000) == 0x110000 && ((s_gpu.rc.stage_program >> 10) & 31) == 17;
        if (!(said >> known & 1)) {
            said |= 1u << known;
            fprintf(stderr, "[LAMP] %s: mapping %X inputs %X stages %X, table %02X %ux%u at %08X wrap %u %u, directions %02X %ux%u at %08X\n", known ? "lamps on bumpy surfaces" : "SETTINGS NOT DRAWN RIGHT",
                    s_gpu.rc.dot_mapping, s_gpu.rc.stage_input, s_gpu.rc.stage_program, t->color, t->width, t->height, t->offset, t->addr_u, t->addr_v, n->color, n->width, n->height, n->offset);
        }
    }
    if (map) image = map->image;
    else if ((s_gpu.rc_seen ? (mode >= 1 && mode <= 3) || (i && resot_ps_dependent(mode)) || (resot_ps_dot_table(i, mode) && ng_lamps_on()) : i == 0) && t->valid) {
        /* reWW: in place only where stage_uv is exact: a projective 2D read
         * (mode 1, or stage 0 without combiners), clamped both ways (no wrap or
         * mirror), no guest border drawn, not a shadow map or cube. */
        uint32_t au = t->addr_u < 6 ? t->addr_u : 3, av = t->addr_v < 6 ? t->addr_v : 3;
        /* ng_sampler: modes 0, 3, 4 and 5 all sample clamp-to-edge; a guest border
         * (4) is then blended by guest_border from the rectangle's own 0..1, as
         * with the copy. */
        static int addr3 = -1;   /* reWW diag: RESOT_INPLACE_ADDR3=0 keeps copies for clamp-to-edge (3) reads */
        if (addr3 < 0) { const char *e = getenv("RESOT_INPLACE_ADDR3"); addr3 = !(e && *e == '0'); }
        s_ng_inplace_ok = (s_gpu.rc_seen ? mode == 1 : 1) && !t->cube &&
                          au != 1 && au != 2 && av != 1 && av != 2 && !hw_shadow_receiver(t) &&
                          (addr3 || (au != 3 && av != 3));
        s_ng_inplace_dbg[0] = i; s_ng_inplace_dbg[1] = s_gpu.rc_seen ? mode : 99;
        s_ng_inplace_dbg[2] = t->addr_u; s_ng_inplace_dbg[3] = t->addr_v;
        s_ng_inplace_why = s_ng_inplace_ok ? 1 : !(s_gpu.rc_seen ? mode == 1 : 1) ? 2 :
                           !(au != 1 && au != 2 && av != 1 && av != 2) ? 3 : 5;
        s_ng_inplace.valid = 0; s_ng_inplace_target = s;
        image = ng_texture(i, s);
        s_ng_inplace_ok = 0; s_ng_inplace_why = 1; s_ng_inplace_target = NULL;
        if (s_ng_inplace.valid && image) {
            memcpy(pc->subr[2*i], s_ng_inplace.m, sizeof s_ng_inplace.m);
            pc->subr[2*i+1][0] = s_ng_inplace.h[0]; pc->subr[2*i+1][1] = s_ng_inplace.h[1];
            for (int c = 0; c < 2; c++) /* reWW: the rectangle's far limit, for reww_ps_glsl.h */
                pc->subr[2*i+1][2+c] = (s_ng_inplace.m[2+c] + s_ng_inplace.m[c]) - s_ng_inplace.h[c];
            pc->misc[1] |= 16u << i;
        }
        s_ng_inplace.valid = 0;
    }
#else
    if ((s_gpu.rc_seen ? mode >= 1 && mode <= 3 : i == 0) && t->valid) image = ng_texture(i, s);
#endif
    pc->tscale[i][0] = pc->tscale[i][1] = 1;
    if (t->valid && !tex_size_from_format(t->color)) {
        pc->tscale[i][0] = 1.0f/t->width; pc->tscale[i][1] = 1.0f/t->height;
    }
    pc->tscale[i][2] = image ? 1.0f : 0;
    pc->tscale[i][3] = image && t->cube ? 1.0f : 0;
    /* RE-SoT: RGB565 target alpha is implicit one, not the BGRA clear
     * alpha left by RGB-only casters. Clip only proven shadow receivers. */
    if(t->valid && (t->color==0x05 || t->color==0x11)) pc->misc[2]|=1u<<i;
    if(hw_shadow_receiver(t)) pc->misc[1]|=1u<<i;
    tex[i].texture = image && !t->cube ? image : s_ng.white;
    tex[i+4].texture = image && t->cube ? image : s_ng.white_cube;
    tex[i].sampler = tex[i+4].sampler = ng_sampler(t);
    if (map) { /* reT2T: resot_native_combiner.h RESOT_PS_DEPTHCMP */
        pc->tscale[i][0] = 1.0f/map->w; pc->tscale[i][1] = 1.0f/map->h;
        pc->subr[2*i][0] = t->color == 0x2C || t->color == 0x2D || t->color == 0x30 || t->color == 0x31 ? 1.0f/65535 : 1.0f/16777215;
        pc->misc[1] |= 0x100u << i;
        tex[i].sampler = ng_shadow_sampler();
    }
}
static void ng_constants(NgSurface *s, NgVsConst *vc, HwPsConst *pc, SDL_GPUTextureSamplerBinding tex[8])
{
    uint32_t i;
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    ++s_ng_feedback_draw; /* RE-WW: share one pre-draw copy across stages. */
#endif
    int main_view = s->w == 640 && s_gpu.clip_w == 640 && s_gpu.clip_h >= 448;
    /* reWW: no memset of vc/pc here: both callers (ng_draw, ng_draw_program_batch)
     * clear the whole NgDraw first (console run 2: 1.2% of the executor). */
    vc->vp[0] = 2.0f/s->w; vc->vp[1] = 2.0f/s->h; vc->vp[2] = 1.0f/hw_zmax_bits();
    vc->vp[3] = (float)hw_depthless_shadow(); /* RE-SoT: preserve depthless shadow casters on Vulkan/D3D12 too. */
    vc->pad[3] = vc->vp[3] > 0.5f ? 0.0f : 1e30f; /* reT2T: the limits of z, s_hw_hlsl_vs_common */
    vc->ws[0] = main_view && !s_hw.batch_full_width && !s_hw.native_wide ? 1.0f/s_hw.widen : 1;
    if (main_view && s_hw.batch_projected_screen) vc->ws[0] = s_hw.widen;
    if (main_view && s_hw.batch_projected_2d) vc->ws[0] = 1; /* RE-SoT: hw_classify_screen */
    vc->ws[1] = (float)s->w; vc->ws[2] = 1;
    if (main_view && s_hw.batch_hud) { vc->ws[0] = 1; vc->ws[3] = hw_hud_shift(); }
    uint32_t stages = s_gpu.rc_seen ? s_gpu.rc.control & 255u : 0;
    if (stages > 8) stages = 8; /* reT2T: only the stages in use, no shader or key reads the others (they stay 0) */
    for (i = 0; i < stages; i++) {
        pc->cw[i][0] = s_gpu.rc.color_icw[i]; pc->cw[i][1] = s_gpu.rc.alpha_icw[i];
        pc->cw[i][2] = s_gpu.rc.color_ocw[i]; pc->cw[i][3] = s_gpu.rc.alpha_ocw[i];
        hw_color4(s_gpu.rc.factor0[i], pc->fac0[i]); hw_color4(s_gpu.rc.factor1[i], pc->fac1[i]);
    }
    pc->ctl[0] = s_gpu.rc.control; pc->ctl[1] = s_gpu.rc.stage_program;
    pc->ctl[2] = s_gpu.rc.final0; pc->ctl[3] = s_gpu.rc.final1;
    pc->atest[0] = s_gpu.alpha_test; pc->atest[1] = s_gpu.alpha_func;
    pc->atest[2] = s_gpu.alpha_ref; pc->atest[3] = s_gpu.clip_plane_mode;
    hw_color4(s_gpu.rc.final_c0, pc->finc0); hw_color4(s_gpu.rc.final_c1, pc->finc1);
    hw_color4(s_gpu.fog_color, pc->fogc);
    { float r = pc->fogc[2]; pc->fogc[2] = pc->fogc[0]; pc->fogc[0] = r; }
    pc->misc[0] = (uint32_t)s_gpu.rc_seen;
    pc->misc[3] = (uint32_t)s_hw.batch_debug;
    for (i = 0; i < 4; i++) ng_constants_stage(s, pc, tex, i);
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    ng_dirty_add(s);   /* reWW: after this draw's reads (a copy above starts a new list) */
#endif
}
#if defined(__SWITCH__)
void RESOT_UploadHostToGPUBuffer(SDL_GPUCopyPass *pass, const void *data, const SDL_GPUBufferRegion *dst); /* sdl_gpu_deko3d.cpp */
void RESOT_UploadHostToGPURing(SDL_GPUCopyPass *pass, const void *data, const SDL_GPUBufferRegion *dst); /* reWW: no barrier before */
void RESOT_UploadHostToGPUMore(SDL_GPUCopyPass *pass, const void *data, const SDL_GPUBufferRegion *dst); /* reT2T: no barrier between those of one run */
bool RESOT_RingWrite(SDL_GPUCommandBuffer *c, SDL_GPUBuffer *b, Uint32 off, const void *data, Uint32 bytes); /* reWW */
void RESOT_RingRead(SDL_GPUCommandBuffer *c, SDL_GPUBuffer *b, Uint32 off, Uint32 bytes); /* reWW */
#endif
/* reT2T: whether what this entry stored is still there: its part has not come round again */
static inline int ng_res_live(const NvDirectResident *r) { return s_ng.res_generation-r->generation<s_ng.res_parts; }
static void ng_resident_init(void)
{
    const char *parts=getenv("RESOT_RES_PARTS"), *mb=getenv("RESOT_RES_MB");
    uint32_t vbytes=mb && atoi(mb)>0 && ((uint32_t)atoi(mb)<<20)<NG_RES_VB_BYTES ? (uint32_t)atoi(mb)<<20 : NG_RES_VB_BYTES;
    uint32_t ibytes=vbytes/(NG_RES_VB_BYTES/NG_RES_IB_BYTES);
    SDL_GPUBufferCreateInfo vb={SDL_GPU_BUFFERUSAGE_VERTEX,vbytes,0};
    SDL_GPUBufferCreateInfo ib={SDL_GPU_BUFFERUSAGE_INDEX,ibytes,0};
    SDL_GPUTransferBufferCreateInfo ti={SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,1u<<20,0};
    s_ng.res_vertices=SDL_CreateGPUBuffer(s_ng.device,&vb);
    s_ng.res_indices=SDL_CreateGPUBuffer(s_ng.device,&ib);
    s_ng.res_transfer=SDL_CreateGPUTransferBuffer(s_ng.device,&ti);
    s_ng.res_transfer_size=ti.size;
    s_ng.res_parts=parts && atoi(parts)>0 && atoi(parts)<=64 ? (uint32_t)atoi(parts) : NG_RES_PARTS;
    s_ng.res_vpart=(vbytes/s_ng.res_parts)&~127u; s_ng.res_ipart=(ibytes/s_ng.res_parts)&~127u;
    s_ng.res_generation=s_ng.res_parts;     /* its part is 0, and an entry's 0 ("never stored") is too old */
    if(!s_ng.res_vertices || !s_ng.res_indices || !s_ng.res_transfer) {
        fprintf(stderr,"[DIRECT] no resident buffers (%s): draws stay in the ring\n",SDL_GetError());
        s_ng.res_vertices=NULL;
    }
}
/* RE-SoT: the run's new resident geometry, before any of its draws. */
static void ng_resident_flush(void)
{
    SDL_GPUCopyPass *copy;
    uint8_t *mapped;
    if(!s_ng.res_upload_count) return;
    if(s_ng.res_upload_bytes>s_ng.res_transfer_size) {
        SDL_GPUTransferBufferCreateInfo ti={SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD,s_ng.res_transfer_size,0};
        SDL_GPUTransferBuffer *transfer;
        while(ti.size<s_ng.res_upload_bytes) ti.size*=2;
        transfer=SDL_CreateGPUTransferBuffer(s_ng.device,&ti);
        if(!transfer) ng_fail("grow resident staging");
        SDL_ReleaseGPUTransferBuffer(s_ng.device,s_ng.res_transfer);
        s_ng.res_transfer=transfer; s_ng.res_transfer_size=ti.size;
    }
#if defined(__SWITCH__)
    /* RE-SoT: staged straight from res_upload (RESOT_UploadHostToGPUBuffer). */
    copy=SDL_BeginGPUCopyPass(ng_cmd());
    for(uint32_t i=0;i<s_ng.res_upload_count;i++) {
        const NgResidentUpload *u=&s_ng.res_uploads[i];
        SDL_GPUBufferRegion dst={s_ng.res_vertices,u->vertex_offset,u->vertex_bytes};
        (i ? RESOT_UploadHostToGPUMore : RESOT_UploadHostToGPUBuffer)(copy,s_ng.res_upload+u->staged,&dst);
        dst.buffer=s_ng.res_indices; dst.offset=u->index_offset; dst.size=u->index_bytes;
        (i ? RESOT_UploadHostToGPUMore : RESOT_UploadHostToGPUBuffer)(copy,s_ng.res_upload+u->staged+u->vertex_bytes,&dst);
    }
    SDL_EndGPUCopyPass(copy);
    (void)mapped;
    if(0)
#endif
    {
    mapped=(uint8_t *)SDL_MapGPUTransferBuffer(s_ng.device,s_ng.res_transfer,true);
    if(!mapped) ng_fail("resident transfer mapping");
    memcpy(mapped,s_ng.res_upload,s_ng.res_upload_bytes);
    SDL_UnmapGPUTransferBuffer(s_ng.device,s_ng.res_transfer);
    copy=SDL_BeginGPUCopyPass(ng_cmd());
    for(uint32_t i=0;i<s_ng.res_upload_count;i++) {
        const NgResidentUpload *u=&s_ng.res_uploads[i];
        SDL_GPUTransferBufferLocation src={s_ng.res_transfer,u->staged};
        SDL_GPUBufferRegion dst={s_ng.res_vertices,u->vertex_offset,u->vertex_bytes};
        /* Only offset 0 can be read by a frame in flight (see ng_resident_reserve). */
        SDL_UploadToGPUBuffer(copy,&src,&dst,u->vertex_offset==0);
        src.offset=u->staged+u->vertex_bytes;
        dst.buffer=s_ng.res_indices; dst.offset=u->index_offset; dst.size=u->index_bytes;
        SDL_UploadToGPUBuffer(copy,&src,&dst,u->index_offset==0);
    }
    SDL_EndGPUCopyPass(copy);
    }
    s_ng.res_upload_count=s_ng.res_upload_bytes=0;
}
/* RE-SoT: collect a run of guest draws, upload its vertices once, then
 * keep a native render pass open across compatible draws. Per-draw transfer
 * buffers and copy/render barriers otherwise dominate the initial encoder. */
static void ng_flush_draws_body(void);
static void ng_flush_draws(void)
{
    NG_SECT_BEGIN(NG_SECT_FLUSH);
    ng_flush_draws_body();
    NG_SECT_END(NG_SECT_FLUSH);
}
/* RE-SoT: ends the open pass: queries end inside it and resolve outside it. */
#define NG_END_PASS() do { \
        if (x->query) { s_ng_visibility.api->end(s_ng.cmd,x->query->query); x->ended_queries[x->ended_count++] = x->query->query; x->query = NULL; } \
        SDL_EndGPURenderPass(x->pass); x->pass = NULL; x->last_color = x->last_depth = NULL; \
        while (x->ended_count) s_ng_visibility.api->resolve(s_ng.cmd,x->ended_queries[--x->ended_count]); \
    } while (0)
/* reWW: records one job's draws. Runs on the encoder thread, or on the executor
 * (a job not started yet, a flush). The pass stays open in `x` at the end. */
static void ng_encode_job(NgJob *j, NgEncCtx *x)
{
    SDL_GPUTransferBufferLocation src = {0};
    SDL_GPUBufferRegion dst = {0};
    SDL_GPUCopyPass *copy;
    const NgDraw *bound_textures = NULL;
    const NgDraw *bound_dynamic = NULL; /* RE-SoT: retain unchanged viewport/scissor/blend within a pass. */
    /* RE-SoT: expose every cold reference job before waiting for the first.
     * Resolve PSOs before upload/render encoding so compilation never leaves
     * an open guest render pass idle. Only job scheduling changes draw order. */
    SDL_GPUGraphicsPipeline *ready[NG_DRAW_QUEUE];
    uint8_t reference_draw[NG_DRAW_QUEUE] = {0};
    uint32_t next_event = 0, next_clear = 0;
    uint32_t i;
    void *mapped;
    uint32_t staged;
    s_ng.stat_flushes++;
    s_ng.last_cslot = s_ng.last_pslot = s_ng.last_fslot = -1; /* reWW: this job's own pools */
    if (x->ended_count > NG_VIS_EVENTS) NG_END_PASS();
    ng_boot_stage(8,"first guest queue flush begin"); /* RE-SoT */
    for (i = 0; i < j->queued_count; i++) {
        const NgPipelineKey *key = &j->queued[i].key;
        if (i && ready[i-1] && !reference_draw[i-1] && !memcmp(key,&j->queued[i-1].key,sizeof *key)) { ready[i] = ready[i-1]; continue; } /* reT2T */
        ready[i] = ng_pipeline_raw(key,1);
        if (!ready[i] && !s_ng_compact_pipelines && (key->translated_vs || key->specialized_ps)) {
            NgPipelineKey reference = *key;
            reference.translated_vs = NULL; reference.specialized_ps = NULL;
#if defined(__SWITCH__)
            /* RE-SoT: only the vertex program waits for its translation; the
             * specialized fragment program stays (built at once, see
             * ng_pipeline_body), never the reference combiner. */
            if (key->specialized_ps) {
                reference.specialized_ps = key->specialized_ps;
                ready[i] = ng_pipeline_raw(&reference,1);
                if (!ready[i]) reference.specialized_ps = NULL;
            }
            if (!ready[i])
#endif
            ready[i] = ng_pipeline_raw(&reference,1);
            reference_draw[i] = 1;
        }
    }
    for (i = 0; i < j->queued_count; i++) {
        if (!ready[i]) {
            NgPipelineKey reference = j->queued[i].key;
            Uint64 start = SDL_GetPerformanceCounter();
            if(!s_ng_compact_pipelines) {
                reference_draw[i] = (reference.translated_vs || reference.specialized_ps) != 0;
                reference.translated_vs = NULL; reference.specialized_ps = NULL;
            } /* RE-SoT: Mali waits for the original compact key, preserving all draw state. */
            ready[i] = ng_pipeline_raw(&reference,0);
            /* RE-SoT: the driver rejected the compact program; try the
             * reference one before giving the draw up (see ng_pipeline). */
            if (!ready[i] && (reference.translated_vs || reference.specialized_ps)) {
                reference.translated_vs = NULL; reference.specialized_ps = NULL;
                reference_draw[i] = 1;
                ready[i] = ng_pipeline_raw(&reference,0);
            }
            s_ng.pipeline_wait_ticks += SDL_GetPerformanceCounter()-start;
            s_ng.pipeline_waits++;
            if (!ready[i]) s_ng.rejected_draws++;
        }
    }
    /* RE-SoT: visibility transitions flush small runs very frequently in
     * retail. Cycling a full 16 MB staging allocation and GPU allocation
     * for each run creates hundreds of MB of transient buffers per frame.
     * Grow staging to the run size, then append to the GPU ring. A wrap
     * cycles its backing storage so queued/in-flight draws keep their data.
     * The run's indices (vs_uber draws) follow its vertices in staging. */
    ng_boot_stage(16,"first guest pipelines ready"); /* RE-SoT */
    staged = j->queued_bytes + j->queued_index_bytes;
    if (staged > s_ng.vertex_transfer_size) {
        SDL_GPUTransferBufferCreateInfo ti = {SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, s_ng.vertex_transfer_size, 0};
        SDL_GPUTransferBuffer *transfer;
        while (ti.size < staged) ti.size *= 2;
        transfer = SDL_CreateGPUTransferBuffer(s_ng.device,&ti);
        if (!transfer) ng_fail("grow vertex staging");
        SDL_ReleaseGPUTransferBuffer(s_ng.device,s_ng.vertex_transfer);
        s_ng.vertex_transfer = transfer; s_ng.vertex_transfer_size = ti.size;
    }
    /* RE-SoT: admission reserves space before queuing any draw, including
     * cached draws referring to older ranges. Never cycle underneath them. */
    if (j->vertex_offset + j->queued_bytes > HW_VB_BYTES ||
        j->index_offset + j->queued_index_bytes > HW_IB_BYTES) ng_fail("unreserved geometry ring wrap");
#if defined(__SWITCH__)
    if (staged) { /* RE-SoT: staged straight from the queue (RESOT_UploadHostToGPUBuffer). */
        SDL_GPUBufferRegion hd = {s_ng.vertices, j->vertex_offset, j->queued_bytes};
        /* reWW: written by the CPU into the ring when it can (RESOT_RingWrite);
         * otherwise copied with the ordered call (its barrier retires what the
         * command buffer being recorded still reads there). */
        int vcpu = j->queued_bytes &&
            RESOT_RingWrite(ng_cmd_raw(),s_ng.vertices,j->vertex_offset,j->queued_vertices,j->queued_bytes);
        int icpu = j->queued_index_bytes &&
            RESOT_RingWrite(ng_cmd_raw(),s_ng.indices,j->index_offset,j->queued_indices,j->queued_index_bytes);
        if ((j->queued_bytes && !vcpu) || (j->queued_index_bytes && !icpu)) {
        int host = s_ng_host_ring;
        if (x->pass) NG_END_PASS(); /* reWW */
        copy = SDL_BeginGPUCopyPass(ng_cmd_raw());
        /* reWW: appends need no full barrier before them (82 a frame in a WW
         * fight, 19 of them here). The first upload at offset 0 -- the ring's
         * start or a wrap, whose earlier contents in-flight draws may still
         * read -- keeps the ordered call; after its barrier the old lap is retired. */
        if (j->queued_bytes && !vcpu)
            (j->vertex_offset && !host ? RESOT_UploadHostToGPURing : RESOT_UploadHostToGPUBuffer)(copy,j->queued_vertices,&hd);
        if (j->queued_index_bytes && !icpu) {
            hd.buffer = s_ng.indices; hd.offset = j->index_offset; hd.size = j->queued_index_bytes;
            (j->index_offset && !host ? RESOT_UploadHostToGPURing : RESOT_UploadHostToGPUBuffer)(copy,j->queued_indices,&hd);
        }
        SDL_EndGPUCopyPass(copy);
        }
    }
    else
#endif
    if (staged) { /* RE-SoT: an all-cache-hit run needs no map/copy pass. */
    mapped = SDL_MapGPUTransferBuffer(s_ng.device,s_ng.vertex_transfer,true);
    if (!mapped) ng_fail("vertex transfer mapping");
    memcpy(mapped,j->queued_vertices,j->queued_bytes);
    if (j->queued_index_bytes)
        memcpy((uint8_t *)mapped+j->queued_bytes,j->queued_indices,j->queued_index_bytes);
    SDL_UnmapGPUTransferBuffer(s_ng.device,s_ng.vertex_transfer);
    if (x->pass) NG_END_PASS(); /* reWW */
    copy = SDL_BeginGPUCopyPass(ng_cmd_raw());
    src.transfer_buffer = s_ng.vertex_transfer; dst.buffer = s_ng.vertices; dst.size = j->queued_bytes;
    dst.offset = j->vertex_offset;
    /* RE-SoT: only the first run after wrapping needs fresh backing storage. */
    if (j->queued_bytes) SDL_UploadToGPUBuffer(copy,&src,&dst,j->vertex_offset == 0);
    if (j->queued_index_bytes) {
        src.offset = j->queued_bytes;
        dst.buffer = s_ng.indices; dst.size = j->queued_index_bytes; dst.offset = j->index_offset;
        SDL_UploadToGPUBuffer(copy,&src,&dst,j->index_offset == 0);
    }
    SDL_EndGPUCopyPass(copy);
    }
    if (j->resident && s_ng.res_upload_count) { /* RE-SoT: before any draw of this run reads it. */
        if (x->pass) NG_END_PASS(); /* reWW: so ng_cmd() inside finds nothing to finish */
        ng_resident_flush();
    }
    ng_boot_stage(32,"first guest geometry uploaded"); /* RE-SoT */
    if (j->vis_event_count) {
        /* RE-SoT: a segment starting inside a pass needs a query reset before
         * that pass: one per draw position where counting (re)starts. */
        int counting = s_ng_visibility.enabled;
        uint32_t need = 0, last = UINT32_MAX;
        for (i = 0; i < j->vis_event_count; i++) {
            const NgVisEvent *e = &j->vis_events[i];
            if (e->method == 0x17CC) counting = e->value != 0;
            if (counting && e->draw < j->queued_count && e->draw != last) { need++; last = e->draw; }
        }
        if (need > s_ng_visibility.spare_count) { /* reWW: resets are recorded between passes */
            if (x->pass) NG_END_PASS();
            if (!ng_vis_reserve(&s_ng_visibility,ng_cmd_raw(),need)) ng_fail("reserve native visibility queries");
        }
    }
    NG_SECT_BEGIN(NG_SECT_ENCODE); /* reWW diag: the per-draw encode loop */
    for (i = 0; i < j->queued_count; i++) {
        NgDraw *draw = &j->queued[i];
        SDL_GPUGraphicsPipeline *pipeline = ready[i]; /* RE-SoT: resolved before encoding. */
        SDL_GPUBufferBinding vb = {draw->resident?s_ng.res_vertices:s_ng.vertices,0}; /* RE-SoT: absolute ranges also address cached geometry. */
        uint32_t sampler_count = draw->key.shader >= 5 ? 1 : 8; /* RE-SoT */
        int new_samplers,reference_pipeline=reference_draw[i]; /* RE-SoT */
        /* RE-SoT: visibility methods between draws close the current segment,
         * which every report issued after that point counts. */
        while (next_event < j->vis_event_count && j->vis_events[next_event].draw == i) {
            const NgVisEvent *e = &j->vis_events[next_event++];
            if (x->query) { s_ng_visibility.api->end(s_ng.cmd,x->query->query); x->ended_queries[x->ended_count++] = x->query->query; x->query = NULL; }
            ng_visibility_apply(e->method,e->value,e->stamp);
        }
        if (!pipeline) continue; /* RE-SoT: no program the driver accepts (counted above). */
        s_ng.reference_draws+=reference_pipeline;
        /* RE-SoT: SDL 3.4.18's D3D12 descriptor writer checks only the
         * current index, not index+table size, against its 2048-sampler heap.
         * One-slot host blits followed by eight-slot guest draws can cross
         * that boundary. Bound each D3D12 submission to 1536 sampler
         * descriptors, preserving guest order without changing upstream SDL.
         * Descriptors are written only when the pipeline or the samplers
         * change, so draws that share them do not count; Vulkan has no limit. */
        new_samplers = !x->pass || x->last_color != draw->color || x->last_depth != draw->depth ||
            pipeline != x->bound_pipeline || !bound_textures || /* reWW: NULL at a job's first draw */
            memcmp(bound_textures->textures,draw->textures,sampler_count*sizeof draw->textures[0]);
        if (new_samplers && ng_sampler_budget(sampler_count)) {
            if (x->pass) NG_END_PASS();
            x->pass = NULL; x->last_color = x->last_depth = NULL;
            ng_submit_encoded();
        }
        /* RE-SoT: with no query reset ahead, the only legal place is between passes. */
        if (!x->pass || x->last_color != draw->color || x->last_depth != draw->depth ||
            (!x->query && s_ng_visibility.enabled && !s_ng_visibility.spare_count)) {
            SDL_GPUColorTargetInfo ct = {0};
            SDL_GPUDepthStencilTargetInfo ds = {0};
            if (x->pass) NG_END_PASS();
            ct.texture = draw->color; ct.load_op = SDL_GPU_LOADOP_LOAD; ct.store_op = SDL_GPU_STOREOP_STORE;
            ds.texture = draw->depth; ds.load_op = ds.stencil_load_op = SDL_GPU_LOADOP_LOAD;
            ds.store_op = ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
            /* RE-SoT: no separate pass for a waiting clear (reWW: taken by ng_job_make). */
            for (uint32_t k = next_clear; k < j->nclears && j->clears[k].draw <= i; k++) {
                if (j->clears[k].ct.texture != draw->color || j->clears[k].ds.texture != draw->depth) continue;
                ct = j->clears[k].ct; ds = j->clears[k].ds; next_clear = k+1;
                break;
            }
            x->query = ng_vis_prepare(&s_ng_visibility,ng_cmd_raw(),draw->pixel_scale);
            if (s_ng_visibility.failed) ng_fail("prepare native visibility query");
            x->pass = SDL_BeginGPURenderPass(ng_cmd_raw(),&ct,1,draw->depth ? &ds : NULL);
            if (!x->pass) ng_fail("draw render pass");
            s_ng.stat_passes++;
            if (x->query) s_ng_visibility.api->begin(s_ng.cmd,x->query->query);
            if (s_ng.indices) { /* RE-SoT: all-cache-hit runs have no new index bytes. */
                SDL_GPUBufferBinding ib = {s_ng.indices,0}; /* RE-SoT: cached and fresh indices share this generation. */
                SDL_BindGPUIndexBuffer(x->pass,&ib,SDL_GPU_INDEXELEMENTSIZE_16BIT);
                x->bound_ib = s_ng.indices;
            }
            x->last_color = draw->color; x->last_depth = draw->depth;
            x->bound_pipeline = NULL; bound_textures = NULL; bound_dynamic = NULL;
        }
        if (!x->query && s_ng_visibility.enabled) { /* RE-SoT: a new segment in the open pass, from a spare. */
            x->query = ng_vis_prepare(&s_ng_visibility,s_ng.cmd,draw->pixel_scale);
            if (!x->query) ng_fail("prepare native visibility query");
            s_ng_visibility.api->begin(s_ng.cmd,x->query->query);
        }
        if (pipeline != x->bound_pipeline) {
            SDL_BindGPUGraphicsPipeline(x->pass,pipeline);
            /* RE-SoT: SDL 3.4.18's D3D12 driver rebuilds its vertex view, with
             * the current pipeline's stride, only when buffer or offset changed.
             * Binding another offset first marks it without any driver call. */
            if (s_ng.active == 12) {
                SDL_GPUBufferBinding other = {s_ng.vertices,128};
                SDL_BindGPUVertexBuffers(x->pass,0,&other,1);
            }
            SDL_BindGPUVertexBuffers(x->pass,0,&vb,1);
            x->bound_vb = vb.buffer;
            x->bound_pipeline = pipeline; bound_textures = NULL;
        } else if (x->bound_vb != vb.buffer) { /* RE-SoT */
            SDL_BindGPUVertexBuffers(x->pass,0,&vb,1);
            x->bound_vb = vb.buffer;
        }
        if (draw->key.raw_streams) {
            /* RE-SoT (run 32): raw guest vertex streams (ng_raw_vertices), each
             * at its own place in this batch's vertices; the next converted
             * draw binds the ring again. */
            SDL_GPUBufferBinding rb[4];
            uint32_t k;
            for (k = 0; k < draw->key.raw_streams; k++) {
                /* reWW: a resident mesh's streams are absolute places in res_vertices */
                rb[k].buffer = draw->resident ? s_ng.res_vertices : s_ng.vertices;
                rb[k].offset = draw->resident ? draw->raw_off[k] : j->vertex_offset + draw->raw_off[k];
            }
            SDL_BindGPUVertexBuffers(x->pass,0,rb,draw->key.raw_streams);
            x->bound_vb = NULL;
        }
        if (draw->index_count) { /* RE-SoT */
            SDL_GPUBufferBinding ib = {draw->resident?s_ng.res_indices:s_ng.indices,0};
            if (x->bound_ib != ib.buffer) {
                SDL_BindGPUIndexBuffer(x->pass,&ib,SDL_GPU_INDEXELEMENTSIZE_16BIT);
                x->bound_ib = ib.buffer;
            }
        }
        if (!bound_dynamic || memcmp(&bound_dynamic->vp,&draw->vp,sizeof draw->vp))
            SDL_SetGPUViewport(x->pass,&draw->vp);
        if (!bound_dynamic || memcmp(&bound_dynamic->sc,&draw->sc,sizeof draw->sc))
            SDL_SetGPUScissor(x->pass,&draw->sc);
        if (!bound_dynamic || memcmp(&bound_dynamic->blend,&draw->blend,sizeof draw->blend))
            SDL_SetGPUBlendConstants(x->pass,draw->blend);
        if (draw->key.stencil) SDL_SetGPUStencilReference(x->pass,(Uint8)draw->stencil_ref); /* reT2T */
        bound_dynamic = draw;
        if (!bound_textures || memcmp(bound_textures->textures,draw->textures,sampler_count*sizeof draw->textures[0])) {
            SDL_BindGPUFragmentSamplers(x->pass,0,draw->textures,sampler_count);
            bound_textures = draw;
            s_ng.command_samplers += sampler_count;
        }
        /* RE-SoT: CPU-transformed vs_main reads only the 64-byte header,
         * not the translated-program register arrays following it. */
        if (!s_ng.vc_valid || memcmp(&s_ng.last_vc,&draw->vc,64)) {
            SDL_PushGPUVertexUniformData(s_ng.cmd,0,&draw->vc,64);
            memcpy(&s_ng.last_vc,&draw->vc,64); s_ng.vc_valid = 1;
        }
        if (!s_ng.pc_valid || s_ng.last_fslot != (int)draw->fslot) {
            SDL_PushGPUFragmentUniformData(s_ng.cmd,0,&j->fpool[draw->fslot],sizeof j->fpool[0]);
            s_ng.last_fslot = (int)draw->fslot; s_ng.pc_valid = 1;
        }
#if defined(__SWITCH__)
        {   /* reWW diag: RESOT_DRAW_LIST */
            extern int g_resot_draw_list; extern char g_resot_draw_label[256];
            if (g_resot_draw_list) {
                const HwPsConst *pc = &j->fpool[draw->fslot];
                int at = snprintf(g_resot_draw_label,sizeof g_resot_draw_label,"sh%u sp%d at%u/%x prog %x ctl %x fin %08X/%08X",
                    draw->key.shader,draw->key.specialized_ps != NULL,pc->atest[0],pc->atest[1],pc->ctl[1],pc->ctl[0],pc->ctl[2],pc->ctl[3]);
                for (uint32_t k = 0; k < (pc->ctl[0]&15) && k < 4 && at > 0 && at < 220; k++)
                    at += snprintf(g_resot_draw_label+at,sizeof g_resot_draw_label-at," |%08X %08X %08X %08X",pc->cw[k][0],pc->cw[k][1],pc->cw[k][2],pc->cw[k][3]);
            }
        }
#endif
        if (draw->index_count) {
            /* RE-SoT: vs_uber's constants (3 KB) and program, pushed when the
             * snapshot changes rather than for every draw. */
            {
                /* RE-SoT: a translated program reads only c[0..n-1]: push those
                 * (3 KB to uncached memory per draw was the largest copy left,
                 * console run 20). Interpreter pipelines read them all. */
                int full = reference_pipeline || !draw->key.translated_vs || !draw->key.translated_vs->shader;
                uint32_t clen = full || !draw->cbytes ? (uint32_t)sizeof j->cpool[0] : draw->cdense ? draw->cdense * 16u : draw->cbytes;
                if (s_ng.last_cslot != (int)draw->cslot || clen > s_ng.last_clen || (draw->cdense && s_ng.last_cfull != full)) {
                    const float *from = (const float *)j->cpool + 4 * (size_t)draw->cslot;
                    static float all[NV2A_VSH_CONSTANTS][4];
                    if (draw->cdense && full) { /* reT2T: the interpreter wants them in their registers; the program reads no others */
                        for (uint32_t k = 0; k < draw->cdense; k++) memcpy(all[draw->key.translated_vs->map[k]], from + 4 * k, 16);
                        from = all[0];
                    }
                    SDL_PushGPUVertexUniformData(s_ng.cmd,1,from,clen);
                    s_ng.last_cslot = (int)draw->cslot;
                    s_ng.last_clen = clen; s_ng.last_cfull = full;
                }
            }
            /* RE-SoT: ng_pipeline acquired the worker's ready publication;
             * shader is immutable after that point. Successful translations
             * consume constants only, so omit the interpreter program UBO. */
            if ((reference_pipeline || !draw->key.translated_vs || !draw->key.translated_vs->shader) &&
                s_ng.last_pslot != (int)draw->pslot) {
                SDL_PushGPUVertexUniformData(s_ng.cmd,2,draw->pslot == NG_PSLOT_OWN ? draw->key.translated_vs->words : j->ppool[draw->pslot][0],draw->pcount*16);
                s_ng.last_pslot = draw->pslot == NG_PSLOT_OWN ? -1 : (int)draw->pslot;
            }
#if defined(__SWITCH__)
            if (draw->reused_geometry && !draw->resident) { /* reWW: the ring must not be written there before this is drawn */
                RESOT_RingRead(s_ng.cmd,s_ng.vertices,draw->offset,draw->reused_bytes);
                RESOT_RingRead(s_ng.cmd,s_ng.indices,draw->first_index*2,draw->index_count*2);
            }
#endif
            SDL_DrawGPUIndexedPrimitives(x->pass,draw->index_count,1,
                draw->first_index+(draw->reused_geometry?0:j->index_offset/2),
                draw->key.raw_streams ? 0 : /* RE-SoT (run 32): bound at the streams' places */
                (Sint32)((draw->offset+(draw->reused_geometry?0:j->vertex_offset))/
                    (draw->key.vertex_stride ? draw->key.vertex_stride : (uint32_t)sizeof(HwVertex))),0); /* RE-SoT: absolute range. */
        } else
            SDL_DrawGPUPrimitives(x->pass,draw->count,1,(j->vertex_offset+draw->offset)/(uint32_t)sizeof(HwVertex),0); /* RE-SoT */
        ng_boot_stage(64,"first guest draw encoded"); /* RE-SoT */
    }
    NG_SECT_END(NG_SECT_ENCODE);
#if defined(__SWITCH__)
    if (staged && s_ng.cmd) { /* reWW: this run's own bytes: a submission in between gave its last draws another command buffer */
        RESOT_RingRead(s_ng.cmd,s_ng.vertices,j->vertex_offset,j->queued_bytes);
        RESOT_RingRead(s_ng.cmd,s_ng.indices,j->index_offset,j->queued_index_bytes);
    }
#endif
    /* Methods after the last draw: the segment still open counts for them. */
    if (x->query && next_event < j->vis_event_count) {
        s_ng_visibility.api->end(s_ng.cmd,x->query->query); x->ended_queries[x->ended_count++] = x->query->query; x->query = NULL;
    }
    while (next_event < j->vis_event_count) {
        const NgVisEvent *e = &j->vis_events[next_event++];
        ng_visibility_apply(e->method,e->value,e->stamp);
    }
}
static uint32_t s_ng_queue_serial = 1; /* reT2T: which run of the queue this is (ng_join, s_same.pc_serial) */
/* reT2T: fragment constants are made in the queue's next free place, and belong to it once kept. A flush in between
 * (a changed picture) goes on with another queue: then they are copied there. */
static HwPsConst *ng_pc_begin(void)
{
    HwPsConst *pc = &s_ng.fpool[s_ng.fcount];
    memset(pc, 0, sizeof *pc);
    return pc;
}
static uint32_t ng_pc_keep(const HwPsConst *pc)
{
    if (pc != &s_ng.fpool[s_ng.fcount]) s_ng.fpool[s_ng.fcount] = *pc;
    return s_ng.fcount++;
}
/* reWW: the queue as a job: its place in the rings, and the clears waiting on its
 * targets (taken here, on the executor, which owns the surfaces). */
static void ng_job_make(NgJob *j, int resident)
{
    uint32_t i;
    s_ng_queue_serial++;
    j->queued = s_ng.queued; j->queued_vertices = s_ng.queued_vertices; j->queued_indices = s_ng.queued_indices;
    j->cpool = s_ng.cpool; j->ppool = s_ng.ppool; j->fpool = s_ng.fpool; j->vis_events = s_ng.vis_events;
    j->queued_count = s_ng.queued_count; j->queued_bytes = s_ng.queued_bytes;
    j->queued_index_bytes = s_ng.queued_index_bytes; j->vis_event_count = s_ng.vis_event_count;
    j->resident = resident; j->nclears = 0;
    for (i = 0; i < j->queued_count; i++) {
        const NgDraw *d = &j->queued[i];
        NgPassClear *c;
        if (d->color == s_enc.kick_color && d->depth == s_enc.kick_depth) continue;
        s_enc.kick_color = d->color; s_enc.kick_depth = d->depth;
        if (j->nclears == NG_ENC_CLEARS) ng_fail("too many waiting clears");
        c = &j->clears[j->nclears];
        memset(c,0,sizeof *c);
        c->draw = i;
        c->ct.texture = d->color; c->ct.load_op = SDL_GPU_LOADOP_LOAD; c->ct.store_op = SDL_GPU_STOREOP_STORE;
        c->ds.texture = d->depth; c->ds.load_op = c->ds.stencil_load_op = SDL_GPU_LOADOP_LOAD;
        c->ds.store_op = c->ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
        ng_take_clears(&c->ct,&c->ds);
        if (c->ct.load_op == SDL_GPU_LOADOP_CLEAR || c->ds.load_op == SDL_GPU_LOADOP_CLEAR ||
            c->ds.stencil_load_op == SDL_GPU_LOADOP_CLEAR) j->nclears++;
    }
    /* RE-SoT: every supported vertex pitch divides HwVertex's 128 bytes. */
    j->vertex_offset = (s_ng.vertex_offset + sizeof(HwVertex)-1) & ~(uint32_t)(sizeof(HwVertex)-1);
    j->index_offset = s_ng.index_offset;
    s_ng.vertex_offset = j->vertex_offset + j->queued_bytes;
    s_ng.index_offset += j->queued_index_bytes;
#if defined(__SWITCH__)
    /* reWW: each run on a fresh 256-byte line (RESOT_RingWrite: the GPU may hold the
     * previous run's last line in its L2). Both ring sizes are multiples. */
    s_ng.vertex_offset = (s_ng.vertex_offset + 255u) & ~255u;
    s_ng.index_offset = (s_ng.index_offset + 255u) & ~255u;
#endif
    s_ng.queued_count = s_ng.queued_bytes = s_ng.queued_index_bytes = 0;
    s_ng.vis_event_count = 0;
    /* RE-SoT: pool slots are reused by the next run; force fresh snapshots. */
    s_ng.ccount = s_ng.pcount = s_ng.fcount = 0;
}
/* Holds s_enc.lock on entry and return; the job at head is nobody's. */
static void ng_enc_run_head(int worker)
{
    NgJob *j = &s_enc.jobs[s_enc.head%NG_ENC_SETS];
    s_enc.running = 1;
    SDL_UnlockMutex(s_enc.lock);
    ng_encode_job(j,&s_enc.ctx);
    SDL_LockMutex(s_enc.lock);
    s_enc.running = 0;
    if (worker) s_enc.n_worker++; else s_enc.n_inline++;
    __atomic_store_n(&s_enc.head,s_enc.head+1,__ATOMIC_RELEASE);
    SDL_BroadcastCondition(s_enc.done);
}
static int SDLCALL ng_enc_main(void *unused)
{
    (void)unused;
#if defined(__SWITCH__)
    { extern void resot_nx_thread_encoder(void); resot_nx_thread_encoder(); }
#endif
    SDL_LockMutex(s_enc.lock);
    for (;;) {
        while (!s_enc.quit && (s_enc.running || s_enc.head == __atomic_load_n(&s_enc.tail,__ATOMIC_RELAXED)))
            SDL_WaitCondition(s_enc.work,s_enc.lock);
        if (s_enc.quit) break;
#if defined(__SWITCH__)
        uint64_t t = ng_now();
        ng_enc_run_head(1);
        s_enc.busy_ticks += ng_now()-t;
#else
        ng_enc_run_head(1);
#endif
    }
    SDL_UnlockMutex(s_enc.lock);
    return 0;
}
/* Every job handed over is recorded when this returns. */
static void ng_enc_drain(void)
{
    if (!ng_enc_busy()) return;
    SDL_LockMutex(s_enc.lock);
    while (s_enc.head != s_enc.tail) {
        if (!s_enc.running) { ng_enc_run_head(0); continue; }
#if defined(__SWITCH__)
        uint64_t t = ng_now();
        SDL_WaitCondition(s_enc.done,s_enc.lock);
        s_enc.wait_ticks += ng_now()-t;
#else
        SDL_WaitCondition(s_enc.done,s_enc.lock);
#endif
        s_enc.n_wait++;
    }
    SDL_UnlockMutex(s_enc.lock);
}
static void ng_enc_sync(void)
{
    NgEncCtx *x = &s_enc.ctx;
    ng_enc_drain();
    if (x->pass) NG_END_PASS();
    s_enc.kick_color = s_enc.kick_depth = NULL;
}
static void ng_enc_start(void)
{
#if defined(__SWITCH__)
    const char *e = getenv("RESOT_ENCODER"), *b = getenv("RESOT_ENCODER_BATCH"), *ab = getenv("RESOT_ENCODER_AB");
    if (s_enc.lock || (e && *e == '0')) return;
    s_enc.batch = b ? (uint32_t)atoi(b) : 40;
    if (s_enc.batch < 8 || s_enc.batch > 512) s_enc.batch = 40;
    s_enc.ab = ab && *ab == '1';
    s_enc.lock = SDL_CreateMutex(); s_enc.work = SDL_CreateCondition(); s_enc.done = SDL_CreateCondition();
    if (!s_enc.lock || !s_enc.work || !s_enc.done) return;
    s_enc.thread = SDL_CreateThread(ng_enc_main,"reww-encoder",NULL);
    s_enc.allowed = s_enc.on = s_enc.thread != NULL;
    fprintf(stderr,"[ENCODER] %s: %u draws a job, %u sets\n",s_enc.on ? "on" : "no thread, off",s_enc.batch,NG_ENC_SETS);
#endif
}
static void ng_enc_stop(void)
{
    if (!s_enc.lock) return;
    ng_enc_sync();
    SDL_LockMutex(s_enc.lock);
    s_enc.quit = 1; s_enc.on = s_enc.allowed = 0;
    SDL_BroadcastCondition(s_enc.work);
    SDL_UnlockMutex(s_enc.lock);
    if (s_enc.thread) SDL_WaitThread(s_enc.thread,NULL);
    SDL_DestroyCondition(s_enc.work); SDL_DestroyCondition(s_enc.done); SDL_DestroyMutex(s_enc.lock);
    s_enc.thread = NULL; s_enc.work = s_enc.done = NULL; s_enc.lock = NULL;
}
/* After a queued draw: hand the queue over once it holds a batch. Never waits. */
static void ng_enc_kick(void)
{
    NgJob *j, *n;
    if (!s_enc.on || s_ng.queued_count < s_enc.batch) return;
    if (s_ng.res_upload_count) { ng_flush_draws(); return; } /* new resident geometry goes first */
    if (s_enc.tail - __atomic_load_n(&s_enc.head,__ATOMIC_ACQUIRE) > NG_ENC_SETS-2) {
        s_enc.n_full++;         /* no free set: the queue grows until one is, or a flush */
        return;
    }
    j = &s_enc.jobs[s_enc.tail%NG_ENC_SETS];
    s_enc.n_draws += s_ng.queued_count;
    ng_job_make(j,0);
    n = &s_enc.jobs[(s_enc.tail+1)%NG_ENC_SETS];
    s_ng.queued = n->queued; s_ng.queued_vertices = n->queued_vertices; s_ng.queued_indices = n->queued_indices;
    s_ng.cpool = n->cpool; s_ng.ppool = n->ppool; s_ng.fpool = n->fpool; s_ng.vis_events = s_enc.vis[(s_enc.tail+1)%NG_ENC_SETS];
    SDL_LockMutex(s_enc.lock);
    __atomic_store_n(&s_enc.tail,s_enc.tail+1,__ATOMIC_RELEASE);
    SDL_SignalCondition(s_enc.work);
    SDL_UnlockMutex(s_enc.lock);
}
static void ng_flush_draws_body(void)
{
    NgEncCtx *x = &s_enc.ctx;
    uint32_t i;
    ng_enc_drain();
    if (s_ng.queued_count) {
#if (defined(__ANDROID__) || defined(__SWITCH__))
        extern void resot_android_wait_foreground(void); /* RE-SoT: as ng_cmd() */
        resot_android_wait_foreground();
#endif
        ng_job_make(&s_enc.flush,1);
        ng_encode_job(&s_enc.flush,x);
        if (x->pass) NG_END_PASS();
    } else {
        if (x->pass) NG_END_PASS();
        for (i = 0; i < s_ng.vis_event_count; i++)
            ng_visibility_apply(s_ng.vis_events[i].method,s_ng.vis_events[i].value,s_ng.vis_events[i].stamp);
        s_ng.vis_event_count = 0;
    }
    s_enc.kick_color = s_enc.kick_depth = NULL;
}
static void ng_geometry_expire(void) /* what the geometry cache holds is stored afresh at its next use */
{
    if(++s_ng.geometry_generation==0) {
        resot_geometry_destroy(&s_ng.geometry); s_ng.geometry_generation=1;
    }
}
/* RE-SoT: flush all references before cycling either append ring. Cached
 * ranges survive submissions/frames, but never a storage generation change.
 * reWW: the ring is written in place by the CPU (RESOT_RingWrite), so "cycling" is starting again at 0 over the bytes of the last lap, and frames
 * in flight may still draw cached meshes from there. In a lap's last quarter everything drawn again is therefore stored afresh once: whatever the
 * frames around the wrap read then lies three quarters of a lap ahead of the writing. RESOT_RingRead is the guarantee behind it.
 * RESOT_RING_READS=0: without both; RESOT_TEST_RING_KB=<n> (a test): laps of n KB of vertices and n/8 KB of indices. */
static void ng_queue_reserve(uint32_t vertices,uint32_t indices)
{
    uint32_t vb=HW_VB_BYTES, ib=HW_IB_BYTES;
#if defined(__SWITCH__)
    static int reads=-1; static uint32_t test;
    if(reads<0) {
        const char *e=getenv("RESOT_RING_READS"), *t=getenv("RESOT_TEST_RING_KB");
        reads=!(e && *e=='0'); test=t?(uint32_t)strtoul(t,NULL,10)<<10:0;
        if(test>HW_VB_BYTES) test=0;
    }
    if(__builtin_expect(test!=0,0)) { vb=test; ib=test/8<HW_IB_BYTES?test/8:HW_IB_BYTES; }
#endif
    s_ng.queued_bytes=(s_ng.queued_bytes+127u)&~127u;
    if(s_ng.queued_count==NG_DRAW_QUEUE || s_ng.queued_bytes+vertices>HW_VB_BYTES ||
       s_ng.queued_index_bytes+indices>HW_IB_BYTES) ng_flush_draws();
    if(((s_ng.vertex_offset+127u)&~127u)+s_ng.queued_bytes+vertices>vb ||
       s_ng.index_offset+s_ng.queued_index_bytes+indices>ib) {
        ng_flush_draws();
        s_ng.vertex_offset=s_ng.index_offset=0;
        s_ng.geometry_late=0;
        ng_geometry_expire();
    }
#if defined(__SWITCH__)
    else if(!s_ng.geometry_late && reads && (s_ng.vertex_offset>vb/4*3 || s_ng.index_offset>ib/4*3)) {
        s_ng.geometry_late=1;
        ng_geometry_expire();
    }
#endif
}
static void ng_queue_alloc(void);
static void ng_draw_state(NgSurface *s, SDL_GPUTexture *depth, NgDraw *out);
static int ng_simple_combiner(void); /* RE-SoT: shared by GPU and CPU vertex paths. */
/* reWW diag: RESOT_FX_SKIP bits drop parts of the attack-trail effect (band hunt).
 * 1 = trail pieces into 8078D000 sampling a 640 screen; 2 = pieces into a 640
 * screen sampling 8078D000 640 wide; 4 = glow levels (<=160 wide, 8078D000..) added to a screen. */
static int ng_fx_skip(const NgSurface *s)
{
    static int m = -1;
    const Texture *t = &s_gpu.texs[0];
    uint32_t so, to;
    if (m < 0) { const char *e = getenv("RESOT_FX_SKIP"); m = e ? atoi(e) : 0; }
    if (!m || !t->valid || s->w != 640) return 0;
    so = s->offset & 0x0FFFFFFFu; to = t->offset & 0x0FFFFFFFu;
    if ((m & 1) && so == REWW_GLOW_BASE && to != REWW_GLOW_BASE && t->width == 640 && s_gpu.clip_w == 640) return 1;
    if ((m & 2) && so != REWW_GLOW_BASE && to == REWW_GLOW_BASE && t->width == 640) return 1;
    if ((m & 4) && so != REWW_GLOW_BASE && to >= REWW_GLOW_BASE && to < REWW_GLOW_END && t->width <= 160) return 1;
    return 0;
}
/* reWW diag: RESOT_GLOW_SNAP=1 copies the 640-wide 8078D000 host image at the frame's
 * first glow-level composite (a <=160-wide level drawn into a 640 screen), and the frame
 * dump writes that copy as -glow.bmp (what the composite really read). */
static SDL_GPUTexture *s_glow_snap; static uint32_t s_glow_snap_w, s_glow_snap_h, s_glow_snap_frame = ~0u;
static void ng_glow_snap(const NgSurface *s)
{
    static int on = -1;
    const Texture *t = &s_gpu.texs[0];
    uint32_t so, to, i;
    const NgSurface *g = NULL;
    if (on < 0) { const char *e = getenv("RESOT_GLOW_SNAP"); on = e && *e == '1'; }
    if (!on || !t->valid || s->w != 640 || s_glow_snap_frame == s_hw.frame) return;
    so = s->offset & 0x0FFFFFFFu; to = t->offset & 0x0FFFFFFFu;
    if (so == REWW_GLOW_BASE || to < REWW_GLOW_BASE || to >= REWW_GLOW_END || t->width > 160) return;
    for (i = 0; i < HW_MAX_SURFACES; i++) {
        const NgSurface *c = &s_ng.surfaces[i];
        if (c->color && (c->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE && c->w == 640) g = c;
    }
    if (!g) return;
    s_glow_snap_frame = s_hw.frame;
    glowev_add(0, "SNAP of %ux%u host %p pending %d", g->w, g->h, (void *)g->color, g->clear_pending);
    {
        uint32_t w = ng_px(g->w, g->sc), h = ng_py(g->h, g->sc);
        SDL_GPUTextureLocation from = {0}, tol = {0};
        SDL_GPUCopyPass *copy;
        ng_flush_draws();
        if (g->clear_pending) ng_settle_color((NgSurface *)g);
        if (!s_glow_snap || s_glow_snap_w != w || s_glow_snap_h != h) {
            if (s_glow_snap) SDL_ReleaseGPUTexture(s_ng.device, s_glow_snap);
            s_glow_snap = ng_image(w, h, 0, 1, SDL_GPU_TEXTUREUSAGE_SAMPLER, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
            s_glow_snap_w = w; s_glow_snap_h = h;
        }
        from.texture = g->color; tol.texture = s_glow_snap;
        copy = SDL_BeginGPUCopyPass(ng_cmd());
        if (!copy) ng_fail("glow snap"); s_ng_rt_copy_gen++; /* reWW: ng_dirty */
        SDL_CopyGPUTextureToTexture(copy, &from, &tol, w, h, 1, false);
        SDL_EndGPUCopyPass(copy);
    }
}
/* reT2T: the vertices of a draw at the end of the queue's */
static void ng_put_vertices(const HwVertex *vertices, uint32_t count)
{
    HwVertex *v = (HwVertex *)(s_ng.queued_vertices+s_ng.queued_bytes);
    memcpy(v,vertices,count*sizeof *v);
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    {   /* reWW (console run 15, glow band along the top at 80-90%): Xbox D3D nudges
         * pre-transformed 2D by 1/32 pixel (WW's glow levels: 0.031..80.031); the NV2A
         * snaps positions to a 1/16 grid, so at 1x the nudge never changes coverage.
         * Scaled, (e + 1/32) * f can pass a host pixel centre that e * f does not: at
         * about a third of the scale steps the first host row/column of a glow level
         * was left undrawn, kept an older picture, and the bloom stretched it over the
         * screen. Snap flat (w = 1) positions down to the 1/16 grid before scaling, as
         * the NV2A does. RESOT_SUBPIXEL_SNAP=0 = old. */
        static int snap = -1;
        if (snap < 0) { const char *e = getenv("RESOT_SUBPIXEL_SNAP"); snap = !(e && *e == '0'); }
        if (snap) {
            uint32_t k;
            for (k = 0; k < count; k++)
                if (fabsf(v[k].pos[3] - 1.0f) < 0.0001f) {
                    v[k].pos[0] = floorf(v[k].pos[0] * 16.0f) * 0.0625f;
                    v[k].pos[1] = floorf(v[k].pos[1] * 16.0f) * 0.0625f;
                }
        }
    }
#endif
    s_ng.queued_bytes += count*(uint32_t)sizeof *v;
}
/* reT2T: neighbouring draws of processor-made vertices with the same state in every respect are one draw. A line of
 * text is one Begin/End per letter, ~150 a frame in play and ~400 in the menu, and each cost what a mesh costs: target,
 * four texture lookups, constants, combiner, pipeline and a draw call. Compared by value: every register a draw reads
 * outside its vertices, so nothing has to be tracked. The one before must still be the queue's last draw, with no
 * visibility event since, and must not read a drawn picture (the next one could need its own copy of it). Triangles keep their order inside one draw, so the picture is the same. RESOT_JOIN_DRAWS=0
 * draws each on its own. */
static struct { uint32_t valid, serial, count, events, bytes; uint8_t state[1536]; } s_join;
static uint32_t ng_join_state(uint8_t *to)
{
    uint8_t *p = to;
#define SPAN(from, end) do { size_t n_ = (size_t)((const uint8_t *)(end) - (const uint8_t *)(from)); memcpy(p, (from), n_); p += n_; } while (0)
    const uint32_t w[10] = {s_gpu.prim, s_gpu.idx_count, s_hw.front_face, s_hw.cull_enable, s_hw.cull_face, (uint32_t)s_hw.batch_full_width,
                            (uint32_t)s_hw.batch_projected_screen, (uint32_t)s_hw.batch_hud, (uint32_t)s_hw.batch_projected_2d, (uint32_t)s_hw.batch_debug};
    memcpy(p, w, sizeof w); p += sizeof w;
    SPAN(&s_gpu.color_offset, &s_gpu.drawn_offset);     /* target, shadow compare, stencil */
    SPAN(&s_gpu.clip_x, &s_gpu.clear_color);
    SPAN(&s_gpu.blend_enable, &s_gpu.zpass_count);      /* blend, colour mask, pixel counting */
    SPAN(&s_gpu.texs[0], &s_gpu.xf_mode);               /* textures, combiners, clip planes, alpha test, fog */
    SPAN(&s_gpu.depth_test, &s_gpu + 1);                /* depth, polygon offset */
#undef SPAN
    return (uint32_t)(p - to);
}
static int ng_join(const HwVertex *vertices, uint32_t count)
{
    static int on = -1;
    static uint8_t now[sizeof s_join.state];
    uint32_t n, bytes = count*(uint32_t)sizeof(HwVertex);
    NgDraw *d;
    if (on < 0) {
        const char *e = getenv("RESOT_JOIN_DRAWS");
        on = !(e && *e == '0') && (size_t)((const uint8_t *)&s_gpu.xf_mode - (const uint8_t *)&s_gpu.texs[0]) < sizeof now - 512;
    }
    if (!on) return 0;
    n = ng_join_state(now);
    if (s_join.valid && s_join.serial == s_ng_queue_serial && s_ng.queued_count && s_join.count == s_ng.queued_count &&
        s_join.events == s_ng.vis_event_count && s_join.bytes == s_ng.queued_bytes &&
        ((s_ng.vertex_offset+127u)&~127u)+s_ng.queued_bytes+bytes <= HW_VB_BYTES && !memcmp(now,s_join.state,n)) {
        d = &s_ng.queued[s_ng.queued_count-1];
        ng_put_vertices(vertices,count);
        d->count += count;
        s_join.bytes = s_ng.queued_bytes;
        s_hw_stat_joined++;
        s_ng.guest_draws++; s_hw.draws++; s_hw.cpu_vsh_batches++; s_hw.tris += count/3;
        s_gpu.tris_drawn += count/3; s_gpu.xf_drawn += count/3;
        return 1;
    }
    {   /* RESOT_JOIN_LOG=1: what kept the last 2000 from joining: which test, and the first bytes that differ */
        static int log = -1; static uint32_t why[6], seen, where[8], many[8];
        if (log < 0) { const char *e = getenv("RESOT_JOIN_LOG"); log = e && *e == '1'; }
        if (log) {
            uint32_t w = !s_join.valid ? 0 : s_join.serial != s_ng_queue_serial ? 1 : !s_ng.queued_count || s_join.count != s_ng.queued_count ? 2 :
                         s_join.events != s_ng.vis_event_count ? 3 : s_join.bytes != s_ng.queued_bytes ? 4 : 5;
            why[w]++;
            if (w == 5) for (uint32_t k = 0; k < n; k++) if (now[k] != s_join.state[k]) {
                uint32_t q; k &= ~3u;
                for (q = 0; q < 8 && many[q] && where[q] != k; q++) {}
                if (q < 8) { where[q] = k; many[q]++; }
                break;
            }
            if (++seen >= 2000) {
                fprintf(stderr, "[JOIN] of %u: none open %u, other run %u, other draw between %u, visibility %u, bytes %u, state %u; first difference at", seen, why[0], why[1], why[2], why[3], why[4], why[5]);
                for (uint32_t q = 0; q < 8 && many[q]; q++) fprintf(stderr, " %u:%u", where[q], many[q]);
                fprintf(stderr, " (texs at %u)\n", (uint32_t)(40 + ((uint8_t *)&s_gpu.drawn_offset - (uint8_t *)&s_gpu.color_offset) + ((uint8_t *)&s_gpu.clear_color - (uint8_t *)&s_gpu.clip_x) + ((uint8_t *)&s_gpu.zpass_count - (uint8_t *)&s_gpu.blend_enable)));
                memset(why, 0, sizeof why); memset(many, 0, sizeof many); seen = 0;
            }
        }
    }
    memcpy(s_join.state,now,n);
    s_join.valid = 0;   /* until this draw is in the queue (ng_draw) */
    return 0;
}
static void ng_draw(const HwVertex *vertices, uint32_t count)
{
    ng_boot_stage(1,"first guest resources begin (CPU-transformed vertices)"); /* RE-SoT */
    if (ng_join(vertices,count)) return; /* reT2T */
    NgSurface *s = ng_surface();
    SDL_GPUTexture *depth;
    NgDraw draw = {0};
    uint32_t bytes = count*sizeof(HwVertex);
    if (!s) return;
    if (ng_fx_skip(s)) return; /* reWW diag */
    ng_glow_snap(s); /* reWW diag */
    { /* reWW diag: RESOT_GLOWPOS on the CPU-vertex path */
        static int gp = -2, gpn;
        if (gp == -2) { const char *e = getenv("RESOT_GLOWPOS"); gp = e ? atoi(e) : 0; }
        if (gp > 0 && gpn < gp && (s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE && s_gpu.clip_w < 640) {
            char buf[600]; int L; uint32_t k;
            gpn++;
            L = snprintf(buf, sizeof buf, "[GLOWPOS] cpu f%u n%u prim %u clip %u,%u %ux%u surf %ux%u sc %u t0 %08X %ux%u:",
                         s_hw.frame, count, s_gpu.prim, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                         s->w, s->h, s->sc, s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height);
            for (k = 0; k < count && k < 6; k++)
                L += snprintf(buf + L, sizeof buf - L, " (%.3f,%.3f w%.2f t%.4f,%.4f)", vertices[k].pos[0],
                              vertices[k].pos[1], vertices[k].pos[3], vertices[k].tex[0][0], vertices[k].tex[0][1]);
            fprintf(stderr, "%s\n", buf);
        }
    }
    if (bytes > HW_VB_BYTES) ng_fail("oversized vertex batch");
    ng_queue_alloc();
    /* RE-SoT: align after preceding compact program vertices. */
    ng_queue_reserve(bytes,0); /* RE-SoT: CPU fallback draws can also exhaust the shared rings. */
    depth = ng_depth(s);
    draw.pc = ng_pc_begin();
    ng_constants(s,&draw.vc,draw.pc,draw.textures);
    ng_boot_stage(4,"first guest textures/constants ready"); /* RE-SoT */
    ng_queue_reserve(bytes,0); /* RE-SoT: texture uploads may flush the preceding run. */
    ng_draw_state(s,depth,&draw);
    { int simple = ng_simple_combiner(); draw.key.shader = simple ? (simple == 2 ? 8 : 6) : 0; } /* RE-SoT: same fragment specialization on fallback vertices. */
    draw.key.specialized_ps=draw.key.shader==0 ? ng_specialized_ps(draw.pc) : ng_short_simple_ps(draw.pc); /* RE-SoT; reWW */
    s_ng.spec_ps_draws+=draw.key.specialized_ps!=0; /* RE-SoT */
    ng_fs_diag(&draw,count,"CPU-vertex"); /* RE-SoT: big hall diagnostic */
    { /* reWW: RESOT_MOVIE_DIAG=1: what the movie quad samples (tex0 640x480), once a second. */
        static int on=-1; static uint64_t last;
        if(on<0) { const char *e=getenv("RESOT_MOVIE_DIAG"); on=e && *e=='1'; }
        if(on && s_gpu.texs[0].valid && s_gpu.texs[0].width==640 && s_gpu.texs[0].height==480) {
            uint64_t now=GetTickCount();
            if(now-last>=1000) {
                const Texture *t=&s_gpu.texs[0]; const Texture *u=&s_gpu.texs[1];
                uint64_t sum=0; uint32_t nz=0;
                if(hw_mem_ok(t->offset,t->pitch*480u)) {
                    const uint8_t *px=(const uint8_t *)xbox_GetMemoryOffset()+t->offset;
                    for(uint32_t y=0;y<480;y+=16) for(uint32_t x=0;x<t->pitch;x+=37) { sum+=px[y*t->pitch+x]; nz+=px[y*t->pitch+x]!=0; }
                }
                last=now;
                fprintf(stderr,"[MOVIE] tex0 %08X fmt %02X pitch %u sample sum %llu nonzero %u; tex1 %ux%u fmt %02X valid %d; "
                        "rc control %08X final %08X/%08X stage %08X; blend %d alpha test %d; verts %u\n",
                        t->offset,t->color,t->pitch,(unsigned long long)sum,nz,u->width,u->height,u->color,u->valid,
                        s_gpu.rc.control,s_gpu.rc.final0,s_gpu.rc.final1,s_gpu.rc.stage_program,s_gpu.blend_enable,
                        s_gpu.alpha_test,count);
            }
        }
    }
    s_ng.guest_draws++; if (draw.key.shader >= 5) s_ng.simple_draws++;
    draw.offset = s_ng.queued_bytes; draw.count = count;
    ng_put_vertices(vertices,count);
    draw.fslot = ng_pc_keep(draw.pc);
    s_ng.queued[s_ng.queued_count++] = draw;
    ng_mark(s); s_hw.draws++; s_hw.cpu_vsh_batches++; s_hw.tris += count/3;
    s_join.serial = s_ng_queue_serial; s_join.count = s_ng.queued_count; /* reT2T: the next one may join it (ng_join) */
    s_join.events = s_ng.vis_event_count; s_join.bytes = s_ng.queued_bytes; s_join.valid = 1;
    for (uint32_t i = 0; i < 4; i++) /* one that reads a drawn picture may have to see what the draw before it left there */
        if (s_gpu.texs[i].valid && (s_gpu.rc_seen ? s_gpu.rc.stage_program >> (5*i) & 31u : !i) && ng_surface_may_hold(s_gpu.texs[i].offset)) s_join.valid = 0;
    s_gpu.tris_drawn += count/3; s_gpu.xf_drawn += count/3;
}
static void ng_queue_alloc(void)
{
    uint32_t i, n = 1;
    NgJob *c;
    if (s_ng.queued_vertices) return;
    ng_enc_start(); /* reWW */
    if (s_enc.on) n = NG_ENC_SETS;
    for (i = 0; i < n; i++) {
        NgJob *j = &s_enc.jobs[i];
        j->queued_vertices = (uint8_t *)malloc(HW_VB_BYTES);
        j->queued_indices = (uint8_t *)malloc(HW_IB_BYTES);
        j->queued = (NgDraw *)calloc(NG_DRAW_QUEUE,sizeof(NgDraw));
        j->cpool = calloc(NG_DRAW_QUEUE,sizeof *j->cpool);
        j->ppool = calloc(NG_DRAW_QUEUE,sizeof *j->ppool);
        j->fpool = calloc(NG_DRAW_QUEUE+1,sizeof *j->fpool);
        if (!j->queued_vertices || !j->queued_indices || !j->queued || !j->cpool || !j->ppool || !j->fpool) {
            if (!i) ng_fail("draw queue allocation");
            s_enc.on = s_enc.allowed = 0; /* one set is enough without the encoder thread */
            fprintf(stderr,"[ENCODER] no memory for its buffers: off\n");
            break;
        }
    }
    c = &s_enc.jobs[0]; /* nothing was handed over yet: tail is 0 */
    s_ng.queued = c->queued; s_ng.queued_vertices = c->queued_vertices; s_ng.queued_indices = c->queued_indices;
    s_ng.cpool = c->cpool; s_ng.ppool = c->ppool; s_ng.fpool = c->fpool;
    if (!s_ng.vis_events) s_ng.vis_events = s_enc.vis[0];
}
#if RESOT_RUNTIME_RETAIL
/* reWW (console run 7): a white disc beside a bush on the beach after the
 * shipwreck, while the halo counter stopped growing after the deck: some
 * additive, RGB-doubling quad (the halo's combiner output) misses
 * hw_retail_halo_material there. Log each distinct near miss once (24 at
 * most) with the fields the predicate tests, so a console log names it. */
static void ng_halo_near_miss(uint32_t w, uint32_t h, int depth, int querying)
{
    static uint64_t seen[24]; static unsigned n;
    const Texture *t = &s_gpu.texs[0];
    uint64_t k = 1469598103934665603ull; unsigned i;
    uint32_t f[] = { w, h, (uint32_t)depth, (uint32_t)querying, s_gpu.depth_test, s_gpu.depth_mask,
        s_gpu.depth_func, s_gpu.color_mask, s_gpu.alpha_test, s_gpu.blend_equation,
        (uint32_t)t->valid, (uint32_t)t->cube, t->color, t->width, t->height,
        s_gpu.rc.control, s_gpu.rc.stage_program, s_gpu.rc.color_icw[0], s_gpu.rc.alpha_icw[0],
        s_gpu.rc.alpha_ocw[0], s_gpu.rc.final0, s_gpu.rc.final1 };
    if (n >= 24) return;
    for (i = 0; i < sizeof f / sizeof f[0]; i++) k = (k ^ f[i]) * 1099511628211ull;
    for (i = 0; i < n; i++) if (seen[i] == k) return;
    seen[n++] = k;
    fprintf(stderr,"[HALO-MISS] %ux%u depth %u query %u ztest %u zmask %u zfunc %x cmask %x atest %u eq %x "
        "tex %u/%u fmt %x %ux%u rc %x/%x cicw %08x aicw %08x aocw %08x final %08x/%08x idx %u\n",
        f[0],f[1],f[2],f[3],f[4],f[5],f[6],f[7],f[8],f[9],f[10],f[11],f[12],f[13],f[14],
        f[15],f[16],f[17],f[18],f[19],f[20],f[21],(unsigned)s_gpu.idx_count);
}
#endif
/* reT2T: NV2A's stencil operations (OpenGL numbers) as SDL's. */
static uint32_t ng_stencil_op(uint32_t op)
{
    switch (op) {
    case 0: return SDL_GPU_STENCILOP_ZERO;
    case 0x1E01: return SDL_GPU_STENCILOP_REPLACE;
    case 0x1E02: return SDL_GPU_STENCILOP_INCREMENT_AND_CLAMP;
    case 0x1E03: return SDL_GPU_STENCILOP_DECREMENT_AND_CLAMP;
    case 0x150A: return SDL_GPU_STENCILOP_INVERT;
    case 0x8507: return SDL_GPU_STENCILOP_INCREMENT_AND_WRAP;
    case 0x8508: return SDL_GPU_STENCILOP_DECREMENT_AND_WRAP;
    default: return SDL_GPU_STENCILOP_KEEP; /* 0x1E00 */
    }
}
/* reT2T: the stencil test was never drawn. T2T has two material modes (0x000C4E10): 1 marks the pixels it draws (ALWAYS,
 * count up), 2 draws only on marked ones (reference 0 LESS than the count) and counts down; 0x0043B689..0x0043B71F draws a
 * see-through part of a figure like that, once in each mode. RESOT_STENCIL=0: as before. */
static void ng_stencil_state(NgPipelineKey *key, NgDraw *out)
{
    static int on = -1; static unsigned told;
    if (on < 0) { const char *e = getenv("RESOT_STENCIL"); on = !(e && *e == '0'); }
    s_ng_seen[1]++;
    if (told < 8) {
        told++;
        fprintf(stderr, "[STENCIL] f%u draw: write %X func %X ref %X mask %X ops %X %X %X | prim %u n %u mask %08X blend %u %X/%X z %u/%X/%u t0 %08X %ux%u ctl %08X clear %08X%s\n", s_hw.frame,
                s_gpu.st[0], s_gpu.st[1], s_gpu.st[2], s_gpu.st[3], s_gpu.st[4], s_gpu.st[5], s_gpu.st[6], s_gpu.prim, s_gpu.idx_count, s_gpu.color_mask, s_gpu.blend_enable,
                s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask, s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height,
                s_gpu.rc.control, s_gpu.zstencil_clear, on ? "" : " (off)");
    }
    if (!on) return;
    key->stencil = 1u | (s_gpu.st[1] & 7) << 1 | ng_stencil_op(s_gpu.st[4]) << 4 | ng_stencil_op(s_gpu.st[5]) << 8 | ng_stencil_op(s_gpu.st[6]) << 12;
    key->stencil_masks = (s_gpu.st[3] & 255) | (s_gpu.st[0] & 255) << 8;
    out->stencil_ref = s_gpu.st[2] & 255;
}
/* RE-SoT: pipeline key, viewport and scissor of a guest draw (both kinds). */
static void ng_draw_state(NgSurface *s, SDL_GPUTexture *depth, NgDraw *out)
{
    NgPipelineKey key = {0};
    SDL_GPUViewport vp;
    SDL_Rect sc;
    key.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    key.mask = ((s_gpu.color_mask&0x10000) ? 1:0) | ((s_gpu.color_mask&0x100) ? 2:0) |
               ((s_gpu.color_mask&1) ? 4:0) | ((s_gpu.color_mask&0x1000000) ? 8:0);
    if (s->zonly) key.mask = 0; /* reT2T: there is no colour target */
    key.blend = s_gpu.blend_enable && !(s_gpu.blend_sfactor == 1 && s_gpu.blend_dfactor == 0);
    key.src = s_gpu.blend_sfactor; key.dst = s_gpu.blend_dfactor; key.op = s_gpu.blend_equation;
    key.depth = depth ? 2 | (s_gpu.depth_test ? 1 : 0) : 0;
    key.write = depth && s_gpu.depth_test && s_gpu.depth_mask;
    key.cmp = s_gpu.depth_func;
    if (depth && s_gpu.depth_test && s_gpu.poly_fill && (s_gpu.poly_scale != 0.0f || s_gpu.poly_bias != 0.0f) &&
        s_gpu.poly_scale == s_gpu.poly_scale && s_gpu.poly_bias == s_gpu.poly_bias) {
        key.poly_scale = s_gpu.poly_scale; key.poly_bias = s_gpu.poly_bias; /* RE-SoT (run 32) */
        s_ng.poly_offset_draws++;
    }
    if (s_gpu.st_test && depth) ng_stencil_state(&key, out); /* reT2T */
    float halo_max_depth = 1.0f;
    key.ccw = s_hw.front_face == 0x901;
    key.cull = s_hw.cull_enable && !s_hw.nocull ? s_hw.cull_face == 0x404 ? 2 : s_hw.cull_face == 0x405 ? 1 : 0 : 0;
#if RESOT_RUNTIME_RETAIL
    /* RE-SoT: user-requested foreground occlusion of retail light halos.
     * retail-light-query.txt identifies this final additive material after
     * the ALWAYS/LEQUAL query pair. The guest deliberately submits ALWAYS
     * for the large halo, making it cover foreground objects even when its
     * centre's visibility ratio is correct. Apply scene depth only to this
     * material's final quad; never change visibility probes or their counts,
     * particles, alpha writes, HUD, or fullscreen effect consumers. This is
     * an intentional halo presentation correction, not Xbox behavior inferred
     * from the demo. No texture heap address is used as material identity. */
    /* RE-SoT: already-LEQUAL and batched final halos still need attenuation;
     * their query probes remain excluded by the shared retail predicate. */
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    {   /* reWW diag (console run 11: the mast lantern's halo cycles cyan/purple/blue/white):
         * RESOT_HALO_LOG=1 logs additive (ONE/ONE) quads with a 64x64 or 128x128 texture:
         * their constant colour c0 before any correction, texture, combiner inputs, and
         * whether the halo material matched. Distinct ones, at most 300 lines. */
        static int on = -1; static unsigned n; static uint64_t seen[256]; static unsigned nseen;
        if (on < 0) { const char *e = getenv("RESOT_HALO_LOG"); on = e && *e == '1'; }
        if (on && n < 300 && s_gpu.prim == NV_PRIM_QUADS && s_gpu.blend_enable && s_gpu.blend_sfactor == 1 &&
            s_gpu.blend_dfactor == 1 && s_gpu.texs[0].valid &&
            ((s_gpu.texs[0].width == 64 && s_gpu.texs[0].height == 64) || (s_gpu.texs[0].width == 128 && s_gpu.texs[0].height == 128))) {
            const float *c = out->pc->fac0[0];
            int matched = hw_retail_halo(s->w,s->h,depth != NULL,s_ng.vis_queue_enabled);
            uint64_t sig = ((uint64_t)(uint32_t)(c[0] * 15.0f) << 40) ^ ((uint64_t)(uint32_t)(c[1] * 15.0f) << 32) ^
                           ((uint64_t)(uint32_t)(c[2] * 15.0f) << 24) ^ dma_resolve(s_gpu.texs[0].offset) ^
                           ((uint64_t)matched << 60) ^ ((uint64_t)(s_hw.frame / 60u) << 48);
            unsigned j;
            for (j = 0; j < nseen && seen[j] != sig; j++) {}
            if (j == nseen) {
                seen[nseen++ & 255] = sig; if (nseen > 256) nseen = 256;
                n++;
                fprintf(stderr, "[HALO] f%u c0 %.3f %.3f %.3f %.3f tex %08X %ux%u f%x halo %d icw %08X/%08X ocw %08X idx %u depth %d func %x\n",
                    s_hw.frame, c[0], c[1], c[2], c[3], dma_resolve(s_gpu.texs[0].offset), s_gpu.texs[0].width,
                    s_gpu.texs[0].height, s_gpu.texs[0].color, matched, s_gpu.rc.color_icw[0], s_gpu.rc.alpha_icw[0],
                    s_gpu.rc.color_ocw[0], s_gpu.idx_count, depth != NULL, s_gpu.depth_func);
            }
        }
    }
#endif
    if (hw_retail_halo(s->w,s->h,depth != NULL,s_ng.vis_queue_enabled)) {
        key.cmp = 0x203; s_ng.flare_depth_draws++;
        halo_max_depth = hw_halo_max_depth(); /* RE-SoT: same as D3D11. */
        /* RE-SoT: the captured DXT1 image has a soft star-shaped falloff.
         * This material doubles RGB (OCW 0x00010C00) before ONE/ONE and
         * the bloom chain, clipping that falloff into a white disc. Keep
         * its original image and visibility modulation, but reduce only
         * this final halo's emission (net 0.5x texture RGB). This is a
         * presentation adjustment, not a general combiner correction. */
        hw_halo_emission(out->pc->fac0[0]);
    }
    else if (hw_retail_halo_probe(s->w,s->h,depth != NULL,s_ng.vis_queue_enabled))
        halo_max_depth = hw_halo_max_depth(); /* RE-SoT: same as D3D11. */
    else if (s_gpu.blend_enable && s_gpu.blend_sfactor == 1 && s_gpu.blend_dfactor == 1 &&
             s_gpu.prim == NV_PRIM_QUADS && s_gpu.rc.color_ocw[0] == 0x00010C00)
        ng_halo_near_miss(s->w,s->h,depth != NULL,s_ng.vis_queue_enabled); /* reWW: console run 7 */
#endif
    vp.x = vp.y = 0; vp.w = (float)ng_px(s->w,s->sc); vp.h = (float)ng_py(s->h,s->sc); vp.min_depth = 0; vp.max_depth = halo_max_depth;
    ng_scissor_rect(s, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_x+s_gpu.clip_w, s_gpu.clip_y+s_gpu.clip_h, &sc); /* reWW */
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    { /* reWW diag (console run 8, left-edge light): RESOT_GLOW_LOG=1 logs each distinct
       * draw into or sampling WW's glow target 8078D000 (clip, target, textures). */
        static int on = -1; static unsigned n; static uint64_t seen[96]; static unsigned nseen;
        if (on < 0) { const char *e = getenv("RESOT_GLOW_LOG"); on = e && *e == '1'; }
        if (on && n < 96) {
            int into = (s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE, from = 0, k;
            for (k = 0; k < 4; k++)
                if (s_gpu.texs[k].valid && (dma_resolve(s_gpu.texs[k].offset) & 0x0FFFFFF0u) >= REWW_GLOW_BASE &&
                    (dma_resolve(s_gpu.texs[k].offset) & 0x0FFFFFFFu) < REWW_GLOW_END) from |= 1 << k;
            if (into || from) {
                uint64_t sig = ((uint64_t)s_gpu.clip_x << 52) ^ ((uint64_t)s_gpu.clip_y << 40) ^ ((uint64_t)s_gpu.clip_w << 28) ^
                    ((uint64_t)s_gpu.clip_h << 16) ^ ((uint64_t)from << 12) ^ (s->offset & 0xFFFu) ^ ((uint64_t)s->w << 4) ^
                    ((uint64_t)s_gpu.texs[0].width * 7919u) ^ ((uint64_t)s_gpu.texs[0].offset << 20) ^ ((uint64_t)s_gpu.prim << 60);
                unsigned j;
                for (j = 0; j < nseen && seen[j] != sig; j++) {}
                if (j == nseen) {
                    if (nseen < 96) seen[nseen++] = sig;
                    n++;
                    fprintf(stderr, "[GLOWLOG] f%u into %08X %ux%u sc %u clip %u,%u %ux%u prim %u idx %u blend %d %x/%x",
                        s_hw.frame, s->offset, s->w, s->h, s->sc, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                        s_gpu.prim, s_gpu.idx_count, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor);
                    for (k = 0; k < 4; k++) if (s_gpu.texs[k].valid)
                        fprintf(stderr, " | t%d %08X %ux%u p%u f%x a%u/%u", k, dma_resolve(s_gpu.texs[k].offset),
                            s_gpu.texs[k].width, s_gpu.texs[k].height, s_gpu.texs[k].pitch, s_gpu.texs[k].color,
                            s_gpu.texs[k].addr_u, s_gpu.texs[k].addr_v);
                    fprintf(stderr, "\n");
                }
            }
        }
    }
#endif
    out->key = key; out->vp = vp; out->sc = sc;
    out->color = s->color; out->depth = depth;
    hw_color4(s_gpu.blend_color,(float *)&out->blend);
    out->pixel_scale = ((double)ng_px(s->w,s->sc)/s->w)*ng_py(s->h,s->sc)/s->h;
}

/* RE-SoT: demo evidence (demo-hud-after-err.txt and
 * hourglass-ftrace-visible2.txt) has the same exact one-stage states as
 * retail: 08040000/18140000 -> 00010C00/00000C00, final 130C0300/00001C80.
 * Enable the state whitelist for both checked XBEs; never infer an address
 * or accept additional combiner states from the other target. A switch
 * permits same-build A/B tests at identical resolution and pacing. */
static int ng_simple_combiner(void)
{
#if RESOT_RUNTIME_RETAIL || RESOT_RUNTIME_DEMO
    static int enabled = -1;
    if (enabled < 0) { const char *e = getenv("RESOT_NATIVE_SIMPLE"); enabled = !(e && *e == '0'); }
    int eligible = enabled && !s_ng_compat && !s_hw.batch_debug && s_ng.simple_ps && s_ng.simple_alpha_ps && s_gpu.rc_seen && resot_native_simple(
        s_gpu.rc.control,s_gpu.rc.stage_program,s_gpu.rc.color_icw[0],s_gpu.rc.alpha_icw[0],
        s_gpu.rc.color_ocw[0],s_gpu.rc.alpha_ocw[0],s_gpu.rc.final0,s_gpu.rc.final1,
        s_gpu.alpha_test,s_gpu.alpha_func,s_gpu.texs[0].cube);
    return eligible ? (s_gpu.alpha_test && s_gpu.alpha_func != 0x207 ? 2 : 1) : 0;
#else
    return 0;
#endif
}

/* RE-SoT: describe exactly the raw inputs consumed by fetch_attr. This is
 * target-independent NV2A state, not an inferred mesh identity or address.
 * Inline payloads retain the original path; sparse/oversized ranges bypass. */
#if defined(__SWITCH__)
/* RE-SoT (run 35): RESOT_GEOMETRY_FULL_EVERY (default 8, 1 = every draw). */
static uint32_t ng_geometry_full_every(void)
{
    static uint32_t every;
    if(!every) {
        const char *e=getenv("RESOT_GEOMETRY_FULL_EVERY");
        every=e && atoi(e)>0 ? (uint32_t)atoi(e) : 8;
        fprintf(stderr,"[HW native] geometry cache: full compare every %u frames, probes between\n",every);
    }
    return every;
}
#endif
static ResotGeometryEntry *ng_geometry_find(const uint8_t *inputs,uint32_t ninputs,uint32_t stride,
                                           const NvDirectDraw *direct,ResotGeometryKey *key)
{
    uint32_t lo=65535,hi=0,n=s_gpu.idx_count;
    if(!s_ng.geometry_enabled || s_gpu.inline_active || ninputs>8) return NULL;
    memset(key,0,sizeof *key);
    key->primitive=s_gpu.prim; key->inputs=ninputs; key->stride=stride; key->indices=n;
    /* RE-SoT: a direct record's range was taken from these same indices when it
     * was made (nv2a_direct_prepare): no walk per draw. */
    if(direct && direct->count==n) { lo=direct->lo; hi=direct->hi; }
    else for(uint32_t i=0;i<n;i++) { if(s_gpu.idx[i]<lo) lo=s_gpu.idx[i]; if(s_gpu.idx[i]>hi) hi=s_gpu.idx[i]; }
    for(uint32_t i=0;i<ninputs;i++) {
        const VertexAttr *at=&s_gpu.attr[inputs[i]];
        key->attributes[i][0]=inputs[i];
        memcpy(&key->attributes[i][1],at,sizeof *at);
        if(!at->offset || !at->stride || !at->size) {
            memcpy(key->current[i],s_gpu.imm_attr[inputs[i]],16);
        } else {
            uint32_t components=at->size<4?at->size:4;
            uint32_t bytes=at->type==0 || at->type==6?4:at->type==4?components:
                at->type==1 || at->type==5?components*2:components*4;
            uint64_t first=(uint64_t)at->offset+(uint64_t)lo*at->stride;
            uint64_t span=(uint64_t)(hi-lo)*at->stride+bytes;
            if(first>UINT32_MAX || span>RESOT_GEOMETRY_MAX_SOURCE ||
               !hw_mem_ok((uint32_t)first,(uint32_t)span) ||
               !resot_geometry_span(key,(uint32_t)first,(uint32_t)span)) return NULL;
        }
    }
    if(!resot_geometry_source_bytes(key)) return NULL;
    return resot_geometry_slot(&s_ng.geometry,key,s_gpu.idx);
}

/* RE-SoT: the same key the ring cache builds, from a range known in advance. */
static int ng_resident_key(const uint8_t *inputs,uint32_t ninputs,uint32_t stride,uint32_t lo,uint32_t hi,
                           ResotGeometryKey *key)
{
    memset(key,0,sizeof *key);
    key->primitive=s_gpu.prim; key->inputs=ninputs; key->stride=stride; key->indices=s_gpu.idx_count;
    for(uint32_t i=0;i<ninputs;i++) {
        const VertexAttr *at=&s_gpu.attr[inputs[i]];
        key->attributes[i][0]=inputs[i];
        memcpy(&key->attributes[i][1],at,sizeof *at);
        if(!at->offset || !at->stride || !at->size) {
            memcpy(key->current[i],s_gpu.imm_attr[inputs[i]],16);
        } else {
            uint32_t components=at->size<4?at->size:4;
            uint32_t bytes=at->type==0 || at->type==6?4:at->type==4?components:
                at->type==1 || at->type==5?components*2:components*4;
            uint64_t first=(uint64_t)at->offset+(uint64_t)lo*at->stride;
            uint64_t span=(uint64_t)(hi-lo)*at->stride+bytes;
            if(first>UINT32_MAX || span>RESOT_GEOMETRY_MAX_SOURCE ||
               !hw_mem_ok((uint32_t)first,(uint32_t)span) ||
               !resot_geometry_span(key,(uint32_t)first,(uint32_t)span)) return 0;
        }
    }
    return 1;
}
/* RE-SoT: the entry still describes the guest's bytes. Every byte is compared:
 * the title owns the vertices and nothing here can see it write them. */
/* RE-SoT: presented frames, for ng_resident_valid. */
static uint32_t s_ng_frame_id=1;
static uint32_t direct_resident_evict(uint32_t now, uint32_t age); /* nv2a_direct.inc */
/* RE-SoT: NV_DIRECT_SOURCE_BUDGET, or RESOT_RESIDENT_MB (tests of the eviction). */
static uint32_t ng_resident_budget(void)
{
    static uint32_t budget;
    if (!budget) {
        const char *e = getenv("RESOT_RESIDENT_MB");
        budget = e && atoi(e) > 0 ? (uint32_t)atoi(e) << 20 : NV_DIRECT_SOURCE_BUDGET;
    }
    return budget;
}
#if defined(__SWITCH__)
/* reWW (perf, console run 4 profile): the probes compared 64-byte windows of the
 * guest's vertices with the same windows of the kept copy, two scattered cache
 * misses each (ng_resident_valid: memcmp's largest caller, ~6% of the executor's
 * busy time). The copy's windows are hashed when it is taken; a probe hashes the
 * guest's window alone. The full byte-for-byte compare every
 * RESOT_RESIDENT_FULL_EVERY frames is unchanged. RESOT_RESIDENT_PROBE_HASH=0 = old. */
static int ng_res_probe_hash_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_RESIDENT_PROBE_HASH"); on = !(e && *e == '0'); }
    return on;
}
#if defined(__ARM_FEATURE_CRC32)
/* reWW (perf): CRC32C lanes (__crc32cd: one instruction, 1 a cycle on the A57)
 * in place of the multiply chains below (a 64-bit mul there issues once every
 * 3 cycles and the window's chain was serial). Console run 6 fight: ng_res_full_hash
 * 3.1% of the executor, two thirds of it the chain. Both sides of every compare --
 * the copy's hashes when it is stored, the guest's at the check -- use these, so
 * only the speed changes. Four lanes of 32 bits: a change inside one lane is
 * missed with odds 2^-32, and the full compare every 16 frames still runs. */
static inline uint64_t ng_res_crc_lanes(const uint8_t *p, uint32_t n)
{
    uint32_t a = 0x9E3779B9u ^ n, b = 0x85EBCA6Bu, c = 0xC2B2AE35u, d = 0x27D4EB2Fu, i = 0;
    uint64_t w0, w1, w2, w3;
    for (; i + 32 <= n; i += 32) {
        __builtin_prefetch(p + i + 256);
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = __crc32cd(a, w0); b = __crc32cd(b, w1); c = __crc32cd(c, w2); d = __crc32cd(d, w3);
    }
    for (; i + 8 <= n; i += 8) { memcpy(&w0, p + i, 8); a = __crc32cd(a, w0); }
    for (; i < n; i++) b = __crc32cb(b, p[i]);
    return ((((uint64_t)a << 32) | b) ^ ((((uint64_t)c << 32) | d) * 0x9E3779B97F4A7C15ull)) + n;
}
static inline uint64_t ng_res_window_hash(const uint8_t *p, uint32_t n) { return ng_res_crc_lanes(p, n); }
#else
static inline uint64_t ng_res_window_hash(const uint8_t *p, uint32_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n, w;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) { memcpy(&w, p + i, 8); h = (h ^ w) * 0x100000001B3ull; h ^= h >> 29; }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}
#endif
/* Probe k of 10 (as ng_resident_valid places them): its span, offset in that
 * span, length and position in the copy; 0 past the last span. */
static inline int ng_res_probe_at(const ResotGeometryKey *key, uint32_t total, uint32_t k,
                                  uint32_t *span, uint32_t *off, uint32_t *n, uint32_t *pos_out)
{
    uint32_t pos = (uint32_t)((uint64_t)(total - 64) * k / 9), base = 0, i = 0;
    while (i < key->spans && pos >= base + key->span[i].bytes) base += key->span[i++].bytes;
    if (i == key->spans) return 0;
    *span = i; *off = pos - base; *pos_out = pos;
    *n = key->span[i].bytes - *off < 64 ? key->span[i].bytes - *off : 64;
    return 1;
}
/* reWW: the full check hashes the guest's bytes against a hash of the copy taken
 * when it was stored, instead of comparing the two: one stream read, not two (the
 * copy is cold by then). Console run 4: the full compare was memcmp's largest
 * caller (~2% of the executor's samples). Four independent lanes so the multiplies
 * overlap; spans hashed one by one, so the copy and the guest agree. A 64-bit
 * mismatch-free change is not a practical concern. RESOT_RESIDENT_FULL_HASH=0 = old. */
static int ng_res_full_hash_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_RESIDENT_FULL_HASH"); on = !(e && *e == '0'); }
    return on;
}
#if defined(__ARM_FEATURE_CRC32)
static inline uint64_t ng_res_span_hash(const uint8_t *p, uint32_t n) { return ng_res_crc_lanes(p, n); }
#else
static inline uint64_t ng_res_span_hash(const uint8_t *p, uint32_t n)
{
    uint64_t a = 0x9E3779B97F4A7C15ull ^ n, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull,
             d = 0x27D4EB2F165667C5ull, w0, w1, w2, w3;
    uint32_t i = 0;
    for (; i + 32 <= n; i += 32) {
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8); memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        a = (a ^ w0) * 0x100000001B3ull; b = (b ^ w1) * 0x100000001B3ull;
        c = (c ^ w2) * 0x100000001B3ull; d = (d ^ w3) * 0x100000001B3ull;
        a ^= a >> 29; b ^= b >> 31; c ^= c >> 27; d ^= d >> 33;
    }
    for (; i + 8 <= n; i += 8) { memcpy(&w0, p + i, 8); a = (a ^ w0) * 0x100000001B3ull; a ^= a >> 29; }
    for (; i < n; i++) b = (b ^ p[i]) * 0x100000001B3ull;
    a = (a ^ (b * 0x9E3779B97F4A7C15ull)) * 0xBF58476D1CE4E5B9ull;
    c = (c ^ (d * 0x94D049BB133111EBull)) * 0xBF58476D1CE4E5B9ull;
    return (a ^ (a >> 31)) + 0x9E3779B97F4A7C15ull * (c ^ (c >> 29));
}
#endif
static uint64_t ng_res_full_hash(const uint8_t *mem, const ResotGeometryKey *key, const uint8_t *copy)
{
    uint64_t h = 0x84222325CBF29CE4ull;
    uint32_t i, at = 0;
    for (i = 0; i < key->spans; i++) {
        const uint8_t *p = copy ? copy + at : mem + key->span[i].offset;
        h = (h ^ ng_res_span_hash(p, key->span[i].bytes)) * 0x100000001B3ull;
        h ^= h >> 32;
        at += key->span[i].bytes;
    }
    return h;
}
static void ng_res_probe_hashes(NvDirectResident *r, const ResotGeometryKey *key)
{
    r->full_hash = ng_res_full_hash(NULL, key, r->source);
    uint32_t total = 0, k, sp, off, n, pos;
    for (k = 0; k < key->spans; k++) total += key->span[k].bytes;
    for (k = 0; k < 10; k++)
    {
        const int there = total > 1024 && ng_res_probe_at(key, total, k, &sp, &off, &n, &pos);
        r->probe_hash[k] = there ? ng_res_window_hash(r->source + pos, n) : 0;
        r->probe_at[k] = there ? key->span[sp].offset + off : 0; r->probe_n[k] = there ? (uint8_t)n : 0;
    }
    /* reT2T: a small mesh has no probes: these hold its spans, addresses and lengths, so a check reads neither the key (two more lines)
     * nor anything the drawing before could not ask for (ahead_mesh) */
    if (total <= 1024) for (k = 0; k < key->spans && k < 8; k++) { r->probe_at[k] = key->span[k].offset; r->probe_hash[k] = key->span[k].bytes; }
}
/* ng_res_full_hash(mem, &r->key, NULL) of a small mesh */
static inline uint64_t ng_res_small_hash(const uint8_t *mem, const NvDirectResident *r)
{
    uint64_t h = 0x84222325CBF29CE4ull;
    for (uint32_t k = 0; k < 8 && r->probe_hash[k]; k++) {
        h = (h ^ ng_res_span_hash(mem + r->probe_at[k], (uint32_t)r->probe_hash[k])) * 0x100000001B3ull;
        h ^= h >> 32;
    }
    return h;
}
/* reT2T: a hash of everything ng_resident_key puts in a key: 64 bits, the second half over the first's words mixed with their
 * neighbours. RESOT_KEY_CHECK=1 builds the key as well and compares. */
#if defined(__ARM_FEATURE_CRC32)
static inline uint64_t ng_resident_print(const uint8_t *inputs, uint32_t ninputs, uint32_t stride, uint32_t lo, uint32_t hi)
{
    uint32_t a = 0x9E3779B9u, b = 0x85EBCA6Bu;
#define PRINT(x, y) do { uint64_t x_ = (x), y_ = (y); a = __crc32cd(a, x_); b = __crc32cd(b, y_ ^ x_ * 0x9E3779B97F4A7C15ull); } while (0)
    PRINT(s_gpu.prim | (uint64_t)s_gpu.idx_count << 32, lo | (uint64_t)hi << 16 | (uint64_t)stride << 32 | (uint64_t)ninputs << 56);
    for (uint32_t i = 0; i < ninputs; i++) {
        const VertexAttr *at = &s_gpu.attr[inputs[i]];
        PRINT(at->offset | (uint64_t)at->stride << 32, at->type | (uint64_t)at->size << 16 | (uint64_t)inputs[i] << 32);
        if (!at->offset || !at->stride || !at->size) {
            uint64_t v[2];
            memcpy(v, s_gpu.imm_attr[inputs[i]], 16);
            PRINT(v[0], v[1]);
        }
    }
#undef PRINT
    return (uint64_t)a << 32 | b;
}
static int ng_resident_quick(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_RESIDENT_QUICK"); on = !(e && *e == '0') && ng_res_probe_hash_on() && ng_res_full_hash_on(); }
    return on;
}
/* The mesh of this list stored with this print, and still what the guest's memory holds: 1 (-1: the same, but to be stored anew, see
 * ng_res_renew). 0 and *found: stored, but its bytes changed.
 * Every frame a mesh is looked at in ten places of 64 bytes (reWW), and in full every 16 frames. One that has not changed for a
 * second is looked at in three (its two ends and one of the others in turn; two when drawn again in the frame) and in full every 32:
 * in 30 million draws of a tour through the whole game the full look never found what the ten places had missed. */
static uint32_t ng_resident_ways(void);
/* reT2T: a mesh still drawn whose part is one of the next two to be written: is it stored anew now? At most eight a frame, one run of them:
 * each run of stores is a copy pass between the draws. */
static int ng_res_renew(const NvDirectResident *r)
{
    static uint32_t frame, n;
    if (s_ng.res_parts < 4 || s_ng.res_generation - r->generation < s_ng.res_parts - 2) return 0;
    if (frame != s_ng_frame_id) { frame = s_ng_frame_id; n = 0; }
    if (n >= 8 || (n && !s_ng.res_upload_count)) return 0;
    n++; s_direct_res_renewed++;
    return 1;
}
static int ng_resident_hit(NvDirectDraw *d, uint64_t print, NvDirectResident **res, int *found)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    NvDirectResident *r = NULL;
    const uint32_t now = s_ng_frame_id;
    *found = 0;
    for (uint32_t k = 0, ways = d->more ? ng_resident_ways() : 1, at = d->way < ways ? d->way : 0; k < ways; k++, at = at + 1 < ways ? at + 1 : 0) {
        NvDirectResident *t = at ? &d->more[at - 1] : &d->resident;
        if (t->print == print && t->source && ng_res_live(t)) { r = t; if (d->way != at) d->way = at; break; }
    }
    if (!r) return 0;
    *found = 1; *res = r;
    {
        static uint32_t every;
        const int calm = now - r->since >= 60;
        uint32_t e;
        int full;
        if (!every) {
            const char *v = getenv("RESOT_RESIDENT_FULL_EVERY");
            every = v && atoi(v) > 0 ? (uint32_t)atoi(v) : 16;
            fprintf(stderr, "[DIRECT] resident meshes: full compare every %u frames (%u once unchanged for a second), probes between\n", every, every > 1 ? 2 * every : 1);
        }
        e = every > 1 && calm ? 2 * every : every;
        full = e <= 1 || r->bytes <= 1024 || !r->full_frame || now - r->full_frame >= 2 * e || ((now + (uint32_t)((uintptr_t)r >> 6)) % e) == 0;
        if (full && r->full_frame == now) full = 0;             /* once a frame is enough, small ones too */
        s_direct_res_checks[full ? (r->bytes <= 1024 ? 0 : 1) : 2]++;
        if (full) {
            if ((r->bytes <= 1024 ? ng_res_small_hash(mem, r) : ng_res_full_hash(mem, &r->key, NULL)) != r->full_hash) {
                if (r->full_frame && r->checked_frame == now - 1) s_direct_res_probe_miss++;
                return 0;
            }
            r->full_frame = now;
        } else if (r->bytes > 1024) {
            uint8_t look[10];
            uint32_t n = 0;
            if (!calm) for (; n < 10; n++) look[n] = (uint8_t)n;
            else {
                look[n++] = 0; look[n++] = (uint8_t)(1 + ((now + d->count) & 7));
                if (r->checked_frame != now) look[n++] = 9;
            }
            for (uint32_t k = 0; k < n; k++) {
                const uint8_t *p = mem + r->probe_at[look[k]];
                __builtin_prefetch(p); __builtin_prefetch(p + 63);
            }
            for (uint32_t k = 0; k < n; k++)
                if (r->probe_n[look[k]] && ng_res_window_hash(mem + r->probe_at[look[k]], r->probe_n[look[k]]) != r->probe_hash[look[k]]) return 0;
        } else if (ng_res_small_hash(mem, r) != r->full_hash) return 0;
        r->checked_frame = now;
    }
    return ng_res_renew(r) ? -1 : 1;
}
#endif
#endif
static int ng_resident_valid(const NvDirectResident *r,const ResotGeometryKey *key)
{
    const uint8_t *mem=(const uint8_t *)xbox_GetMemoryOffset();
    uint32_t at=0;
    /* reWW: the key (372 bytes) is compared once, by ng_resident_way, whose "found"
     * is this function's only way in; comparing it again here was ~1% of the
     * executor (console run 4). */
    if(!r->source || !ng_res_live(r)) return 0;
#if defined(__ANDROID__)
    /* RE-SoT: compared in full once per frame. A mesh drawn several times in a
     * frame was compared byte for byte at every draw: about 4 MB a frame, the
     * executor's largest cost in the Switch profile (memcmp, 12% of samples). */
    if(r->checked_frame==s_ng_frame_id) return 1;
#endif
#if defined(__SWITCH__)
    /* RE-SoT: once a frame was still ~8 MB of compares a frame (Ryujinx run 88,
     * first level: 2.3 GB per 5 s from this loop, 11 KB a mesh; console run 18
     * profile: memcmp 17.7% of the executor's samples, its largest entry).
     * Now: every frame 64-byte probes at the start, the end and eight points
     * between (a rewritten or reused buffer differs there); the full compare
     * every RESOT_RESIDENT_FULL_EVERY frames (default 8, 1 = every frame),
     * staggered by mesh so no one frame carries them all, and always after a
     * gap of twice that. A full compare that finds a change the probes passed
     * is counted ([DIRECT] resident: "... missed by probes"). */
    {
        static uint32_t every;
        uint32_t total=0, full;
        if(!every) {
            const char *e=getenv("RESOT_RESIDENT_FULL_EVERY");
            /* RE-SoT (safe cut 3): 16, was 8. Console logs: "0 changes missed by
             * probes" over ~4 million full compares (sessions of 2026-12-03). */
            every=e && atoi(e)>0 ? (uint32_t)atoi(e) : 16;
            fprintf(stderr,"[DIRECT] resident meshes: full compare every %u frames, probes between\n",every);
        }
        for(uint32_t i=0;i<key->spans;i++) total+=key->span[i].bytes;
        /* A second draw of the same list in one frame used to return at once
         * ("checked this frame"). The title can refill one vertex buffer
         * between two draws of a frame (pieces of cloth from one dynamic
         * buffer), and the later draws then showed the first piece's shape:
         * the clothing glitches (user's videos, runs 17-19). Repeats now take
         * the probes; a full compare runs at most once a frame. */
        full=every<=1 || total<=1024 || !r->full_frame || s_ng_frame_id-r->full_frame>=2*every ||
             ((s_ng_frame_id+(uint32_t)((uintptr_t)r>>6))%every)==0;
        if(full && r->full_frame==s_ng_frame_id && total>1024) full=0;
        s_direct_res_checks[full ? (total<=1024 ? 0 : 1) : 2]++;
        if(!full) {
            /* RE-SoT (safe cut 6): all probe lines requested first so their cache
             * misses overlap (~20 scattered lines a draw, ~900 draws a frame in the
             * big hall: geometry 5.8 ms/frame on the console). Same compares. */
            for(uint32_t k=0;k<10;k++) {
                uint32_t pos=(uint32_t)((uint64_t)(total-64)*k/9), base=0, i=0;
                while(i<key->spans && pos>=base+key->span[i].bytes) base+=key->span[i++].bytes;
                if(i==key->spans) break;
                if(!ng_res_probe_hash_on()) { __builtin_prefetch(r->source+pos); __builtin_prefetch(r->source+pos+63); }
                __builtin_prefetch(mem+key->span[i].offset+(pos-base));
                __builtin_prefetch(mem+key->span[i].offset+(pos-base)+63);
            }
            /* probe k of 10 starts at (total-64)*k/9 */
            if(ng_res_probe_hash_on()) { /* reWW: guest bytes against the copy's hashes */
                for(uint32_t k=0;k<10;k++) {
                    uint32_t sp, off, n, pos;
                    if(!ng_res_probe_at(key,total,k,&sp,&off,&n,&pos)) break;
                    if(ng_res_window_hash(mem+key->span[sp].offset+off,n)!=r->probe_hash[k]) return 0;
                }
                ((NvDirectResident *)r)->checked_frame=s_ng_frame_id;
                return 1;
            }
            for(uint32_t k=0;k<10;k++) {
                uint32_t pos=(uint32_t)((uint64_t)(total-64)*k/9), base=0, i=0;
                while(i<key->spans && pos>=base+key->span[i].bytes) base+=key->span[i++].bytes;
                if(i==key->spans) break;
                {
                    uint32_t off=pos-base, n=key->span[i].bytes-off<64?key->span[i].bytes-off:64;
                    if(memcmp(r->source+pos,mem+key->span[i].offset+off,n)) return 0;
                }
            }
            ((NvDirectResident *)r)->checked_frame=s_ng_frame_id;
            return 1;
        }
        if(ng_res_full_hash_on()) {
            if(ng_res_full_hash(mem,key,NULL)!=r->full_hash) {
                if(r->full_frame && r->checked_frame==s_ng_frame_id-1) s_direct_res_probe_miss++;
                return 0;
            }
        } else
        for(uint32_t i=0;i<key->spans;i++) {
            if(memcmp(r->source+at,mem+key->span[i].offset,key->span[i].bytes)) {
                if(r->full_frame && r->checked_frame==s_ng_frame_id-1) s_direct_res_probe_miss++;
                return 0;
            }
            at+=key->span[i].bytes;
        }
        ((NvDirectResident *)r)->checked_frame=s_ng_frame_id;
        ((NvDirectResident *)r)->full_frame=s_ng_frame_id;
        return 1;
    }
#endif
    for(uint32_t i=0;i<key->spans;i++) {
        if(memcmp(r->source+at,mem+key->span[i].offset,key->span[i].bytes)) return 0;
        at+=key->span[i].bytes;
    }
    ((NvDirectResident *)r)->checked_frame=s_ng_frame_id;
    return 1;
}
/* reWW: RESOT_RESIDENT_WAYS (default NV_DIRECT_WAYS, 1 = one mesh a list) */
static uint32_t ng_resident_ways(void)
{
    static uint32_t ways;
    if(!ways) {
        const char *e=getenv("RESOT_RESIDENT_WAYS");
        ways=e && atoi(e)>0 ? (uint32_t)atoi(e) : NV_DIRECT_WAYS;
        if(ways>NV_DIRECT_WAYS) ways=NV_DIRECT_WAYS;
        fprintf(stderr,"[DIRECT] resident meshes: up to %u per index list\n",ways);
    }
    return ways;
}
/* reWW: the way holding this key (*found), else the one to store it in: an
 * empty or stale way, else the least recently drawn. *valid: ways holding a
 * mesh of this generation. The other ways are allocated when a list first
 * needs a second. */
static NvDirectResident *ng_resident_way(NvDirectDraw *d,const ResotGeometryKey *key,int *found,int *valid)
{
    NvDirectResident *victim=NULL, *empty=NULL;
    uint32_t ways=d->more ? ng_resident_ways() : 1;
    *found=0; *valid=0;
    for(uint32_t k=0;k<ways;k++) {
        NvDirectResident *r=k ? &d->more[k-1] : &d->resident;
        if(!r->source || !ng_res_live(r)) { if(!empty) empty=r; continue; }
        (*valid)++;
        if(r->key.spans==key->spans && r->key.span[0].offset==key->span[0].offset &&
           !memcmp(&r->key,key,sizeof *key)) { *found=1; return r; }
        if(!victim || (int32_t)(r->used_frame-victim->used_frame)<0) victim=r;
    }
    if(empty) return empty;
    if(!d->more && ng_resident_ways()>1) {
        d->more=(NvDirectResident *)calloc(NV_DIRECT_WAYS-1,sizeof *d->more);
        if(d->more) return &d->more[0];
    }
    return victim;
}
/* RE-SoT: room for one draw's converted geometry; on overflow everything stored
 * starts again. Queued draws are flushed first, and the next upload at offset 0
 * cycles the buffers, so frames in flight keep what they read. */
static int ng_resident_reserve(uint32_t vertices,uint32_t indices)
{
    uint32_t part=s_ng.res_generation%s_ng.res_parts;
    uint32_t vertex_at=(s_ng.res_vertex_used+127u)&~127u;
    if(vertices>s_ng.res_vpart || indices>s_ng.res_ipart) return 0;
    if(vertex_at+vertices>(part+1)*s_ng.res_vpart || s_ng.res_index_used+indices>(part+1)*s_ng.res_ipart) {
        /* reT2T: on to the next part; what it held is lost (ng_res_live), the other parts stay. The queued draws, which may still read it,
         * are recorded first, and the uploads that follow wait for them (RESOT_UploadHostToGPUBuffer's barrier). */
        ng_flush_draws();
        s_ng.res_generation++;
        part=s_ng.res_generation%s_ng.res_parts;
        s_ng.res_vertex_used=vertex_at=part*s_ng.res_vpart; s_ng.res_index_used=part*s_ng.res_ipart;
        s_direct_res_resets++;
    }
    s_ng.res_vertex_used=vertex_at;
    if(s_ng.res_upload_bytes+vertices+indices>s_ng.res_upload_cap) {
        uint32_t cap=s_ng.res_upload_cap?s_ng.res_upload_cap:(1u<<20);
        while(cap<s_ng.res_upload_bytes+vertices+indices) cap*=2;
        s_ng.res_upload=(uint8_t *)realloc(s_ng.res_upload,cap);
        if(!s_ng.res_upload) ng_fail("resident staging");
        s_ng.res_upload_cap=cap;
    }
    if(s_ng.res_upload_count==NG_RES_UPLOADS) ng_flush_draws();
    return 1;
}
/* RE-SoT: keep the guest bytes for the next comparison and queue the upload. */
static int ng_resident_store(NvDirectResident *r,const ResotGeometryKey *key,uint32_t nv,uint32_t ni,uint32_t vbytes)
{
    const uint8_t *mem=(const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes=0,at=0;
    NgResidentUpload *u=&s_ng.res_uploads[s_ng.res_upload_count];
    for(uint32_t i=0;i<key->spans;i++) bytes+=key->span[i].bytes;
    if(bytes!=r->bytes) {
        /* RE-SoT: over budget: drop meshes not drawn for 30 frames (one sweep
         * a frame at most), then try again. */
        if(s_direct_source_bytes-r->bytes+bytes>ng_resident_budget())
            direct_resident_evict(s_ng_frame_id,30);
        if(s_direct_source_bytes-r->bytes+bytes>ng_resident_budget()) return 0;
        s_direct_source_bytes+=bytes-r->bytes;
        r->source=(uint8_t *)realloc(r->source,bytes?bytes:1);
        r->bytes=bytes;
    }
    for(uint32_t i=0;i<key->spans;i++) {
        memcpy(r->source+at,mem+key->span[i].offset,key->span[i].bytes);
        at+=key->span[i].bytes;
    }
    r->key=*key; r->generation=s_ng.res_generation;
#if defined(__SWITCH__)
    ng_res_probe_hashes(r,key); /* reWW */
    r->print=s_ng.res_print; r->since=s_ng_frame_id; /* reT2T: ng_resident_hit */
#endif
    r->checked_frame=0; /* RE-SoT: new bytes: compared again before reuse */
    r->full_frame=s_ng_frame_id; /* RE-SoT: the copy was just taken: equal now */
    r->used_frame=s_ng_frame_id;
    r->vertex_offset=s_ng.res_vertex_used; r->index_offset=s_ng.res_index_used;
    r->vertices=nv; r->indices=ni;
    r->raw_streams=0; /* reWW: converted vertices; ng_raw_resident_store sets its own */
    u->staged=s_ng.res_upload_bytes; u->vertex_offset=r->vertex_offset; u->vertex_bytes=vbytes;
    u->index_offset=r->index_offset; u->index_bytes=ni*2;
    s_ng.res_upload_count++;
    s_ng.res_upload_bytes+=vbytes+ni*2;
    s_ng.res_vertex_used+=vbytes;
    s_ng.res_index_used+=(ni*2+3)&~3u;
    s_direct_res_upload+=vbytes+ni*2;
    return 1;
}

/* RE-SoT: the batch's vertex program runs on the GPU (vs_uber): its distinct
 * vertices go up as their raw input registers (fetch_attr, as the CPU
 * interpreter reads them), the primitive as 16-bit indices. Mirrors
 * hw_draw_program_batch (D3D11). Returns 0 for the interpreter path. */
enum { NG_RAW_inline, NG_RAW_inputs, NG_RAW_constant, NG_RAW_stride, NG_RAW_format, NG_RAW_sparse, NG_RAW_streams,
       NG_RAW_align, NG_RAW_range, NG_RAW_size };
#if defined(__SWITCH__)
/* RE-SoT (run 32): a draw whose vertices are not cached (the ring path) had
 * every distinct vertex converted on the executor, input by input, into float4
 * slots -- about 120,000 vertices a frame in a heavy fight, the largest part
 * of the executor's 7.8 ms "geometry" (console run 31, 1160 draws, 29 fps).
 * The GPU's vertex fetch converts the guest's own formats itself (floats,
 * D3DCOLOR with its byte swap, normalized/scaled bytes and shorts), so here
 * the guest's vertex bytes for the indexed range are copied as they are,
 * one copy per interleaved stream, and the pipeline describes their layout.
 * Inline vertices, constant inputs and packed 11:11:10 normals keep the
 * converting path. RESOT_RAW_VERTICES=0: off. */
/* reWW: the raw layout split out of ng_raw_vertices so resident meshes can be
 * stored the same way (ng_raw_layout: the streams; ng_raw_copy: their bytes;
 * ng_raw_indices: the list relative to lo; ng_raw_key: the pipeline's view). */
typedef struct { uint32_t off, stride, fmt, bytes, comp, stream; } NgRawAttr;
typedef struct { NgRawAttr at[8]; uint32_t nstreams, total, base[4], sstride[4], send[4]; } NgRawLayout;
static int ng_raw_enabled(void)
{
    static int enabled=-1;
    if(enabled<0) {
        const char *e=getenv("RESOT_RAW_VERTICES");
        enabled=!(e && *e=='0');
        fprintf(stderr,"[HW native] raw guest vertex layouts: %s\n",enabled?"on":"off");
    }
    return enabled;
}
/* limit: an inline payload's bytes (offsets relative to it); 0: guest memory */
static int ng_raw_layout(NgRawLayout *L,const uint8_t *inputs,uint32_t ninputs,uint32_t lo,uint32_t hi,uint64_t limit)
{
    static const uint8_t size32[5]={0,0x12,0x04,0x02,0x01}, size16[5]={0,0x1b,0x0f,0x05,0x03}, size8[5]={0,0x1d,0x18,0x13,0x0a};
    uint32_t order[8], i, a;
    NgRawAttr *at=L->at;
#define NG_RAW_NO(why) do { static int told_##why; s_ng.raw_refused[NG_RAW_##why]++; if(told_##why++<3) \
        fprintf(stderr,"[HW native] raw layout refused (%s): %u inputs, attr0 offset %08X stride %u type %u size %u\n",#why,ninputs, \
                s_gpu.attr[inputs[0]].offset,s_gpu.attr[inputs[0]].stride,s_gpu.attr[inputs[0]].type,s_gpu.attr[inputs[0]].size); return 0; } while(0)
    L->nstreams=0; L->total=0;
    if(!ninputs || ninputs>8) NG_RAW_NO(inputs);
    for(a=0;a<ninputs;a++) {
        const VertexAttr *v=&s_gpu.attr[inputs[a]];
        uint32_t sz=v->size<4?v->size:4;
        if(!v->size || !v->stride || (!limit && !v->offset)) NG_RAW_NO(constant);
        if(v->stride>2047) NG_RAW_NO(stride);
        at[a].off=v->offset; at[a].stride=v->stride;
        switch(v->type) {
        case 2: at[a].fmt=size32[sz]|7u<<8; at[a].bytes=4*sz; at[a].comp=4; break;          /* float */
        case 0: at[a].fmt=size8[4]|2u<<8; at[a].bytes=4; at[a].comp=4; break;            /* D3DCOLOR: B,G,R,A swapped in ng_raw_copy */
        case 4: at[a].fmt=size8[sz]|2u<<8; at[a].bytes=sz; at[a].comp=1; break;           /* ubyte, /255 */
        case 1: at[a].fmt=size16[sz]|1u<<8; at[a].bytes=2*sz; at[a].comp=2; break;        /* short, /32767 */
        case 5: at[a].fmt=size16[sz]|6u<<8; at[a].bytes=2*sz; at[a].comp=2; break;        /* short, as is */
        default: NG_RAW_NO(format);                                                        /* 11:11:10, ... */
        }
        order[a]=a;
    }
    /* by offset; an input within one stride of a stream's first input (same
     * stride) is in that stream */
    for(a=1;a<ninputs;a++) { uint32_t t=order[a], b=a; while(b && at[order[b-1]].off>at[t].off) { order[b]=order[b-1]; b--; } order[b]=t; }
    for(a=0;a<ninputs;a++) {
        uint32_t k=order[a], st;
        for(st=0;st<L->nstreams;st++)
            if(L->sstride[st]==at[k].stride && at[k].off-L->base[st]<L->sstride[st]) break;
        if(st==L->nstreams) {
            if(L->nstreams==4) NG_RAW_NO(streams);
            L->base[st]=at[k].off; L->sstride[st]=at[k].stride; L->send[st]=0; L->nstreams++;
        }
        at[k].stream=st;
        if(((at[k].off-L->base[st])%at[k].comp) || (L->sstride[st]%at[k].comp)) NG_RAW_NO(align);
        if(at[k].off-L->base[st]+at[k].bytes>L->send[st]) L->send[st]=at[k].off-L->base[st]+at[k].bytes;
    }
    for(i=0;i<L->nstreams;i++) {
        uint64_t first=(uint64_t)L->base[i]+(uint64_t)lo*L->sstride[i], bytes=(uint64_t)(hi-lo)*L->sstride[i]+L->send[i];
        /* guest memory: physical (0..64 MB) or the contiguous window at
         * 0x80000000, both mapped at xbox_GetMemoryOffset(); inline: the payload */
        if(limit ? first+bytes>limit :
           !((first>=0x1000u && first+bytes<=0x04000000u) ||
             (first>=0x80001000u && first+bytes<=0x84000000u))) NG_RAW_NO(range);
        L->total+=((uint32_t)bytes+15u)&~15u;
    }
    if(L->total>HW_VB_BYTES/4) NG_RAW_NO(size);
#undef NG_RAW_NO
    return 1;
}
/* The streams' bytes for vertices lo..hi, each at a 16-byte place in dst
 * (off[i]); D3DCOLOR is B,G,R,A in memory: R and B exchanged here, in the copy
 * (Maxwell's attribute R/B swap bit, deko3d isBgra, is ignored by Ryujinx: red
 * fire trails came out blue there). Returns the bytes written. */
static uint32_t ng_raw_copy(uint8_t *dst,const uint8_t *mem,const NgRawLayout *L,const uint8_t *inputs,uint32_t ninputs,
                            uint32_t lo,uint32_t hi,uint32_t off[4])
{
    uint32_t at_byte=0;
    for(uint32_t i=0;i<L->nstreams;i++) {
        uint32_t first=L->base[i]+lo*L->sstride[i], bytes=(hi-lo)*L->sstride[i]+L->send[i];
        uint8_t *d=dst+at_byte;
        memcpy(d,mem+first,bytes);
        for(uint32_t a=0;a<ninputs;a++) {
            if(L->at[a].stream!=i || s_gpu.attr[inputs[a]].type!=0) continue;
            uint8_t *c=d+(L->at[a].off-L->base[i]);
            for(uint32_t v=0;v<=hi-lo;v++,c+=L->sstride[i]) {
                uint32_t x;
                memcpy(&x,c,4);
                x=(x&0xFF00FF00u)|((x>>16)&0xFFu)|((x&0xFFu)<<16);
                memcpy(c,&x,4);
            }
        }
        off[i]=at_byte;
        at_byte+=(bytes+15u)&~15u;
    }
    return at_byte;
}
/* s_gpu.idx[0..n) as triangles, relative to lo. Returns the index count. */
static uint32_t ng_raw_indices(uint16_t *iout,uint32_t lo,uint32_t n)
{
    uint32_t i, ni=0;
#define NG_RIDX(x, y, z) do { iout[ni] = (uint16_t)(s_gpu.idx[x]-lo); \
        iout[ni + 1] = (uint16_t)(s_gpu.idx[y]-lo); iout[ni + 2] = (uint16_t)(s_gpu.idx[z]-lo); \
        ni += 3; } while (0)
    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3) NG_RIDX(i, i + 1, i + 2);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) NG_RIDX(i + 1, i, i + 2);
            else       NG_RIDX(i, i + 1, i + 2);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++) NG_RIDX(0, i, i + 1);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            NG_RIDX(i, i + 1, i + 2);
            NG_RIDX(i, i + 2, i + 3);
        }
        break;
    default:
        for (i = 0; i + 3 < n; i += 2) {
            NG_RIDX(i, i + 1, i + 3);
            NG_RIDX(i, i + 3, i + 2);
        }
        break;
    }
#undef NG_RIDX
    return ni;
}
static void ng_raw_key(NgDraw *draw,const NgRawLayout *L,uint32_t ninputs)
{
    draw->key.raw_streams=L->nstreams;
    for(uint32_t i=0;i<L->nstreams;i++) draw->key.raw_stride[i]=L->sstride[i];
    for(uint32_t a=0;a<8;a++) {
        uint32_t k=a<ninputs?a:0;
        draw->key.raw_attr[a]=(L->at[k].off-L->base[L->at[k].stream]) | L->at[k].fmt<<11 | L->at[k].stream<<23;
    }
    draw->key.vertex_stride=0;
}
static int ng_raw_vertices(NgDraw *draw,const uint8_t *inputs,uint32_t ninputs,uint32_t n,uint32_t *pnv,uint32_t *pni)
{
    NgRawLayout L;
    uint32_t lo=0xFFFFu, hi=0, i, ni, off[4];
    const uint8_t *mem=(const uint8_t *)xbox_GetMemoryOffset();
    uint64_t limit=0; /* inline: the payload's bytes; guest memory: 0 */
    if(!ng_raw_enabled()) return 0;
    if(s_gpu.inline_active) {
        /* vertices inline in the pushbuffer (fetch_plan's payload): copied
         * from there, offsets relative to it */
        mem=(const uint8_t *)s_gpu.inline_buf;
        limit=(uint64_t)s_gpu.inline_count*4;
        if(!mem || limit<4) {
            static int told; s_ng.raw_refused[NG_RAW_inline]++;
            if(told++<3) fprintf(stderr,"[HW native] raw layout refused (inline): %u inputs\n",ninputs);
            return 0;
        }
    }
    if(!ninputs || ninputs>8) { s_ng.raw_refused[NG_RAW_inputs]++; return 0; }
    for(i=0;i<n;i++) { uint32_t ix=s_gpu.idx[i]; if(ix<lo) lo=ix; if(ix>hi) hi=ix; }
    if(hi-lo+1>2*n+64) { s_ng.raw_refused[NG_RAW_sparse]++; return 0; } /* converting the few used is cheaper */
    if(!ng_raw_layout(&L,inputs,ninputs,lo,hi,limit)) return 0;
    ng_queue_reserve(L.total,n*6+4);
    ng_raw_copy(s_ng.queued_vertices+s_ng.queued_bytes,mem,&L,inputs,ninputs,lo,hi,off);
    for(i=0;i<L.nstreams;i++) draw->raw_off[i]=s_ng.queued_bytes+off[i];
    s_ng.queued_bytes+=L.total;
    ni=ng_raw_indices((uint16_t *)(s_ng.queued_indices+s_ng.queued_index_bytes),lo,n);
    draw->offset=0; draw->first_index=s_ng.queued_index_bytes/2;
    s_ng.queued_index_bytes+=(ni*2+3)&~3u;
    ng_raw_key(draw,&L,ninputs);
    s_ng.raw_vertex_draws++;
    s_ng.raw_vertices+=hi-lo+1;
    *pnv=hi-lo+1; *pni=ni;
    return 1;
}
/* reWW: a resident mesh stored as its raw guest streams (ng_raw_layout already
 * accepted it, and ng_resident_reserve made room for L->total): no per-vertex
 * conversion, and the upload is the guest's own size. Console run 2 (ship
 * fight): converting resident meshes was ~17% of the executor's samples and
 * their copies another ~14%. RESOT_RAW_RESIDENT=0: converted as before.
 * Returns 1 when stored, 0 when it went to the ring instead. */
static int ng_raw_resident_ok(void)
{
    static int on=-1;
    if(on<0) {
        const char *e=getenv("RESOT_RAW_RESIDENT");
        on=!(e && *e=='0') && ng_raw_enabled();
        fprintf(stderr,"[HW native] resident meshes stored as raw guest streams: %s\n",on?"on":"off");
    }
    return on;
}
static int ng_raw_resident_store(NgDraw *draw,NvDirectDraw *direct,NvDirectResident *res,const ResotGeometryKey *key,
                                 const NgRawLayout *L,const uint8_t *inputs,uint32_t ninputs,uint32_t n,uint32_t *pnv,uint32_t *pni)
{
    const uint8_t *mem=(const uint8_t *)xbox_GetMemoryOffset();
    uint32_t lo=direct->lo, hi=direct->hi, off[4], vbytes, ni, i;
    uint8_t *dst=s_ng.res_upload+s_ng.res_upload_bytes;
    int stored=0;
    vbytes=ng_raw_copy(dst,mem,L,inputs,ninputs,lo,hi,off);
    ni=ng_raw_indices((uint16_t *)(dst+vbytes),lo,n);
    ng_raw_key(draw,L,ninputs);
    if(ni && ng_resident_store(res,key,hi-lo+1,ni,vbytes)) {
        NvDirectResident *r=res;
        r->raw_streams=L->nstreams;
        for(i=0;i<L->nstreams;i++) { r->raw_off[i]=off[i]; r->raw_stride[i]=L->sstride[i]; }
        for(i=0;i<8;i++) r->raw_attr[i]=draw->key.raw_attr[i];
        for(i=0;i<L->nstreams;i++) draw->raw_off[i]=r->vertex_offset+off[i];
        draw->offset=0; draw->first_index=r->index_offset/2;
        draw->reused_geometry=1; draw->resident=1;
        stored=1;
    } else {
        /* over the source budget (or nothing to draw): the ring, as
         * ng_raw_vertices; a flush in ng_queue_reserve leaves res_upload's
         * bytes past res_upload_bytes alone */
        ng_queue_reserve(vbytes,ni*2+4);
        memcpy(s_ng.queued_vertices+s_ng.queued_bytes,dst,vbytes);
        memcpy(s_ng.queued_indices+s_ng.queued_index_bytes,dst+vbytes,(size_t)ni*2);
        for(i=0;i<L->nstreams;i++) draw->raw_off[i]=s_ng.queued_bytes+off[i];
        s_ng.queued_bytes+=vbytes;
        draw->offset=0; draw->first_index=s_ng.queued_index_bytes/2;
        s_ng.queued_index_bytes+=(ni*2+3)&~3u;
        s_direct_res_ring++;
    }
    s_ng.raw_vertex_draws++;
    s_ng.raw_vertices+=hi-lo+1;
    *pnv=hi-lo+1; *pni=ni;
    return stored;
}
#endif
/* reT2T diag, RESOT_SHADOW_LOG=1: each distinct pass without a colour target (the shadow map's casters and clears) and each
 * distinct draw that reads a depth texture (its receivers): state, and what the vertex program gives for four vertices. */
static void ng_shadow_log(const char *what, uint32_t param)
{
    static int on = -1; static uint32_t seen[256], nseen;
    uint32_t sig, i, k, st = 9;
    if (on < 0) { const char *e = getenv("RESOT_SHADOW_LOG"); on = e && *e == '1'; }
    if (!on || nseen >= 256) return;
    if (*what == 'r') {
        for (i = 0; i < 4; i++) if (s_gpu.texs[i].valid && s_gpu.texs[i].color >= 0x2A && s_gpu.texs[i].color <= 0x31 && s_gpu.rc.stage_program >> (5 * i) & 31) st = i;
        if (st == 9) return;
    }
    sig = what[0] * 31u + param * 7u + s_gpu.zeta_offset + s_gpu.clip_w * 77u + s_gpu.clip_h * 1313u + s_gpu.format * 3u + s_gpu.rc.stage_program * 5u +
          s_gpu.rc.control * 11u + s_gpu.shadow_func * 101u + s_gpu.alpha_test * 17u + s_gpu.color_mask * 13u + s_gpu.depth_func * 19u + s_gpu.blend_sfactor * 23u +
          s_gpu.rc.color_icw[0] * 29u + (s_gpu.poly_fill ? 5u : 0u) + s_hw.cull_enable * 41u + s_hw.cull_face * 43u + s_gpu.prim * 47u + s_gpu.rc.final0;
    for (i = 0; i < nseen; i++) if (seen[i] == sig) return;
    seen[nseen++] = sig;
    fprintf(stderr, "[SHADOW] f%u %s %X: colour %08X zeta %08X pitch %u/%u format %X clip %u,%u %ux%u clear z %08X rect %d %X %X | prim %u n %u z %u/%X/%u cull %u/%X front %X mask %08X "
            "atest %u/%X/%u blend %u %X/%X poly %u %g %g | func %X ctl %08X prog %05X fin %08X %08X\n", s_hw.frame, what, param, s_gpu.color_offset, s_gpu.zeta_offset, s_gpu.pitch,
            s_gpu.zeta_pitch, s_gpu.format, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h, s_gpu.zstencil_clear, s_hw.clear_rect_set, s_hw.clear_rect_h, s_hw.clear_rect_v,
            s_gpu.prim, s_gpu.idx_count, s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask, s_hw.cull_enable, s_hw.cull_face, s_hw.front_face, s_gpu.color_mask,
            s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.poly_fill, s_gpu.poly_scale, s_gpu.poly_bias,
            s_gpu.shadow_func, s_gpu.rc.control, s_gpu.rc.stage_program, s_gpu.rc.final0, s_gpu.rc.final1);
    if (*what == 'c' && what[1] == 'l') return;
    for (i = 0; i < 4; i++) if (s_gpu.texs[i].valid && s_gpu.rc.stage_program >> (5 * i) & 31)
        fprintf(stderr, "[SHADOW]   t%u %08X fmt %02X %ux%u pitch %u wrap %u/%u filter %08X border %08X\n", i, s_gpu.texs[i].offset, s_gpu.texs[i].color, s_gpu.texs[i].width,
                s_gpu.texs[i].height, s_gpu.texs[i].pitch, s_gpu.texs[i].addr_u, s_gpu.texs[i].addr_v, s_gpu.texs[i].filter, s_gpu.texs[i].border_color);
    for (i = 0; i < (s_gpu.rc.control & 15u) && i < 8; i++)
        fprintf(stderr, "[SHADOW]   s%u icw %08X %08X ocw %08X %08X c %08X %08X\n", i, s_gpu.rc.color_icw[i], s_gpu.rc.alpha_icw[i], s_gpu.rc.color_ocw[i], s_gpu.rc.alpha_ocw[i],
                s_gpu.rc.factor0[i], s_gpu.rc.factor1[i]);
    for (k = 0; k < 4 && s_gpu.idx_count; k++) {
        float in[NV2A_VSH_INPUTS][4]; Nv2aVshOutput out; uint32_t v = s_gpu.idx[(uint64_t)k * (s_gpu.idx_count - 1) / 3];
        for (i = 0; i < NV2A_VSH_INPUTS; i++) fetch_attr(&s_gpu.attr[i], v, in[i]);
        if (!nv2a_vsh_run((const float (*)[4])in, &out)) break;
        fprintf(stderr, "[SHADOW]   v%u pos %g %g %g %g d0 %g %g %g %g", v, out.pos[0], out.pos[1], out.pos[2], out.pos[3], out.d0[0], out.d0[1], out.d0[2], out.d0[3]);
        for (i = 0; i < 4; i++) if (s_gpu.rc.stage_program >> (5 * i) & 31)
            fprintf(stderr, " | t%u %g %g %g %g", i, out.tex[i][0], out.tex[i][1], out.tex[i][2], out.tex[i][3]);
        fprintf(stderr, "\n");
    }
}
#if defined(__SWITCH__)
/* reT2T diag, live file: "!draws" writes the next frame's program draws to logs/draws.txt (where each lands, computed on the CPU from up
 * to 96 of its vertices, the light colours that come out, textures, combiners, blending) and logs/draws.bin (its 192 constants
 * and its program); "!skip A B" leaves the draws A..B of every frame out. Returns 1 when this one is left out. */
volatile int g_ret2t_draws;              /* frames still to list; with an id (Minus + L) the files are draws-<id>-<n> */
volatile unsigned g_ret2t_draws_id;
static volatile LONG s_direct_flips_done;   /* defined again in nv2a_direct.inc */
volatile uint32_t g_ret2t_skip[2];
volatile int g_ret2t_geo;                /* "!geo ID": the same lists, and draws-<id>-<n>.geo with every index and vertex of each draw */
/* Test aid, RESOT_BONE_CHECK=1: every draw of a mesh bent by bones (input 7 = bone numbers): are the bones its vertices use turns with a small
 * offset, and does every vertex name a bone? A wrong one stretches a part of a figure over the whole picture (save 16_1685, the Prince's
 * waistcloth for one picture as he turns from see-through to solid). Prints the bad ones with the frame's number. */
static __attribute__((noinline, cold)) void ng_bone_check(uint32_t n)
{
    static uint32_t draws, bad, told;
    const uint32_t *words; const uint8_t *inputs; uint32_t ninputs, pcount, i, k, base = 192, h = 2166136261u, wrong = 0;
    const float (*c)[4] = (const float (*)[4])nv2a_vsh_constants();
    uint8_t seen[192] = {0};
    if (!n || !s_gpu.attr[7].size) return;
    pcount = nv2a_vsh_pack_gpu(&words, &inputs, &ninputs);
    for (i = 0; i < pcount; i++) if ((words[i * 4] & 0x2000000u) && (words[i * 4 + 1] >> 8 & 255u) < base) base = words[i * 4 + 1] >> 8 & 255u;
    if (base >= 192u) return;
    for (i = 0; i < pcount * 4; i++) h = (h ^ words[i]) * 16777619u;
    draws++;
    for (i = 0; i < n; i++) {
        float b[4], w[4], p[4]; int m;
        fetch_attr(&s_gpu.attr[7], s_gpu.idx[i], b); fetch_attr(&s_gpu.attr[1], s_gpu.idx[i], w); fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], p);
        m = !(fabsf(p[0]) < 100.f && fabsf(p[1]) < 100.f && fabsf(p[2]) < 100.f) || !(w[0] >= -0.01f && w[0] <= 1.01f);
        for (k = 0; k < 3 && !m; k++) { if (!(b[k] >= 0.f && b[k] + (float)base < 190.f)) m = 1; else seen[(uint32_t)(b[k] + 0.5f) + base] = 1; }
        if (m && !wrong++ && told < 60) { told++;
            fprintf(stderr, "[BONES] frame %u prog %08X n %u: vertex %u (index %u) at %g %g %g weights %g %g bones %g %g %g\n", s_ng_frame_id, h, n, i, s_gpu.idx[i], p[0], p[1], p[2], w[0], w[1], b[0], b[1], b[2]); }
    }
    for (i = base; i + 2 < 192u; i++) if (seen[i]) for (k = 0; k < 3; k++) {
        const float *r = c[i + k]; float l = r[0] * r[0] + r[1] * r[1] + r[2] * r[2];
        if (l > 0.05f && l < 20.f && fabsf(r[3]) < 100.f) continue;
        wrong++;
        if (told < 60) { told++; fprintf(stderr, "[BONES] frame %u prog %08X n %u tex %08X blend %u: bone %u row %u = %g %g %g %g\n", s_ng_frame_id, h, n, s_gpu.texs[0].offset, s_gpu.blend_enable, i - base, k, r[0], r[1], r[2], r[3]); }
    }
    if (wrong) bad++;
    if (draws % 5000 == 0) fprintf(stderr, "[BONES] %u bent meshes checked up to frame %u, %u bad\n", draws, s_ng_frame_id, bad);
}
static int ng_diag_draw(uint32_t n)
{
    static FILE *f, *b, *g; static uint32_t frame, at;
    const uint32_t *words; const uint8_t *inputs; uint32_t ninputs, pcount, i, k, a, got = 0, h = 2166136261u;
    float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f}, c[8] = {0}, top[8];
    { static int bones = -1; if (bones < 0) { const char *e = getenv("RESOT_BONE_CHECK"); bones = e && *e == '1'; } if (bones) ng_bone_check(n); }
    if (frame != s_ng_frame_id) {
        frame = s_ng_frame_id; at = 0;
        if (f) { fclose(f); fclose(b); if (g) fclose(g); f = b = g = NULL; fprintf(stderr, "[LIVE] draws written\n"); }
        if (g_ret2t_draws > 0) {
            char name[80] = "sdmc:/switch/reWW/logs/draws"; size_t end = strlen(name);
            if (g_ret2t_draws_id) end += (size_t)snprintf(name + end, sizeof name - end, "-%06u-%d", g_ret2t_draws_id, g_ret2t_draws);
            g_ret2t_draws--;
            strcpy(name + end, ".txt"); f = fopen(name, "w"); strcpy(name + end, ".bin"); b = fopen(name, "wb");
            if (g_ret2t_geo && b) { strcpy(name + end, ".geo"); if ((g = fopen(name, "wb"))) setvbuf(g, NULL, _IOFBF, 1 << 20); if (!g_ret2t_draws) g_ret2t_geo = 0; }
            if (!f || !b) { if (f) fclose(f); if (b) fclose(b); f = b = NULL; }
            else { setvbuf(f, NULL, _IOFBF, 1 << 19); setvbuf(b, NULL, _IOFBF, 1 << 20); fprintf(stderr, "[LIVE] list of frame %u, flip %ld\n", frame, (long)s_direct_flips_done); }
        }
    }
    at++;
    if (g_ret2t_skip[1] && at >= g_ret2t_skip[0] && at <= g_ret2t_skip[1]) return 1;
    if (!f) return 0;
    pcount = nv2a_vsh_pack_gpu(&words, &inputs, &ninputs);
    for (i = 0; i < pcount * 4; i++) h = (h ^ words[i]) * 16777619u;
    for (i = 0; i < 8; i++) top[i] = -1e9f;
    for (i = 0; i < n && pcount && got < 96; i += n > 96 ? n / 96 : 1) {
        float in[NV2A_VSH_INPUTS][4]; Nv2aVshOutput o;
        for (a = 0; a < NV2A_VSH_INPUTS; a++) fetch_attr(&s_gpu.attr[a], s_gpu.idx[i], in[a]);
        if (!nv2a_vsh_run((const float (*)[4])in, &o)) break;
        got++;
        if (o.pos[3] > 0) for (k = 0; k < 3; k++) { if (o.pos[k] < lo[k]) lo[k] = o.pos[k]; if (o.pos[k] > hi[k]) hi[k] = o.pos[k]; }
        for (k = 0; k < 4; k++) { c[k] += o.d0[k]; c[4 + k] += o.d1[k]; if (o.d0[k] > top[k]) top[k] = o.d0[k]; if (o.d1[k] > top[4 + k]) top[4 + k] = o.d1[k]; }
    }
    for (k = 0; k < 8 && got; k++) c[k] /= got;
    fprintf(f, "%u prim %u n %u at %.0f %.0f .. %.0f %.0f z %.4g %.4g | prog %08X/%u | d0 %.3f %.3f %.3f %.3f top %.3f %.3f %.3f %.3f | d1 %.3f %.3f %.3f top %.3f %.3f %.3f | to %06X %ux%u z %06X"
            " | stages %05X ctl %X fin %08X %08X | %08X %08X %08X %08X ; %08X %08X %08X %08X | c0 %08X %08X c1 %08X %08X | blend %u %X/%X ztest %u %X w %u mask %X atest %u %X %u st %u",
            at, s_gpu.prim, n, lo[0], lo[1], hi[0], hi[1], lo[2], hi[2], h, pcount, c[0], c[1], c[2], c[3], top[0], top[1], top[2], top[3], c[4], c[5], c[6], top[4], top[5], top[6],
            s_gpu.color_offset, s_gpu.clip_w, s_gpu.clip_h, s_gpu.zeta_offset, s_gpu.rc.stage_program, s_gpu.rc.control, s_gpu.rc.final0, s_gpu.rc.final1,
            s_gpu.rc.color_icw[0], s_gpu.rc.alpha_icw[0], s_gpu.rc.color_ocw[0], s_gpu.rc.alpha_ocw[0], s_gpu.rc.color_icw[1], s_gpu.rc.alpha_icw[1], s_gpu.rc.color_ocw[1], s_gpu.rc.alpha_ocw[1],
            s_gpu.rc.factor0[0], s_gpu.rc.factor0[1], s_gpu.rc.factor1[0], s_gpu.rc.factor1[1], s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor,
            s_gpu.depth_test, s_gpu.depth_func, s_gpu.depth_mask, s_gpu.color_mask, s_gpu.alpha_test, s_gpu.alpha_func, s_gpu.alpha_ref, s_gpu.st_test);
    for (i = 0; i < 4; i++) if (s_gpu.texs[i].valid && (s_gpu.rc.stage_program >> (5 * i) & 31))
        fprintf(f, " | t%u %08X %02X %ux%u", i, s_gpu.texs[i].offset, s_gpu.texs[i].color, s_gpu.texs[i].width, s_gpu.texs[i].height);
    fprintf(f, " | in");
    for (a = 0; a < ninputs; a++) { const VertexAttr *v = &s_gpu.attr[inputs[a]]; float x[4]; fetch_attr(v, s_gpu.idx[0], x); fprintf(f, " v%u s%u t%u (%.3g %.3g %.3g %.3g)", inputs[a], v->size, v->stride, x[0], x[1], x[2], x[3]); }
    fputc('\n', f);
    { uint32_t head[4] = {0x57415244u, at, pcount, h}; fwrite(head, 4, 4, b); fwrite(nv2a_vsh_constants(), 16, NV2A_VSH_CONSTANTS, b); fwrite(words, 16, pcount, b); }
    if (g && n) {   /* 'MESH', draw, primitive, indices, lowest index, vertices, inputs; the indices (16 bits, padded to 4 bytes); 4 floats for each input of each vertex */
        uint32_t lo = ~0u, hi_ = 0, head[7];
        for (i = 0; i < n; i++) { if (s_gpu.idx[i] < lo) lo = s_gpu.idx[i]; if (s_gpu.idx[i] > hi_) hi_ = s_gpu.idx[i]; }
        head[0] = 0x4853454Du; head[1] = at; head[2] = s_gpu.prim; head[3] = n; head[4] = lo; head[5] = hi_ - lo + 1; head[6] = ninputs;
        fwrite(head, 4, 7, g); fwrite(s_gpu.idx, 2, n, g); if (n & 1) fwrite(&lo, 2, 1, g);
        for (i = lo; i <= hi_; i++) for (a = 0; a < ninputs; a++) { float x[4]; fetch_attr(&s_gpu.attr[inputs[a]], i, x); fwrite(x, 4, 4, g); }
    }
    return 0;
}
#endif
#if defined(__SWITCH__) && defined(__ARM_FEATURE_CRC32)
static void ng_resident_print_check(const uint8_t *inputs, uint32_t ninputs, uint32_t stride, const NvDirectDraw *direct, const NvDirectResident *res)
{
    static int on = -1;
    static uint32_t checked, bad;
    ResotGeometryKey key;
    if (on < 0) { const char *e = getenv("RESOT_KEY_CHECK"); on = e && *e == '1'; }
    if (!on) return;
    if ((!ng_resident_key(inputs, ninputs, stride, direct->lo, direct->hi, &key) || memcmp(&key, &res->key, sizeof key) ||
         ng_res_full_hash((const uint8_t *)xbox_GetMemoryOffset(), &key, NULL) != res->full_hash) && bad++ < 16)
        fprintf(stderr, "[PRINT] a mesh found by its print is another or has changed: prim %u, %u indices, %u bytes, stored %u frames ago\n",
                s_gpu.prim, s_gpu.idx_count, res->bytes, s_ng_frame_id - res->since);
    if (++checked % 50000 == 0) fprintf(stderr, "[PRINT] %u meshes checked in full, %u wrong\n", checked, bad);
}
#endif
/* reT2T: what the draw before this one was given. Most neighbours in a frame differ only in their mesh, their vertex constants, a picture
 * or a material colour; pipeline key, view, fragment constants and program choice are then copied instead of being worked out again (about
 * 1,300 instructions). "The same" is every register those depend on (as ng_join_state), compared byte for byte; remembered pictures hold
 * for the same frame and epochs as ng_texture_body's memo, and never when they come from a render target or a depth image. Quads are left
 * out: hw_retail_halo treats some of them by texture and size. RESOT_SAME_STATE=0: off; RESOT_SAME_CHECK=1: works both out and compares. */
#define NG_SAME_BYTES 640
static struct {
    uint32_t ok, len, frame, tex_epoch, rt_epoch, stage_ok, colour[19];
    int simple;
    NgTranslatedFragment *spec;
    uint8_t state[NG_SAME_BYTES];
    Texture texs[4];
    NgDraw last;                /* its state: everything up to 'offset', and pixel_scale */
    HwPsConst pc;               /* its fragment constants, */
    uint32_t pc_serial, pc_slot; /* and where the queue numbered pc_serial has them (0: nowhere) */
} s_same;
static uint64_t s_same_stat[4];  /* draws, same state, of these with a changed picture, with changed colours */
static uint32_t ng_same_bytes(uint8_t *to, const NgSurface *s, const SDL_GPUTexture *depth)
{
    uint8_t *p = to;
#define SPAN(from, end) do { size_t n_ = (size_t)((const uint8_t *)(end) - (const uint8_t *)(from)); memcpy(p, (from), n_); p += n_; } while (0)
    float widen = s_hw.widen;
    uint32_t w[16] = {s_hw.front_face, s_hw.cull_enable, s_hw.cull_face, (uint32_t)s_hw.nocull, (uint32_t)s_hw.batch_full_width,
                      (uint32_t)s_hw.batch_projected_screen, (uint32_t)s_hw.batch_hud, (uint32_t)s_hw.batch_projected_2d, (uint32_t)s_hw.batch_debug,
                      (uint32_t)s_hw.native_wide, 0, s->w, s->h, (uint32_t)s->sc, (uint32_t)s->zonly, 0};
    memcpy(&w[10], &widen, 4);
#if defined(__SWITCH__)
    { extern volatile int g_resot_ab_specialize_off; w[15] = (uint32_t)g_resot_ab_specialize_off; }
#endif
    memcpy(p, w, sizeof w); p += sizeof w;
    { const void *q[3] = {s, s->color, depth}; memcpy(p, q, sizeof q); p += sizeof q; }
    SPAN(&s_gpu.color_offset, &s_gpu.drawn_offset);          /* target, format, shadow compare, stencil */
    SPAN(&s_gpu.clip_x, &s_gpu.clear_color);
    SPAN(&s_gpu.blend_enable, &s_gpu.zpass_count);           /* blend, colour mask, pixel counting */
    SPAN(&s_gpu.rc.color_icw[0], &s_gpu.rc.factor0[0]);
    SPAN(&s_gpu.rc.final0, &s_gpu.rc.final_c0);
    SPAN(&s_gpu.rc.control, &s_gpu.fog_enable);              /* stages, their modes, clip planes, alpha test */
    SPAN(&s_gpu.depth_test, &s_gpu + 1);                     /* depth, polygon offset */
#undef SPAN
    return (uint32_t)(p - to);
}
static void ng_same_colours(uint32_t c[19])
{
    memcpy(c, s_gpu.rc.factor0, 32); memcpy(c + 8, s_gpu.rc.factor1, 32);
    c[16] = s_gpu.rc.final_c0; c[17] = s_gpu.rc.final_c1; c[18] = s_gpu.fog_color;
}
static int ng_same_stage_ok(uint32_t i)
{
    const Texture *t = &s_gpu.texs[i];
    if (!t->valid || (s_gpu.rc_seen ? !(s_gpu.rc.stage_program >> (5*i) & 31u) : i)) return 1; /* no picture is looked up */
    return !(t->color >= 0x2A && t->color <= 0x31) && !ng_surface_may_hold(t->offset);
}
static int ng_same_on(void)
{
    static int on = -1;
    if (on < 0) { const char *e = getenv("RESOT_SAME_STATE"); on = !(e && *e == '0'); }
    return on;
}
/* 1: s_same.last now holds this draw's state (s_same.simple and .spec too, unless *keys: those must be asked for again). */
static int ng_same_draw(NgSurface *s, SDL_GPUTexture *depth, uint8_t now[NG_SAME_BYTES], uint32_t *len, int *keys)
{
    uint32_t colour[19], n;
    *keys = 0;
    *len = n = ng_same_bytes(now, s, depth);
    s_same_stat[0]++;
    if (!s_same.ok || s_same.len != n || s_gpu.prim == NV_PRIM_QUADS || s_same.frame != s_hw.frame ||
        s_same.tex_epoch != s_ng_tex_epoch || s_same.rt_epoch != s_ng_rt_mark_epoch || memcmp(now, s_same.state, n)) return 0;
    s_same_stat[1]++;
    ++s_ng_feedback_draw;
    if (s_same.stage_ok != 15 || memcmp(s_same.texs, s_gpu.texs, sizeof s_same.texs)) {
        HwPsConst *pc = &s_same.pc;
        s_same_stat[2]++;
        s_same.ok = 0;                       /* until it is whole again (a picture may flush the queue on the way) */
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t was[6], is[6];
            float part[2][5][4];             /* all of pc that a stage has, besides the flags */
            const Texture *t = &s_gpu.texs[i];
            if ((s_same.stage_ok >> i & 1) && !memcmp(&s_same.texs[i], t, sizeof *t)) continue;
#define FLAGS(v) do { v[0] = pc->tscale[i][2] > 0.5f; v[1] = pc->tscale[i][3] > 0.5f; memcpy(&v[2], &pc->border_info[i][2], 8); \
            v[4] = pc->misc[1] & 0x111u << i; v[5] = pc->misc[2] & 1u << i; } while (0)
            FLAGS(was);
#define PART(v) do { memcpy(v[0], pc->tscale[i], 16); memcpy(v[1], pc->border[i], 16); memcpy(v[2], pc->border_info[i], 16); memcpy(v[3], pc->subr[2*i], 32); } while (0)
            PART(part[0]);
            memset(pc->tscale[i], 0, sizeof pc->tscale[i]); memset(pc->border[i], 0, sizeof pc->border[i]);
            memset(pc->border_info[i], 0, sizeof pc->border_info[i]); memset(pc->subr[2*i], 0, 2 * sizeof pc->subr[0]);
            pc->misc[1] &= ~(0x111u << i); pc->misc[2] &= ~(1u << i);
            ng_constants_stage(s, pc, s_same.last.textures, i);
            FLAGS(is);
            PART(part[1]);
            if (memcmp(was, is, sizeof was) || memcmp(part[0], part[1], sizeof part[0])) s_same.pc_serial = 0;
#undef PART
#undef FLAGS
            if (memcmp(was, is, sizeof was) || (!i && s_same.texs[0].cube != t->cube)) *keys = 1;
            s_same.texs[i] = *t;
            s_same.stage_ok = (s_same.stage_ok & ~(1u << i)) | (uint32_t)ng_same_stage_ok(i) << i;
        }
        s_same.tex_epoch = s_ng_tex_epoch; s_same.rt_epoch = s_ng_rt_mark_epoch;
        s_same.ok = 1;
    }
    ng_same_colours(colour);
    if (memcmp(colour, s_same.colour, sizeof colour)) {
        HwPsConst *pc = &s_same.pc;
        s_same.pc_serial = 0;
        uint32_t stages = s_gpu.rc_seen ? s_gpu.rc.control & 255u : 0;
        s_same_stat[3]++;
        if (stages > 8) stages = 8;
        for (uint32_t i = 0; i < stages; i++) { hw_color4(colour[i], pc->fac0[i]); hw_color4(colour[8 + i], pc->fac1[i]); }
        hw_color4(colour[16], pc->finc0); hw_color4(colour[17], pc->finc1); hw_color4(colour[18], pc->fogc);
        { float r = pc->fogc[2]; pc->fogc[2] = pc->fogc[0]; pc->fogc[0] = r; }
        memcpy(s_same.colour, colour, sizeof colour);
    }
#if defined(REWW_RUNTIME) && REWW_RUNTIME
    ng_dirty_add(s);
#endif
    return 1;
}
/* After ng_constants and ng_draw_state: this draw is what the next one is compared with. */
static void ng_same_keep(const NgDraw *draw, const uint8_t *now, uint32_t len)
{
    s_same.ok = s_gpu.prim != NV_PRIM_QUADS;
    if (!s_same.ok) return;
    if (s_same.pc_serial != s_ng_queue_serial || memcmp(&s_same.pc, draw->pc, sizeof s_same.pc)) { s_same.pc = *draw->pc; s_same.pc_serial = 0; }
    memcpy(s_same.state, now, len); s_same.len = len;
    memcpy(&s_same.last, draw, offsetof(NgDraw, offset)); s_same.last.pixel_scale = draw->pixel_scale;
    memcpy(s_same.texs, s_gpu.texs, sizeof s_same.texs);
    ng_same_colours(s_same.colour);
    s_same.stage_ok = 0;
    for (uint32_t i = 0; i < 4; i++) s_same.stage_ok |= (uint32_t)ng_same_stage_ok(i) << i;
    s_same.frame = s_hw.frame; s_same.tex_epoch = s_ng_tex_epoch; s_same.rt_epoch = s_ng_rt_mark_epoch;
}
/* RESOT_SAME_CHECK=1: the long way as well. */
static void ng_same_check(NgSurface *s, SDL_GPUTexture *depth, const NgDraw *draw)
{
    static int on = -1;
    static uint32_t checked, bad;
    static NgDraw ref;
    static HwPsConst pc;
    if (on < 0) { const char *e = getenv("RESOT_SAME_CHECK"); on = e && *e == '1'; }
    if (!on) return;
    memset(&ref, 0, sizeof ref); memset(&pc, 0, sizeof pc);
    ref.pc = &pc;
    ng_constants(s, &ref.vc, &pc, ref.textures);
    ng_draw_state(s, depth, &ref);
    if (memcmp(&pc, draw->pc, sizeof pc) || (s_same.pc_serial == s_ng_queue_serial && memcmp(&pc, &s_ng.fpool[s_same.pc_slot], sizeof pc))) {
        const uint32_t *a = (const uint32_t *)&pc, *b = (const uint32_t *)draw->pc;
        uint32_t k = 0;
        while (k < sizeof pc / 4 && a[k] == b[k]) k++;
        if (bad++ < 24) fprintf(stderr, "[SAME] fragment constants differ at word %u (200: only the queue's copy): prim %u, %u indices, texture %08X\n", k, s_gpu.prim, s_gpu.idx_count, s_gpu.texs[0].offset);
    } else
    if (memcmp(&ref, draw, offsetof(NgDraw, offset)) || ref.pixel_scale != draw->pixel_scale) {
        const uint8_t *a = (const uint8_t *)&ref, *b = (const uint8_t *)draw;
        uint32_t k = 0;
        while (k < offsetof(NgDraw, offset) && a[k] == b[k]) k++;
        if (bad++ < 24)
            fprintf(stderr, "[SAME] differs at byte %u (key 0, textures %u, vc %u, view %u): %08X here, %08X the long way; prim %u, %u indices, texture %08X\n", k,
                    (uint32_t)offsetof(NgDraw, textures), (uint32_t)offsetof(NgDraw, vc), (uint32_t)offsetof(NgDraw, vp),
                    k < offsetof(NgDraw, offset) ? *(const uint32_t *)(b + (k & ~3u)) : 0, k < offsetof(NgDraw, offset) ? *(const uint32_t *)(a + (k & ~3u)) : 0,
                    s_gpu.prim, s_gpu.idx_count, s_gpu.texs[0].offset);
    }
    if (++checked % 20000 == 0) fprintf(stderr, "[SAME] %u draws worked out both ways, %u differ\n", checked, bad);
}

static int ng_draw_program_batch(void)
{
    static uint32_t stamp[65536], batch_id;
    static uint16_t remap[65536];
    const uint32_t *words;
    const uint8_t *inputs;
    uint32_t ninputs, pcount, stride, slots, n = s_gpu.idx_count, i, a, nv = 0, ni = 0;
    NgSurface *s;
    SDL_GPUTexture *depth;
    NgDraw local, *draw;
    ResotGeometryKey geometry_key; /* RE-SoT: full source/format validation. */
    ResotGeometryEntry *geometry=NULL;
    int reused=0;
    NvDirectDraw *direct=s_ng.res_vertices?g_nv2a_direct_draw:NULL; /* RE-SoT: nv2a_direct.h */
    int resident=0;
    ResotGeometryKey resident_key;
#if defined(__SWITCH__)
    NgRawLayout raw_layout; /* reWW: ng_raw_resident_store */
#endif
    int raw_res=0, quick_found=0, quick=0;
    NvDirectResident *res=NULL; /* reWW: the way this draw hits or is stored in */
    int simple;
    uint8_t *vout;
    uint16_t *iout;
    LARGE_INTEGER t0, t1;
    if (!s_ng.gpu_vsh || n < 3 || n > NV_MAX_INDICES) return 0;
    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES: case NV_PRIM_TRIANGLE_STRIP: case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON: case NV_PRIM_QUADS: case NV_PRIM_QUAD_STRIP:
        break;
    default:
        {   /* reT2T: does the game use them at all? */
            static unsigned told;
            s_ng_seen[2]++;
            if (told++ < 8) fprintf(stderr, "[HW native] points or lines, not drawn: prim %u, %u vertices, target %08X, texture %08X %ux%u, blend %u %X/%X\n", s_gpu.prim, n,
                    s_gpu.color_offset, s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height, s_gpu.blend_enable, s_gpu.blend_sfactor, s_gpu.blend_dfactor);
        }
        return 1;                           /* points and lines: not drawn on either path */
    }
#if defined(__SWITCH__)
    if (ng_diag_draw(n)) return 1; /* reT2T diag */
#endif
    NG_SECT_BEGIN(NG_SECT_PREP); /* reWW diag: up to the surface (early returns uncounted) */
    pcount = nv2a_vsh_pack_gpu(&words, &inputs, &ninputs);
    if (!pcount) return 0;
    if (hw_skip_shadow()) return 1; /* RE-SoT: same effect policy as D3D11/CPU. */
    if (hw_debug_begin(hw_debug_flat())) return 1; /* RE-SoT */
    /* RE-SoT: use 1/2/4/8 float4 inputs instead of always uploading eight.
     * This removes unused zero stores and cuts CPU/GPU transfer bytes for
     * small programs; formats still use the exact fetch_attr conversion. */
    slots = ninputs <= 1 ? 1 : ninputs <= 2 ? 2 : ninputs <= 4 ? 4 : 8;
    stride = slots * 16;
    if ((uint64_t)n * stride > HW_VB_BYTES || (uint64_t)n * 6 + 4 > HW_IB_BYTES) return 0;
    /* The same CPU checks hw_draw_program_batch makes: the glow composite's
     * corners, and the bounds of a flat 2D batch for the widened picture. */
    if (hw_postprocess_candidate(n)) {
        Nv2aVshOutput post[4];
        float in[NV2A_VSH_INPUTS][4];
        for (i = 0; i < 4; i++) {
            for (a = 0; a < NV2A_VSH_INPUTS; a++)
                fetch_attr(&s_gpu.attr[a], s_gpu.idx[i], in[a]);
            if (!nv2a_vsh_run((const float (*)[4])in, &post[i])) break;
        }
        if (i == 4 && hw_skip_postprocess(post, 4)) return 1;
    }
    s_hw.batch_full_width = s_hw.batch_projected_screen = s_hw.batch_hud = 0;
    s_hw.batch_projected_2d = 0;
    /* RE-SoT: 3D world geometry (depth tested and written) is never one of
     * the flat, pre-transformed batches this looks for (HUD, overlays, full-
     * screen effects); it was 2 ms a frame at ~930 such draws (console run 20). */
    if (s_hw.widen > 1.0f && !s_hw.native_wide && s_gpu.clip_w == 640 && s_gpu.clip_h >= 448 &&
        !(s_gpu.depth_test && s_gpu.depth_mask)) {
        NG_SECT_BEGIN(NG_SECT_CLASSIFY);
        float in[NV2A_VSH_INPUTS][4], lo = 1e9f, hi = -1e9f, top = 1e9f, bottom = -1e9f;
        Nv2aVshOutput o;
        uint32_t k;
        FetchPlan plan[NV2A_VSH_INPUTS]; /* RE-SoT: fetch_attr's checks once per batch. */
        uint32_t wmask, wskip = 0;
        /* reWW: the first vertex's oPos.w first, from the inputs it needs: for a 3D draw
         * that is the whole answer. RESOT_POS_FAST_CHECK=1 compares it with the full pass. */
        if (nv2a_vsh_pos_w_inputs(&wmask)) {
            static int wcheck = -1;
            float w;
            for (a = 0; a < ninputs; a++)
                if (wmask >> inputs[a] & 1u) {
                    fetch_plan(&s_gpu.attr[inputs[a]], &plan[0]);
                    fetch_planned(&plan[0], s_gpu.idx[0], in[inputs[a]]);
                }
            w = nv2a_vsh_run_pos_w((const float (*)[4])in);
            wskip = fabsf(w - 1.0f) > 0.0001f;
            if (wcheck < 0) { const char *e = getenv("RESOT_POS_FAST_CHECK"); wcheck = e && *e == '1'; }
            if (wcheck) {
                static uint32_t nw, skipped, bad;
                for (a = 0; a < ninputs; a++) fetch_attr(&s_gpu.attr[inputs[a]], s_gpu.idx[0], in[inputs[a]]);
                nw++; skipped += wskip;
                if (!nv2a_vsh_run_pos((const float (*)[4])in, o.pos) || memcmp(&w, &o.pos[3], 4)) {
                    if (bad++ < 8) fprintf(stderr, "[POS] w differs: %.9g full pass %.9g\n", w, o.pos[3]);
                }
                if ((nw & 0x3FFF) == 0) fprintf(stderr, "[POS] w alone: %u draws, %u decided by it, %u differ\n", nw, skipped, bad);
            }
        }
        if (!wskip)
        for (a = 0; a < ninputs; a++) fetch_plan(&s_gpu.attr[inputs[a]], &plan[a]);
        for (k = 0; k < n && !wskip; k++) {
            for (a = 0; a < ninputs; a++)
                fetch_planned(&plan[a], s_gpu.idx[k], in[inputs[a]]);
            if (!nv2a_vsh_run_pos((const float (*)[4])in, o.pos) || fabsf(o.pos[3] - 1.0f) > 0.0001f)
                break;
            if (o.pos[0] < lo) lo = o.pos[0];
            if (o.pos[0] > hi) hi = o.pos[0];
            if (o.pos[1] < top) top = o.pos[1];
            if (o.pos[1] > bottom) bottom = o.pos[1];
        }
        if (k == n && !wskip)
            hw_classify_screen(lo, hi, top, bottom);
        NG_SECT_END(NG_SECT_CLASSIFY);
    }
    { /* reWW diag: RESOT_FX_TRACE=N logs N draws that sample a 640-wide render target */
        static int fxt = -2; static int fxn;
        if (fxt == -2) { const char *e = getenv("RESOT_FX_TRACE"); fxt = e ? atoi(e) : 0; }
        if (fxt > 0 && fxn < fxt && s_gpu.texs[0].valid && s_gpu.texs[0].width == 640 &&
            s_gpu.texs[0].height >= 448 && ng_surface_may_hold(s_gpu.texs[0].offset)) {
            float in[NV2A_VSH_INPUTS][4]; Nv2aVshOutput o; uint32_t k, m = n < 6 ? n : 6;
            char buf[600]; int L;
            fxn++;
            L = snprintf(buf, sizeof buf, "[FXT] f%u n%u prim %u clip %u,%u %ux%u t0 %08X a%u/%u full%d proj%d hud%d p2d%d widen %.3f:",
                         s_hw.frame, n, s_gpu.prim, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                         s_gpu.texs[0].offset, s_gpu.texs[0].addr_u, s_gpu.texs[0].addr_v,
                         s_hw.batch_full_width, s_hw.batch_projected_screen, s_hw.batch_hud, s_hw.batch_projected_2d, s_hw.widen);
            for (k = 0; k < m && L < (int)sizeof buf - 60; k++) {
                for (a = 0; a < NV2A_VSH_INPUTS; a++) fetch_attr(&s_gpu.attr[a], s_gpu.idx[k], in[a]);
                if (!nv2a_vsh_run((const float (*)[4])in, &o)) break;
                L += snprintf(buf + L, sizeof buf - L, " (%.1f,%.1f w%.3f t%.3f,%.3f,%.3f)",
                              o.pos[0], o.pos[1], o.pos[3], o.tex[0][0], o.tex[0][1], o.tex[0][3]);
            }
            fprintf(stderr, "%s\n", buf);
        }
    }

    NG_SECT_END(NG_SECT_PREP);
#if defined(__SWITCH__)
    t0.QuadPart = 0;
    if (NG_TIMING) /* RE-SoT: the "draw" ms/frame figure, with the section timers */
#endif
    QueryPerformanceCounter(&t0);
    EnterCriticalSection(&s_hw.lock);
    ng_boot_stage(2,"first guest resources begin (GPU vertex program)"); /* RE-SoT */
    {
    NG_SECT_BEGIN(NG_SECT_SURF);
    s = ng_surface();
    if (s) {
        ng_queue_alloc();
        ng_queue_reserve(0,0); /* RE-SoT: hits need a draw slot, no new geometry. */
        depth = ng_depth(s);
    }
    NG_SECT_END(NG_SECT_SURF);
    }
    if (!s) { ng_shadow_log("caster", 0); LeaveCriticalSection(&s_hw.lock); return 1; }
    ng_shadow_log(s->zonly ? "caster" : "receiver", 0);
    if (ng_fx_skip(s)) { LeaveCriticalSection(&s_hw.lock); return 1; } /* reWW diag */
    ng_glow_snap(s); /* reWW diag */
    { /* reWW diag: RESOT_GLOWPOS=N logs N draws into 8078D000 with a small clip (glow levels) */
        static int gp = -2, gpn;
        if (gp == -2) { const char *e = getenv("RESOT_GLOWPOS"); gp = e ? atoi(e) : 0; }
        if (gp > 0 && gpn < gp && (s->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE && s_gpu.clip_w < 640) {
            float in[NV2A_VSH_INPUTS][4]; Nv2aVshOutput o; uint32_t k, m = n < 4 ? n : 4;
            char buf[600]; int L;
            gpn++;
            L = snprintf(buf, sizeof buf, "[GLOWPOS] gpu f%u n%u prim %u clip %u,%u %ux%u surf %ux%u sc %d t0 %08X %ux%u:",
                         s_hw.frame, n, s_gpu.prim, s_gpu.clip_x, s_gpu.clip_y, s_gpu.clip_w, s_gpu.clip_h,
                         s->w, s->h, (int)s->sc, s_gpu.texs[0].offset, s_gpu.texs[0].width, s_gpu.texs[0].height);
            for (k = 0; k < m; k++) {
                for (a = 0; a < NV2A_VSH_INPUTS; a++) fetch_attr(&s_gpu.attr[a], s_gpu.idx[k], in[a]);
                if (!nv2a_vsh_run((const float (*)[4])in, &o)) break;
                L += snprintf(buf + L, sizeof buf - L, " (%.3f,%.3f w%.2f t%.4f,%.4f)",
                              o.pos[0], o.pos[1], o.pos[3], o.tex[0][0], o.tex[0][1]);
            }
            fprintf(stderr, "%s\n", buf);
        }
    }
    /* ng_constants may flush (a texture changed), so the queue position is
     * taken only afterwards, as in ng_draw. */
    /* RE-SoT (safe cut 4): built in its queue slot, not copied there at the end
     * (~1.1 KB a draw, 83 MB per 5 s in the hall, MEMSTAT run 184). A flush on
     * the way (ng_queue_reserve) empties the queue but never reads past its
     * count, so the slot keeps what was written; it moves to the new end below. */
    (void)local;
    uint8_t same_now[NG_SAME_BYTES]; uint32_t same_len = 0; /* reT2T: ng_same_draw */
    int same_keys = 0, same = ng_same_on() && ng_same_draw(s, depth, same_now, &same_len, &same_keys);
    draw = &s_ng.queued[s_ng.queued_count];
    if (same) {
        memcpy(draw, &s_same.last, offsetof(NgDraw, offset));
        memset((uint8_t *)draw + offsetof(NgDraw, offset), 0, sizeof *draw - offsetof(NgDraw, offset));
        draw->pixel_scale = s_same.last.pixel_scale;
        draw->pc = &s_same.pc;
        ng_same_check(s, depth, draw);
    } else {
        memset(draw, 0, sizeof *draw);
        NG_SECT_BEGIN(NG_SECT_CONST);
        draw->pc = ng_pc_begin();
        ng_constants(s,&draw->vc,draw->pc,draw->textures);
        NG_SECT_END(NG_SECT_CONST);
    }
    ng_boot_stage(4,"first guest textures/constants ready"); /* RE-SoT */
    ahead_run(6);
    NG_SECT_BEGIN(NG_SECT_GEOM);
    if(direct && direct->res_misses>NV_DIRECT_MAX_CHANGES*(direct->more ? 4u : 1u)) {
        /* RE-SoT: this list's vertices move: the ring handles those. Retrying one
         * draw in 64 was tried (retail, 2026-11-02): the ring's share stayed the
         * same and resident uploads rose fivefold: these vertices change each frame.
         * reWW: counted over all of the list's ways (stores since the last hit). */
    } else
#if defined(__SWITCH__) && defined(__ARM_FEATURE_CRC32)
    if(direct && ng_resident_quick() && (quick=ng_resident_hit(direct,s_ng.res_print=ng_resident_print(inputs,ninputs,stride,direct->lo,direct->hi),&res,&quick_found))>0) {
        reused=1; resident=1; /* reT2T: as the hit below */
        res->used_frame=s_ng_frame_id;
        s_direct_res_hits++;
        s_direct_res_avoided+=(uint64_t)res->vertices*stride+res->indices*2;
        if(res->changes) res->changes=0;
        if(direct->res_misses) direct->res_misses=0; /* the title reads this line at every draw: written only when it must be */
        ng_resident_print_check(inputs,ninputs,stride,direct,res);
    } else
#endif
    if(direct && ng_resident_key(inputs,ninputs,stride,direct->lo,direct->hi,&resident_key)) {
        int found, valid;
        res=ng_resident_way(direct,&resident_key,&found,&valid);
        if(found && !quick_found && ng_resident_valid(res,&resident_key)) { /* reT2T: quick_found: its bytes were just found changed, or it is stored anew (quick < 0) */
            reused=1; resident=1;
            res->used_frame=s_ng_frame_id; /* RE-SoT: eviction age */
            s_direct_res_hits++;
            s_direct_res_avoided+=(uint64_t)res->vertices*stride+res->indices*2;
            res->changes=0; direct->res_misses=0; /* RE-SoT: only consecutive changes count. */
        } else {
            uint32_t vreserve=n*stride;
#if defined(__SWITCH__)
            /* reWW: as ng_raw_vertices decides, from the list's known range */
            raw_res=ng_raw_resident_ok() && !s_gpu.inline_active &&
                (uint32_t)(direct->hi-direct->lo)+1<=2*n+64 &&
                ng_raw_layout(&raw_layout,inputs,ninputs,direct->lo,direct->hi,0);
            if(raw_res) vreserve=raw_layout.total;
#endif
            if(!ng_resident_reserve(vreserve,n*6)) { raw_res=0; res=NULL; }
            else {
                resident=2;
                if(quick<0) { /* reT2T: the same mesh, moved: neither new nor changed */ }
                else if(valid) {
                    /* reWW diag: [3] the same source with other bytes, [0] another source */
                    uint32_t why=found ? 3 : 0, src=0;
                    for(uint32_t k=0;k<resident_key.spans;k++) src+=resident_key.span[k].bytes;
                    s_direct_res_changed++; res->changes++;
                    s_direct_res_why[why]++; s_direct_res_why[4+why]+=src;
                    s_direct_res_why[8]+=res->used_frame==s_ng_frame_id;
                }
                else s_direct_res_new++;
                if(quick>=0) direct->res_misses++;
            }
        }
    }
    if(direct && !resident) s_direct_res_ring++;
    if(!resident) geometry=ng_geometry_find(inputs,ninputs,stride,g_nv2a_direct_draw,&geometry_key);
    if(resident) {
        /* RE-SoT: neither the ring's hash and index compare nor its generation. */
    } else if(geometry &&
#if defined(__SWITCH__)
            resot_geometry_match_probed(geometry,&geometry_key,s_gpu.idx,(const uint8_t*)xbox_GetMemoryOffset(),
                s_ng.geometry_generation,s_ng_frame_id,ng_geometry_full_every(),&s_ng.geometry_probe_missed)
#else
            resot_geometry_match(geometry,&geometry_key,s_gpu.idx,
            (const uint8_t*)xbox_GetMemoryOffset(),s_ng.geometry_generation)
#endif
            ) {
        reused=1; s_ng.geometry.hits++;
        geometry->miss_streak=0;
        s_ng.geometry.saved_vertices+=geometry->vertices;
        s_ng.geometry.saved_bytes+=(uint64_t)geometry->vertices*stride+geometry->indices*2;
    } else {
        if(geometry) { s_ng.geometry.misses++; if(geometry->miss_streak<255) geometry->miss_streak++; }
        else s_ng.geometry.bypasses++;
        ng_queue_reserve(n*stride,n*6+4); /* RE-SoT: only misses consume ring storage. */
    }
    NG_SECT_END(NG_SECT_GEOM);
    {
        NG_SECT_BEGIN(NG_SECT_STATE);
        if (!same) {
            ng_draw_state(s,depth,draw);
            if (same_len) ng_same_keep(draw, same_now, same_len);
        }
        NG_SECT_END(NG_SECT_STATE);
    }
    draw->key.vertex_stride = stride;
    ahead_run(6);
    if (s_ftrace == 2 && !s_ftrace_small && n <= 24) {
        /* RE-SoT: generic frame traces retain stale CPU vertices when the
         * GPU runs the program. Trace a few true outputs for light/visibility
         * quads; diagnostic only, never replace the submitted GPU vertices. */
        fprintf(stderr,"[FTRACE native] n=%u color=%08X zeta=%08X mask=%X z=%u/%X/%u tex=%08X\n",
            n,s_gpu.color_offset,s_gpu.zeta_offset,draw->key.mask,
            s_gpu.depth_test,s_gpu.depth_func,s_gpu.depth_mask,s_gpu.texs[0].offset);
        for (uint32_t sample=0;sample<n && sample<4;sample++) {
            float in[NV2A_VSH_INPUTS][4]; Nv2aVshOutput out;
            for (uint32_t attr=0;attr<NV2A_VSH_INPUTS;attr++)
                fetch_attr(&s_gpu.attr[attr],s_gpu.idx[sample],in[attr]);
            if (nv2a_vsh_run((const float (*)[4])in,&out))
                fprintf(stderr,"[FTRACE native] v%u pos=%g,%g,%g,%g d0=%g,%g,%g,%g uv=%g,%g,%g,%g\n",
                    sample,out.pos[0],out.pos[1],out.pos[2],out.pos[3],
                    out.d0[0],out.d0[1],out.d0[2],out.d0[3],
                    out.tex[0][0],out.tex[0][1],out.tex[0][2],out.tex[0][3]);
        }
    }
    NG_SECT_BEGIN(NG_SECT_KEYS); /* reWW diag */
    const int same_program = same && !same_keys; /* reT2T */
    simple = same_program ? s_same.simple : ng_simple_combiner();
    draw->key.translated_vs=ng_translated_vs(words,pcount); /* RE-SoT: both targets. */
    s_ng.translated_vsh_draws+=draw->key.translated_vs!=NULL;
#if RESOT_RUNTIME_RETAIL
    {
        /* reWW: built once per program, kept in the program cache's entry. */
        uint32_t *small_state, *small_count;
        uint32_t *compact_words = nv2a_vsh_program_small(&small_state, &small_count);
        int eligible;
        uint32_t compact_count;
        if (!*small_state) {
            eligible = resot_native_pack_small_vsh(words,pcount,compact_words);
            *small_count = eligible ? resot_native_trim_small_vsh(compact_words,pcount) : 0;
            *small_state = eligible ? 2u : 1u;
        }
        eligible = *small_state == 2u; compact_count = *small_count;
        /* RE-SoT: this variant retains four packed inputs and only the
         * outputs consumed by the one-stage fragment shaders: d0/fog/t0. */
        draw->key.small_vsh = !draw->key.translated_vs && s_ng.small_vs && eligible && ninputs <= 4 && simple &&
            !raw_res && !(resident == 1 && res->raw_streams); /* reWW: raw streams need the full program */
        if (draw->key.small_vsh) { words = compact_words; pcount = compact_count; } /* RE-SoT */
        s_ng.small_vsh_draws += draw->key.small_vsh;
    }
#endif
    draw->key.shader = simple ? (simple == 2 ? 7 : 5) : 4; /* RE-SoT: exact opaque fragment specialization. */
    draw->key.specialized_ps=same_program ? s_same.spec :
        draw->key.shader==4 ? ng_specialized_ps(draw->pc) : ng_short_simple_ps(draw->pc); /* RE-SoT; reWW */
    s_same.simple = simple; s_same.spec = draw->key.specialized_ps; /* reT2T: only read while s_same.ok */
    s_ng.spec_ps_draws+=draw->key.specialized_ps!=0; /* RE-SoT */
    ng_fs_diag(draw,s_gpu.idx_count,"GPU-program"); /* RE-SoT: big hall diagnostic */
    NG_SECT_END(NG_SECT_KEYS);
    s_ng.guest_draws++; if (draw->key.shader >= 5) s_ng.simple_draws++;
    draw->vc.fogp[0] = s_gpu.fog_param[0]; draw->vc.fogp[1] = s_gpu.fog_param[1];
    draw->vc.fogp[2] = (float)s_gpu.fog_mode; draw->vc.fogp[3] = s_gpu.fog_enable ? 1.0f : 0.0f;

#if defined(__SWITCH__)
    const uint64_t ng_geom_t1 = NG_TIMING ? ng_now() : 0; /* RE-SoT: NG_SECT_GEOM, second part (no count) */
#endif
    if(resident==1) {
        nv=res->vertices; ni=res->indices;
        draw->offset=res->vertex_offset; draw->first_index=res->index_offset/2;
        draw->reused_geometry=1; draw->resident=1;
        if(res->raw_streams) { /* reWW: stored as raw guest streams */
            const NvDirectResident *r=res;
            draw->key.raw_streams=r->raw_streams;
            for(uint32_t k=0;k<r->raw_streams;k++) {
                draw->key.raw_stride[k]=r->raw_stride[k];
                draw->raw_off[k]=r->vertex_offset+r->raw_off[k];
            }
            for(uint32_t k=0;k<8;k++) draw->key.raw_attr[k]=r->raw_attr[k];
            draw->key.vertex_stride=0; draw->offset=0;
        }
    } else if(reused) {
        nv=geometry->vertices; ni=geometry->indices;
        draw->offset=geometry->vertex_offset; draw->first_index=geometry->index_offset/2;
        draw->reused_geometry=1; draw->reused_bytes=nv*stride;
    } else {
#if defined(__SWITCH__)
    /* only draws the geometry cache cannot hold (no entry: inline vertices,
     * ...): a cacheable miss is converted and stored, and reused next frame */
    /* run 33: also a cacheable mesh that missed twice in a row -- its
     * vertices change every frame (animation, effects), storing them buys
     * nothing */
    if(resident==2 && raw_res) {
        /* reWW: stored (or, over budget, queued) as raw guest streams */
        if(!ng_raw_resident_store(draw,direct,res,&resident_key,&raw_layout,inputs,ninputs,n,&nv,&ni)) resident=0;
    } else
    if(!resident && (!geometry || geometry->miss_streak>=2) && !draw->key.small_vsh &&
       ng_raw_vertices(draw,inputs,ninputs,n,&nv,&ni)) {
        /* RE-SoT (run 32): raw guest vertices queued; no conversion */
    } else
#endif
    {
    vout = resident ? s_ng.res_upload+s_ng.res_upload_bytes : s_ng.queued_vertices + s_ng.queued_bytes;
    /* RE-SoT: a resident draw's indices follow its vertices; their place is known
     * only once the distinct vertices are counted. */
    iout = resident ? ng_resident_iout : (uint16_t *)(s_ng.queued_indices + s_ng.queued_index_bytes);
    FetchPlan plan[NV2A_VSH_INPUTS]; /* RE-SoT: fetch_attr's checks once per batch. */
    for (a = 0; a < ninputs; a++) fetch_plan(&s_gpu.attr[inputs[a]], &plan[a]);
    if (++batch_id == 0) { memset(stamp, 0, sizeof stamp); batch_id = 1; }
    for (i = 0; i < n; i++) {
        uint16_t ix = s_gpu.idx[i];
        float (*slot)[4];
        if (stamp[ix] == batch_id) continue;
        stamp[ix] = batch_id;
        remap[ix] = (uint16_t)nv;
        slot = (float (*)[4])(vout + (size_t)nv * stride);
        for (a = 0; a < ninputs; a++)
            fetch_planned(&plan[a], ix, slot[a]);
        for (; a < slots; a++)
            slot[a][0] = slot[a][1] = slot[a][2] = slot[a][3] = 0.0f;
        nv++;
    }
#define NG_IDX(x, y, z) do { iout[ni] = remap[s_gpu.idx[x]]; \
        iout[ni + 1] = remap[s_gpu.idx[y]]; iout[ni + 2] = remap[s_gpu.idx[z]]; \
        ni += 3; } while (0)
    switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3) NG_IDX(i, i + 1, i + 2);
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) NG_IDX(i + 1, i, i + 2);      /* keep the winding */
            else       NG_IDX(i, i + 1, i + 2);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++) NG_IDX(0, i, i + 1);
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            NG_IDX(i, i + 1, i + 2);
            NG_IDX(i, i + 2, i + 3);
        }
        break;
    default:                                         /* quad strip */
        for (i = 0; i + 3 < n; i += 2) {
            NG_IDX(i, i + 1, i + 3);
            NG_IDX(i, i + 3, i + 2);
        }
        break;
    }
#undef NG_IDX
    if(resident && ni) {
        memcpy(vout+(size_t)nv*stride,iout,(size_t)ni*2);
        if(ng_resident_store(res,&resident_key,nv,ni,nv*stride)) {
            draw->offset=res->vertex_offset; draw->first_index=res->index_offset/2;
            draw->reused_geometry=1; draw->resident=1;
        } else {
            /* RE-SoT: over the source budget: this draw has no resident copy, so
             * it goes in the ring with what was just converted. */
            ng_queue_reserve(n*stride,n*6+4);
            s_direct_res_ring++;
            memcpy(s_ng.queued_vertices+s_ng.queued_bytes,vout,(size_t)nv*stride);
            memcpy(s_ng.queued_indices+s_ng.queued_index_bytes,iout,(size_t)ni*2);
            resident=0;
            draw->offset=s_ng.queued_bytes; draw->first_index=s_ng.queued_index_bytes/2;
            s_ng.queued_bytes+=nv*stride;
            s_ng.queued_index_bytes+=(ni*2+3)&~3u;
        }
    } else {
    /* RE-SoT: offsets are reserved in this generation before queuing. The
     * single copy pass uploads all misses before any cached/fresh draws. */
    if(ni && geometry && resot_geometry_store(&s_ng.geometry,geometry,&geometry_key,s_gpu.idx,
            (const uint8_t*)xbox_GetMemoryOffset())) {
        geometry->generation=s_ng.geometry_generation;
        geometry->vertex_offset=((s_ng.vertex_offset+127u)&~127u)+s_ng.queued_bytes;
        geometry->index_offset=s_ng.index_offset+s_ng.queued_index_bytes;
        geometry->vertices=nv; geometry->indices=ni;
    }
    draw->offset=s_ng.queued_bytes; draw->first_index=s_ng.queued_index_bytes/2;
    s_ng.queued_bytes+=nv*stride;
    s_ng.queued_index_bytes+=(ni*2+3)&~3u;
    }
    }
    }
#if defined(__SWITCH__)
    if (NG_TIMING && ng_geom_t1) s_ng_sect[NG_SECT_GEOM][0] += ng_now() - ng_geom_t1;
#endif
    if (ni) {
        uint32_t cgen = nv2a_vsh_constant_generation(), pgen = nv2a_vsh_program_generation();
        /* RE-SoT (run 35): only the constants the program can read
         * (nv2a_vsh_gpu_const_count: every one for a0-relative programs) --
         * the 3 KB snapshot per draw was most of the executor's memmove (9.5%
         * of its samples, console run 33). vs_uber runs the same program and
         * reads the same ones. A later draw sharing the snapshot that reads
         * further gets the rest copied then (same constants generation). */
        const NgTranslatedVertex *dense = draw->key.translated_vs && draw->key.translated_vs->dense && !draw->key.small_vsh ? draw->key.translated_vs : NULL; /* reT2T */
        uint32_t cneed = draw->key.small_vsh ? 0 : nv2a_vsh_gpu_const_count() * 16u;
        if (!cneed || cneed > sizeof s_ng.cpool[0]) cneed = sizeof s_ng.cpool[0];
        if (dense) {
            if (!s_ng.ccount || s_ng.c_gen != cgen || s_ng.c_dense != dense) {
                const float *c = nv2a_vsh_constants();
                float *to = (float *)s_ng.cpool + 4 * (size_t)s_ng.ccount;
                for (uint32_t k = 0; k < dense->dense; k++) memcpy(to + 4 * k, c + 4 * dense->map[k], 16);
                s_ng.c_at = s_ng.ccount; s_ng.ccount += dense->dense;
                s_ng.c_gen = cgen; s_ng.c_dense = dense;
            }
        } else if (!s_ng.ccount || s_ng.c_gen != cgen || s_ng.c_dense) {
            memcpy((float *)s_ng.cpool + 4 * (size_t)s_ng.ccount, nv2a_vsh_constants(), cneed);
            s_ng.c_at = s_ng.ccount; s_ng.ccount += NV2A_VSH_CONSTANTS;
            s_ng.cpool_len = cneed;
            s_ng.c_gen = cgen; s_ng.c_dense = NULL;
        } else if (cneed > s_ng.cpool_len) {
            memcpy((uint8_t *)s_ng.cpool + 16 * (size_t)s_ng.c_at + s_ng.cpool_len,
                   (const uint8_t *)nv2a_vsh_constants() + s_ng.cpool_len, cneed - s_ng.cpool_len);
            s_ng.cpool_len = cneed;
        }
        if (draw->key.translated_vs) {} /* reT2T: NG_PSLOT_OWN */
        else if (!s_ng.pcount || s_ng.p_gen != pgen || s_ng.p_small != draw->key.small_vsh) { /* RE-SoT */
            memcpy(s_ng.ppool[s_ng.pcount++], words, (size_t)pcount * 16);
            s_ng.p_gen = pgen;
            s_ng.p_small = draw->key.small_vsh; /* RE-SoT: distinguish the remapped snapshot. */
        }
        if (s_same.ok && s_same.pc_serial == s_ng_queue_serial) draw->fslot = s_same.pc_slot;
        else {
            draw->fslot = ng_pc_keep(draw->pc);
            if (s_same.ok) { s_same.pc_serial = s_ng_queue_serial; s_same.pc_slot = draw->fslot; } /* s_same.pc: these very bytes */
        }
        draw->cslot = s_ng.c_at; draw->pslot = draw->key.translated_vs ? NG_PSLOT_OWN : s_ng.pcount - 1; draw->pcount = pcount;
        draw->cbytes = draw->key.small_vsh ? 0 : nv2a_vsh_gpu_const_count() * 16u; /* RE-SoT */
        draw->cdense = dense ? dense->dense : 0; /* reT2T */
        draw->count=nv; draw->index_count=ni; /* RE-SoT: cache hits retain their absolute ranges. */
        if (draw != &s_ng.queued[s_ng.queued_count]) s_ng.queued[s_ng.queued_count] = *draw; /* flushed meanwhile */
        s_ng.queued_count++;
        ng_mark(s); s_hw.draws++; s_hw.gpu_vsh_batches++; s_hw.tris += ni/3;
        s_gpu.tris_drawn += ni/3; s_gpu.xf_drawn += ni/3;
        s_hw_stat_verts += nv;
        ng_enc_kick(); /* reWW */
    }
    LeaveCriticalSection(&s_hw.lock);
#if defined(__SWITCH__)
    if (t0.QuadPart)
#endif
    {
    QueryPerformanceCounter(&t1);
    s_hw_stat_draw_ticks += (uint64_t)(t1.QuadPart - t0.QuadPart);
    }
    return 1;
}

/* RE-SoT: full-screen draws also implement masked/scissored guest clears. */
static void ng_blit(SDL_GPUTexture *target_image, SDL_GPUTextureFormat format,
                    SDL_GPUTexture *image, const SDL_GPUViewport *vp, const SDL_Rect *sc,
                    int shader, uint32_t mask, const float *solid, int clear)
{
    NgPipelineKey key = {0};
    SDL_GPUColorTargetInfo target = {0};
    SDL_GPUTextureSamplerBinding tex = {image, s_ng.linear};
    SDL_GPURenderPass *pass;
    SDL_GPUGraphicsPipeline *pipeline;
    if (ng_sampler_budget(1)) ng_submit(); /* RE-SoT: D3D12 sampler-heap budget. */
    key.shader = shader; key.mask = mask; key.format = format;
    if (shader == 3) { key.blend = 1; key.src = 0x302; key.dst = 0x303; }
    pipeline = ng_pipeline(&key,0);
    if (!pipeline) ng_fail("create blit pipeline");
    target.texture = target_image; target.store_op = SDL_GPU_STOREOP_STORE;
    target.load_op = clear ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
    target.clear_color.a = 1;
    pass = SDL_BeginGPURenderPass(ng_cmd(), &target, 1, NULL);
    if (!pass) ng_fail("blit pass");
    s_ng.stat_passes++;
    SDL_BindGPUGraphicsPipeline(pass, pipeline);
    SDL_SetGPUViewport(pass, vp);
    if (sc) SDL_SetGPUScissor(pass, sc);
    if (shader == 2) {
        HwPsConst pc = {0};
        memcpy(pc.finc0, solid, 16);
        SDL_PushGPUFragmentUniformData(s_ng.cmd, 0, &pc, sizeof pc);
        /* RE-SoT: host fills replaced slot zero outside the guest cache. */
        s_ng.pc_valid = 0;
    } else SDL_BindGPUFragmentSamplers(pass, 0, &tex, 1);
    SDL_DrawGPUPrimitives(pass, 3, 1, 0, 0);
    if (shader != 2) s_ng.command_samplers++;
    SDL_EndGPURenderPass(pass);
}
static void ng_clear(uint32_t param)
{
    if (!s_gpu.color_offset) ng_shadow_log("clear", param);
    ng_flush_draws(); /* RE-SoT: the clear follows all preceding guest draws. */
    NgSurface *s = ng_surface();
    uint32_t x0 = s_gpu.clip_x, y0 = s_gpu.clip_y;
    uint32_t x1 = x0+s_gpu.clip_w, y1 = y0+s_gpu.clip_h;
    if (!s) return;
    if (s_hw.clear_rect_set) {
        uint32_t cx0 = s_hw.clear_rect_h&65535, cx1 = (s_hw.clear_rect_h>>16)+1;
        uint32_t cy0 = s_hw.clear_rect_v&65535, cy1 = (s_hw.clear_rect_v>>16)+1;
        if (cx0 > x0) x0 = cx0; if (cy0 > y0) y0 = cy0;
        if (cx1 < x1) x1 = cx1; if (cy1 < y1) y1 = cy1;
    }
    if ((param&3) && x1 > x0 && y1 > y0 && ng_depth(s)) {
        SDL_GPUDepthStencilTargetInfo ds = {0};
        SDL_GPURenderPass *pass;
        ds.texture = s->depth;
        ds.load_op = (param&1) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        ds.stencil_load_op = (param&2) ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        ds.store_op = ds.stencil_store_op = SDL_GPU_STOREOP_STORE;
        ds.clear_depth = (float)(hw_zmax_bits() == 65535 ? s_gpu.zstencil_clear&65535 : s_gpu.zstencil_clear>>8)/hw_zmax_bits();
        ds.clear_stencil = s_gpu.zstencil_clear&255;
        if (x0 == 0 && y0 == 0 && x1 >= s->w && y1 >= s->h && s_ng.fold_clears) {
            NgDepth *d = ng_depth_entry(s->depth);
            /* RE-SoT: the queue is empty here (flushed above), so the next
             * pass on this image comes after the clear in guest order. */
            d->clear_mask |= param&3;
            if (param&1) d->clear_depth = ds.clear_depth;
            if (param&2) d->clear_stencil = ds.clear_stencil;
            s_ng.stat_folded_clears++;
        } else if (x0 == 0 && y0 == 0 && x1 >= s->w && y1 >= s->h) {
            pass = SDL_BeginGPURenderPass(ng_cmd(), NULL, 0, &ds);
            if (!pass) ng_fail("clear depth");
            SDL_EndGPURenderPass(pass);
            s_ng.stat_passes++;
        } else if (s->zonly && param == 1 && (ng_depth_entry(s->depth)->clear_mask&1) &&
                   ng_depth_entry(s->depth)->clear_depth == ds.clear_depth) {
            /* reT2T: a part of a shadow map whose whole clear to the same depth still waits */
        } else {
            /* RE-SoT: load-op CLEAR ignores scissor. Draw a depth-only
             * fullscreen triangle through the requested rectangle instead.
             * A constant viewport depth supplies the exact clear value. */
            NgPipelineKey key = {0};
            SDL_GPUColorTargetInfo ct = {0};
            SDL_GPUViewport vp = {0,0,(float)ng_px(s->w,s->sc),(float)ng_py(s->h,s->sc),ds.clear_depth,ds.clear_depth};
            SDL_Rect sc = {(int)ng_px(x0,s->sc),(int)ng_py(y0,s->sc),
                (int)(ng_px(x1,s->sc)-ng_px(x0,s->sc)),(int)(ng_py(y1,s->sc)-ng_py(y0,s->sc))};
            HwPsConst pc = {0};
            key.shader = 2; key.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
            key.depth = 2 | ((param&1) != 0); key.write = (param&1) != 0;
            key.cmp = 0x207; key.clear_stencil = (param&2) != 0;
            ct.texture = s->color; ct.load_op = SDL_GPU_LOADOP_LOAD; ct.store_op = SDL_GPU_STOREOP_STORE;
            ds.load_op = ds.stencil_load_op = SDL_GPU_LOADOP_LOAD;
            SDL_GPUGraphicsPipeline *pipeline = ng_pipeline(&key,0);
            if (!pipeline) ng_fail("create depth-clear pipeline");
            ng_settle_color(s); ng_settle_depth(s->depth); /* RE-SoT: this pass loads both. */
            pass = SDL_BeginGPURenderPass(ng_cmd(),&ct,1,&ds);
            if (!pass) ng_fail("rectangle depth clear");
            s_ng.stat_passes++;
            SDL_BindGPUGraphicsPipeline(pass,pipeline);
            SDL_SetGPUViewport(pass,&vp); SDL_SetGPUScissor(pass,&sc);
            SDL_SetGPUStencilReference(pass,ds.clear_stencil);
            SDL_PushGPUFragmentUniformData(s_ng.cmd,0,&pc,sizeof pc);
            s_ng.pc_valid = 0;
            SDL_DrawGPUPrimitives(pass,3,1,0,0);
            SDL_EndGPURenderPass(pass);
        }
    }
    if ((param&0xF0) && x1 > x0 && y1 > y0) {
        float color[4];
        SDL_GPUViewport vp = {0, 0, (float)ng_px(s->w,s->sc), (float)ng_py(s->h,s->sc), 0, 1};
        SDL_Rect sc;
        hw_color4(s_gpu.clear_color, color);
        ng_scissor_rect(s, x0, y0, x1, y1, &sc); /* reWW */
        if (s_ng.fold_clears && (param&0xF0) == 0xF0 && x0 == 0 && y0 == 0 && x1 >= s->w && y1 >= s->h) {
            /* RE-SoT: same value as ps_solid's finc0, in the image's channels. */
            s->clear_color.r = color[0]; s->clear_color.g = color[1];
            s->clear_color.b = color[2]; s->clear_color.a = color[3];
            s->clear_pending = 1;
            s_ng_tex_epoch++; s_ng_epoch_site[3]++;
            s_ng.stat_folded_clears++;
        } else {
            ng_settle_color(s);
            ng_blit(s->color, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, NULL, &vp, &sc, 2, (param>>4)&15, color, 0);
        }
        ng_mark(s);
    }
    s_gpu.clears++;
}
#if (defined(__ANDROID__) || defined(__SWITCH__))
/* RE-SoT (run 39): the debug/options panel straight over the presented
 * image when ng_compose took the exact-copy path. Same placement as there. */
static int s_ng_panel_at_present;
static void ng_panel_over(SDL_GPUTexture *dst, SDL_GPUTextureFormat format, uint32_t bw, uint32_t bh)
{
    const uint32_t *pixels;
    uint32_t w, h;
    SDL_GPUViewport vp;
    float scale;
    if (!xbox_FramebufferDebugPanelGet(&pixels,&w,&h) || !w || !h) return;
    scale = bh/720.0f;
    if (scale < 0.75f) scale = 0.75f;
    if ((w+16)*scale > bw) scale = (float)bw/(w+16);
    if (!s_ng.panel || s_ng.panel_w != w || s_ng.panel_h != h) {
        if (s_ng.panel) SDL_ReleaseGPUTexture(s_ng.device,s_ng.panel);
        s_ng.panel = ng_image(w,h,0,1,SDL_GPU_TEXTUREUSAGE_SAMPLER,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
        s_ng.panel_w = w; s_ng.panel_h = h;
    }
    ng_upload_cycle(s_ng.panel,pixels,w,h,1,0,1);
    vp.x = vp.y = 8*scale; vp.w = w*scale; vp.h = h*scale; vp.min_depth = 0; vp.max_depth = 1;
    ng_blit(dst,format,s_ng.panel,&vp,NULL,3,15,NULL,0);
}
#endif
static void ng_compose(void)
{
    ng_flush_draws(); /* RE-SoT: snapshot the completed guest surface. */
    if (s_ng.front) ng_settle_color(s_ng.front); /* RE-SoT: cleared and not drawn since. */
    uint32_t bw, bh, w, h, rect[4], serial;
    const uint32_t *pixels;
    RECT client;
    SDL_GPUViewport vp;
    float pw, ph, px, py;
    SDL_GPUColorTargetInfo target = {0};
    SDL_GPURenderPass *pass;
#if defined(_WIN32)
    GetClientRect(s_hw.hwnd, &client);
#else
    {   /* RE-SoT (Android): the swapchain's size is the window's in pixels. */
        int cw = 0, ch = 0;
        SDL_GetWindowSizeInPixels(s_ng.window, &cw, &ch);
        client.left = client.top = 0; client.right = cw; client.bottom = ch;
    }
#endif
    if (client.right < 16 || client.bottom < 16) return;
    bw = client.right; bh = client.bottom;
#if (defined(__ANDROID__) || defined(__SWITCH__))
    /* RE-SoT: without host overlays and letterboxing, preserve the frame at
     * its existing internal resolution, then upscale once in ng_present.
     * The old path upscaled into a full-display intermediate, stored it,
     * and sampled all those pixels again. An exact ordered copy retains
     * deferred-present lifetime without lowering the game's resolution. */
    if (s_ng.front) {
        const uint32_t *unused_pixels;
        uint32_t ow,oh,orct[4],oserial;
        uint32_t fw=ng_px(s_ng.front->w,s_ng.front->sc), fh=ng_py(s_ng.front->h,s_ng.front->sc);
        int64_t aspect_error=(int64_t)fw*bh-(int64_t)fh*bw;
        /* RE-SoT (run 39): the FPS/options panel no longer forces the slow
         * path (a 1280x720 compose pass, then a second full copy to the
         * swapchain image, ~1.1 ms of GPU a frame): ng_present draws it over
         * the upscaled picture instead (ng_panel_over). */
        if (fw<=bw && fh<=bh && llabs(aspect_error)<=(int64_t)bw &&
            !xbox_FramebufferOverlayGet(&unused_pixels,&ow,&oh,orct,&oserial)) {
            SDL_GPUTextureLocation from={0},to={0};
            SDL_GPUCopyPass *copy;
            if (!s_ng.composed || s_ng.compose_w!=fw || s_ng.compose_h!=fh) {
                if(s_ng.composed) SDL_ReleaseGPUTexture(s_ng.device,s_ng.composed);
                s_ng.composed=ng_image(fw,fh,0,1,SDL_GPU_TEXTUREUSAGE_COLOR_TARGET|SDL_GPU_TEXTUREUSAGE_SAMPLER,
                                        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
                s_ng.compose_w=fw; s_ng.compose_h=fh;
                { static unsigned told; /* RE-SoT (run 39): every dynamic-resolution step resizes it */
                  if (told++ < 20) fprintf(stderr,"[POWER] exact frame snapshot %ux%u, display %ux%u\n",fw,fh,bw,bh); } /* RE-SoT: observe use, not assumed power savings. */
            }
            from.texture=s_ng.front->color; to.texture=s_ng.composed;
            copy=SDL_BeginGPUCopyPass(ng_cmd());
            if(!copy) ng_fail("frame snapshot");
            SDL_CopyGPUTextureToTexture(copy,&from,&to,fw,fh,1,true);
            SDL_EndGPUCopyPass(copy);
            s_ng.movie_log=0; s_ng.movie_composes=0;
            s_ng_panel_at_present=1;
            s_hw.pending_present=1;
            return;
        }
    }
    s_ng_panel_at_present=0;
#endif
    if (!s_ng.composed || bw != s_ng.compose_w || bh != s_ng.compose_h) {
        if (s_ng.composed) SDL_ReleaseGPUTexture(s_ng.device, s_ng.composed);
        s_ng.composed = ng_image(bw,bh,0,1,SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
                                 SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
        s_ng.compose_w = bw; s_ng.compose_h = bh;
    }
    /* RE-SoT: combine the background clear with the front-surface draw.
     * Tile GPUs otherwise store and reload a full display-sized attachment. */
    if (!s_ng.front) {
    target.texture = s_ng.composed; target.load_op = SDL_GPU_LOADOP_CLEAR;
    target.store_op = SDL_GPU_STOREOP_STORE; target.clear_color.a = 1;
    pass = SDL_BeginGPURenderPass(ng_cmd(), &target, 1, NULL);
    if (!pass) ng_fail("compose clear");
    SDL_EndGPURenderPass(pass);
    }
    if (bw > bh*s_hw.aspect) { ph = (float)bh; pw = bh*s_hw.aspect; }
    else { pw = (float)bw; ph = bw/s_hw.aspect; }
    px = (bw-pw)*0.5f; py = (bh-ph)*0.5f;
    vp.x = px; vp.y = py; vp.w = pw; vp.h = ph; vp.min_depth = 0; vp.max_depth = 1;
    if (s_ng.front)
        ng_blit(s_ng.composed, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, s_ng.front->color, &vp, NULL, 1, 15, NULL, 1);
    if (xbox_FramebufferOverlayGet(&pixels, &w, &h, rect, &serial) && w && h) {
        /* RE-SoT: movies often issue no FLIP_STALL; guest FPS cannot measure
         * their presenter. Report compositions, not claimed decoded frames. */
        DWORD now = GetTickCount();
        if (!s_ng.movie_log) s_ng.movie_log = now;
        ++s_ng.movie_composes;
        if (now-s_ng.movie_log >= 1000) {
            fprintf(stderr,"[HW native] movie composition %.1f Hz\n",
                    s_ng.movie_composes*1000.0/(now-s_ng.movie_log));
            s_ng.movie_log = now; s_ng.movie_composes = 0;
        }
        float mw = ph*(4.0f/3.0f), mx = px+(pw-mw)*0.5f;
        if (!s_ng.overlay || s_ng.overlay_w != w || s_ng.overlay_h != h) {
            if (s_ng.overlay) SDL_ReleaseGPUTexture(s_ng.device,s_ng.overlay);
            s_ng.overlay = ng_image(w,h,0,1,SDL_GPU_TEXTUREUSAGE_SAMPLER,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
            s_ng.overlay_w = w; s_ng.overlay_h = h; s_ng.overlay_serial = serial-1;
        }
        /* The overlay (a movie frame) changes only when its serial moves. */
        if (s_ng.overlay_serial != serial) {
            ng_upload_cycle(s_ng.overlay, pixels, w,h,1,0,1);
            s_ng.overlay_serial = serial;
        }
        vp.x = mx+rect[0]*mw/640; vp.y = py+rect[1]*ph/480;
        vp.w = rect[2]*mw/640; vp.h = rect[3]*ph/480;
        ng_blit(s_ng.composed,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,s_ng.overlay,&vp,NULL,1,15,NULL,0);
    }
    else { s_ng.movie_log = 0; s_ng.movie_composes = 0; }
    /* RE-SoT: F8 Show triggers: over the picture, under the panels. */
    if (xbox_FramebufferDebugLinesGet(&pixels,&w,&h) && w && h) {
        if (!s_ng.lines)
            s_ng.lines = ng_image(w,h,0,1,SDL_GPU_TEXTUREUSAGE_SAMPLER,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
        ng_upload_cycle(s_ng.lines,pixels,w,h,1,0,1);
        vp.x = px; vp.y = py; vp.w = pw; vp.h = ph;
        ng_blit(s_ng.composed,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,s_ng.lines,&vp,NULL,3,15,NULL,0);
    }
    if (xbox_FramebufferDebugPanelGet(&pixels,&w,&h) && w && h) {
        float scale = bh/720.0f;
        if (scale < 0.75f) scale = 0.75f;
        if ((w+16)*scale > bw) scale = (float)bw/(w+16);
        if (!s_ng.panel || s_ng.panel_w != w || s_ng.panel_h != h) {
            if (s_ng.panel) SDL_ReleaseGPUTexture(s_ng.device,s_ng.panel);
            s_ng.panel = ng_image(w,h,0,1,SDL_GPU_TEXTUREUSAGE_SAMPLER,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
            s_ng.panel_w = w; s_ng.panel_h = h;
        }
        ng_upload_cycle(s_ng.panel,pixels,w,h,1,0,1);
        vp.x = vp.y = 8*scale; vp.w = w*scale; vp.h = h*scale;
        ng_blit(s_ng.composed,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,s_ng.panel,&vp,NULL,3,15,NULL,0);
    }
    /* RE-SoT: the F8 mode's name, top right, over both game and movies. */
    if (xbox_FramebufferRenderLabelGet(&pixels,&w,&h) && w && h) {
        float scale = bh/720.0f;
        if (scale < 0.75f) scale = 0.75f;
        if ((w+16)*scale > bw) scale = (float)bw/(w+16);
        if (!s_ng.label)
            s_ng.label = ng_image(w,h,0,1,SDL_GPU_TEXTUREUSAGE_SAMPLER,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
        ng_upload_cycle(s_ng.label,pixels,w,h,1,0,1);
        vp.x = bw-(w+8)*scale; vp.y = 8*scale; vp.w = w*scale; vp.h = h*scale;
        ng_blit(s_ng.composed,SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,s_ng.label,&vp,NULL,3,15,NULL,0);
    }
    s_hw.pending_present = 1;
}
static void ng_present(int sync)
{
    s_ng_frame_id++; /* RE-SoT: ng_resident_valid's frame */
    {   /* reT2T diag */
        static int on = -1; static uint32_t frames;
        if (on < 0) { const char *e = getenv("RESOT_SEEN_LOG"); on = e && *e == '1'; }
        if (++frames >= 300) {
            if (on && (s_ng_seen[0] | s_ng_seen[1] | s_ng_seen[2] | s_ng_seen[3]))
                fprintf(stderr, "[SEEN] f%u, draws in 300 frames: lamps %u, stencil %u, points or lines %u, shadow maps read %u\n", s_hw.frame, s_ng_seen[0], s_ng_seen[1], s_ng_seen[2], s_ng_seen[3]);
            memset(s_ng_seen, 0, sizeof s_ng_seen); frames = 0;
        }
    }
    extern int xbox_FramebufferVSync(void);
    SDL_GPUTexture *swap = NULL;
    SDL_GPUViewport vp;
    uint32_t w,h;
    int pref = xbox_FramebufferVSync();
    int enabled = sync && (pref < 0 ? s_hw.vsync : pref);
    LARGE_INTEGER before, after;
    SDL_GPUPresentMode mode = enabled ? SDL_GPU_PRESENTMODE_VSYNC : SDL_GPU_PRESENTMODE_IMMEDIATE;
    if (!s_hw.pending_present || !s_ng.composed) return;
#if (defined(__ANDROID__) || defined(__SWITCH__))
    {
        /* RE-SoT: an Android SurfaceView can be destroyed while hidden.
         * Adreno then reports an abandoned BufferQueue without reliably
         * returning SURFACE_LOST on SDL's old swapchain acquisition loop.
         * Reclaim only the presentation window, retaining all guest images,
         * shaders, queries and the independent composed frame. Executor only. */
        extern void resot_android_wait_foreground(void);
        extern unsigned resot_android_resume_generation(void);
        unsigned generation;
        resot_android_wait_foreground();
        generation=resot_android_resume_generation();
        if (generation != s_ng.resume_generation) {
            if (!SDL_GetPointerProperty(SDL_GetWindowProperties(s_ng.window),
                    SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER,NULL)) return;
            ng_submit();
            SDL_ReleaseWindowFromGPUDevice(s_ng.device,s_ng.window);
            if (!SDL_ClaimWindowForGPUDevice(s_ng.device,s_ng.window))
                ng_fail("reclaim Android presentation surface");
            s_ng.present_mode=-1;
            s_ng.resume_generation=generation;
            fprintf(stderr,"[POWER] Vulkan presentation surface reclaimed (%u)\n",generation);
        }
    }
#endif
    /* RE-SoT: Android may temporarily lose its surface while backgrounded.
     * Defer presentation until it is usable instead of treating that as fatal. */
    if (SDL_GetWindowFlags(s_ng.window) & SDL_WINDOW_MINIMIZED) return;
    QueryPerformanceCounter(&before);
    /* RE-SoT: with VSync off and no tearing support, mailbox still lets the
     * game run unthrottled; plain VSync would silently ignore the option. */
    /* RE-SoT: asked once per requested mode and swapchain, not every frame: on
     * Vulkan with the NVIDIA driver the query enumerates display devices through
     * GDI, about 13% of the executor's samples in a heavy retail scene
     * (RESOT_PROFILE_MS, Windows, 2026-11-02). */
    {
        static int requested = -1, resolved = -1;
        if (requested != (int)mode || resolved < 0 || s_ng.present_mode < 0) {
            requested = (int)mode;
            if (!SDL_WindowSupportsGPUPresentMode(s_ng.device,s_ng.window,mode))
                mode = !enabled && SDL_WindowSupportsGPUPresentMode(s_ng.device,s_ng.window,SDL_GPU_PRESENTMODE_MAILBOX)
                    ? SDL_GPU_PRESENTMODE_MAILBOX : SDL_GPU_PRESENTMODE_VSYNC;
            resolved = (int)mode;
        } else mode = (SDL_GPUPresentMode)resolved;
    }
    if (s_ng.present_mode != (int)mode) {
        ng_submit();
        /* RE-SoT: SDL's composition/present support queries can fail while an
         * Android surface is being replaced. Retain the last valid mode and
         * retry next frame; SDL rejects unsupported composition before mutation. */
        if (!SDL_WindowSupportsGPUSwapchainComposition(s_ng.device,s_ng.window,SDL_GPU_SWAPCHAINCOMPOSITION_SDR)) return;
        if (!SDL_SetGPUSwapchainParameters(s_ng.device,s_ng.window,SDL_GPU_SWAPCHAINCOMPOSITION_SDR,mode)) {
            static DWORD last_warning;
            DWORD now=GetTickCount();
            if (!last_warning || now-last_warning>5000) {
                fprintf(stderr,"[HW native] swapchain change deferred: %s\n",SDL_GetError());
                last_warning=now;
            }
            return;
        }
        s_ng.present_mode = (int)mode;
    }
    /* RE-SoT: Vulkan has growing descriptor pools and can submit the guest
     * rendering and presentation together. D3D12 must reserve a fresh heap
     * before acquiring an image, or a budget flush could present it early. */
    if (s_ng.active == 12) ng_submit();
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(ng_cmd(),s_ng.window,&swap,&w,&h)) ng_fail("acquire swapchain");
    if (swap) {
        vp.x = vp.y = 0; vp.w = (float)w; vp.h = (float)h; vp.min_depth = 0; vp.max_depth = 1;
        ng_blit(swap,SDL_GetGPUSwapchainTextureFormat(s_ng.device,s_ng.window),s_ng.composed,&vp,NULL,1,15,NULL,1);
#if (defined(__ANDROID__) || defined(__SWITCH__))
        if (s_ng_panel_at_present)
            ng_panel_over(swap,SDL_GetGPUSwapchainTextureFormat(s_ng.device,s_ng.window),w,h);
#endif
    }
#if defined(__SWITCH__) && defined(REWW_RUNTIME) && REWW_RUNTIME
    {   /* reWW diag (console run 7, left-edge glow): a frame dump also writes the
         * glow target 8078D000's host image (sdl_gpu_deko3d.cpp Submit). */
        extern SDL_GPUTexture *g_resot_aux_dump_tex;
        uint32_t i; const NgSurface *b = NULL;
        for (i = 0; i < HW_MAX_SURFACES; i++) {   /* the most recently drawn, then the tallest */
            const NgSurface *c = &s_ng.surfaces[i];
            if (c->color && (c->offset & 0x0FFFFFFFu) == REWW_GLOW_BASE &&
                (!b || c->frame > b->frame || (c->frame == b->frame && c->h > b->h))) b = c;
        }
        g_resot_aux_dump_tex = b ? b->color : NULL;
        if (s_glow_snap && s_glow_snap_frame == s_hw.frame) g_resot_aux_dump_tex = s_glow_snap; /* RESOT_GLOW_SNAP */
    }
#endif
    ng_submit();
    QueryPerformanceCounter(&after);
    s_hw.present_ticks += (uint64_t)(after.QuadPart-before.QuadPart);
    s_hw.pending_present = 0; s_hw.last_flip_ms = GetTickCount();
}
#if defined(__SWITCH__)
/* RE-SoT (Switch): dynamic resolution. Heavy scenes (console run 37: alleys,
 * fights, fire) need more GPU time a frame than 60 fps leaves; nearly all of
 * it is per-pixel work in the display-sized targets. While the GPU's busy
 * time (the passes' own durations, resot_dk_gpu_busy_us) stays over budget,
 * those targets get fewer lines, in steps of 5% (480 * 5% = 24 lines, so the
 * picture keeps its shape); after a calm second they get them back. Changes
 * take effect at the next frame's first target (ng_surface). Effects' own
 * small targets are not touched. RESOT_DYNAMIC_RES=0 off; _MIN lowest
 * percent (default 65); _BUDGET busy ms aimed under (default 14.0; GPU ticks converted to ns since run 39);
 * _TEST=<frames> alternates 100%/minimum to exercise the resize path;
 * _WALK=<frames> steps 5% down to the minimum and back up, as the console does. */
static int s_drs_cur = 100;
int resot_nx_drs_percent(void) { return s_drs_cur; }   /* the FPS panel (fb_present.c) */
static int s_drs_prev = 100; static uint32_t s_drs_changed_frame;
static uint32_t s_drs_heavy_until[21], s_drs_hold[21]; /* per 5% level: closed until frame */
/* reWW: the step down being checked (from that level), and the hold after steps that did not help */
static int s_drs_check_from; static double s_drs_check_busy, s_drs_check_wait;
static uint32_t s_drs_futile_until, s_drs_futile_hold;
/* frame dumps (sdl_gpu_deko3d.cpp): previous step and frames since the change */
int resot_nx_drs_prev(void) { return s_drs_prev; }
uint32_t resot_nx_drs_age(void) { return s_hw.frame - s_drs_changed_frame; }
static void ng_dynamic_resolution(void)
{
    extern uint32_t resot_dk_gpu_busy_us(uint32_t *seq);
    extern uint64_t resot_dk_gpu_wait_us(void);
    static int enabled = -1, lo = 65, test, walk, walk_dir = -1;
    static double budget = 14.0, avg, avg_wait;
    static uint32_t last_seq, since_change, told, calm;
    static uint64_t last_wait;
    uint64_t wait_now;
    uint32_t seq, us;
    int next;
    if (enabled < 0) {
        const char *e = getenv("RESOT_DYNAMIC_RES");
        enabled = !e || atoi(e) != 0;
        if ((e = getenv("RESOT_DYNAMIC_RES_MIN"))) lo = atoi(e);
        if (lo < 50) lo = 50;
        if (lo > 100) lo = 100;
        lo = lo / 5 * 5;
        if ((e = getenv("RESOT_DYNAMIC_RES_BUDGET"))) budget = atof(e);
        if (budget < 6.0 || budget > 33.0) budget = 14.0;
        if ((e = getenv("RESOT_DYNAMIC_RES_TEST"))) test = atoi(e);
        if ((e = getenv("RESOT_DYNAMIC_RES_WALK"))) walk = atoi(e);
        if ((e = getenv("RESOT_DYNAMIC_RES_FIXED")) && atoi(e) >= 50 && atoi(e) < 100) {
            /* test aid: hold one step for the whole run */
            s_drs_cur = atoi(e) / 5 * 5;
            InterlockedExchange(&s_drs_percent, s_drs_cur);
            fprintf(stderr, "[HW native] dynamic resolution held at %d%%\n", s_drs_cur);
            enabled = 0;
        }
        fprintf(stderr, "[HW native] dynamic resolution: %s (%d%% to 100%%, GPU budget %.1f ms)\n",
                enabled ? "on" : "off", lo, budget);
    }
    if (!enabled) return;
    since_change++;
    next = s_drs_cur;
    if (walk > 0) {
        if (since_change >= (uint32_t)walk) {
            if (s_drs_cur + walk_dir * 5 < lo || s_drs_cur + walk_dir * 5 > 100) walk_dir = -walk_dir;
            next = s_drs_cur + walk_dir * 5;
        }
    } else if (test > 0) {
        if (since_change >= (uint32_t)test) next = s_drs_cur == 100 ? lo : 100;
    } else {
        us = resot_dk_gpu_busy_us(&seq);
        if (seq == last_seq) return;
        last_seq = seq;
        avg = avg > 0 ? avg * 0.75 + us / 1000.0 * 0.25 : us / 1000.0;
        /* RE-SoT (run 43): the passes' durations include the GPU idling for
         * the next piece of a frame when the executor is slow (list splits),
         * so CPU-bound fights read as GPU-heavy: console run 42 dropped to 65%
         * with the GPU busy ~11 ms and the CPU never waiting for it. A lower
         * resolution helps only while the CPU waits for the GPU (WaitFence:
         * frames in flight, ring room, list splits), so it steps down only
         * then, and comes back up after 1.5 s without such waits. */
        wait_now = resot_dk_gpu_wait_us();
        if (last_wait && wait_now >= last_wait)
            avg_wait = avg_wait * 0.75 + (double)(wait_now - last_wait) / 1000.0 * 0.25;
        last_wait = wait_now;
        calm = avg_wait < 0.3 ? calm + 1 : 0;
        /* reWW (console run 13): in CPU-bound fights it stepped 95% -> 70% while
         * "GPU busy" stayed at 14.8 ms at every size (the passes' spans include
         * the GPU idling for the executor's next piece), so the picture got
         * blurrier for nothing. Each step down is now checked a second later:
         * if neither the busy time nor the CPU's waits for the GPU fell, the
         * old size comes back and further steps down wait (20 s, doubling to
         * 160 s while it keeps not helping) unless the waits get large. */
        if (s_drs_check_from && since_change >= 60) {
            int helped = avg < s_drs_check_busy * 0.93 || avg_wait < s_drs_check_wait * 0.6;
            if (!helped) {
                s_drs_futile_hold = s_drs_futile_hold ? (s_drs_futile_hold * 2 > 9600 ? 9600 : s_drs_futile_hold * 2) : 1200;
                s_drs_futile_until = s_hw.frame + s_drs_futile_hold;
                s_drs_heavy_until[s_drs_check_from / 5] = 0;
                next = s_drs_check_from;
                if (told < 400)
                    fprintf(stderr, "[HW native] dynamic resolution: %d%% did not lighten the GPU (busy %.1f -> %.1f ms,"
                            " waits %.1f -> %.1f ms); back to %d%%, no step down for %u s\n", s_drs_cur,
                            s_drs_check_busy, avg, s_drs_check_wait, avg_wait, next, s_drs_futile_hold / 60);
            } else s_drs_futile_hold = 0;
            s_drs_check_from = 0;
            if (next != s_drs_cur) goto drs_apply;
        }
        if (avg > budget + 0.75 && avg_wait >= 1.0 && since_change >= 12 && s_drs_cur > lo &&
            !s_drs_check_from &&   /* reWW: one step at a time while it is being checked */
            (s_hw.frame >= s_drs_futile_until || avg_wait >= 4.0)) {
            /* per-pixel work goes with the square of the scale */
            next = (int)(s_drs_cur * sqrt((budget - 0.5) / avg)) / 5 * 5;
            if (next >= s_drs_cur) next = s_drs_cur - 5;
            if (next < lo) next = lo;
            s_drs_check_from = s_drs_cur; s_drs_check_busy = avg; s_drs_check_wait = avg_wait;   /* reWW */
            {   /* close this level for a while (see the step up) */
                int l = s_drs_cur / 5;
                uint32_t hold = s_hw.frame < s_drs_heavy_until[l] + 600u ? s_drs_hold[l] * 2 : 300;
                if (hold < 300) hold = 300;
                if (hold > 2400) hold = 2400;
                s_drs_hold[l] = hold;
                s_drs_heavy_until[l] = s_hw.frame + hold;
            }
        } else if (s_drs_cur < 100 && since_change >= 45) {
            double up = (s_drs_cur + 5) / (double)s_drs_cur;
            /* reWW (console run 4): "calm" alone stepped up with the GPU at
             * 16-24 ms (95% -> 100% at 23.9 ms), then 100% measured 25-28 ms and
             * it fell to 65-70%: a saw-tooth every few seconds (shimmer and a
             * hitch at each resize). Calm now only lets it up when the larger
             * size is predicted to stay near the budget. */
            double grown = avg * up * up;
            int to = s_drs_cur + 5;
            /* reWW (console run 5): still a step every ~1 s (85 <-> 90 <-> 95): 85%
             * read 11 ms, 90% then measured ~15 ms, not the 12.3 predicted. A level
             * just left for being too heavy now stays closed for 5 s, doubling when
             * it bounces again (up to 40 s); a clearly lighter scene still opens it. */
            if (grown < budget - 1.5 || (calm >= 90 && grown < budget + 1.0)) {
                if (s_hw.frame >= s_drs_heavy_until[to / 5] || grown < budget - 4.0) next = to;
            }
        }
    }
drs_apply:
    if (next == s_drs_cur) return;
    if (told++ < 400)
        fprintf(stderr, "[HW native] dynamic resolution %d%% -> %d%% (GPU busy %.1f ms/frame, CPU waits for GPU %.1f ms/frame)\n",
                s_drs_cur, next, avg, avg_wait);
    s_drs_prev = s_drs_cur; s_drs_changed_frame = s_hw.frame;
    s_drs_cur = next;
    since_change = 0;
    InterlockedExchange(&s_drs_percent, next);
}
#endif

static void ng_flip(void)
{
    static DWORD last_log;
    static uint32_t last_frame;
    static uint64_t last_draws;
    DWORD now;
    if (s_hw.pending_present) nv2a_hw_flush_present();
    {
        /* RE-SoT test aid: RESOT_TEST_FLIP_DELAY_US=<us> stalls the executor at
         * every flip, standing in for a slow GPU (pacing experiments). */
        static int delay_us = -1;
        if (delay_us < 0) { const char *e = getenv("RESOT_TEST_FLIP_DELAY_US"); delay_us = e ? atoi(e) : 0; }
        if (delay_us > 0) {   /* a throughput limit (like a GPU busy that long), not added latency */
            static Uint64 next;
            Uint64 f = SDL_GetPerformanceFrequency(), now = SDL_GetPerformanceCounter();
            Uint64 period = (Uint64)delay_us * f / 1000000ull;
            if (next && now < next) { while ((now = SDL_GetPerformanceCounter()) < next) Sleep(1); }
            next = now + period;
        }
    }
    EnterCriticalSection(&s_hw.lock);
    {
        Uint64 counter=SDL_GetPerformanceCounter();
        if (s_ng.last_flip_counter) {
            double ms=1000.0*(double)(counter-s_ng.last_flip_counter)/(double)SDL_GetPerformanceFrequency();
            if (ms>s_ng.worst_frame_ms) s_ng.worst_frame_ms=ms;
            s_ng.frames_over_33ms+=ms>33.0; s_ng.frames_over_100ms+=ms>100.0;
#if defined(__SWITCH__)
            {
                /* RE-SoT: a frame over 50 ms (the user: stutters when the
                 * camera cuts, e.g. drinking water, dropping off a ledge):
                 * where the executor's time went in that frame, the longest
                 * GPU fence wait and its site, and the title's longest wait.
                 * Executor sections small and no long waits: the time was the
                 * title's own. At most 1500 lines. */
                extern double resot_dk_frame_wait(const char **);
                extern double xbox_Nv2aTitleWaitFrameMax(void);
                static int spikes;
                const char *site = "";
                double gpu_wait = resot_dk_frame_wait(&site);
                double title_wait = xbox_Nv2aTitleWaitFrameMax();
                if (ms > 50.0 && spikes < 1500) { /* reT2T: was 300, gone after ten levels */
                    static const char *const names[NG_SECT_COUNT] = {"hash","decode+upload","GPU draws",
                        "CPU draws","constants","present","tex lookups","flushes","pipelines","targets",
                        "tex flushes","rt checks","classify","geometry","prep","keys","state","encode"};
                    char line[640]; int at = 0;
                    line[0] = 0;
                    for (int k = 0; k < NG_SECT_COUNT && at < (int)sizeof line - 48; k++) {
                        double d = (s_ng_sect[k][0]-s_ng_sect_snap[k][0])/19200.0;
                        if (d >= 1.0)
                            at += snprintf(line+at,sizeof line-at," %s %.1f ms (%llu)",names[k],d,
                                           (unsigned long long)(s_ng_sect[k][1]-s_ng_sect_snap[k][1]));
                    }
                    fprintf(stderr,"[SPIKE] %.0f ms frame at %u s, %llu draws: longest GPU wait %.1f ms (%s),"
                            " longest title wait %.1f ms; %llu meshes new/changed, %llu KB geometry uploaded; executor:%s\n",
                            ms,(unsigned)(GetTickCount()/1000),(unsigned long long)(s_hw.draws-s_ng_spike_draws),
                            gpu_wait,site,title_wait,
                            (unsigned long long)(s_direct_res_new+s_direct_res_changed-s_ng_spike_meshes),
                            (unsigned long long)((s_direct_res_upload-s_ng_spike_upload)>>10),line);
                    spikes++;
                }
            }
#endif
        }
        s_ng.last_flip_counter=counter;
#if defined(__SWITCH__)
        g_resot_flip_tick=ng_now(); /* RE-SoT: main_switch.c's spike sampler */
        g_resot_flip_count++;
        memcpy(s_ng_sect_snap,s_ng_sect,sizeof s_ng_sect_snap);
        s_ng_spike_draws=s_hw.draws;
        s_ng_spike_meshes=s_direct_res_new+s_direct_res_changed;
        s_ng_spike_upload=s_direct_res_upload;
#endif
    }
    {
        /* RE-SoT: keep new driver-compiled pipelines for the next run; the
         * save is skipped when nothing was created since the last one. */
        static DWORD last_save;
        DWORD t = GetTickCount();
        if (s_ng_cache_save && t - last_save >= 5000) {
            last_save = t;
            /* RE-SoT: 2.7 MB through Android's FUSE storage; the compiler
             * thread writes it, not the executor holding s_hw.lock. */
            if (s_ngc.running) {
                SDL_LockMutex(s_ngc.lock);
                s_ngc.save = 1;
                SDL_SignalCondition(s_ngc.cond);
                SDL_UnlockMutex(s_ngc.lock);
            } else if (!s_ng_cache_save(s_ng.device))
                fprintf(stderr, "[HW native] pipeline cache save failed: %s\n", SDL_GetError());
        }
    }
    if (s_ng.largest) s_ng.front = s_ng.largest;
    s_ng.largest = NULL; s_hw.frame++;
#if defined(__SWITCH__)
    ng_dynamic_resolution();
#endif
    hw_diag_sample(); /* RE-SoT: native CPU/GPU timings feed the existing F5/F6 UI. */
    now = GetTickCount();
    if (!last_log) { last_log = now; last_frame = s_hw.frame; last_draws = s_hw.draws; }
    else if (now-last_log >= 5000) {
        /* RE-SoT: optional same-scene A/B. Cache data stays valid while off;
         * re-enabling still checks every source byte and ring generation. */
        const char *geometry_control=getenv("RESOT_NATIVE_GEOMETRY_CONTROL");
        if(geometry_control) {
            FILE *f=fopen(geometry_control,"r");
            if(f) { int value=fgetc(f); fclose(f);
                if(value=='0' || value=='1') s_ng.geometry_enabled=value=='1'; }
        }
        /* RE-SoT: developer-only A/B: bit 0 selects payload batching in the
         * executor, bit 1 disables query pooling. No probe in ordinary runs. */
        const char *control = getenv("RESOT_PB_PAYLOAD_CONTROL");
        if (control) {
            FILE *f = fopen(control,"r");
            if (f) { int mode = fgetc(f); fclose(f);
                if (mode >= '0' && mode <= '3') s_ng_visibility.pool_disabled = ((mode-'0') & 2) != 0; }
        }
        uint32_t frames = s_hw.frame-last_frame;
#if defined(__SWITCH__)
        if (s_ng_timing < 0) {
            const char *e = getenv("RESOT_PERF_SECTIONS");
            s_ng_timing = e && *e == '1';
            fprintf(stderr, "[HW native] per-draw section timers %s (RESOT_PERF_SECTIONS=1 turns them on)\n",
                    s_ng_timing ? "on" : "off");
        }
        if (frames && s_ng_timing > 0) { /* RE-SoT: see NG_SECT_* in nv2a_hw_d3d11.inc */
            static const char *const names[NG_SECT_COUNT] = {"texture hash","texture decode+upload",
                "GPU-program draws","CPU-vertex draws","constants","compose+present",
                "texture lookups","draw flushes","pipeline lookups","target setup","flushes for textures","render-target checks",
                "screen classification","geometry","draw prep","shader keys","draw state","draw encode"};
            char line[1024]; int at = 0;
            for (int k = 0; k < NG_SECT_COUNT; k++) {
                at += snprintf(line+at,sizeof line-at,"%s%s %.2f ms (%.1f)",k?", ":"",names[k],
                               s_ng_sect[k][0]/19200.0/frames,(double)s_ng_sect[k][1]/frames);
                s_ng_sect[k][0] = s_ng_sect[k][1] = 0;
                s_ng_sect_snap[k][0] = s_ng_sect_snap[k][1] = 0;
            }
            fprintf(stderr,"[HW native] executor per frame: %s\n",line);
            fprintf(stderr,"[HW native] texture memo per frame: %.1f hits, %.1f stale, %.1f other key, %.1f render targets\n",
                    s_ng_memo_stat[0]/(double)frames,s_ng_memo_stat[1]/(double)frames,
                    s_ng_memo_stat[2]/(double)frames,s_ng_memo_stat[3]/(double)frames);
            fprintf(stderr,"[HW native] texture memo stale by: frame %.1f, epoch %.1f, target %.1f, target marks %.1f, other %.1f\n",
                    s_ng_memo_why[0]/(double)frames,s_ng_memo_why[1]/(double)frames,s_ng_memo_why[2]/(double)frames,
                    s_ng_memo_why[3]/(double)frames,s_ng_memo_why[4]/(double)frames);
            memset(s_ng_memo_why,0,sizeof s_ng_memo_why);
            memset(s_ng_memo_stat,0,sizeof s_ng_memo_stat);
            fprintf(stderr,"[HW native] texture memo resets per frame: %.1f new targets, %.1f CPU-rewritten targets, %.1f textures remade, %.1f folded clears, %.1f targets marked\n",
                    s_ng_epoch_site[0]/(double)frames,s_ng_epoch_site[1]/(double)frames,s_ng_epoch_site[2]/(double)frames,
                    s_ng_epoch_site[3]/(double)frames,s_ng_epoch_site[4]/(double)frames);
            memset(s_ng_epoch_site,0,sizeof s_ng_epoch_site);
            fprintf(stderr,"[HW native] texture hashes per frame: %.1f new, %.1f small, %.1f recently changed, %.1f scheduled, %.1f probe mismatch; %.0f lines read; %.1f changed; %u in all seen only by the full look\n",
                    s_ng_hash_stat[0]/(double)frames,s_ng_hash_stat[1]/(double)frames,s_ng_hash_stat[2]/(double)frames,
                    s_ng_hash_stat[3]/(double)frames,s_ng_hash_stat[4]/(double)frames,s_ng_hash_stat[5]/(double)frames,
                    s_ng_hash_stat[6]/(double)frames,s_ng_hash_stat[7]);
            memset(s_ng_hash_stat,0,sizeof s_ng_hash_stat);
        }
#endif
        fprintf(stderr,"[HW native] %s %.1f fps; %.1f draws/frame; %llu total draws (vertex programs on the %s)\n",
                s_ng.active == 12 ? "D3D12" : "Vulkan",frames*1000.0/(now-last_log),
                frames ? (double)(s_hw.draws-last_draws)/frames : 0,(unsigned long long)s_hw.draws,
                s_ng.gpu_vsh ? "GPU" : "CPU");
        fprintf(stderr,"[HW native] frame spikes: worst %.1f ms, %u over 33 ms, %u over 100 ms\n",
                s_ng.worst_frame_ms,s_ng.frames_over_33ms,s_ng.frames_over_100ms);
        s_ng.worst_frame_ms=0; s_ng.frames_over_33ms=s_ng.frames_over_100ms=0;
        {
            /* RE-SoT: what a tile GPU pays for: render passes, not draws. */
            static uint64_t last_passes,last_flushes,last_submits,last_folded;
            double per=frames?1.0/frames:0;
            fprintf(stderr,"[HW native] per frame: %.1f render passes, %.1f queue flushes, %.1f submissions, %.1f clears in load ops\n",
                (double)(s_ng.stat_passes-last_passes)*per,(double)(s_ng.stat_flushes-last_flushes)*per,
                (double)(s_ng.stat_submits-last_submits)*per,(double)(s_ng.stat_folded_clears-last_folded)*per);
            last_passes=s_ng.stat_passes; last_flushes=s_ng.stat_flushes;
            last_submits=s_ng.stat_submits; last_folded=s_ng.stat_folded_clears;
        }
#if defined(__SWITCH__)
        if (s_enc.allowed) {
            /* reWW: the encoder thread's share (its counters under its lock) */
            static uint64_t w0,n0,d0,q0,b0,u0,f0;
            uint64_t w,n,d,q,b,u,f;
            double per=frames?1.0/frames:0;
            SDL_LockMutex(s_enc.lock);
            w=s_enc.n_worker; n=s_enc.n_inline; d=s_enc.n_draws; q=s_enc.n_wait; b=s_enc.busy_ticks; u=s_enc.wait_ticks; f=s_enc.n_full;
            SDL_UnlockMutex(s_enc.lock);
            fprintf(stderr,"[ENCODER] %s %.1f fps; per frame: %.1f jobs on its thread (%.2f ms), %.1f taken back, %.1f draws handed over, %.1f waits (%.2f ms), %.1f times no free set\n",
                s_enc.on?"on ":"off",frames*1000.0/(now-last_log),(double)(w-w0)*per,(double)(b-b0)/19200.0*per,(double)(n-n0)*per,
                (double)(d-d0)*per,(double)(q-q0)*per,(double)(u-u0)/19200.0*per,(double)(f-f0)*per);
            w0=w; n0=n; d0=d; q0=q; b0=b; u0=u; f0=f;
            if (s_enc.ab) s_enc.on=!s_enc.on; /* handed-over jobs still finish (ng_enc_drain) */
        }
#endif
        fprintf(stderr,"[HW native] simple combiners: %llu/%llu guest draws\n",
            (unsigned long long)s_ng.simple_draws,(unsigned long long)s_ng.guest_draws); /* RE-SoT: verify coverage, not assumed speedup. */
        fprintf(stderr,"[HW native] geometry cache %s: %llu hits, %llu misses, %llu bypasses, %u source bytes, gen %u, %llu upload bytes avoided\n",
            s_ng.geometry_enabled?"on":"off",(unsigned long long)s_ng.geometry.hits,
            (unsigned long long)s_ng.geometry.misses,(unsigned long long)s_ng.geometry.bypasses,
            s_ng.geometry.bytes,s_ng.geometry_generation,(unsigned long long)s_ng.geometry.saved_bytes); /* RE-SoT: measure reuse separately from FPS. */
        fprintf(stderr,"[HW native] small-register programs: %llu/%llu guest draws\n",
            (unsigned long long)s_ng.small_vsh_draws,(unsigned long long)s_ng.guest_draws); /* RE-SoT: distinguish eligibility from speedup. */
        fprintf(stderr,"[HW native] geometry changes missed by probes: %llu; compressed texture uploads: %llu\n",
            (unsigned long long)s_ng.geometry_probe_missed,(unsigned long long)s_ng.bc_textures);
        fprintf(stderr,"[HW native] polygon-offset draws: %llu; raw-layout draws: %llu (%llu vertices not converted); refused: "
            "inline %llu constant %llu format %llu sparse %llu streams %llu align %llu range %llu other %llu\n",
            (unsigned long long)s_ng.poly_offset_draws,(unsigned long long)s_ng.raw_vertex_draws,(unsigned long long)s_ng.raw_vertices,
            (unsigned long long)s_ng.raw_refused[NG_RAW_inline],(unsigned long long)s_ng.raw_refused[NG_RAW_constant],
            (unsigned long long)s_ng.raw_refused[NG_RAW_format],(unsigned long long)s_ng.raw_refused[NG_RAW_sparse],
            (unsigned long long)s_ng.raw_refused[NG_RAW_streams],(unsigned long long)s_ng.raw_refused[NG_RAW_align],
            (unsigned long long)s_ng.raw_refused[NG_RAW_range],
            (unsigned long long)(s_ng.raw_refused[NG_RAW_inputs]+s_ng.raw_refused[NG_RAW_stride]+s_ng.raw_refused[NG_RAW_size]));
        fprintf(stderr,"[HW native] specialized combiners: %llu/%llu guest draws, %u cached variants\n",
            (unsigned long long)s_ng.spec_ps_draws,(unsigned long long)s_ng.guest_draws,s_ng.spec_ps_count); /* RE-SoT */
        fprintf(stderr,"[HW native] direct vertex programs admitted %llu/%llu guest draws\n",
            (unsigned long long)s_ng.translated_vsh_draws,(unsigned long long)s_ng.guest_draws); /* RE-SoT: admission is not compilation success. */
        {   /* reT2T */
            static uint64_t p0, j0;
            fprintf(stderr,"[HW native] draws of ready-made screen vertices: %.1f per frame, %.1f of them joined to the draw before\n",
                frames?(double)(s_hw_stat_pass-p0)/frames:0.0,frames?(double)(s_hw_stat_joined-j0)/frames:0.0);
            p0=s_hw_stat_pass; j0=s_hw_stat_joined;
            static uint64_t q[4];
            fprintf(stderr,"[HW native] GPU-program draws with the state of the one before: %.1f of %.1f per frame (%.1f with another picture, %.1f with other colours)\n",
                frames?(double)(s_same_stat[1]-q[1])/frames:0.0,frames?(double)(s_same_stat[0]-q[0])/frames:0.0,
                frames?(double)(s_same_stat[2]-q[2])/frames:0.0,frames?(double)(s_same_stat[3]-q[3])/frames:0.0);
            memcpy(q,s_same_stat,sizeof q);
        }
#if defined(__SWITCH__)
        ng_psdef_scan(); /* reWW: test aid, off */
#endif
        fprintf(stderr,"[HW native] reference pipeline draws while translating: %llu\n",
            (unsigned long long)s_ng.reference_draws); /* RE-SoT: distinguish temporary fallbacks. */
        if (s_ng.rejected_draws)
            fprintf(stderr,"[HW native] draws skipped, no program accepted by the driver: %llu\n",
                (unsigned long long)s_ng.rejected_draws);
        fprintf(stderr,"[HW native] cold reference waits: %llu, %.1f ms total (draws preserved)\n",
            (unsigned long long)s_ng.pipeline_waits,
            1000.0*s_ng.pipeline_wait_ticks/SDL_GetPerformanceFrequency()); /* RE-SoT */
        fprintf(stderr,"[HW native] retail depth-tested halo draws: %llu\n",
            (unsigned long long)s_ng.flare_depth_draws); /* RE-SoT: probes are excluded by enabled query state. */
        if (s_ngc.async) /* RE-SoT: what background compilation cost in skipped draws. */
            { uint32_t vd, vp, vq, vs, vh; nv2a_vsh_take_stats(&vd,&vp,&vq); nv2a_vsh_take_cache_stats(&vs,&vh); /* reWW */
              fprintf(stderr,"[HW native] vertex program changes per frame: %.1f switches, %.1f cache hits; built %.1f decoded, %.1f packed, %.1f position-prepared\n",
                      frames?(double)vs/frames:0.0,frames?(double)vh/frames:0.0,
                      frames?(double)vd/frames:0.0,frames?(double)vp/frames:0.0,frames?(double)vq/frames:0.0); }
            fprintf(stderr,"[HW native] background pipelines: %d compiled, %d guest draws skipped while compiling\n",
                    SDL_GetAtomicInt(&s_ngc.compiled),SDL_GetAtomicInt(&s_ngc.skipped));
        /* RE-SoT: expose the existing F6 timings on Android as well, where
         * there is no diagnostics panel. Avoid inferring CPU/GPU bottlenecks
         * from FPS alone. Values are the latest half-second sample. */
        {
            extern int xbox_DiagRenderer(double *, int);
            double timing[15];
            xbox_DiagRenderer(timing,15);
            fprintf(stderr,"[HW native] ms/frame: vertex %.2f draw %.2f executor %.2f present %.2f title %.2f; textures %.1f vertices %.0f\n",
                    timing[8],timing[9],timing[10],timing[11],timing[12],timing[6],timing[7]);
        }
#if RESOT_RUNTIME_RETAIL
        fprintf(stderr,"[HW native] visibility: %llu queries, %llu/%llu reports completed\n",
                (unsigned long long)s_ng_visibility.queries,(unsigned long long)s_ng_visibility.completed,
                (unsigned long long)s_ng_visibility.reports);
        /* RE-SoT: distinguish real resource reuse from query/draw omission. */
        fprintf(stderr,"[HW native] visibility resources: %llu allocated, %llu reused, %u idle\n",
                (unsigned long long)s_ng_visibility.allocated,(unsigned long long)s_ng_visibility.reused,
                s_ng_visibility.idle_count);
#endif
        last_log = now; last_frame = s_hw.frame; last_draws = s_hw.draws;
    }
    {
        NG_SECT_BEGIN(NG_SECT_PRESENT);
        ng_compose();
        if (!xbox_FramebufferDeferPresent()) ng_present(1);
        NG_SECT_END(NG_SECT_PRESENT);
    }
    s_hw.last_flip_ms = GetTickCount();
    LeaveCriticalSection(&s_hw.lock);
}
static int ng_readback(uint32_t *dst, uint32_t w, uint32_t h)
{
    ng_flush_draws(); /* RE-SoT: publish queued geometry before GPU download. */
    SDL_GPUTextureRegion src = {0};
    SDL_GPUTextureTransferInfo out = {0};
    SDL_GPUTransferBufferCreateInfo ci = {0};
    SDL_GPUTransferBuffer *transfer;
    SDL_GPUCopyPass *copy;
    SDL_GPUFence *fence;
    const uint32_t *mapped;
    uint32_t sw, sh, pitch, x,y;
    if (!s_ng.front || !w || !h) return 0;
    ng_settle_color(s_ng.front); /* RE-SoT: cleared and not drawn since. */
    sw = ng_px(s_ng.front->w,s_ng.front->sc); sh = ng_py(s_ng.front->h,s_ng.front->sc);
    pitch = (sw+63)&~63u; /* RE-SoT: D3D12 texture transfer rows align to 256 bytes. */
    ci.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD; ci.size = pitch*sh*4;
    transfer = SDL_CreateGPUTransferBuffer(s_ng.device,&ci);
    if (!transfer) return 0;
    src.texture = s_ng.front->color; src.w = sw; src.h = sh; src.d = 1;
    out.transfer_buffer = transfer; out.pixels_per_row = pitch; out.rows_per_layer = sh;
    if (s_ng_visibility.pending) ng_submit_encoded(); /* RE-SoT: query fences retain their own ownership. */
    copy = SDL_BeginGPUCopyPass(ng_cmd()); SDL_DownloadFromGPUTexture(copy,&src,&out); SDL_EndGPUCopyPass(copy);
    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(s_ng.cmd);
    /* RE-SoT: readback submits commands, it does not retire cached geometry.
     * Keep append positions, as ng_submit_encoded does. Resetting them here
     * reused cached offsets after cycling/overwriting their buffers, causing
     * intermittent distorted geometry and colors during screenshot capture. */
    s_ng.cmd = NULL; s_ng.command_samplers = 0;
    s_ng.vc_valid = s_ng.pc_valid = 0;
    s_ng.last_cslot = s_ng.last_pslot = -1;
    if (!fence) ng_fail("readback fence");
    if (!SDL_WaitForGPUFences(s_ng.device,true,&fence,1)) ng_fail("wait readback");
    mapped = (const uint32_t *)SDL_MapGPUTransferBuffer(s_ng.device,transfer,false);
    if (!mapped) ng_fail("map readback");
    for (y = 0; y < h; y++) for (x = 0; x < w; x++) dst[(size_t)y*w+x] = mapped[(size_t)(y*sh/h)*pitch+x*sw/w];
    SDL_UnmapGPUTransferBuffer(s_ng.device,transfer);
    SDL_ReleaseGPUFence(s_ng.device,fence); SDL_ReleaseGPUTransferBuffer(s_ng.device,transfer);
    return 1;
}
