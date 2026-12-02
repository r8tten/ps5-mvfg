/* mvfg.inc - the game MOTION-VECTOR FRAME GENERATION (G6_MVFG=1; 2026-11-28, AI-assisted; MVFG-DESIGN.md phase 3,
 * HANDOFF item 51). Included by loop_label_inline.inc after mvview.inc (it uses mvview's upscaler hook, its
 * descriptor snapshot mv_snapshot and its two dummy views for the game's motion and depth).
 *
 * This generator is the default (since v0.5); /data/ps5-fg-lsfg (live, or the menu's Generator row) switches the chain
 * to LSFG, removing it switches back (LSFG's history restarts when it comes on). Everything else stays: the inline block, the frame ring, the output images the present thread
 * shows, the pacing. Per block j (recorded at frame j's publish, run at frame j+1's flip - item 50's command-buffer
 * ring keeps its tables and push constants alive until then):
 *   pass 0  snapshot the live motion + depth (frame j+1's, items 48/50) into ring slot (j+1) % 3, tagged j+1;
 *   then, if the previous block snapshotted frame j:
 *   pass 1  dilate frame j's motion (nearest depth in 3x3); clear the scatter keys and level 0
 *   pass 2,3 scatter B's texels to t (2x2, nearest depth wins: atomicMax), then their motion
 *   pass 4,5 pyramid down (farthest valid) and up (holes take the parent), per generated frame
 *   pass 7  (HUD rectangles on) is the minimap / compass up? once per block, for both resolves
 *   pass 6  resolve each generated frame at 4K into LSFG's output image (mvfg.comp has the details).
 * The GPU checks the tags itself: a frame whose snapshot never ran is shown as itself, not guessed. */

#include "mvfg_spv.h"

#define FG_RW 2560u
#define FG_RH 1440u
#define FG_OW 3840u
#define FG_OH 2160u
/* build 23: 9 levels (down to 5x3), was 6 (down to 40x23). A hole wider than the coarsest cell (64 texels) found no
 * valid parent and kept motion 0: at the screen's edge in a pan faster than ~145 px a frame (and beside near objects)
 * the generated frame showed A and B unwarped, blended - a band of double image (real frames, 11.60, 219 px/frame:
 * the band matched A unwarped). With 9 levels every hole gets the farthest motion around it. */
#define FG_LEVELS 9
#define FG_PASSES 9 /* 8 = the LSFG Guard (mvfg.comp, lsfg_guard_record below) */

struct fg_push
{
    uint32_t seq, ntimes;
    float t0, t1, t;
    uint32_t half_, hud_mask, stale; /* stale: bit 0 = no new motion (a menu), bit 1 = this frame starts a camera cut */
};
/* the fixed HUD rectangles (minimap, compass) shown from the nearer real frame while the shader sees that overlay up;
 * /data/ps5-fg-nohudmask turns it off */
static volatile bool g_fg_hud_mask = true;
/* The HUD boxes only while the minimap / compass is seen on screen (#27's check): the default again since the owner's
 * test of main with #92 (2026-11-30, Pro 13.00 SDR: DETECT judged best). /data/ps5-fg-hudalways (live) keeps them always
 * on with the minimap's full rectangle (the earlier default: one test saw #27's check miss the minimap in a moving
 * scene). The old opt-in /data/ps5-fg-huddetect now means the default. */
static volatile bool g_fg_hud_always = false;
/* the extra HUD rectangles (mvfg.comp, hud_mask bit 2): status bars, money, vehicle-name popup. On unless
 * /data/ps5-fg-nohudextra exists (live, for A/B). */
static volatile bool g_fg_hud_extra = true;
/* the LSFG Guard (2026-12-02, mvfg.comp pass 8): with LSFG generating, the player is taken from the real frame inside
 * her outline (the game's depth and motion). On by default in SDR; /data/ps5-fg-noguard turns it off (live, for A/B) */
static volatile bool g_fg_guard_on = true;
static uint64_t g_fg_guard_blocks = 0;
/* HDR output: the game's display buffers are 2:10:10:10 words instead of four bytes, and the resolve pass unpacks
 * them itself (mvfg.comp px(); the images stay R8G8B8A8 - the same 32 bits). Found from the game's own buffer
 * (mvfg_detect_hdr); /data/ps5-fg-hdr and /data/ps5-fg-sdr force it either way. LSFG's passes do not know the
 * layout - lsfg_hdr.inc reads and writes them as 2_10_10_10 for it (below; opt-in: /data/ps5-fg-lsfg-hdr). */
static volatile bool g_fg_hdr = false;
static int g_fg_hdr_votes = 0;
/* LSFG with 10-bit buffers (OPT-IN: /data/ps5-fg-lsfg-hdr, live, turns it on): its frame and output views are read
 * and written as 2_10_10_10 (lsfg_hdr.inc), so HDR no longer selects mvfg by itself - the mvfg flag decides, as in
 * SDR. Off (the default), or when that path cannot work here (lsfg_hdr_unavailable), HDR selects mvfg. Tested only
 * on a base PS5 at 13.60 with the unmodified game, 30 -> 60; 40 -> 120 (all 5 raw-view slots) and the Pro are not. */
static volatile bool g_fg_lsfg_hdr = false;
static bool lsfg_hdr_unavailable(void); /* lsfg_hdr.inc: the 10-bit path cannot work here -> HDR selects mvfg */

