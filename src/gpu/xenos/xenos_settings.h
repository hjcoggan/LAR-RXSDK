/**
 * @file        gpu/xenos/xenos_settings.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/setting.h>
#include <rex/types.h>

namespace rex::gpu {

/** The gpu.xenos settings. The Xenos graphics driver derives from it. */
class XenosSettings : public SettingOwner {
 public:
  REX_SETTING(bool, present_letterbox, true, "Keep the title's aspect ratio when presenting");
  REX_SETTING(std::string, present_aspect, "",
              "Aspect ratio to present at as W:H, such as 16:9. When empty, the image has the "
              "ratio of the video mode. "
              "Title code can set it while content of another ratio shows",
              kNoSave);
  REX_SETTING(i32, present_safe_area_x, 90, "Horizontal title safe area percent", Range{50, 100});
  REX_SETTING(i32, present_safe_area_y, 90, "Vertical title safe area percent", Range{50, 100});
  REX_SETTING(bool, present_dither, false, "Dither when presenting to an 8 bit swap chain");
  REX_SETTING(bool, present_allow_overscan_cutoff, false, "Allow cutting off overscan");
  REX_SETTING(std::string, readback_resolve, "none",
              "Controls CPU readback of render to texture resolve results",
              Allowed("none", "fast", "some", "full"));
  REX_SETTING(std::string, readback_resolve_rules, "",
              "Read back only the resolves that match a rule, whatever readback_resolve says: with "
              "readback_resolve none and rules set, just those, synchronously, which costs "
              "nothing for the others. Rules are separated by ';', a rule is key=value pairs "
              "separated by ',', all of which must match: addr=LO-HI (the written memory touches "
              "that range of guest physical addresses), len=LO-HI (bytes written), pitch=LO-HI "
              "and height=LO-HI (the destination's, in pixels), fmt=N (its ColorFormat), src=N "
              "(RB_COPY_CONTROL copy_src_select, 4 is depth), mode=full|fast|some (default full). "
              "A range is N, LO-HI, LO- or -HI (inclusive; decimal or 0x hex). Empty or off: no "
              "rules",
              kDebugOnly);
  REX_SETTING(std::string, resolve_unscaled_copy_rules, "",
              "With draw resolution scaling (gpu.resolution_scale above 1), also write the "
              "unscaled (1x) version of the resolves that match a rule into the shared memory, on "
              "the GPU and without waiting. A scaled resolve writes only the scaled resolve "
              "buffer, which the GPU reads as a texture; a title that then reads the same memory "
              "as something else on the GPU (vertex data, for instance: a particle system whose "
              "state is rendered to a texture and fetched as vertices) saw whatever the shared "
              "memory held. The scaled data is downscaled to the 1x layout by the pass "
              "readback_resolve uses and written to the destination range; texture fetches are "
              "still served from the scaled buffer. Rules are those of readback_resolve_rules "
              "(addr, len, pitch, height, fmt, src; mode is not used). Nothing happens without "
              "draw resolution scaling. Empty or off: no rules",
              kDebugOnly);
  REX_SETTING(bool, resolve_unscaled_copy_batch, true,
              "With resolve_unscaled_copy_rules: the copies of the scaled resolves wait for the "
              "next draw, swap or end of the submission and are made together, with one set of "
              "barriers around them, instead of one set around each copy (the game's four copies "
              "of a frame cost 3.4% of the GPU time at 2x on an RTX 5080 when each had its own "
              "barriers). The result is the same. Off: each copy right after its resolve",
              kDebugOnly);
  REX_SETTING(bool, readback_memexport, true,
              "Enable CPU readback of shader memexport writes. Keeps guest memory coherent and "
              "adds GPU and CPU sync cost");
  REX_SETTING(i32, query_occlusion_fake_sample_count, 1000,
              "Fake sample count for occlusion queries", Range{1, 100000});
  REX_SETTING(bool, allow_invalid_fetch_constants, false, "Allow invalid fetch constants");
  REX_SETTING(std::string, dump_shaders, "", "Path to dump shaders to");
  REX_SETTING(std::string, swap_post_effect, "none", "Swap post effect",
              Allowed("none", "fxaa", "fxaa_extreme"), kRequiresRestart);
  REX_SETTING(bool, store_shaders, true,
              "Keep compiled shaders on disk and load them on later runs to avoid stutter");
  REX_SETTING(bool, mrt_edram_used_range_clamp_to_min, true,
              "Clamp MRT EDRAM used range to minimum");
  REX_SETTING(bool, execute_unclipped_draw_vs_on_cpu_for_psi_render_backend, true,
              "Execute the unclipped draw vertex shader on the CPU for the pixel shader interlock "
              "render backend");
  REX_SETTING(i32, texture_cache_memory_limit_render_to_texture, 24,
              "Texture cache memory limit for render to texture (MB)", Range{1, 256},
              kRequiresRestart);
  REX_SETTING(i32, texture_cache_memory_limit_soft, 384, "Soft texture cache memory limit (MB)",
              Range{64, 4096}, kRequiresRestart);
  REX_SETTING(i32, texture_cache_memory_limit_hard, 768, "Hard texture cache memory limit (MB)",
              Range{128, 8192}, kRequiresRestart);
  REX_SETTING(i32, texture_cache_memory_limit_soft_lifetime, 30,
              "Soft texture cache memory limit lifetime (seconds)", Range{1, 3600});
  REX_SETTING(u32, render_target_max_height, 0,
              "With host render targets, the tallest host render target to make, in pixels at 1x "
              "resolution (a multiple of the EDRAM tile height, at least 32; 0: as tall as the "
              "console's whole EDRAM from the base, up to 8192, which makes every render target "
              "about 10 MB times the resolution scale squared, however little of it is drawn). A "
              "title that never draws a surface taller than this loses nothing; a taller draw is "
              "cut at the limit (logged). Memory only",
              Range{0, 8192}, kRequiresRestart);
  REX_SETTING(u32, render_target_trim_seconds, 0,
              "With host render targets, free the ones that hold no EDRAM data (another render "
              "target has the tiles they last had) and have not been used for this many seconds "
              "(0: keep every one made). They are made again if needed, which takes a few "
              "milliseconds each (a hitch when the pause menu opens after a long time). A trim "
              "waits for the GPU to finish a frame",
              Range{0, 3600});
  REX_SETTING(u32, memory_pressure_percent, 0,
              "When the process uses this percentage of its video memory budget (from the OS), "
              "give memory back: render targets that hold no data and were not used for 2 seconds "
              "go (render_target_trim_seconds must be set) and the texture cache's limits are "
              "halved. It ends 8 points under the threshold. 0: off",
              Range{0, 100});
  REX_SETTING(bool, shared_memory_request_fast_path, true,
              "A shared memory request whose pages are all valid already, which nearly every one "
              "is (most draws request buffers and textures that did not change), returns before "
              "its ranges are batched, sorted and the memory watch lock is taken: about 2.4% less "
              "GPU command thread time per draw (D3D12, native, uncapped). Off: every request "
              "takes the full path, to compare",
              kDebugOnly);
  REX_SETTING(u32, shared_memory_hot_page_faults, 0,
              "Guest write faults on one page, within about a second, after which the page is "
              "treated as hot: not watched, and uploaded whenever it is requested (in the Vulkan "
              "driver only the bytes a draw asks for, in the Direct3D 12 driver the whole page). "
              "0 never does. For hosts where a fault and the protection changes around it are "
              "expensive: a page the guest rewrites constantly (vertex and constant data) cost "
              "12,000 faults and 190,000 protection changes a second in a heavy view",
              Range{0, 255});
  REX_SETTING(u32, shared_memory_hot_page_ms, 2000,
              "How long a hot page stays hot before it is watched again", Range{1, 3600000});
  REX_SETTING(bool, pre_mask_resolve_l2_block, true,
              "Mask scaled resolve L2 blocks to the write range before iterating");
  REX_SETTING(bool, force_convert_line_loops_to_strips, false,
              "Force convert line loops to strips");
  REX_SETTING(bool, force_convert_quad_lists_to_triangle_lists, false,
              "Force convert quad lists to triangle lists");
  REX_SETTING(bool, force_convert_triangle_fans_to_lists, false,
              "Force convert triangle fans to lists");
  REX_SETTING(i32, primitive_processor_cache_min_indices, 0,
              "Minimum indices for primitive processor cache", Range{0, 1000000});
  REX_SETTING(bool, half_pixel_offset, true, "Enable half pixel offset");
  REX_SETTING(bool, resolve_resolution_scale_fill_half_pixel_offset, true,
              "Fill half pixel offset during resolution scale resolve");
  REX_SETTING(bool, execute_unclipped_draw_vs_on_cpu, true,
              "Execute the unclipped draw vertex shader on the CPU");
  REX_SETTING(bool, execute_unclipped_draw_vs_on_cpu_with_scissor, false,
              "Execute the unclipped draw vertex shader on the CPU with scissor");
  REX_SETTING(bool, clear_memory_page_state, true,
              "Refresh the page valid state from GPU written memory at frame end. Turning it off "
              "lowers CPU cost but may break memory coherency");
  REX_SETTING(bool, exact_write_invalidation, false,
              "Invalidate only the pages a CPU write touches instead of up to 64 pages around it. "
              "Fewer texture reloads, more write faults",
              kRequiresRestart);
  REX_SETTING(bool, occlusion_query_enable, true, "Enable host occlusion query handling");
  REX_SETTING(bool, readback_resolve_half_pixel_offset, false,
              "When draw resolution scaling is active, sample from the center of each scaled block "
              "during resolve readback downscale");
  REX_SETTING(bool, readback_memexport_fast, true,
              "Use fast double buffered memexport readback when possible, with automatic fallback "
              "to full synchronous readback");
  REX_SETTING(
      bool, async_shader_compilation, true,
      "Compile shaders and create pipelines asynchronously in background threads. This reduces "
      "stutter but may cause brief visual artifacts while pipelines are being prepared");
  REX_SETTING(i32, async_pipeline_wait_budget_ms, 4,
              "With async shader compilation, how long a frame may wait in total for pipelines its "
              "draws need that are still being created, before those draws are left out until "
              "their pipelines are ready. 0 leaves them out at once, -1 waits as long as it takes",
              Range{-1, 1000});
  REX_SETTING(bool, native_2x_msaa, true, "Enable native 2x MSAA");
  REX_SETTING(bool, depth_float24_round, false, "Round float24 depth values");
  REX_SETTING(bool, depth_float24_convert_in_pixel_shader, false,
              "Convert float24 depth in pixel shader");
  REX_SETTING(bool, depth_transfer_not_equal_test, true,
              "Use the not equal test for depth transfer");
  REX_SETTING(bool, gamma_render_target_as_unorm16, true,
              "Use R16G16B16A16_UNORM for gamma render targets (more accurate than sRGB)");
  REX_SETTING(bool, snorm16_render_target_full_range, true,
              "Use full range for SNORM16 render targets");
  REX_SETTING(bool, direct_host_resolve, true,
              "Resolve from host render targets to shared memory when possible");
  REX_SETTING(bool, texture_3d_to_2d, true, "Sample 3D textures as 2D textures");
  REX_SETTING(bool, texture_load_direct_unscaled, true,
              "At native resolution, load single-level 2D textures over memory that a resolve "
              "has written straight into the host texture in one compute pass, instead of "
              "decoding into a buffer and copying that into the texture (at a scaled resolution "
              "such textures are always loaded straight in, where the host allows it). Gains were "
              "measured on an integrated Radeon (4% of the frame); the pictures were not proved "
              "identical on every GPU, so off keeps the buffer and the copy, to compare",
              kRequiresRestart, kDebugOnly);

 protected:
  XenosSettings() : SettingOwner("gpu.xenos") {}
};

}  // namespace rex::gpu
