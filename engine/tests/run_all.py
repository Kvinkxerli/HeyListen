# Copyright (C) 2026 Sacrappy

"""Every game-free check in one run: each tests/test_*.py and nx2/test_*.py in its own process, the C++ unit tests under
gpu/vk/tests and a byte-compile of every tracked Python file. All of them run even when one fails; the failures are
printed whole at the end, with a table of every check (slowest first), also to $GITHUB_STEP_SUMMARY when it is set.
Exits 1 when anything failed.

    python -I -B tests/run_all.py [--jobs N] [--timeout SECONDS] [--strict] [--no-skip] [name ...]

A name picks the checks whose path contains it. --strict: a check that needs a tool this PC lacks (a compiler, the
SPIR-V or Vulkan headers, spirv-val) fails instead of being skipped (CI installs them all). --no-skip runs the checks on
the skip list below too. Standard library only: no package is installed for the runner itself.
"""
import argparse
import concurrent.futures
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WINDOWS = os.name == "nt"
OS = "windows" if WINDOWS else "linux"

# Arguments some tests need. {name} is a tool or folder found below (find_tools); a check whose tools are missing is
# skipped, or fails with --strict. Tests not listed run with no arguments and their own defaults.
ARGS = {
    "tests/test_switches_documented.py": [],
    "tests/test_sampler_retirement.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_texel_buffer_ownership.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_staging_burst.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_dummy_views.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_sparse_bind_failure.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_dead_targets_sweep.py": ["--cxx", "{cxx}"],
    "tests/test_modmenu_core.py": ["--cxx", "{cxx}"],
    "tests/test_modmenu_helper.py": ["--cxx", "{cxx}"],
    "tests/test_cold_gate.py": ["--cxx", "{cxx}"],
    "tests/test_target_retention.py": ["--cxx", "{cxx}"],
    "tests/test_precompile_save.py": ["--cxx", "{cxx}"],
    "tests/test_prepare_speed.py": ["--cxx", "{cxx}"],
    "tests/test_state_report.py": ["--cxx", "{cxx}"],
    "tests/test_present_pace_rule.py": ["--cxx", "{cxx}"],
    "tests/test_commit_grow_rule.py": ["--cxx", "{cxx}"],
    "tests/test_zone_report.py": ["--cxx", "{cxx}"],
    "tests/test_linux_pressure.py": ["--cxx", "{cxx}"],
    "tests/test_mem_guard_rule.py": ["--cxx", "{cxx}"],
    "tests/test_compile_gate.py": ["--cxx", "{cxx}"],
    "tests/test_thread_prio.py": ["--cxx", "{cxx}"],
    "tests/test_profile_report.py": ["--cxx", "{cxx}"],
    "tests/test_settings_atomic.py": ["--cc", "gcc"],
    "tests/test_host_alloc_wait.py": ["--cc", "gcc"],
    "tests/test_audio_speaker_layout.py": ["--cxx", "{cxx}"],
    "tests/test_audio_centre_spread.py": ["--cxx", "{cxx}"],
    "tests/test_mma_software.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "tests/test_native_float_atomic_add.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "tests/test_compute_local_memory.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "tests/test_shader_module_guard.py": ["--cxx", "{cxx}"],
    "tests/test_widen_alpha.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_flat_map.py": ["--cxx", "{cxx}"],
    "tests/test_registration_host_copies.py": ["--cxx", "{cxx}"],
    "tests/test_psychov35.py": ["--cxx", "{cxx}"],
    "tests/test_scene_tonemap_pass.py": ["--cxx", "{cxx}"],
    "tests/test_output_encode_pass.py": ["--cxx", "{cxx}"],
    "tests/test_scene_format.py": ["--cc", "gcc"],
    "tests/test_psychov35_dlss.py": ["--cxx", "{cxx}"],
    "tests/test_dlss_pre_bloom.py": ["--cxx", "{cxx}"],
    "tests/test_menu_rows.py": ["--cxx", "{cxx}"],
    "tests/test_psychov35_default.py": ["--cxx", "{cxx}"],
    "tests/test_psychov35_fsr3.py": ["--cxx", "{cxx}"],
    "tests/test_psychov35_fsr3_fg.py": ["--cxx", "{cxx}"],
    "tests/test_fsr3fi_hud_capture.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_fsr3fi_hudless_colour.py": ["--cxx", "{cxx}"],
    "tests/test_fg_hudless.py": [],
    "tests/test_fsr3fi_hud_layer.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_taau_typed_dispatch.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_replay_copies.py": ["--cxx", "{cxx}"],
    "tests/test_png_publication.py": ["--cxx", "{cxx}"],
    "tests/test_framelog_sink.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_capture_slot_ownership.py": ["--cxx", "{cxx}"],
    "tests/test_setup_tar_diagnostics.py": ["--cc", "gcc"],
    "tests/test_display_startup_failure.py": ["--cxx", "{cxx}"],
    "tests/test_wayland_libdecor_hint.py": ["--cxx", "{cxx}"],
    "tests/test_frame_wait_bounds.py": ["--cxx", "{cxx}"],
    "tests/test_draw_capture.py": ["--cxx", "{cxx}"],
    "tests/test_fallback_buffer_cleanup.py": ["--cxx", "{cxx}"],
    "tests/test_capture_resources.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_capture_readback_visibility.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_mesh_args_cleanup.py": ["--cxx", "{cxx}"],
    "tests/test_present_aspect.py": ["--cxx", "{cxx}"],
    "tests/test_present_aspect_vulkan.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_pipeline_cache_save.py": ["--cxx", "{cxx}"],
    "tests/test_predict_limits.py": ["--cxx", "{cxx}"],
    "tests/test_ssbo_binding_align.py": ["--cxx", "{cxx}"],
    "tests/test_capture_copy_runs.py": ["--cxx", "{cxx}"],
    "tests/test_msync_fast.py": ["--cxx", "{cxx}"],
    "tests/test_wb_pool_eager.py": ["--cxx", "{cxx}"],
    "tests/test_wb_guess.py": ["--cxx", "{cxx}"],
    "tests/test_wb_guess_gpu.py": [],   # (FOLIAGE2: the guessed heads checked on the GPU in their own part)
    "tests/test_meter_pace.py": [],   # (FLICK1: the meter's reads before the frame's present)
    "tests/test_rb_c0_keep.py": [],   # (FLICK1: the meter's 0xc0 companion kept)
    "tests/test_wb_defer.py": ["--cxx", "{cxx}"],
    "tests/test_grow_lock.py": ["--cxx", "{cxx}"],
    "tests/test_readback_ticket.py": ["--cxx", "{cxx}"],
    "tests/test_capture_claim.py": ["--cxx", "{cxx}"],
    "tests/test_pcie_link.py": ["--cxx", "{cxx}"],
    "tests/test_amdgpu_stats.py": ["--cxx", "{cxx}"],
    "tests/test_cpu_temp.py": ["--cxx", "{cxx}"],
    "tests/test_exe_base.py": ["--cxx", "{cxx}"],
    "tests/test_sparse_queue.py": ["--cxx", "{cxx}"],
    "tests/test_radv_submit_thread.py": ["--cxx", "{cxx}"],
    "tests/test_driver_env_choose.py": ["--cxx", "{cxx}"],
    "tests/test_readback_timeout_reuse.py": ["--cxx", "{cxx}"],
    "tests/test_import_reach.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_pending_guest_import.py": ["--cxx", "{cxx}"],
    "tests/test_vk_collect_window.py": ["--cxx", "{cxx}"],
    "tests/test_astc_cpu.py": ["--cxx", "{cxx}"],
    "tests/test_astc_cpu_policy.py": ["--cxx", "{cxx}"],
    "tests/test_texcache_pack.py": ["--cxx", "{cxx}"],
    "tests/test_capture_past_end.py": ["--cxx", "{cxx}"],
    "tests/test_target_pool_cap.py": ["--cxx", "{cxx}"],
    "tests/test_present_mode.py": ["--cxx", "{cxx}"],
    "tests/test_display_mode.py": ["--cxx", "{cxx}"],
    "tests/test_shadow_fast.py": ["--cxx", "{cxx}"],
    "tests/test_wb_shadow_sync.py": ["--cxx", "{cxx}"],
    "tests/test_collect_fast.py": ["--cc", "{cxx}"],
    "tests/test_late_fix_order.py": ["--cxx", "{cxx}"],
    "tests/test_early_gpu.py": ["--cxx", "{cxx}"],
    "tests/test_capture_stream_copy.py": ["--cxx", "{cxx}"],
    "tests/test_cap_read_copy.py": ["--cxx", "{cxx}"],
    "tests/test_capture_merge.py": ["--cxx", "{cxx}"],
    "tests/test_flash_sampling.py": ["--cxx", "{cxx}"],
    "tests/test_capture_dimensions.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_ui_texture_upload.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_texture_staging_publication.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_multiwait_wake.py": ["--cxx", "{cxx}"],
    "tests/test_event_handoff.py": ["--cxx", "{cxx}"],
    "tests/test_recording_log_handoff.py": ["--cc", "clang"],
    "tests/test_stream_decode_away.py": ["--cc", "clang"],
    "tests/test_capture_pool_refresh.py": ["--cxx", "{cxx}"],
    "tests/test_capture_get_fallback.py": ["--cxx", "{cxx}"],
    "tests/test_capture_read_mapped.py": ["--cxx", "{cxx}"],
    "tests/test_pass_sample_mask.py": ["--cxx", "{cxx}"],
    "tests/test_write_history.py": ["--cxx", "{cxx}"],
    "tests/test_posix_cv_wake.py": ["--cc", "cc"],
    "tests/test_posix_thread_cycle_time.py": ["--cc", "cc"],
    "tests/test_parallel_rb_refresh.py": ["--cxx", "{cxx}"],
    "tests/test_prof_sampling.py": ["--cxx", "{cxx}"],
    "tests/test_present_geometry_trace.py": ["--cxx", "{cxx}"],
    "tests/test_screensaver.py": ["--cc", "gcc"],
    "tests/test_update_order.py": ["--cc", "gcc"],
    "tests/test_update_offer.py": ["--cc", "gcc"],
    "tests/test_short_sleep_timer.py": ["--cc", "gcc"],
    "tests/test_sdl_audio_reopen.py": ["--cc", "gcc"],
    "tests/test_guestpages.py": ["--cc", "gcc"],
    "tests/test_region_keep.py": ["--cc", "gcc"],
    "tests/test_hl_trace.py": ["--cc", "gcc"],
    "tests/test_windows_display_startup.py": ["--cc", "gcc"],
    "tests/test_texture_handle_banks.py": ["--cxx", "{cxx}"],
    "tests/test_system_header_cache.py": ["--cc", "clang"],
    "tests/test_precompile_compute_guard.py": ["--cxx", "clang++"],
    "tests/test_vulkan_clear_mip.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_vulkan_copy_span.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_vulkan_copy_span_gpu_compile.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_input_background.py": ["--cc", "gcc"],
    "tests/test_log_batch.py": ["--cc", "gcc"],
    "tests/test_framegen_resources.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_framegen_preset.py": ["--cxx", "{cxx}"],
    "tests/test_oot_wide_save_picture.py": ["--cc", "gcc"],
    "nx2/test_import_windows.py": ["--cxx", "g++"],
    "tests/test_import_write_watch.py": ["--cxx", "{cxx}"],
    "tests/test_lower_depbar.py": ["--cxx", "clang++"],
    "tests/test_lower_register_markers.py": ["--cxx", "clang++"],
    "tests/test_text_speed.py": ["--cc", "gcc"],
    "tests/test_oot_voice_option.py": ["--cc", "gcc"],
    "tests/test_input_options.py": ["--cc", "gcc", "--cxx", "g++"],
    "tests/test_movie_frame_count.py": ["--cc", "gcc"],
    "tests/test_high_fps_fixes.py": ["--cc", "gcc"],
    "tests/test_cloth_gate.py": ["--cc", "gcc"],
    "tests/test_frame_whole.py": ["--cc", "gcc"],
    "tests/test_web_floor_steps.py": ["--cc", "gcc"],
    "tests/test_scarecrow_timing.py": ["--cc", "gcc"],
    "tests/test_above60_gameplay.py": ["--cc", "gcc"],
    "tests/test_above60_ledge_zora_song.py": ["--cc", "gcc"],
    "tests/test_vcore_held_flush.py": ["--cxx", "{cxx}"],
    "tests/test_audio_in.py": ["--cc", "gcc", "--cxx", "g++"],
    "tests/test_upscale_fallback.py": ["--cxx", "g++"],
    "tests/test_vcore_fs_write.py": ["--cxx", "{cxx}"],
    "tests/test_reserved_core.py": ["--cxx", "g++"],
    "tests/test_vcore_multiwait_scan.py": ["--cxx", "{cxx}"],
    "tests/test_log_qpc.py": ["--cxx", "g++"],
    "tests/test_cold_heaps_listed.py": ["--cxx", "g++"],
    "tests/test_pcache_play_save.py": ["--cxx", "g++"],
    "tests/test_pcache_bound.py": ["--cxx", "{cxx}"],
    "tests/test_logcut.py": ["--cc", "gcc"],
    "tests/test_log_every.py": ["--cxx", "{cxx}"],
    "tests/test_fsr3_shaders.py": ["--glslang", "{glslang}", "--spirv-val", "{spirv_val}"],
    "tests/test_fg_scale_sharpen.py": ["--cxx", "g++"],
    "tests/test_astc_bc_encode.py": ["--cxx", "{cxx}"],
    "tests/test_taau_env_lookup.py": ["--cxx", "g++"],
    "tests/test_upscaler_off.py": ["--cxx", "{cxx}"],
    "tests/test_target_overlap.py": ["--cxx", "g++"],
    "tests/test_segment_plan.py": ["--cxx", "g++"],
    "tests/test_completion_tracker.py": ["--cxx", "g++"],
    "tests/test_feed_stats.py": ["--cxx", "g++"],
    "tests/test_desc_counts.py": ["--cxx", "{cxx}"],
    "tests/test_gone_ring.py": ["--cxx", "g++"],
    "tests/test_split_count.py": ["--cxx", "g++"],
    "tests/test_mirror_inherit.py": ["--cxx", "{cxx}"],
    "tests/test_retired_bound.py": ["--cxx", "{cxx}"],
    "tests/test_menu_hit.py": ["--cxx", "g++"],
    "tests/test_ui_record.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_game_font.py": ["--cxx", "{cxx}"],
    "tests/test_menu_utf8.py": ["--cxx", "{cxx}"],
    "tests/test_menu_keys.py": ["--cxx", "{cxx}"],
    "tests/test_menu_touchpad.py": [],
    "tests/test_warp_wide.py": [],
    "tests/test_subgroup_pin_limit.py": ["--cxx", "{cxx}"],
    "tests/test_uint8_quads.py": ["--cxx", "{cxx}"],
    "tests/test_prompt_font_bind.py": ["--cc", "gcc"],
    "tests/test_prompts_live.py": ["--cc", "gcc"],
    "tests/test_prompts_face_runs.py": ["--cc", "gcc"],
    "tests/test_hl_gates.py": ["--cc", "gcc"],
    "tests/test_stick_dead_zone.py": ["--cc", "gcc", "--cxx", "g++"],
    "tests/test_stick_rest.py": ["--cc", "gcc"],
    "tests/test_xinput_thread.py": ["--cc", "gcc"],
    "tests/test_handle_table_count.py": ["--cxx", "{cxx}"],
    "tests/test_stack_commit.py": ["--cc", "gcc"],
    "tests/test_equal_depth_rule.py": ["--cxx", "{cxx}"],
    "tests/test_menu_restart.py": ["--cxx", "g++", "--cc", "gcc"],
    "tests/test_output_resolution.py": ["--cxx", "{cxx}"],
    "tests/test_handheld_live.py": ["--cxx", "{cxx}"],
    "tests/test_marker_stall.py": ["--cxx", "{cxx}"],
    "tests/test_widescreen_shapes.py": ["--cc", "gcc"],
    "tests/test_nvn_buffer_map.py": ["--cc", "gcc"],
    "tests/test_nvn_host_tables.py": ["--cc", "gcc"],
    "tests/test_nvn_copy_lock.py": ["--cc", "gcc"],
    "tests/test_startup_progress.py": ["--cxx", "g++"],
    "tests/test_audio_voice_biquad.py": ["--cc", "gcc"],
    "tests/test_audio_effects.py": ["--cc", "gcc"],
    "tests/test_audio_output_menu.py": ["--cxx", "g++"],
    "tests/test_audio_output_device.py": ["--cc", "gcc", "--cxx", "g++"],
    "tests/test_motion.py": ["--cc", "gcc"],
    "tests/test_low_memory_notice.py": ["--cc", "gcc"],
    "tests/test_romfs_boot_notice.py": ["--cc", "gcc"],
    "tests/test_cpp_preflight.py": ["--cxx", "g++"],
    "tests/test_invalidate_vcore.py": ["--cxx", "g++"],
    "tests/test_linux_driver_fault_guard.py": ["--cxx", "{cxx}"],
    "tests/test_gpl_cold_library.py": ["--cxx", "{cxx}"],
    "tests/test_seed_cs_pointers.py": ["--cxx", "g++"],
    "tests/test_program_record_head.py": ["--cxx", "g++"],
    "tests/test_seed_kept_loaded.py": ["--cxx", "g++"],
    "tests/test_prepare_seed_stamp.py": ["--cxx", "g++"],
    "tests/test_lower_atomg_cas.py": ["--cxx", "g++"],
    "tests/test_lower_isberd_output.py": ["--cxx", "g++"],
    "tests/test_lower_ldg_uniform_order.py": ["--cxx", "g++"],
    "tests/test_lower_tld_ms.py": ["--cxx", "g++"],
    "tests/test_lower_end_at_closing_branch.py": ["--cxx", "g++"],
    "tests/test_lower_immediate_not_register.py": ["--cxx", "g++"],
    "tests/test_lower_r2ur_one_register.py": ["--cxx", "g++"],
    "tests/test_lower_lds_after_sts.py": ["--cxx", "clang++"],
    "nx2/test_image_arrays.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "tests/test_lower_lea_hi_constant.py": ["--cxx", "g++"],
    "tests/test_wb_diff_split.py": ["--cxx", "g++"],
    "tests/test_native_suatom.py": ["--cxx", "clang++"],
    "nx2/test_cbuf_table_extent.py": ["--cxx", "g++"],
    "nx2/test_dump_ssbo_read.py": ["--cxx", "g++"],
    "nx2/test_mesh_dynamic_state.py": ["--cxx", "g++"],
    "nx2/test_timeline_modes.py": ["--cxx", "g++"],
    "tests/test_keep_rendered.py": ["--cxx", "g++"],
    "tests/test_program_answer_domains.py": ["--cxx", "clang++", "--headers", "{vulkan_headers}"],
    "nx2/test_texture_phi_dominance.py": ["--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_bc_storage_views.py": ["--headers", "{vulkan_headers}"],
    "nx2/test_mesh_first_types.py": ["--headers", "{spirv_headers}"],
    "nx2/test_texture_init_barrier.py": ["--headers", "{vulkan_headers}"],
    "tests/test_parallel_init_order.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_vertex_bind_range.py": ["--cxx", "{cxx}"],
    "tests/test_stutter_report.py": ["--cxx", "{cxx}"],
    "tests/test_device_lost_exit.py": ["--cxx", "{cxx}"],
    "tests/test_mesh_unreachable_outputs.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_default_point_size.py": ["--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_unsigned_image_types.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_depth_sample_types.py": ["--cxx", "{cxx}", "--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_draw_parameters.py": ["--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_coop_spirv.py": ["--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "nx2/test_spirv_struct_identity.py": ["--headers", "{spirv_headers}", "--spirv-val", "{spirv_val}"],
    "tests/test_astc_bc_policy.py": ["--cxx", "g++"],
    "tests/test_astc_opaque.py": ["--cxx", "{cxx}"],
    "tests/test_astc_kinds_file.py": ["--cxx", "{cxx}"],
    "tests/test_pseudo_fold_semantics.py": ["--cxx", "{cxx}"],
    "tests/test_dce_convergent_ops.py": ["--cxx", "{cxx}"],
    "tests/test_tex_low.py": ["--cxx", "{cxx}"],
    "tests/test_grass_distance.py": ["--cxx", "{cxx}"],
    "tests/test_drawn_page_map.py": ["--cxx", "{cxx}"],
    "tests/test_evict_reason.py": ["--cxx", "{cxx}"],
    "tests/test_tl_time_domain.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_jt_mark_export.py": ["--cxx", "{cxx}"],
    "tests/test_vcore_texels.py": ["--cxx", "{cxx}"],
    "tests/test_vcore_video_acquire.py": ["--cxx", "{cxx}"],
    "tests/test_gpu_choice.py": ["--cxx", "{cxx}"],
    "tests/test_gyro_rearm.py": ["--cc", "gcc"],
    "tests/test_motion_background.py": ["--cc", "gcc"],
    "tests/test_mf_buffer_lifetime.py": ["--cc", "{cxx}"],
    "tests/test_texture_layout_sizes.py": ["--cc", "gcc", "--cxx", "g++"],
    "tests/test_ub_word_index.py": ["--cxx", "{cxx}"],
    "tests/test_inline_write_order.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_fallback_pipeline_state.py": ["--cxx", "{cxx}", "--headers", "{vulkan_headers}"],
    "tests/test_gpu_write_intervals.py": ["--cxx", "{cxx}"],
    "tests/test_linux_saves_move.py": ["--cc", "gcc"],
}

# Python packages some tests import (CI installs them; the runner itself needs none)
MODULES = {
    "nx2/test_nup_codec.py": ["zstandard"],
    "nx2/test_nup_verify.py": ["zstandard"],
}

# Checks that cannot run in CI, with why, by OS. Each still runs with --no-skip (or by name).
SKIP = {
    "tests/test_udmabuf_limit_unreadable.py": ({"windows"}, "the Linux guest window's start-up check (POSIX file descriptors)"),
    "tests/test_no_dmabuf_window.py": ({"windows"}, "the Linux guest window's start-up check"),
    "tests/test_fs_path_utf8.py": ({"linux"}, "native Windows filesystem conversion APIs"),
    "tests/test_precompile_compute_guard.py": ({"linux"}, "Windows structured exceptions"),
    "tests/test_shader_module_guard.py": ({"linux"}, "Windows structured exceptions"),
    "tests/test_log_batch.py": ({"linux"}, "the Windows log writer: SRW locks and threads"),
    # (the game: these run the lifted code of a real dump against Unicorn)
    "nx2/test_insn.py": ({"linux", "windows"}, "needs the game's modules (work/dump) and Unicorn"),
    "nx2/test_leaf.py": ({"linux", "windows"}, "needs the game's modules (work/dump) and Unicorn"),
    "nx2/test_dll.py": ({"linux", "windows"}, "needs a full game build (work/build/hookshot_game.dll) and Unicorn"),
    # (a GPU)
    "tests/test_present_aspect_vulkan.py": ({"linux", "windows"}, "needs a Vulkan 1.3 device for offscreen transfer/readback"),
    "nx2/test_bc_storage_views.py": ({"linux", "windows"}, "needs a Vulkan device"),
    # (Linux only)
    "tests/test_appimage_source_headers.py": ({"windows"}, "the AppImage source-copy block uses POSIX Bash and cp"),
    "tests/test_appimage_package_retry.py": ({"windows"}, "the AppImage package bootstrap is POSIX shell; exercised on Linux"),
    "tests/test_hookshot_launch.py": ({"windows"}, "the Linux launcher, a POSIX shell script"),
    "tests/test_linux_update.py": ({"windows"}, "the Linux builder's update and folder launcher, POSIX files and shell scripts"),
    "tests/test_oot_saves.py": ({"windows"}, "the save script's folder discovery is the Linux one (on Windows Hookshot's saves are in the game folder: --hookshot)"),
    "tests/test_linux_driver_fault_guard.py": ({"windows"}, "POSIX signals: the Linux guard"),
    "tests/test_jt_mark_export.py": ({"windows"}, "the Linux exe's dynamic exports (on Windows the mark is a DLL export)"),
    "tests/test_sdl_audio_reopen.py": ({"windows"}, "Linux's waveOut on SDL (host/posix): Windows plays through its own"),
    "tests/test_posix_cv_wake.py": ({"windows"}, "tests the Linux futex implementation (host/posix)"),
    "tests/test_posix_thread_cycle_time.py": ({"windows"}, "tests the Linux implementation in host/posix"),
    "tests/test_ub_word_index.py": ({"windows"}, "the fixture links the CRT's oldnames.lib, which the MSVC-target clang here lacks: checked on Linux"),
    "tests/test_mf_buffer_lifetime.py": ({"windows"}, "the fixture links the CRT's oldnames.lib, which the MSVC-target clang here lacks: checked on Linux"),
    "tests/test_wayland_libdecor_hint.py": ({"windows"}, "the harness sets the Wayland switch with POSIX setenv: checked on Linux"),
    "tests/test_linux_saves_move.py": ({"windows"}, "the Linux saves folder move: POSIX paths and shell"),
}
# (spirv-val: SPIRV-Tools comes with the Linux runner's packages, not on Windows)
for _name in ("nx2/test_texture_phi_dominance.py", "nx2/test_unsigned_image_types.py", "nx2/test_depth_sample_types.py", "nx2/test_default_point_size.py", "nx2/test_draw_parameters.py", "nx2/test_coop_spirv.py",
              "nx2/test_spirv_struct_identity.py", "tests/test_mesh_unreachable_outputs.py"):
    SKIP[_name] = ({"windows"}, "needs spirv-val: checked on Linux")
# (glslang: likewise a Linux runner package. The headers it checks are SPIR-V, the same on every platform)
SKIP["tests/test_fsr3_shaders.py"] = ({"windows"}, "needs glslang: checked on Linux")
# (owner, 2 Dec 2026: the co-op net test starts a freshly built program that opens sockets, and Windows' firewall then asks the
# player of that PC about it at every run of the suite, loopback or not)
SKIP["tests/test_coop_net.py"] = ({"windows"}, "opens sockets (Windows' firewall asks about each freshly built program): checked on Linux")


def which(*names):
    for n in names:
        p = shutil.which(n)
        if p:
            return p
    return None


def header_dir(env, cpm_name, probe):
    """A headers folder: the environment variable, else the CPM cache nx2/build.py reads (RX_CPM, build-linux/deps/cpm)"""
    if os.environ.get(env):
        return os.environ[env]
    for cpm in (os.environ.get("RX_CPM"), os.path.join(ROOT, "build-linux", "deps", "cpm")):
        d = os.path.join(cpm or "", cpm_name)
        if cpm and os.path.isdir(d) and os.listdir(d):
            inc = os.path.join(d, sorted(os.listdir(d))[-1], "include")
            if os.path.exists(os.path.join(inc, probe)):
                return inc
    return None


def find_tools():
    return {
        "spirv_headers": header_dir("HOOKSHOT_SPIRV_HEADERS", "spirv-headers", os.path.join("spirv", "unified1", "spirv.h")),
        "vulkan_headers": header_dir("HOOKSHOT_VULKAN_HEADERS", "vulkanheaders", os.path.join("vulkan", "vulkan.h")),
        "spirv_val": which("spirv-val"),
        "glslang": which("glslangValidator", "glslang"),
        "cxx": which(os.environ.get("CXX", ""), "clang++", "g++", "c++"),
    }


class Check:
    def __init__(self, name, run, why_skip=None):
        self.name, self.run, self.why_skip = name, run, why_skip
        self.status, self.secs, self.output = "skip", 0.0, ""


def python_check(rel, tools, timeout):
    args, missing = [], []
    for a in ARGS.get(rel, []):
        if a.startswith("{"):
            v = tools.get(a.strip("{}"))
            if not v:
                missing.append(a.strip("{}"))
            args.append(v or "")
        else:
            args.append(a)
    # (a compiler named by the arguments, or the test's own default one, must be on PATH)
    for i, a in enumerate(args[:-1]):
        if a in ("--cc", "--cxx") and not which(args[i + 1]):
            missing.append(args[i + 1])
    missing += [m for m in MODULES.get(rel, []) if importlib.util.find_spec(m) is None]

    def run():
        return subprocess.run([sys.executable, "-I", "-B", os.path.join(ROOT, rel)] + args, cwd=ROOT, timeout=timeout,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    return run, missing


def cpp_checks(tools, timeout):
    """gpu/vk/tests: the presentation rectangle (all of it), the mesh fallback's push constant offset rewrite, the lowering
    harness built and run over no programs (the programs it reads are dumped from the game, so here it only shows the
    lowering still compiles), and the lowering's register-marker regression"""
    cxx = tools["cxx"]
    out = []

    def build_and_run(src, flags, args):
        def run():
            with tempfile.TemporaryDirectory() as tmp:
                exe = os.path.join(tmp, "t.exe")
                r = subprocess.run([cxx, "-std=c++20", *flags, os.path.join(ROOT, src), "-o", exe], cwd=ROOT,
                                   timeout=timeout, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
                if r.returncode:
                    return r
                return subprocess.run([exe] + [a.replace("{tmp}", tmp) for a in args], cwd=ROOT, timeout=timeout,
                                      stdout=subprocess.PIPE, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
        return run
    rect = "gpu/vk/tests/present_rect_test.cpp"
    out.append((rect, build_and_run(rect, ["-Wall", "-Wextra", "-Werror"], [])))
    push = "gpu/vk/tests/push_fix_test.cpp"   # (the mesh fallback's push constant access chains: offset given as member index)
    out.append((push, build_and_run(push, ["-O1", "-Wall", "-Wextra", "-Werror"], [])))
    lower = "gpu/vk/tests/lower_test.cpp"
    eden, compat = os.path.join(ROOT, "gpu", "vk", "eden"), os.path.join(ROOT, "gpu", "vk", "compat")
    out.append((lower, build_and_run(lower, ["-O1", "-Wno-everything", "-I" + eden, "-I" + compat], ["{tmp}"])))
    regmap = "gpu/vk/tests/regmap_marker_test.cpp"   # (the lowering's renamed-register markers: no number mapped twice)
    out.append((regmap, build_and_run(regmap, ["-O1", "-Wno-everything", "-I" + eden, "-I" + compat], [])))
    ldsm = "gpu/vk/tests/ldsm_address_test.cpp"   # (LDSM's row addresses kept apart from its shuffles' registers)
    out.append((ldsm, build_and_run(ldsm, ["-O1", "-Wno-everything", "-I" + eden, "-I" + compat], [])))
    gp32 = "gpu/vk/tests/guest_page_fast32_test.cpp"   # (RX_VK_GP_FAST32: the 32-bit page lookup against the 64-bit form)
    out.append((gp32, build_and_run(gp32, ["-O1", "-Wall", "-Wextra", "-Werror"], [])))
    cw = "gpu/vk/tests/wb_cpu_words_set_test.cpp"   # (RX_VK_WB_CPU_WORDS_FAST: the page bitset against a std::set)
    out.append((cw, build_and_run(cw, ["-O1", "-Wall", "-Wextra", "-Werror"], [])))
    return out, ([] if cxx else ["a C++ compiler"])


class Result:
    def __init__(self, returncode, stdout):
        self.returncode, self.stdout = returncode, stdout


def compile_all():
    """Every tracked .py file byte-compiled (in memory: nothing written), so a syntax error anywhere fails"""
    r = subprocess.run(["git", "ls-files", "-z", "--", "*.py"], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode:
        return Result(r.returncode, r.stdout)
    files = [f for f in r.stdout.decode("utf-8").split("\0") if f]
    bad = []
    for f in files:
        try:
            with open(os.path.join(ROOT, f), "rb") as src:
                compile(src.read(), f, "exec", dont_inherit=True)
        except (SyntaxError, ValueError) as e:
            bad.append("%s: %s" % (f, e))
    text = "%d files byte-compiled\n" % len(files) + "".join(b + "\n" for b in bad)
    return Result(1 if bad else 0, text.encode())


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("names", nargs="*")
    p.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    p.add_argument("--timeout", type=int, default=600, help="seconds per check (default 600)")
    p.add_argument("--strict", action="store_true", help="a missing tool fails the check instead of skipping it")
    p.add_argument("--no-skip", action="store_true", help="also run the checks on the skip list")
    a = p.parse_args()
    tools = find_tools()

    checks = []
    tests = sorted(d + "/" + f for d in ("tests", "nx2") for f in os.listdir(os.path.join(ROOT, d))
                   if f.startswith("test_") and f.endswith(".py"))
    for rel in tests:
        oses, reason = SKIP.get(rel, (set(), ""))
        run, missing = python_check(rel, tools, a.timeout)
        c = Check(rel, run)
        if OS in oses and not a.no_skip and not any(n in rel for n in a.names):
            c.why_skip = reason
        elif missing and not a.strict:
            c.why_skip = "not found here: " + ", ".join(missing)
        elif missing:
            c.run = lambda m=missing: Result(1, ("not found: %s (--strict)\n" % ", ".join(m)).encode())
        checks.append(c)
    cpp, missing = cpp_checks(tools, a.timeout)
    for name, run in cpp:
        c = Check(name, run)
        if missing:
            c.why_skip = "not found here: " + ", ".join(missing)
            if a.strict:
                c.why_skip = None
                c.run = lambda m=missing: Result(1, ("not found: %s (--strict)\n" % ", ".join(m)).encode())
        checks.append(c)
    checks.append(Check("(byte-compile every tracked .py)", compile_all))
    if a.names:
        checks = [c for c in checks if any(n in c.name for n in a.names)]

    def one(c):
        t = time.time()
        try:
            r = c.run()
            c.status = "pass" if r.returncode == 0 else "FAIL"
            c.output = r.stdout.decode("utf-8", "replace")
        except subprocess.TimeoutExpired as e:
            c.status = "TIMEOUT"
            c.output = (e.stdout or b"").decode("utf-8", "replace") + "\n(stopped after %d s)\n" % e.timeout
        except Exception as e:   # (a check that could not even start is a failure, not a crash of the runner)
            c.status = "FAIL"
            c.output = "%s: %s\n" % (type(e).__name__, e)
        c.secs = time.time() - t
        return c

    to_run = [c for c in checks if not c.why_skip]
    t0 = time.time()
    print("%d checks, %d skipped, %d at once (%s)" % (len(to_run), len(checks) - len(to_run), a.jobs, OS), flush=True)
    with concurrent.futures.ThreadPoolExecutor(max(1, a.jobs)) as ex:
        for c in concurrent.futures.as_completed([ex.submit(one, c) for c in to_run]):
            c = c.result()
            print("%-7s %6.1fs  %s" % (c.status, c.secs, c.name), flush=True)
    wall = time.time() - t0

    failed = [c for c in to_run if c.status != "pass"]
    gh = os.environ.get("GITHUB_ACTIONS") == "true"
    for c in failed:
        print(("::group::" if gh else "\n==== ") + "%s %s" % (c.status, c.name), flush=True)
        print(c.output.rstrip())
        if gh:
            print("::endgroup::")
            print("::error title=%s %s::see the step's log for its output" % (c.status, c.name))

    order = sorted(to_run, key=lambda c: -c.secs) + sorted((c for c in checks if c.why_skip), key=lambda c: c.name)
    passed = sum(c.status == "pass" for c in to_run)
    head = "%d passed, %d failed, %d skipped in %.0f s (%s, %d at once)" % (passed, len(failed), len(checks) - len(to_run),
                                                                         wall, OS, a.jobs)
    print("\n%-8s %8s  %s" % ("result", "time", "check"))
    for c in order:
        print("%-8s %8s  %s%s" % (c.status, "" if c.why_skip else "%.1fs" % c.secs, c.name,
                                  "  (%s)" % c.why_skip if c.why_skip else ""))
    print(head, flush=True)

    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        mark = {"pass": "pass", "FAIL": "**FAIL**", "TIMEOUT": "**TIMEOUT**", "skip": "skip"}
        lines = ["### Tests (%s): %s" % (OS, head), "", "| Result | Time | Check | Note |", "|---|---:|---|---|"]
        for c in order:
            note = c.why_skip or ""
            if c.status in ("FAIL", "TIMEOUT"):
                last = [l for l in c.output.strip().splitlines() if l.strip()][-1:] or [""]
                note = "`%s`" % last[0].replace("|", "\\|").replace("`", "'")[:160]
            lines.append("| %s | %s | `%s` | %s |" % (mark[c.status], "" if c.why_skip else "%.1f s" % c.secs, c.name, note))
        with open(summary, "a", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