/* 1 = 10-bit, 0 = 8-bit, -1 = cannot tell. The top byte of a pixel: 8-bit buffers carry alpha there (0xff, or 0x00,
 * or anything if the game left a value in alpha); a 10-bit pixel has its 2-bit alpha in the top two bits (opaque:
 * the byte is >= 0xc0) over six bits of a colour channel, so it varies with the picture. Opaque 10-bit: nearly every
 * sampled byte >= 0xc0 and not nearly all 0xff. Read-only, 4096 pixels spread over the buffer. */
static int mvfg_detect_hdr(void)
{
    const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)game_buf(0);
    if (!b)
        return -1;
    const uint32_t npx = 3840u * 2176u, n = 4096u;
    uint32_t ge_c0 = 0, ff = 0;
    for (uint32_t i = 0; i < n; i++)
    {
        const uint32_t px = (uint32_t)(((uint64_t)i * 2654435761ull + 12345ull) % npx);
        const uint8_t top = b[(size_t)px * 4u + 3u];
        ge_c0 += top >= 0xc0u;
        ff += top == 0xffu;
    }
    /* not every pixel: the buffer is 2176 rows for a 2160-row picture, and the 16 spare rows stay zero (the first
     * version asked for all of them and never saw a 10-bit buffer) */
    if (ge_c0 >= n * 19u / 20u && ff < n * 9u / 10u)
        return 1;
    if (ff >= n * 19u / 20u || ge_c0 < n / 2u)
        return 0;
    return -1;
}
/* menus (HANDOFF item 53): the game does not call its upscaler there, so the motion stays the last world frame's.
 * FG_STALE_RUN blocks in a row without a new apply call -> the snapshot is tagged STALE and the generated frames are the
 * nearer real frame. Two, not one: a single block without a call may be timing (the call landing a block late).
 * /data/ps5-fg-nostale turns it off. */
#define FG_STALE_RUN 2u
static volatile bool g_fg_stale_on = true;
static uint64_t g_fg_calls_seen = 0, g_fg_stale_blocks = 0, g_fg_call_hist[4] = {};
static uint32_t g_fg_zero_run = 0;
/* camera cuts (HANDOFF item 55): a real frame for which the game reset its upscaler's history (mvview's g_mv_cuts) is
 * tagged CUT; the frames generated between it and the frame before are the nearer real frame (the motion across a cut
 * is meaningless). /data/ps5-fg-nocut turns it off. */
static volatile bool g_fg_cut_on = true;
static uint64_t g_fg_cuts_seen = 0, g_fg_cut_blocks = 0;

static bool g_fg_ready = false;
static volatile bool g_fg_on = false;
static volatile bool g_fg_test_noresolve = false;
static volatile bool g_fg_copy = false;    /* copy the real frame into our display buffers (generation off) */
static volatile bool g_fg_hdr_voted = false; /* the 10-bit detector has given a definite answer (or a flag forced it) */
/* Our 4 display buffers keep the pixel format of the registration they were appended to (the reghook passes the
 * game's attribute of that call). The game can switch HDR in its own settings without registering again (owner,
 * 2026-11-30: HDR -> SDR in-game, the detector voted 8-bit, our buffers still showed as 10-bit - a broken picture
 * until a restart). So the format ours were registered with is learned from the settled detector after each combined
 * registration, and while the game's buffers are in the other format ours are not presented: fg_wanted() is false,
 * the loop pauses and the game's own flips reach the screen. Back to the registered format, or a new combined
 * registration in the new one, and it re-arms. */
static int g_fg_reg_fmt = -1;               /* our buffers as registered: 1 = 10-bit, 0 = 8-bit, -1 = not known yet */
static uint64_t g_fg_reg_expands = ~0ull;   /* the reghook's expand_count g_fg_reg_fmt belongs to */
static uint64_t g_fg_reg_change_tsc = 0;    /* when expand_count last changed after the load (0 = not since) */
static volatile bool g_fg_fmt_block = false; /* the game's format differs from ours: do not present ours */
static uint64_t g_fg_fmt_blocks = 0;        /* times it blocked */
static uint64_t g_fg_last_seq = ~0ull; /* the last block that recorded a snapshot (seq) */
static uint64_t g_fg_blocks = 0, g_fg_gen_blocks = 0, g_fg_switches = 0;
static VkPipeline g_fg_pipe[FG_PASSES] = {};
static VkPipelineLayout g_fg_playout[FG_PASSES] = {};
static VkDescriptorSetLayout g_fg_dsl[FG_PASSES] = {};
static VkDescriptorPool g_fg_pool = VK_NULL_HANDLE;
static VkDescriptorSet g_fg_set_snap, g_fg_set_prep, g_fg_set_scatter, g_fg_set_scatter2;
static VkDescriptorSet g_fg_set_down[2][FG_LEVELS], g_fg_set_up[2][FG_LEVELS];
static VkDescriptorSet g_fg_set_resolve[3][2][2]; /* [frame count % 3][generation][output set] */
static VkImageView g_fg_dil = VK_NULL_HANDLE;
static VkImageView g_fg_lvl[2][FG_LEVELS + 1] = {};
static uint32_t g_fg_lvl_w[FG_LEVELS + 1], g_fg_lvl_h[FG_LEVELS + 1];
static VkBuffer g_fg_snap = VK_NULL_HANDLE, g_fg_keys = VK_NULL_HANDLE, g_fg_tags = VK_NULL_HANDLE;
static VkSampler g_fg_sampler = VK_NULL_HANDLE;

