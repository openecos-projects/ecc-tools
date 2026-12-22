# 原版 ChipViewer 源文件索引

基线为 Studio `2f1a33fc` 的 `ecos/chip-viewer`。按提交读取全部 325 个 Rust/WGSL 文件（含测试、示例、probe 和 shader），列出行数与按文件顺序匹配的前四个声明供定位。此表用于核对源码范围；人工追踪的产品调用链、剩余缺口及交互证据见[实施计划](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md)。Studio 宿主和 ECC 流程生产者另在计划的外部分析输入表列出。

各文件的责任栏指向该组功能与迁移结论。同一文件内可同时含产品代码和参考测试。

画布 134 个、分析与编辑 27 个、入口与联调 3 个、Replay 98 个、数据与兼容 63 个。此外审计涵盖独立 Python 验收工具及 Replay JSON 签核规则。

| 相对路径 | 行数 | 声明定位 | 功能审计 |
|---|---:|---|---|
| `apps/chip-viewer-native/src/app.rs` | 352 | `open`, `sidebar`, `canvas`, `poll_loading` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/analysis/analysis_loader.rs` | 473 | `AnalysisPaths`, `start_for`, `owns_manifest_sidecar`, `discover_maps` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/app/analysis/analysis_overlays.rs` | 614 | `DrcTypeState`, `DrcTypeCounts`, `DrcViolationRTreeNode`, `envelope` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/app/analysis/clock_tree.rs` | 382 | `ClockTreeHighlightRole`, `ClockTreeNodeMarkerKind`, `ClockTreeNodeMarker`, `ClockTreeHighlight` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/app/analysis/lvs.rs` | 790 | `LvsAnalysis`, `LvsFocusRequest`, `LvsSidebarAction`, `LvsConnectivityAnomaly` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/app/analysis/search_worker.rs` | 298 | `SearchResult`, `ScheduledSearch`, `SearchRequest`, `Mailbox` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/app/analysis/timing.rs` | 2183 | `TimingViewFilter`, `label`, `analysis_type`, `TimingOverlayMode` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_axis_grid.rs` | 47 | `rectangle` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_axis_grid_tests.rs` | 142 | `axis_grid_rectangles_match_original_line_pixels_at_fractional_endpoints`, `axis_grid_admission_preserves_reference_fallback_and_atomic_cancellation` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_axis_profile_tests.rs` | 124 | `Profile`, `paint`, `axis_raster_real_command_profile` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_axis_raster.rs` | 185 | `axis_line_rectangle`, `paint_axis` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_axis_raster_tests.rs` | 334 | `render`, `axis_raster_integer_strokes_match_original_gl_at_fractional_positions_and_clips`, `axis_raster_rejects_noncanonical_lines_and_keeps_rectangle_api_line_free`, `axis_raster_feathered_strips_preserve_original_vertices_indices_and_gl_bytes` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_camera_tests.rs` | 303 | `anchored_pan_dispatches_without_waiting_for_input_to_stop`, `overview_suspension_cancels_stale_camera_work_and_allows_exact_work_to_resume`, `preview_transform_matches_camera_projection_after_pan_zoom_and_resize`, `preview_accepts_camera_changes_but_rejects_hidden_or_changed_geometry` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_canvas_background.rs` | 90 | `central_frame`, `queue` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_canvas_background_tests.rs` | 262 | `cached_heatmap_composition_preserves_alpha_order_and_live_markers`, `central_panel_clear_matches_original_frame_with_side_panels_and_content`, `canvas_background_clear_matches_original_rect_and_following_paint`, `canvas_background_keeps_original_path_for_unsupported_inputs_and_uncertified_cache` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_command_stream.rs` | 181 | `PaintPacket`, `Commands`, `paint`, `begin_shape` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_compact_mesh.rs` | 260 | `Backend`, `CompactPainter`, `Buffers`, `solid_shader_active` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_compact_mesh_tests.rs` | 64 | `vertex`, `compact_storage_preserves_float_bits_premultiplied_color_and_triangle_order`, `compact_eligibility_rejects_textures_bad_indices_and_overflow_without_narrowing` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_compact_solid.rs` | 114 | `SolidProgram`, `new`, `bind`, `destroy` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_coverage_blend_tests.rs` | 249 | `multiply`, `transition`, `renderer`, `primitive` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_coverage_corpus_tests.rs` | 242 | `CommandProfile`, `paint`, `coverage_real_design_command_domain_profile`, `check_sparse` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_geometry.rs` | 229 | `GeometryOutput`, `GeometryMeshSink`, `new`, `new_with_patterns` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_geometry_pack.rs` | 55 | `PackedVertex`, `PackedMesh`, `new`, `pack_meshes` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_geometry_tests.rs` | 306 | `tessellator`, `triangles`, `streaming_kernel_matches_legacy_painter_for_every_style_and_camera`, `streaming_batches_preserve_large_ordered_translucent_scenes` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_history.rs` | 451 | `CpuSceneHistory`, `insert`, `get`, `priority` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_budget_tests.rs` | 275 | `initial_progress_expired_budget_keeps_first_chunk_of_every_layer_in_exact_order`, `initial_progress_ui_geometry_stays_within_256_candidate_quota`, `attach_priority_cache`, `initial_progress_cached_priority_uses_512_records_and_real_source_order` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_geometry_tests.rs` | 278 | `initial_progress_real_gl_seeds_preserve_textures_and_exact_completion_order`, `initial_progress_real_gl_seeds_keep_clipped_mesh_geometry_erased_by_cpu_holes`, `initial_progress_skips_named_labels_and_preserves_exact_geometry`, `initial_progress_large_seed_batches_preserve_translucent_texture_order_and_cancellation` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_pixels.rs` | 95 | `Pool`, `take`, `keep`, `initial_pixel_pool_reuses_an_older_free_buffer_while_the_latest_is_displayed` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_presentation.rs` | 97 | `SeedTarget`, `prepare_initial` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_presentation_tests.rs` | 210 | `initial_progress_equal_primitive_counts_still_present_a_new_refinement`, `initial_progress_ui_first_callback_draws_current_geometry_without_worker_or_readback`, `initial_progress_pending_selection_keeps_rich_equivalent_geometry`, `initial_progress_incompatible_anchor_cleanup_preserves_the_new_first_seed` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_progress.rs` | 440 | `SeedSink`, `paint`, `collect_labels`, `build_initial_scene` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_initial_progress_tests.rs` | 361 | `layered_request`, `layered_request_with_spread`, `renderer`, `initial_pixels` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_interaction_tests.rs` | 562 | `assert_pixels`, `renderer`, `image`, `presentation_uses_progress_published_after_ui_preparation_in_the_same_paint` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_candidates.rs` | 87 | `Candidates`, `snapshot`, `retire`, `reusable` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_collection.rs` | 317 | `Identity`, `Winner`, `Collector`, `for_compact` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_cost_tests.rs` | 102 | `real_design_label_preparation_cost` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_result_cache.rs` | 49 | `LabelResultCache`, `Entry`, `remember`, `reusable` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_result_cache_tests.rs` | 51 | `completed_scene`, `fit_label_result_survives_overlay_flag_and_high_zoom_replacements`, `changed_label_context_replaces_cached_result` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_worker.rs` | 140 | `LabelWorker`, `LabelState`, `LabelInbox`, `LabelJob` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_label_worker_tests.rs` | 438 | `geometry_inbox`, `wait_for_labels`, `scene_with_candidate`, `label_job_shares_inputs_and_can_finish_after_geometry_scene_is_dropped` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_labels.rs` | 95 | `LabelInput`, `from_request`, `LabelResolver`, `resolve` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_labels_parallel_tests.rs` | 79 | `parallel_font_workers_match_serial_layout_across_dpr_fonts_and_selection` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_layer_baseline.rs` | 84 | `run`, `run_shared`, `produce` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_layer_query.rs` | 180 | `run_records`, `run_shared`, `tail_chunk_size`, `Layer` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_layer_schedule.rs` | 204 | `Event`, `StopOnDrop`, `drop`, `PanicSignal` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_layer_schedule_tests.rs` | 482 | `layer_schedule_builds_a_ready_layer_while_the_first_query_is_blocked`, `layer_schedule_prefers_frontier_and_round_robins_when_frontier_is_blocked`, `layer_schedule_saturated_lookahead_keeps_a_whole_frontier_worker_group_busy`, `layer_schedule_bounds_query_concurrency_and_prepared_output_storage` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_offscreen.rs` | 280 | `OffscreenRenderer`, `solid_shader_active`, `font_texture_pixels`, `with_context` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_ordered_coverage.rs` | 195 | `Unsupported`, `RectOp`, `OrderedCoverage`, `try_commands` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_ordered_coverage_tests.rs` | 249 | `commands`, `shifted`, `coverage_ordered_spans_match_every_gl_prefix_with_clipping_and_translucency`, `coverage_rejects_uncertified_inputs_instead_of_silently_snapping` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_ordered_stream.rs` | 283 | `Event`, `PanicSignal`, `drop`, `run` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_overlay_tests.rs` | 208 | `compact_grid_shader_matches_original_full_rgba_at_fractional_cameras`, `overlay_only_bitmap_rebuilds_for_mesh_fallback_after_presentation_failure`, `cached_grid_meshes_match_live_overlay_at_different_cameras_and_visibility`, `overlay_order_policy_and_grid_bounds_invalidate_completed_scene` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_overlays.rs` | 68 | `build`, `build_with_shapes` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_pan_presentation.rs` | 279 | `RetainedTarget`, `prepare_retained`, `upload_retained`, `retained_stats` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_pattern_texture.rs` | 273 | `PatternTexture`, `PatternTextureSet`, `default`, `new` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_pipeline_tests.rs` | 278 | `ordered_vertices`, `streaming_preparation_preserves_geometry_labels_and_cancellation`, `pipelined_gl_pixels_and_every_publication_match_ordered_prefixes`, `queued_gl_work_publishes_a_bounded_prefix_before_the_wall_timer` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_pixel_rect.rs` | 165 | `PixelRectRasterizer`, `RectPacket`, `new`, `paint` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_pixel_rect_tests.rs` | 298 | `meshes`, `pixels`, `exact_pixel_rectangles_match_reference_across_fractional_inputs_dpr_alpha_and_clipping`, `exact_pixel_rectangles_reduce_index_work_without_merging_translucent_commands` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_present_targets.rs` | 53 | `PresentationTargets`, `observe`, `acquire`, `retire` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_present_targets_tests.rs` | 138 | `offscreen_target_survives_cancelled_work_and_clears_before_reuse`, `pixels`, `presentation_target_pool_reuses_one_target_and_fully_replaces_its_contents` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_present_trace.rs` | 99 | `PresentTrace`, `Trace`, `enabled`, `mark` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_presentation_stats.rs` | 60 | `queue_stats`, `update_presentation_stats` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_presentation_test_support.rs` | 196 | `Presentation`, `new`, `paint`, `paint_until_retained` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_preview_priority.rs` | 323 | `PreviewRecord`, `new`, `rank`, `cmp` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_preview_priority_cost_tests.rs` | 325 | `style`, `ordered`, `spatial`, `priority` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_preview_priority_tests.rs` | 198 | `request`, `record`, `priority_capture_is_bounded_and_keeps_the_longest_real_records`, `priority_capture_requires_full_source_and_cancelled_chunks_never_finish` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_progress.rs` | 142 | `Publication`, `ProgressFrame`, `new`, `record_evidence` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_progress_evidence.rs` | 300 | `Pending`, `InitialEvidence`, `InitialEvidenceWrite`, `start` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_progress_tests.rs` | 315 | `initial_evidence_for_superseded_cameras_is_flushed_before_the_latest_scene_arrives`, `publishing_progress_keeps_the_original_pixel_allocation`, `repeated_prefix_requires_every_pixel_and_all_publication_identity_fields_to_match`, `progress_mailbox_rejects_stale_camera_and_generation` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster.rs` | 683 | `CpuRasterCache`, `paint_background`, `paint_with_initial`, `destroy` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster_font.rs` | 63 | `RasterFont`, `new`, `prepare` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster_font_tests.rs` | 226 | `renderer`, `white_geometry_does_not_upload_the_font_atlas_across_camera_changes`, `deferred_atlas_upload_matches_every_mixed_prefix_and_refreshes_same_size_content`, `white_and_textured_streams_reject_an_obsolete_atlas_size` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster_stream.rs` | 366 | `RasterStream`, `rasterize_initial_seeds`, `rasterize_stream_primitives`, `build_streaming_scene` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster_target.rs` | 201 | `RasterTargetPool`, `is_empty`, `acquire`, `retire` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster_trace.rs` | 174 | `ReadbackKind`, `TraceOutcome`, `Readback`, `RasterTrace` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_raster_trace_tests.rs` | 67 | `submission_accounts_for_every_transferred_vertex_and_index`, `trace_records_readback_units_and_an_explicit_nonpresented_outcome` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_cancel_tests.rs` | 84 | `model`, `interrupted_preparation_exits_during_record_traversal`, `interrupted_composition_cannot_return_a_partly_colored_bitmap`, `interrupted_damage_and_mesh_preparation_cannot_publish_incomplete_repairs` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_copy_tests.rs` | 147 | `coalesced_target_rows_match_independent_pixel_copy_at_partial_tile_boundaries`, `retained_target_proof_rejects_other_models_growth_and_changed_targets`, `source_command_eligibility_does_not_decide_target_style` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_cost_tests.rs` | 281 | `RetainedShape`, `Footprints`, `new`, `reset` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_plan.rs` | 284 | `Operation`, `Plan`, `prepare`, `paint` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_regions.rs` | 628 | `Record`, `RegionModel`, `Regions`, `CameraProof` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_regions_tests.rs` | 577 | `Commands`, `paint`, `records`, `project` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_regression_tests.rs` | 407 | `Input`, `rectangle`, `point`, `viewport` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_worker.rs` | 205 | `Request`, `Prepared`, `Attempt`, `matches` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_retained_worker_tests.rs` | 211 | `source`, `request`, `prepared`, `until` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_scene.rs` | 785 | `SceneKey`, `SceneRequest`, `CpuScene`, `WorkerInbox` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_scene_builder.rs` | 418 | `SceneSink`, `collect_labels`, `capture_priority`, `begin_shape` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_scene_stream.rs` | 144 | `build_streaming`, `build_raster_stream`, `build_output`, `ordered_chunks` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_scene_stream_tests.rs` | 55 | `sparse_zoom_queries_keep_the_geometry_workers_busy`, `out_of_order_workers_deliver_a_bounded_ordered_stream`, `cancelled_or_failed_stream_releases_every_blocked_producer` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_scene_tests.rs` | 593 | `Fixture`, `new`, `request`, `drop` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_scene_worker.rs` | 232 | `spawn`, `prepare_presentation`, `build_raster_scene` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_seed_evidence.rs` | 69 | `SeedEvidence`, `default`, `record` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_seed_same_scene_tests.rs` | 172 | `differences`, `real_seed_same_scene_ui_worker_original_byte_exact` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_selection_refresh.rs` | 214 | `LabelsOnly`, `paint`, `capture_priority`, `promoted` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_budget.rs` | 95 | `Operations`, `len`, `push`, `iter` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_coverage.rs` | 96 | `partial_pixels`, `prepare_partial`, `append_meshes` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_coverage_tests.rs` | 192 | `sparse_partial_clears_every_unrepaired_tile_and_keeps_only_current_pixels`, `fully_clipped_outline_meshes_do_not_trigger_density_fallback`, `large_outline_repairs_its_edges_without_abandoning_sparse_rendering`, `triangle_repair_matches_full_gl_with_clipping_order_alpha_and_pixel_scales` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_grid.rs` | 41 | `append_axis_overlays` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_pattern_tests.rs` | 141 | `sparse_pattern_pixels_match_gl_for_every_texture_and_pixel_scale` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_rects.rs` | 656 | `certified_profile`, `Operation`, `PatternOperation`, `ResidualPrimitive` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_rects_tests.rs` | 359 | `sparse_axis_residuals_batch_locally_without_changing_full_rgba`, `sparse_alpha_preserves_operand_order_at_integer_rounding_boundaries`, `sparse_rectangles_preserve_full_rgba_with_ordered_gl_repair`, `sparse_stream_preserves_each_command_prefix_labels_overlays_and_cancellation` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_repairs.rs` | 208 | `stream_repairs`, `DamagePrefix`, `new`, `intersects` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_sparse_stream.rs` | 320 | `build_sparse_updates`, `build_sparse_ready`, `replay_sparse`, `resolve_sparse` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_texture_batch.rs` | 337 | `certified_profile`, `Vertex`, `TextureBatch`, `Buffers` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_texture_batch_shader.rs` | 166 | `Program`, `new`, `bind` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_texture_batch_tests.rs` | 348 | `quad`, `white`, `read`, `check` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_world_source.rs` | 349 | `enabled`, `Record`, `Key`, `new` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/cpu/cpu_world_source_tests.rs` | 420 | `request`, `rect`, `styles`, `world_source_records_pages_palette_and_packet_commands_are_exact` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/display_data.rs` | 127 | `drc`, `antenna`, `poll_map`, `map_worker` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/labels/label_compaction.rs` | 236 | `compact`, `from_compact_parts`, `merge_compact_sources`, `candidate_count` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/labels/label_fit_tests.rs` | 83 | `full_layout_fit`, `height_constrained_labels_match_full_font_layout`, `bounded_measurement_matches_full_egui_layout_at_font_and_pixel_boundaries` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/labels/label_layout.rs` | 966 | `ShapeLabelKind`, `is_pin`, `eligible_in`, `ShapeLabelKey` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/labels/label_measurement.rs` | 153 | `LabelMeasurement`, `measure`, `fit`, `measure` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/labels/label_preparation.rs` | 189 | `LabelPlan`, `PreparedCandidate`, `plan`, `worker_count` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/labels/label_preparation_tests.rs` | 123 | `measure`, `dense_collector`, `parallel_measurement_preserves_complete_ordered_serial_result`, `measurement_cancellation_discards_the_entire_label_result` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/render/gpu_overview.rs` | 870 | `CameraActivity`, `lod3_tile_screen_px`, `overview_tile_rect`, `estimated_visible_shapes_per_pixel` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/render/gpu_tile_worker.rs` | 247 | `TileRequest`, `GpuTileWorker`, `new`, `set_view_state` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/render/heatmap_composition.rs` | 571 | `HeatmapComposition`, `Key`, `OverlayStyle`, `new` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/render/popup_heatmap.rs` | 77 | `PopupHeatmap`, `PreviewTile`, `invalidate_colors`, `preview_tiles` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/render/render_support.rs` | 4257 | `loading_canvas`, `color32`, `ecos_canvas`, `ecos_panel` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/render/world_heatmap.rs` | 375 | `WorldHeatmap`, `invalidate_colors`, `WorldGrid`, `Projection` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/session/session_close.rs` | 202 | `SessionActionRecoveryActions`, `session_action_recovery_actions`, `should_intercept_unsaved_close`, `stop_waiting_for_session_action` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/session/snapshot_reload.rs` | 202 | `PendingReload`, `start`, `started_at`, `ReloadCompletion` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/session/viewer_support.rs` | 206 | `macro_feedback_is_warning`, `SessionActionProgressPoll`, `read_session_action_progress`, `session_action_queue_timed_out` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/state.rs` | 1489 | `CanvasRenderStats`, `GpuCachedLabel`, `GpuTileData`, `estimated_bytes` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/step_view.rs` | 180 | `StepView`, `normalize_step`, `categories`, `prepare` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/tests/coordinate_rulers.rs` | 148 | `coordinate_rulers_cover_full_viewport_when_zoomed_out`, `coordinate_rulers_follow_resize_pan_and_units_for_large_layouts`, `assert_full_viewport_ticks`, `coordinate_rulers_keep_major_ticks_readable_at_small_scales` | [入口与联调](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md) |
| `apps/chip-viewer-native/src/app/tests/general.rs` | 4499 | `gpu_tile_counts_follow_visibility_without_rebuilding`, `gpu_tile_worker_returns_current_geometry_without_blocking_ui`, `world_to_screen_rect_flips_y_and_fits_canvas`, `shape_screen_primitive_for_line_uses_payload_endpoints_not_bbox` | [入口与联调](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md) |
| `apps/chip-viewer-native/src/app/viewer/instance_geometry.rs` | 209 | `category`, `paint_instance_geometry`, `paint_gpu_instance_geometry`, `visit_3d_instance_geometry` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/viewer/mod.rs` | 6735 | `new`, `sidebar`, `has_analysis_panel`, `analysis_sidebar` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/viewer/snapshot_analysis_tests.rs` | 134 | `viewer`, `complete_analysis`, `binary_v3_hidden_metal_layer_filters_rendering_and_picking`, `replace_db_reloads_embedded_drc_and_rebinds_clock_tree` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/app/wheel_camera.rs` | 143 | `WheelCamera`, `Anchor`, `update`, `scroll_logarithm` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/clock_tree/embedded.rs` | 137 | `from_snapshot`, `embedded_ui`, `snapshot`, `replay_clock_graph_uses_stage_appropriate_axis_and_native_layout` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/clock_tree/graph.rs` | 988 | `delay_tick_decimals`, `smoothstep`, `is_leaf`, `leaf_visual_size` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/clock_tree/layout.rs` | 868 | `TreeRow`, `YBand`, `TreeAxisKind`, `TreeAxis` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/clock_tree/mod.rs` | 497 | `LayoutTarget`, `ClockTreeSelection`, `layout_target_for_node`, `directed_net_names` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/clock_tree/panel.rs` | 245 | `open_graph`, `sidebar`, `layout_match_picker` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/controls3d.rs` | 144 | `step`, `scale`, `z_cut`, `z_cut_buttons_decrease_on_the_left_and_increase_on_the_right` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/geometry_maps.rs` | 272 | `assets`, `discover`, `categories`, `load` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/geometry_maps_tests.rs` | 181 | `binary_ir_preserves_scale_sparse_cells_and_rejects_duplicates`, `real_geometry_ir_matches_retained_solver_json`, `real_geometry_rcx_matches_structured_spef_values`, `write_empty_map` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/instance_visibility.rs` | 340 | `InstanceClass`, `tooltip`, `classify_instance`, `is_filler_instance` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/ir_drop.rs` | 251 | `Document`, `IrDrop`, `from_view`, `data` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/ir_drop_tests.rs` | 178 | `view`, `ir_drop_preserves_maxima_units_holes_boundaries_and_layer_scale`, `ir_drop_zero_and_single_point_are_cold_and_spatially_valid`, `ir_drop_rejects_untrusted_units_positions_layers_and_values` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/ir_drop_ui_validation.rs` | 167 | `Probe`, `update`, `real_ir_standalone_screenshots` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/macros/macro_interaction.rs` | 328 | `SelectionMode`, `for_click`, `for_marquee`, `apply_selection` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/macros/macro_ops.rs` | 2241 | `ShiftDirection`, `delta`, `label`, `BoundaryTarget` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/macros/macro_orient.rs` | 407 | `MacroOrientation`, `as_str`, `from_str`, `from_def_alias` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/macros/macro_staging.rs` | 1227 | `MacroStagingManifestFile`, `StdcellStagingFile`, `MacroStagingEntryFile`, `SavedMacroPlacementFile` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/macros/macro_toolbar.rs` | 2682 | `MacroToolboxPreferences`, `load_persisted`, `persist`, `preference_path` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/main.rs` | 729 | `RenderMode`, `Args`, `GraphicsEnvironment`, `detect` | [入口与联调](ChipViewer_CXX_Backend_Extraction_Plan.zh-CN.md) |
| `apps/chip-viewer-native/src/map_data.rs` | 1279 | `MapCatalog`, `MapCategory`, `MapItem`, `HeatmapData` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/map_source.rs` | 101 | `MapSource`, `MapKey`, `key`, `path` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/power_map.rs` | 61 | `legend_rect`, `legend` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/render/camera3d.rs` | 794 | `Vec3`, `new`, `to_array`, `length` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/render/canvas_gpu.rs` | 1025 | `CanvasUniform`, `GpuShapeInstance`, `tile_coords_for_bbox`, `GpuBufferKey` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/render/canvas_gpu3d.rs` | 2138 | `ShadingStyle`, `label`, `CanvasUniform3d`, `GpuShapeInstance3d` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/render/canvas_gpu_tests.rs` | 146 | `interaction_preserves_every_fill_pattern_pixel` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/render/nav3d.rs` | 247 | `InputProfile`, `default`, `CameraController3d`, `default` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/analysis.rs` | 698 | `Geometry`, `reveal_progress`, `ReplayAnalysis`, `selected_label` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/analysis_data.rs` | 212 | `belongs_to_step`, `load`, `expand_references`, `view_seconds` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/analysis_overlay.rs` | 260 | `paint`, `paint_layers`, `paint_projected`, `power_fade` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/analysis_tests.rs` | 274 | `animated_overlays_reserve_a_proportional_settle_capped_at_one_second`, `active_cap_range_uses_selected_corner_values_only`, `power_peak_uses_the_largest_recorded_value_and_its_resolved_instance`, `power_label_avoids_a_tall_completion_hud_in_both_projections` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/batch.rs` | 403 | `CanvasCache`, `AnimatedObject`, `prepare`, `paint_object` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/cache.rs` | 221 | `DeltaCache`, `default`, `get`, `insert` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/camera_plan.rs` | 182 | `Preset`, `for_phase`, `camera`, `is_routing_build` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/canvas.rs` | 353 | `canvas`, `real_layout_animation_cpu_frame_time` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/canvas3d.rs` | 529 | `View3d`, `default`, `configure`, `accept` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/caption.rs` | 748 | `current_phase`, `analysis_phase`, `paint_caption`, `sizing_frame` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/caption_metrics.rs` | 87 | `height`, `paint`, `value` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/checklist.rs` | 212 | `Checklist`, `Item`, `is_blocked`, `Flow` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/choreography_visual_test.rs` | 405 | `Target`, `Sample`, `Choreography`, `stage` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/cinema.rs` | 653 | `PlaybackMode`, `MapClip`, `Filter`, `map_seconds` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/cinema_pacing_tests.rs` | 133 | `schedule`, `check_budget`, `twelve_placement_samples_leave_room_for_milestones`, `routing_pacing_reserves_the_whole_layer_weave_and_each_convergence_pass` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/cinema_visual_test.rs` | 219 | `Capture`, `stage`, `print_plan`, `update` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/clock.rs` | 280 | `ClockOverlay`, `Branch`, `Path`, `load` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/clock_evolution.rs` | 505 | `ClockStageKind`, `from_snapshot`, `label`, `color` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/clock_evolution_card.rs` | 326 | `clock_evolution_card`, `timing_text`, `skew_delta`, `metric_value` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/clock_evolution_visual_test.rs` | 223 | `Capture`, `step`, `print_recorded_results`, `seek` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/clock_loader.rs` | 148 | `ClockLoad`, `spawn`, `start`, `poll` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/clock_tests.rs` | 146 | `branches_expand_in_parallel_without_cell_or_disconnected_lines`, `pin_identity_handles_local_and_qualified_names`, `routed_projection_keeps_via_layers`, `real_clock_networks_resolve` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/completion_results.rs` | 66 | `CompletionResults`, `update_completion_results` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/console_style.rs` | 87 | `panel`, `card`, `style`, `pill` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/console_visual_test.rs` | 322 | `Sample`, `Capture`, `update`, `real_vulkan_console_screenshots` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/dashboard.rs` | 460 | `Dashboard`, `SignoffSummary`, `DesignSummary`, `QorSummary` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/dashboard_tests.rs` | 252 | `final_score_is_authoritative_and_never_fabricated`, `custom_flow_groups_all_checks_without_revealing_future_results`, `frozen_items_override_same_id_but_keep_workspace_only_flow_checks`, `stale_score_does_not_match_changed_flow` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/data.rs` | 618 | `Step`, `Node`, `Catalog`, `read` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/data_tests.rs` | 232 | `Fixture`, `new`, `write`, `open` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/drc_review.rs` | 329 | `Scan`, `glare_reduction`, `drc_scan_3d`, `DrcReview` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/drc_review_tests.rs` | 115 | `review`, `review_follows_physical_order_and_seeks_deterministically`, `markers_use_recorded_layers_and_do_not_invent_missing_associations`, `glare_reduction_fades_in_and_releases_with_the_scan` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/events.rs` | 64 | `show` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/flow_stepper.rs` | 532 | `Chapter`, `name`, `color`, `parse` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/focus.rs` | 86 | `set_focus`, `fit_2d`, `fit_views`, `focus_bounds` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/geometry_analysis.rs` | 311 | `append`, `append_embedded_drc`, `legacy_drc`, `integer` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/gpu_animation.rs` | 183 | `VertexMotion`, `AnimatedMesh`, `Animation`, `supported` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/gpu_mesh.rs` | 499 | `Slot`, `paint`, `paint_animated`, `release_resources` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/gpu_mesh.wgsl` | 31 | `View`, `Motion`, `VertexOut`, `vertex` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/hud_tests.rs` | 222 | `input`, `labels`, `caption`, `panel_shortcut_restores_full_caption_results` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/index.rs` | 150 | `Entry`, `Bounds`, `envelope`, `SceneIndex` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/integrity.rs` | 67 | `verify`, `verify_contents`, `verification_reads_at_most_one_byte_past_the_fingerprint_size` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/ir.rs` | 116 | `IrOverlays`, `load`, `map`, `controls` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/ir_validation.rs` | 244 | `real_ir_values_and_seek_match_structured_solver_nodes`, `Probe`, `update`, `real_ir_replay_screenshots` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/layer_focus.rs` | 318 | `Style`, `default`, `coverage`, `Transition` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/layer_focus_tests.rs` | 160 | `semantic_policy_separates_power_and_signal_on_the_same_layer`, `result_overlays_dim_routing_while_plain_results_remain_opaque`, `result_hold_and_late_overlay_share_a_continuous_fade`, `an_already_active_overlay_does_not_restore_opaque_layers_at_result_hold` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/layer_validation.rs` | 181 | `Probe`, `update`, `real_stage_layers_and_drc_screenshots` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/layout.rs` | 94 | `ViewMode`, `effective_view_mode`, `three_d_supported`, `set_view_mode` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/loader.rs` | 655 | `Request`, `ResultAssets`, `FrameAssets`, `Prepared` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/loading.rs` | 198 | `Progress`, `State`, `default`, `step` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/log.rs` | 702 | `Index`, `Observation`, `Line`, `Log` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/log_scroll.rs` | 57 | `LogScroll`, `advance`, `reset`, `appended_lines_scroll_smoothly_and_rewind_clamps_immediately` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/logic.rs` | 201 | `Logic`, `Connection`, `load`, `show` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/maps.rs` | 358 | `ReplayMaps`, `default`, `selected_label`, `active_range` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/metrics.rs` | 33 | `comparison`, `legacy_and_unbound_values_have_no_inferred_delta` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/mod.rs` | 445 | `step_kind`, `ReplayApp`, `harden_replay_complete`, `show_harden_signoff` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/motion.rs` | 292 | `Motion`, `start_bounds`, `progress`, `contains` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/navigation.rs` | 169 | `Direction`, `keyboard_shortcuts`, `toggle_playback`, `restart_step` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/overlays3d.rs` | 313 | `overlays3d`, `quad`, `append_quad`, `clipped_cells_leave_no_partial_vertices_in_a_shared_mesh` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/plan.rs` | 577 | `Kind`, `Clip`, `StepPlan`, `unavailable` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/playback.rs` | 528 | `PendingLoad`, `clear_animation`, `fail_display`, `select_node` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/playback_tests.rs` | 1351 | `app`, `stage_app`, `open_app`, `transport_rows_fit_both_window_sizes_with_log_collapsed_and_expanded` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/prefetch.rs` | 67 | `invalidate_prefetch`, `prefetch_playback` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/rcx.rs` | 308 | `RcxOverlay`, `Net`, `load`, `bounds` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/report_stage.rs` | 240 | `panel`, `pill`, `report_stage`, `formal_dashboard` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/retained.rs` | 147 | `RetainedFrame`, `retain_display`, `can_display`, `is_step_transition_pending` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/reveal.rs` | 469 | `Entry`, `Pattern`, `routed_shape`, `Reveal` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/route.rs` | 406 | `is_reroute_pass`, `RouteOverlay`, `from_scene`, `inherit_selection` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/scene3d.rs` | 613 | `Metadata`, `open`, `rect`, `height` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/shared_geometry_tests.rs` | 422 | `shared_geometry_fixture`, `shared_geometry_rejects_changed_content_and_stale_attempts`, `shared_geometry_verification_is_scoped_to_one_load`, `shared_scene_is_required_when_building_without_summaries` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/shared_scene.rs` | 190 | `PinAverage`, `include`, `position`, `hydrate` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/shared_scene_tests.rs` | 290 | `write_records`, `snapshot`, `shared_recording`, `shared_3d_metadata_reads_large_off_origin_die_without_decoding_frames` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/sidebar.rs` | 61 | `analysis_controls`, `result_metrics` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_cards.rs` | 315 | `scrim_color`, `card_glass`, `show`, `animation_elapsed` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_cards_tests.rs` | 444 | `summary`, `texts`, `cards_fit_above_playback_controls_and_text_wraps_without_overflow`, `report_scroll_reveals_final_fields` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_content.rs` | 411 | `design`, `report_field`, `report_table`, `qor` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_design.rs` | 464 | `DesignReport`, `formatted`, `field`, `section` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_design_tests.rs` | 241 | `put`, `value`, `builds_cli_sections_without_text_reports_and_preserves_unknowns`, `configured_corners_roll_up_and_ipw_units_match_cli` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_effects_visual_test.rs` | 196 | `Capture`, `seek`, `save`, `update` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_metrics.rs` | 237 | `array`, `number`, `normalized`, `nested` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_report.rs` | 173 | `ReportDetails`, `Section`, `Field`, `Quality` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_report_tests.rs` | 18 | `details_keep_unknown_scores_and_advisory_checks_distinct_from_failure` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_sources.rs` | 268 | `corners`, `merge_corner`, `merge_fields`, `safe` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_visual_test.rs` | 150 | `Preview`, `update`, `existing_workspace_reports_render_in_native_windows` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/signoff_widgets.rs` | 109 | `color`, `value`, `count`, `text` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/startup.rs` | 132 | `accept_plans`, `prepare_for_launch`, `finish_startup`, `external_startup_prepares_layout_before_handing_off_after_a_painted_frame` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/step_metrics.rs` | 363 | `prepare`, `supplement`, `select`, `legacy_feature_reports_require_the_expected_attempt_and_capture_window` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/telemetry_drawer.rs` | 429 | `DrawerTab`, `telemetry_drawer`, `stage_complete`, `has_stage_views` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/timing.rs` | 617 | `Labels`, `TimingPath`, `Stage`, `corner_name` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/timing_effects.rs` | 202 | `ClockRoutes`, `resolve`, `count`, `paint` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/timing_validation.rs` | 148 | `real_power_values_reuse_final_instance_geometry`, `real_sta_corner_routes_follow_frozen_native_geometry` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/transition_visual_test.rs` | 261 | `Audit`, `screenshot`, `save_screenshots`, `assert_visible` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/transport.rs` | 583 | `transport_panel`, `log_time`, `log_strip`, `timeline` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/ui_validation.rs` | 219 | `Measurements`, `Probe`, `update`, `p95` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/validation_tests.rs` | 178 | `fingerprint`, `real_workspace_random_seek_and_frozen_artifacts`, `real_workspace_decode_profile`, `real_routing_frames_stay_inside_3d_budget` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/verification_effects.rs` | 93 | `pin_arrivals_active`, `paint_verification_sweep`, `paint_pin_arrival` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/viewport2d.rs` | 80 | `Viewport2d`, `new`, `pan`, `project` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/viewport3d_controls.rs` | 164 | `viewport3d_controls`, `stage_camera_button_and_fit_restore_automatic_z_scale` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/replay/widgets.rs` | 120 | `SelectionFollow`, `changed`, `CheckMark`, `for_item` | [Replay](ChipViewer_Audit_Replay.zh-CN.md) |
| `apps/chip-viewer-native/src/timing.rs` | 749 | `TimingAnalysisType`, `label`, `TimingStage`, `local_pin_name` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chip-viewer-native/src/timing_route.rs` | 381 | `Point`, `Stroke`, `length`, `Route` | [分析与编辑](ChipViewer_Audit_Analysis_Edit.zh-CN.md) |
| `apps/chipgeom-probe-cli/src/main.rs` | 1995 | `Args`, `main`, `BenchReport`, `LayerQueryReport` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `apps/chipgeom-probe-cli/tests/eccdb_cli.rs` | 58 | `probe_runs_binary_v3_query_and_benchmark_modes` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-display/src/lib.rs` | 1089 | `ColorTheme`, `label`, `background_rgba`, `LightingPreset` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `crates/chip-model/src/clock_tree.rs` | 315 | `ClockTreeStage`, `ClockTreeStatus`, `ClockTreeAnalysisSource`, `ClockNodeKind` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/edit.rs` | 51 | `GeometryEditOp`, `GeometryEditStatus`, `GeometryEditCommand`, `GeometryEditResult` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/geometry.rs` | 361 | `Point32`, `Rect32`, `intersects`, `include` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/lib.rs` | 17 |  | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/metadata.rs` | 167 | `DesignMetadata`, `DrcViolation`, `LayerMetadata`, `SiteMetadata` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/query.rs` | 25 | `QueryPrefixLimits`, `LayerQuerySample`, `BoundedShapeSearch` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/shape_geometry.rs` | 165 | `ShapeGeometryProvider`, `geometry`, `ShapeGeometryView`, `geometry` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-model/src/stats.rs` | 96 | `SnapshotStats`, `ChipViewIndexMemoryStats`, `ChipViewMemoryStats`, `OpenTimings` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-render/src/geometry2d.rs` | 307 | `ScreenPrimitive`, `bounds`, `PaintCommand`, `PaintSink` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `crates/chip-render/src/geometry2d_patterns.rs` | 206 | `dots`, `DiagonalDirection`, `diagonal`, `Axis` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `crates/chip-render/src/geometry2d_tests.rs` | 339 | `RecordingSink`, `paint`, `pass`, `large_pass` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `crates/chip-render/src/lib.rs` | 708 | `RenderPlanner`, `visible_shape_ids`, `visible_shape_ids_for_layers`, `RenderPlanKey` | [画布](ChipViewer_Audit_Canvas.zh-CN.md) |
| `crates/chip-view-db/examples/layer_query_bench.rs` | 84 | `main` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/eccdb.rs` | 517 | `EccdbBackend`, `optional`, `rect`, `open` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/eccdb_catalog.rs` | 292 | `Catalog`, `name`, `net_kind`, `symmetry` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/eccdb_instancing.rs` | 294 | `InstanceBounds`, `envelope`, `InstanceIndex`, `build` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/eccdb_owners.rs` | 155 | `Owners`, `OwnerVariant`, `for_shape`, `index` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/eccdb_packs.rs` | 118 | `Overview`, `occupancy`, `overview`, `drc` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/legacy_ecgeom.rs` | 196 | `LegacyEcgeomBackend`, `open`, `design_metadata`, `source_path` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/mod.rs` | 325 | `LayerRange`, `ChipViewBackend`, `design_metadata`, `source_path` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/backend/tests.rs` | 215 | `MemoryBackend`, `design_metadata`, `source_path`, `watch_paths` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/clock_tree.rs` | 630 | `ClockSubtreeStats`, `skew_ns`, `merge`, `ClockTimingState` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/endpoint_shapes.rs` | 148 | `EndpointShapes`, `new`, `query`, `legacy_pin_port_requires_the_top_level_path` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/layer_query_tests.rs` | 77 | `multi_layer_query_matches_record_order_independent_reference` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/layer_ranges.rs` | 118 | `LayerIndices`, `len`, `get`, `iter` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/lib.rs` | 4858 | `ChipViewDb`, `LayerShapeIndex`, `ShapeIdIndex`, `OwnerNameIndex` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/query_prefix.rs` | 255 | `try_query_layer_intersect_prefix`, `try_query_prefix_records`, `try_query_layer_intersect_prefix`, `try_query_layer_intersect_prefix_with_cancel` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/query_sample.rs` | 175 | `query_layer_intersect_sample`, `sample_records`, `query_layer_intersect_sample`, `dense_spatial_and_whole_layer_samples_stop_at_the_candidate_budget` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/query_window.rs` | 412 | `Window`, `WindowQueries`, `query`, `merge` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/search.rs` | 268 | `query_owner_name_pattern_bounded`, `query_pin_name_bounded`, `query_bus_name_bounded`, `query_group_name_bounded` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/shape_lookup.rs` | 131 | `from_shapes`, `estimated_heap_bytes`, `find`, `direct_and_sparse_shape_lookup_preserve_complete_records_first_duplicates_and_limits` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/src/view_tiles.rs` | 453 | `ViewTileIndex`, `ViewTileGroup`, `ViewTileEntry`, `envelope` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/tests/eccdb_backend.rs` | 207 | `rect`, `mapped_and_compressed_bundles_share_catalog_packs_and_queries`, `instance_geometry_stays_out_of_base_shapes_and_expands_in_viewport`, `binary_v3_preserves_polygon_vertices` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chip-view-db/tests/support/bundle.rs` | 285 | `bundle`, `analysis_bundle`, `owner_variants_bundle`, `build_bundle` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-format/src/display.rs` | 17 | `DisplayCell` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-format/src/lib.rs` | 143 | `GeometryFileKind`, `GeometryFileHeader`, `GeometryMetaRecord`, `GeometrySidMapRecord` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-format/src/replay.rs` | 517 | `Orientation`, `Object`, `Frame`, `clip_kind_hint` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-format/src/replay_analysis.rs` | 53 | `Analysis`, `View`, `Item` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-format/src/replay_object.rs` | 106 | `Key`, `deserialize`, `ObjectVisitor`, `expecting` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-reader/src/clock_tree.rs` | 361 | `ClockTreeRead`, `load`, `ClockTreePaths`, `from_manifest` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-reader/src/display.rs` | 172 | `DisplayAsset`, `open`, `cell`, `record` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-reader/src/display_tests.rs` | 145 | `file`, `cells_preserve_signed_coordinates_and_full_precision`, `records_are_indexed_and_bad_offsets_or_truncation_are_rejected`, `million_display_cells_benchmark` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/chipgeom-reader/src/lib.rs` | 2275 | `GeometryReadError`, `GeometryManifest`, `side_files`, `clock_tree_side_files` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/container.rs` | 85 | `BinaryV3FileHeader`, `BinaryV3ChunkEntry`, `RectPod`, `PointPod` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/design.rs` | 258 | `DesignGlobalPod`, `InstancePod`, `InstanceTableHeader`, `NetPod` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/enums.rs` | 91 |  | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/lib.rs` | 24 |  | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/library.rs` | 131 | `SymbolRange`, `SymbolTableHeader`, `TechLayerPod`, `TechViaPod` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/packs.rs` | 145 | `DrcHeader`, `DrcViolationPod`, `ClockTreeMetaRecord`, `eq` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-format/src/render.rs` | 117 | `RenderLayerHeader`, `RenderLayerDirectoryEntry`, `RenderOwnerPod`, `RenderShapePod` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/codec.rs` | 115 | `AlignedBytes`, `decode`, `zlib`, `zstd` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/container.rs` | 235 | `ChunkState`, `EccdbFile`, `open`, `header` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/design.rs` | 159 | `design_global`, `tech_layers`, `lib_sites`, `flat_table` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/error.rs` | 43 | `EccdbError` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/lib.rs` | 30 |  | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/overview.rs` | 57 | `OverviewView`, `overview`, `totals`, `tiles` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/packs.rs` | 115 | `DrcPack`, `violation_nets`, `violation_names`, `ClockTreePack` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/render.rs` | 278 | `IndexedShape`, `envelope`, `RenderLayer`, `RenderView` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/symbols.rs` | 68 | `SymbolTableView`, `symbols`, `len`, `is_empty` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/table.rs` | 141 | `byte_range`, `section`, `header`, `PodTableView` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/src/transform.rs` | 263 | `Orientation`, `try_from`, `Placement`, `point` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/tests/golden_cpp_parity.rs` | 443 | `fixture_dir`, `compare_codecs`, `assert_render_parity`, `cpp_synthetic_bundle_all_codecs` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/tests/layout_parity.rs` | 181 | `all_wire_pod_layouts_match_cpp` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/tests/support/mod.rs` | 373 | `TestFile`, `new`, `path`, `drop` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
| `crates/eccdb-reader/tests/support/synthetic.rs` | 367 | `open_bytes`, `standalone_reads_mapped_and_zlib_chunks_with_wider_tables`, `standalone_morton_preview_and_lazy_cancelled_viewport_queries`, `malformed_container_errors` | [数据与兼容](ChipViewer_Audit_Storage.zh-CN.md) |