static VkImageView fg_image(VkDevice device, VmaAllocator allocator, uint32_t w, uint32_t h)
{
    VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo aci = {};
    aci.usage = VMA_MEMORY_USAGE_GPU_ONLY;
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    if (vmaCreateImage(allocator, &ici, &aci, &image, &alloc, nullptr) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkImageViewCreateInfo vci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = ici.format;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    return vkCreateImageView(device, &vci, nullptr, &view) == VK_SUCCESS ? view : VK_NULL_HANDLE;
}

static VkBuffer fg_buffer(VmaAllocator allocator, VkDeviceSize bytes, bool mapped, void **out_mapped)
{
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    VmaAllocationCreateInfo aci = {};
    aci.usage = mapped ? VMA_MEMORY_USAGE_CPU_TO_GPU : VMA_MEMORY_USAGE_GPU_ONLY;
    if (mapped)
        aci.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VmaAllocationInfo info = {};
    if (vmaCreateBuffer(allocator, &bci, &aci, &buffer, &alloc, &info) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (out_mapped)
        *out_mapped = info.pMappedData;
    return buffer;
}

/* a pass: its set layout (the given descriptor types at bindings 0..n-1), the shared push-constant range, the pipeline */
static bool fg_pass(VkDevice device, int pass, const VkDescriptorType *types, uint32_t n)
{
    VkDescriptorSetLayoutBinding b[8] = {};
    for (uint32_t i = 0; i < n; i++)
    {
        b[i].binding = i;
        b[i].descriptorType = types[i];
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo lci = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    lci.bindingCount = n;
    lci.pBindings = b;
    if (vkCreateDescriptorSetLayout(device, &lci, nullptr, &g_fg_dsl[pass]) != VK_SUCCESS)
        return false;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fg_push)};
    VkPipelineLayoutCreateInfo pci = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pci.setLayoutCount = 1;
    pci.pSetLayouts = &g_fg_dsl[pass];
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &range;
    if (vkCreatePipelineLayout(device, &pci, nullptr, &g_fg_playout[pass]) != VK_SUCCESS)
        return false;
    VkShaderModuleCreateInfo smi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = g_mvfg_spv_words[pass] * 4;
    smi.pCode = g_mvfg_spv[pass];
    VkShaderModule module = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smi, nullptr, &module) != VK_SUCCESS)
        return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = module;
    ci.stage.pName = "main";
    ci.layout = g_fg_playout[pass];
    return vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, nullptr, &g_fg_pipe[pass]) == VK_SUCCESS;
}

/* descriptor writing: up to 8 bindings of one set */
struct fg_writer
{
    VkWriteDescriptorSet w[8];
    VkDescriptorImageInfo ii[8];
    VkDescriptorBufferInfo bi[8];
    uint32_t n;
    VkDescriptorSet set;
    void begin(VkDescriptorSet s)
    {
        memset(this, 0, sizeof(*this));
        set = s;
    }
    void image(VkDescriptorType type, VkImageView view, VkSampler sampler = VK_NULL_HANDLE)
    {
        ii[n] = {sampler, view, VK_IMAGE_LAYOUT_GENERAL};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = set;
        w[n].dstBinding = n;
        w[n].descriptorCount = 1;
        w[n].descriptorType = type;
        w[n].pImageInfo = &ii[n];
        n++;
    }
    void buffer(VkBuffer b, VkDeviceSize bytes)
    {
        bi[n] = {b, 0, bytes};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[n].dstSet = set;
        w[n].dstBinding = n;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    void commit(VkDevice device) { vkUpdateDescriptorSets(device, n, w, 0, nullptr); }
};

static void mvfg_init(VkDevice device, VmaAllocator allocator)
{
    const char *const L = "/data/ps5-worker.txt";
    if (!g_mv_ready || !g_backend)
    {
        flog(L, "mvfg: needs mvview's hook (ready %d) and the backend\n", (int)g_mv_ready);
        return;
    }
    const VkDescriptorType SI = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SB = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                           ST = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, CS = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    const VkDescriptorType t0[] = {SI, SI, SB, SB}, t1[] = {SB, ST, SB, ST, ST}, t2[] = {ST, SB}, t3[] = {ST, SB, ST, ST},
                           t4[] = {ST, ST}, t6[] = {CS, CS, ST, SB, SB, SB, ST};
    const uint64_t c0 = tsc();
    const bool ok = fg_pass(device, 0, t0, 4) && fg_pass(device, 1, t1, 5) && fg_pass(device, 2, t2, 2) &&
                    fg_pass(device, 3, t3, 4) && fg_pass(device, 4, t4, 2) && fg_pass(device, 5, t4, 2) &&
                    fg_pass(device, 6, t6, 7) && fg_pass(device, 7, t6, 7) && fg_pass(device, 8, t6, 7);
    flog(L, "mvfg: 9 pipelines -> %s (%llu ms)\n", ok ? "ok" : "FAILED", (unsigned long long)(TSC_NS(c0, tsc()) / 1000000ull));
    if (!ok)
        return;

    /* resources (~230 MB from the pool) */
    const size_t rn = (size_t)FG_RW * FG_RH;
    void *tags_mapped = nullptr;
    g_fg_snap = fg_buffer(allocator, rn * 8u * 3u, false, nullptr);
    g_fg_keys = fg_buffer(allocator, rn * 4u * 2u, false, nullptr);
    g_fg_tags = fg_buffer(allocator, 64, true, &tags_mapped);
    g_fg_dil = fg_image(device, allocator, FG_RW, FG_RH);
    bool res = g_fg_snap && g_fg_keys && g_fg_tags && tags_mapped && g_fg_dil;
    for (int l = 0; l <= FG_LEVELS; l++)
    {
        g_fg_lvl_w[l] = l == 0 ? FG_RW : (g_fg_lvl_w[l - 1] + 1) / 2;
        g_fg_lvl_h[l] = l == 0 ? FG_RH : (g_fg_lvl_h[l - 1] + 1) / 2;
        for (int h = 0; h < 2; h++)
        {
            g_fg_lvl[h][l] = fg_image(device, allocator, g_fg_lvl_w[l], g_fg_lvl_h[l]);
            res = res && g_fg_lvl[h][l];
        }
    }
    if (tags_mapped)
    {
        memset(tags_mapped, 0xff, 64); /* no frame has a snapshot yet */
        ps5vk_flush_cpu_cache(tags_mapped, 64);
    }
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    res = res && vkCreateSampler(device, &sci, nullptr, &g_fg_sampler) == VK_SUCCESS;
    flog(L, "mvfg: buffers + images (~%zu MB) + sampler -> %s\n",
         (rn * 8u * 3u + rn * 8u + rn * 8u * 3u + rn * 8u) >> 20, res ? "ok" : "FAILED");
    if (!res)
        return;

    /* descriptor sets */
    {
        VkDescriptorPoolSize ps[4] = {{SI, 4}, {SB, 64}, {ST, 128}, {CS, 32}};
        VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.maxSets = 64;
        ci.poolSizeCount = 4;
        ci.pPoolSizes = ps;
        if (vkCreateDescriptorPool(device, &ci, nullptr, &g_fg_pool) != VK_SUCCESS)
        {
            flog(L, "mvfg: descriptor pool FAILED\n");
            return;
        }
    }
    auto alloc_set = [&](int pass) {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_fg_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_fg_dsl[pass];
        VkDescriptorSet s = VK_NULL_HANDLE;
        return vkAllocateDescriptorSets(device, &ai, &s) == VK_SUCCESS ? s : VK_NULL_HANDLE;
    };
    const VkDeviceSize snap_bytes = rn * 8u * 3u, keys_bytes = rn * 4u * 2u;
    fg_writer w;
    bool sets = true;
    g_fg_set_snap = alloc_set(0);
    w.begin(g_fg_set_snap);
    w.image(SI, g_mv_views[0]); /* the game's motion (raw words installed per block) */
    w.image(SI, g_mv_views[1]); /* the game's depth */
    w.buffer(g_fg_snap, snap_bytes);
    w.buffer(g_fg_tags, 64);
    w.commit(device);
    g_fg_set_prep = alloc_set(1);
    w.begin(g_fg_set_prep);
    w.buffer(g_fg_snap, snap_bytes);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.image(ST, g_fg_lvl[0][0]);
    w.image(ST, g_fg_lvl[1][0]);
    w.commit(device);
    g_fg_set_scatter = alloc_set(2);
    w.begin(g_fg_set_scatter);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.commit(device);
    g_fg_set_scatter2 = alloc_set(3);
    w.begin(g_fg_set_scatter2);
    w.image(ST, g_fg_dil);
    w.buffer(g_fg_keys, keys_bytes);
    w.image(ST, g_fg_lvl[0][0]);
    w.image(ST, g_fg_lvl[1][0]);
    w.commit(device);
    sets = g_fg_set_snap && g_fg_set_prep && g_fg_set_scatter && g_fg_set_scatter2;
    for (int h = 0; h < 2; h++)
        for (int l = 0; l < FG_LEVELS; l++)
        {
            g_fg_set_down[h][l] = alloc_set(4);
            w.begin(g_fg_set_down[h][l]);
            w.image(ST, g_fg_lvl[h][l]);
            w.image(ST, g_fg_lvl[h][l + 1]);
            w.commit(device);
            g_fg_set_up[h][l] = alloc_set(5);
            w.begin(g_fg_set_up[h][l]);
            w.image(ST, g_fg_lvl[h][l]);
            w.image(ST, g_fg_lvl[h][l + 1]);
            w.commit(device);
            sets = sets && g_fg_set_down[h][l] && g_fg_set_up[h][l];
        }
    for (int r = 0; r < 3; r++)
        for (int g = 0; g < 2; g++)
            for (int target = 0; target < 2; target++)
            {
                const VkImageView a = g_backend->FrameView((uint64_t)((r + 2) % 3)); /* frame count - 1 */
                const VkImageView b = g_backend->FrameView((uint64_t)r);             /* frame count */
                const VkImageView out = g_backend->OutputView((uint32_t)g, (uint32_t)target);
                if (!a || !b || !out)
                {
                    sets = false;
                    continue;
                }
                g_fg_set_resolve[r][g][target] = alloc_set(6);
                w.begin(g_fg_set_resolve[r][g][target]);
                w.image(CS, a, g_fg_sampler);
                w.image(CS, b, g_fg_sampler);
                w.image(ST, g_fg_lvl[g][0]);
                w.buffer(g_fg_keys, keys_bytes);
                w.buffer(g_fg_snap, snap_bytes);
                w.buffer(g_fg_tags, 64);
                w.image(ST, out);
                w.commit(device);
                sets = sets && g_fg_set_resolve[r][g][target];
            }
    g_fg_ready = sets;
    flog(L, "mvfg: descriptor sets -> %s; %s (the default generator; /data/ps5-fg-lsfg or the menu picks LSFG)\n",
         sets ? "ok" : "FAILED",
         sets ? "READY" : "not available");
}

/* with the live switches (the worker thread) */
/* the reghook's view of the registrations, for the worker log at every format event (what the game did, if anything) */
static void mvfg_log_reg(const char *why)
{
    const volatile struct reg_shared *r = (const volatile struct reg_shared *)REG_STRUCT_ADDR;
    if (r->magic != REG_MAGIC)
    {
        flog("/data/ps5-worker.txt", "reg: %s (no reghook struct)\n", why);
        return;
    }
    flog("/data/ps5-worker.txt",
         "reg: %s | game calls %llu, combined %llu (last rc %lld), expanded %llu, total %llu | last handle %#llx set %llu "
         "start %llu count %llu attr %#llx | game buffers (latest registration) %#llx %#llx | attr1 %016llx %016llx "
         "%016llx %016llx %016llx %016llx %016llx %016llx\n",
         why, (unsigned long long)r->seen_calls, (unsigned long long)r->expand_count, (long long)r->expand_rc,
         (unsigned long long)r->expanded, (unsigned long long)r->final_count, (unsigned long long)r->last[0],
         (unsigned long long)r->last[1], (unsigned long long)r->last[2], (unsigned long long)r->last[3],
         (unsigned long long)r->last[4], (unsigned long long)r->game_bufs[0], (unsigned long long)r->game_bufs[1],
         (unsigned long long)r->attr1[0],
         (unsigned long long)r->attr1[1], (unsigned long long)r->attr1[2], (unsigned long long)r->attr1[3],
         (unsigned long long)r->attr1[4], (unsigned long long)r->attr1[5], (unsigned long long)r->attr1[6],
         (unsigned long long)r->attr1[7]);
}

/* after the detector, every poll: the format our buffers were registered with vs the game's now (g_fg_fmt_block) */
static void mvfg_check_reg_format(void)
{
    const volatile struct reg_shared *r = (const volatile struct reg_shared *)REG_STRUCT_ADDR;
    const uint64_t ex = r->magic == REG_MAGIC ? r->expand_count : 0;
    const uint64_t now = tsc();
    if (ex != g_fg_reg_expands)
    {
        if (g_fg_reg_expands != ~0ull)
        {
            g_fg_reg_change_tsc = now | 1u; /* never 0 */
            mvfg_log_reg("our buffers were registered again");
        }
        g_fg_reg_expands = ex;
        g_fg_reg_fmt = -1;
    }
    /* learned only from a settled answer: the detector has voted and has no change pending, and a new registration is
     * at least 2 s old (the game may still present the old format right after it) */
    if (g_fg_reg_fmt < 0 && g_fg_hdr_voted && g_fg_hdr_votes == 0 &&
        (g_fg_reg_change_tsc == 0 || TSC_NS(g_fg_reg_change_tsc, now) > 2000000000ull))
    {
        g_fg_reg_fmt = g_fg_hdr ? 1 : 0;
        flog("/data/ps5-worker.txt", "live: our display buffers are registered as %s\n",
             g_fg_reg_fmt ? "10-bit (HDR)" : "8-bit (SDR)");
    }
    const bool block = g_fg_reg_fmt >= 0 && (g_fg_hdr ? 1 : 0) != g_fg_reg_fmt;
    if (block == g_fg_fmt_block)
        return;
    g_fg_fmt_block = block;
    g_fg_fmt_blocks += block ? 1u : 0u;
    flog("/data/ps5-worker.txt", "live: %s\n",
         block ? "the game's display buffers changed format (HDR switched in-game?) but ours are still registered "
                 "with the old one: frame generation PAUSED, the game's own frames are shown"
               : "the game's display buffers match ours again: frame generation can re-arm");
    mvfg_log_reg(block ? "format changed" : "format matches");
}

#if G6_FSR3
static bool fsr3_active(void); /* fsr3.inc (included after this file): FSR3 selected and running */
#endif
static void mvfg_poll(void)
{
    struct stat st;
    const bool mask = stat("/data/ps5-fg-nohudmask", &st) != 0;
    if (mask != g_fg_hud_mask)
    {
        g_fg_hud_mask = mask;
        flog("/data/ps5-worker.txt", "live: mvfg HUD rectangles (minimap, compass) %s\n",
             mask ? "shown from the nearer real frame while up" : "interpolated like the rest");
    }
    const bool always = stat("/data/ps5-fg-hudalways", &st) == 0;
    static bool hud_logged = false;
    if (always != g_fg_hud_always || !hud_logged)
    {
        g_fg_hud_always = always;
        hud_logged = true;
        flog("/data/ps5-worker.txt", "live: mvfg HUD boxes %s\n",
             always ? "always on, the minimap's full rectangle (/data/ps5-fg-hudalways)"
                    : "only while the minimap / compass is seen on screen (the default)");
    }
    {
        const bool extra = stat("/data/ps5-fg-nohudextra", &st) != 0;
        static bool logged = false;
        if (extra != g_fg_hud_extra || !logged)
        {
            g_fg_hud_extra = extra;
            logged = true;
            flog("/data/ps5-worker.txt", "live: mvfg money / status bars / vehicle popup [pr-1160-quality r1] %s\n",
                 extra ? "each held by its own pixels while it is seen on screen"
                       : "interpolated like the rest");
        }
    }
    {
        const bool guard = stat("/data/ps5-fg-noguard", &st) != 0;
        static bool logged = false;
        if (guard != g_fg_guard_on || !logged)
        {
            g_fg_guard_on = guard;
            logged = true;
            flog("/data/ps5-worker.txt", "live: Guard %s\n",
                 guard ? "on (LSFG and MOTION: the player from the real frame inside her outline; SDR)" : "off (/data/ps5-fg-noguard)");
        }
    }
    {
        bool hdr = g_fg_hdr;
        const char *how = "found from the game's buffer";
        const bool forced_hdr = stat("/data/ps5-fg-hdr", &st) == 0;
        if (forced_hdr)
            hdr = true, how = "forced by /data/ps5-fg-hdr", g_fg_hdr_voted = true;
        else if (stat("/data/ps5-fg-sdr", &st) == 0)
            hdr = false, how = "forced by /data/ps5-fg-sdr", g_fg_hdr_voted = true;
        else
        {
            /* three polls in a row must agree before it changes (a black or a white screen says nothing). Until the
             * detector says something definite, generation stays in copy mode - a guess here writes garbage into our
             * display buffers and the game keeps presenting them. */
            const int d = mvfg_detect_hdr();
            if (d >= 0)
                g_fg_hdr_voted = true;
            if (d < 0 || (d == 1) == g_fg_hdr)
                g_fg_hdr_votes = 0;
            else if (++g_fg_hdr_votes >= 3)
                hdr = d == 1, g_fg_hdr_votes = 0;
        }
        if (hdr != g_fg_hdr)
        {
            g_fg_hdr = hdr;
            flog("/data/ps5-worker.txt", "live: mvfg display buffers are %s (%s)\n",
                 hdr ? "10-bit (HDR output): unpacked in the resolve pass" : "8-bit (SDR output)", how);
        }
    }
    mvfg_check_reg_format();
    const bool stale_on = stat("/data/ps5-fg-nostale", &st) != 0;
    if (stale_on != g_fg_stale_on)
    {
        g_fg_stale_on = stale_on;
        flog("/data/ps5-worker.txt", "live: mvfg without new motion (menus) %s\n",
             stale_on ? "shows the nearer real frame" : "warps with the old motion");
    }
    const bool cut_on = stat("/data/ps5-fg-nocut", &st) != 0;
    if (cut_on != g_fg_cut_on)
    {
        g_fg_cut_on = cut_on;
        flog("/data/ps5-worker.txt", "live: mvfg camera cuts %s\n",
             cut_on ? "show the nearer real frame" : "are interpolated like the rest");
    }
    /* 10-bit (HDR) display buffers: the input images hold packed 2:10:10:10 words, so the resolve unpacks them and
     * packs its output back the same way (mvfg.comp bytes(); nothing converts our buffers on present). LSFG's chain
     * blends the packed words as four bytes, so HDR selects mvfg by itself - unless the opt-in /data/ps5-fg-lsfg-hdr
     * (lsfg_hdr.inc: LSFG's views read/written as 2_10_10_10) is set and that path works here.
     * Until the detector has voted, our display buffers get the real frame copied through instead of a guess. */
    /* the generator: MOTION by default (2026-11-30: testers without the old opt-in flag were all on LSFG in SDR);
     * /data/ps5-fg-lsfg picks LSFG (the menu's Generator row writes it). The old /data/ps5-fg-mvfg flag only ever meant
     * MOTION, which is now the default anyway. */
    const bool mvfg_flag = stat("/data/ps5-fg-lsfg", &st) != 0;
#if G6_FSR3
    /* MOTION is off only while FSR3 actually runs: selected but not built (yet), or failed to build, MOTION stays on -
     * falling through to LSFG instead brought back its green frames in HDR (fsr3.inc polls first, fsr3_active) */
    const bool fsr3_on = fsr3_active();
#endif
    const bool lsfg_hdr = stat("/data/ps5-fg-lsfg-hdr", &st) == 0; /* opt-in */
    if (lsfg_hdr != g_fg_lsfg_hdr)
    {
        g_fg_lsfg_hdr = lsfg_hdr;
        flog("/data/ps5-worker.txt", "live: LSFG with 10-bit buffers %s\n",
             lsfg_hdr ? "on (/data/ps5-fg-lsfg-hdr: its views read/written as 2_10_10_10, lsfg_hdr.inc)"
                      : "off (HDR selects mvfg by itself)");
    }
#if G6_FSR3
    const bool want = !fsr3_on && g_fg_ready && (mvfg_flag || (g_fg_hdr && (!g_fg_lsfg_hdr || lsfg_hdr_unavailable())));
#else
    const bool want = g_fg_ready && (mvfg_flag || (g_fg_hdr && (!g_fg_lsfg_hdr || lsfg_hdr_unavailable())));
#endif
    /* diagnostic (final-1160 build 10): /data/ps5-fg-test-copy forces copy mode live - the generated frames become
     * copies of the real one and passes 1-5 and 7 are skipped, so the game's frame time with and without it is what
     * the generation costs on the GPU */
    {
        const bool test_copy = stat("/data/ps5-fg-test-copy", &st) == 0;
        static bool was = false;
        if (test_copy != was)
        {
            was = test_copy;
            flog("/data/ps5-worker.txt", "live: test copy mode %s\n", test_copy ? "ON (no generation)" : "off");
        }
        g_fg_copy = !g_fg_hdr_voted || test_copy;
        /* diagnostic (build 13): /data/ps5-fg-test-noresolve - everything runs but the two 4K resolves only copy the
         * real frame: against the normal run that is the resolves' GPU cost, against test-copy the other passes' */
        g_fg_test_noresolve = stat("/data/ps5-fg-test-noresolve", &st) == 0;
    }
    if (want == g_fg_on)
        return;
    g_fg_on = want;
    g_fg_switches++;
    g_fg_last_seq = ~0ull;
    if (!want && g_backend)
        g_backend->Reset(); /* LSFG's history is stale after frames it did not see */
#if G6_FSR3
    flog("/data/ps5-worker.txt", "live: %s\n",
         want      ? "MOTION-VECTOR frame generation (mvfg)"
         : fsr3_on ? "mvfg off (FSR3 on)"
                     : "LSFG frame generation (mvfg off; LSFG restarts its history)");
#else
    flog("/data/ps5-worker.txt", "live: %s\n",
         want ? "MOTION-VECTOR frame generation (mvfg)" : "LSFG frame generation (mvfg off; LSFG restarts its history)");
#endif
}

static void fg_dispatch(VkCommandBuffer cmd, int pass, VkDescriptorSet set, const fg_push &pc, uint32_t w, uint32_t h)
{
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg_pipe[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_fg_playout[pass], 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_fg_playout[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1);
}

/* the Guard (mvfg.comp pass 8) on this block's generated frames, after the generator wrote them - LSFG's
 * (lsfg_guard_record) or MOTION's resolves (mvfg_record): the player from the real frame inside her outline. r = the
 * frame count % 3 the frames belong to; pc carries seq and the times. SDR only; /data/ps5-fg-noguard turns it off. */
static void guard_dispatch(VkCommandBuffer cmd, fg_push pc, uint32_t r, uint32_t gens, uint32_t target, const char *who)
{
    if (!g_fg_guard_on || g_fg_hdr || gens < 1 || gens > 2)
        return;
    const uint32_t tgt = target & 1u;
    pc.half_ = 0;
    fg_dispatch(cmd, 8, g_fg_set_resolve[r][0][tgt], pc, 1, 1);
    pc.half_ = 1;
    fg_dispatch(cmd, 8, g_fg_set_resolve[r][0][tgt], pc, FG_RW / 8u, FG_RH / 8u);
    pc.half_ = 2;
    fg_dispatch(cmd, 8, g_fg_set_resolve[r][0][tgt], pc, FG_RW / 8u, FG_RH / 8u);
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.half_ = 3;
        pc.t = g == 0 ? pc.t0 : pc.t1;
        fg_dispatch(cmd, 8, g_fg_set_resolve[r][g][tgt], pc, FG_OW, FG_OH);
    }
    if (++g_fg_guard_blocks == 1)
        flog("/data/ps5-worker.txt", "Guard: first block recorded (%s, frame %u, ring %u, %u generated)\n", who, pc.seq,
             r, gens);
}

/* the worker, in place of LSFG's Record: true when this block writes `gens` generated frames into output set target */
static bool mvfg_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target)
{
    const uint64_t count = g_backend->Advance();
    if (g_fg_copy)
    {
        /* generation blocked (10-bit buffers without the opt-in, or the detector has not voted yet): our display
         * buffers are still presented, so write the real frame through instead of leaving them stale */
        fg_push pc = {};
        pc.seq = (uint32_t)seq;
        pc.ntimes = gens;
        pc.hud_mask = 8u; /* bit 3: copy the real frame */
        for (uint32_t g = 0; g < gens; g++)
        {
            pc.t = 0.5f;
            pc.half_ = g;
            fg_dispatch(cmd, 6, g_fg_set_resolve[count % 3][g][target & 1], pc, FG_OW, FG_OH);
        }
        g_fg_gen_blocks++;
        return true;
    }
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
    {
        g_fg_last_seq = ~0ull;
        return false;
    }
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    if (gens < 1 || gens > 2)
        gens = 1;
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    pc.ntimes = gens;
    pc.t0 = gens == 2 ? 1.0f / 3.0f : 0.5f;
    pc.t1 = 2.0f / 3.0f;
    /* bit 1 = the display buffers are 10-bit (HDR): the input images hold packed 2:10:10:10 words;
     * bit 2 = the money, the status bars and the vehicle popup, each held while it is seen on screen (mvfg.comp);
     * bit 4 = the minimap and compass boxes always on (/data/ps5-fg-hudalways; off by default): their check is skipped */
    pc.hud_mask = (g_fg_hud_mask ? 1u : 0u) | (g_fg_hdr ? 2u : 0u) | (g_fg_hud_extra ? 4u : 0u) | (g_fg_hud_always ? 16u : 0u);
    /* did the game run its upscaler (new motion) since the last block? */
    const uint64_t calls = g_mv_calls;
    const uint64_t new_calls = calls - g_fg_calls_seen;
    g_fg_calls_seen = calls;
    g_fg_call_hist[new_calls < 3 ? new_calls : 3]++;
    g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
    const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
    g_fg_stale_blocks += stale;
    const uint64_t cuts = g_mv_cuts;
    const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
    g_fg_cuts_seen = cuts;
    g_fg_cut_blocks += cut;
    pc.stale = (stale ? 1u : 0u) | (cut ? 2u : 0u);
    fg_dispatch(cmd, 0, g_fg_set_snap, pc, FG_RW, FG_RH); /* frame seq+1's motion + depth into its slot */
    const bool can = g_fg_last_seq == seq - 1 && count >= 1;
    g_fg_last_seq = seq;
    g_fg_blocks++;
    if (!can)
        return false;
    fg_dispatch(cmd, 1, g_fg_set_prep, pc, FG_RW, FG_RH);
    fg_dispatch(cmd, 2, g_fg_set_scatter, pc, FG_RW, FG_RH);
    fg_dispatch(cmd, 3, g_fg_set_scatter2, pc, FG_RW, FG_RH);
    for (uint32_t h = 0; h < gens; h++)
    {
        for (int l = 0; l < FG_LEVELS; l++)
            fg_dispatch(cmd, 4, g_fg_set_down[h][l], pc, g_fg_lvl_w[l + 1], g_fg_lvl_h[l + 1]);
        for (int l = FG_LEVELS - 1; l >= 0; l--)
            fg_dispatch(cmd, 5, g_fg_set_up[h][l], pc, g_fg_lvl_w[l], g_fg_lvl_h[l]);
    }
    /* pass 7: one invocation on the first resolve's set (its frames A and B) -> tags.tag[3] for both resolves */
    if (pc.hud_mask & 1u)
    {
        /* twice: half_ 0 - one invocation: the votes' reset and, unless the boxes are always on (bit 4), the minimap /
         * compass check; half_ 1 - the money / bars / popup votes, shared by the group's 64 invocations */
        pc.half_ = 0;
        fg_dispatch(cmd, 7, g_fg_set_resolve[count % 3][0][target & 1], pc, 1, 1);
        pc.half_ = 1;
        fg_dispatch(cmd, 7, g_fg_set_resolve[count % 3][0][target & 1], pc, 1, 1);
    }
    if (g_fg_test_noresolve)
        pc.hud_mask |= 8u;
    for (uint32_t g = 0; g < gens; g++)
    {
        pc.t = g == 0 ? pc.t0 : pc.t1;
        pc.half_ = g;
        fg_dispatch(cmd, 6, g_fg_set_resolve[count % 3][g][target & 1], pc, FG_OW, FG_OH);
    }
    /* the Guard after the resolves (its scratch is the keys buffer: the resolves have read it, pass 1 clears it again) */
    if (!g_fg_test_noresolve)
        guard_dispatch(cmd, pc, (uint32_t)(count % 3), gens, target, "MOTION");
    g_fg_gen_blocks++;
    return true;
}

/* the LSFG Guard (mvfg.comp pass 8), recorded by the worker right after LSFG's own passes (loop_label_inline.inc):
 * MOTION's snapshot (pass 0: the game's motion and depth of the next frame into its slot, the same bookkeeping as
 * mvfg_record) every block, then - with the Guard on, SDR and LSFG's frames written - its four steps. LSFG's Record
 * used the frame count Count() - 1, so the resolve sets of that count bind exactly its two frames and output images. */
static void lsfg_guard_record(VkCommandBuffer cmd, uint64_t seq, uint32_t gens, uint32_t target, bool generated)
{
    if (!g_fg_ready || !g_backend)
        return;
    uint32_t words[3][8];
    uint64_t in[22];
    if (!mv_snapshot(words, in))
        return;
    ps5vk_ps5_set_raw_view(g_mv_views[0], words[0]);
    ps5vk_ps5_set_raw_view(g_mv_views[1], words[1]);
    fg_push pc = {};
    pc.seq = (uint32_t)seq;
    const uint64_t calls = g_mv_calls;
    const uint64_t new_calls = calls - g_fg_calls_seen;
    g_fg_calls_seen = calls;
    g_fg_zero_run = new_calls ? 0u : g_fg_zero_run + 1u;
    const bool stale = g_fg_stale_on && g_fg_zero_run >= FG_STALE_RUN;
    const uint64_t cuts = g_mv_cuts;
    const bool cut = g_fg_cut_on && cuts != g_fg_cuts_seen && new_calls != 0;
    g_fg_cuts_seen = cuts;
    pc.stale = (stale ? 1u : 0u) | (cut ? 2u : 0u);
    fg_dispatch(cmd, 0, g_fg_set_snap, pc, FG_RW, FG_RH);
    if (!generated || g_backend->Count() == 0)
        return;
    pc.ntimes = gens;
    pc.t0 = gens == 2 ? 1.0f / 3.0f : 0.5f;
    pc.t1 = 2.0f / 3.0f;
    guard_dispatch(cmd, pc, (uint32_t)((g_backend->Count() - 1) % 3), gens, target, "LSFG");
}
