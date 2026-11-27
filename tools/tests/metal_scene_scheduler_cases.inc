// Real scene publication, multi-draw consumption, resolves and GPU-to-guest reads.
namespace scene_test {
std::vector<std::vector<uint32_t>> Scheduling(Fixture& f) {
  using namespace rex::graphics::gta4_native::core;
  Check(f.renderer.ConfigureSceneLimits(16777216,16),"Scheduler limits failed");
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0),depth=f.Surface(true,0);
  const auto output=f.MakeTexture(false,false,xenos::Endian::k8in32);
  const auto depth_output=f.MakeTexture(true,false,xenos::Endian::k8in32);
  f.Bind(surface,depth);
  f.Word(f.arena+kDepthEnableOffset,1); f.Word(f.arena+kDepthStencilPackedOffset,0x74);
  auto draw=Geometry(f); auto context=ContextFor(f); auto origin=Origin();
  context.producer_generation=7; context.arena_generation=8; context.command_execution=9;
  const auto scissor=[&](bool right,bool full=false) {
    f.Word(f.arena+kPackedScissorTopLeftOffset,right?8:0);
    f.Word(f.arena+kPackedScissorBottomRightOffset,right||full?1048592:1048584);
  };
  const auto submit=[&](std::array<float,4> color,bool right,const GpuPassOrigin& provenance) {
    scissor(right); Constants(f,color); Submit(f,draw,context,provenance);
  };
  std::vector<std::vector<uint32_t>> images;
  const auto read=[&] {
    f.Submit(f.ResolveRequest(surface,output,false)); images.push_back(f.Read(output));
    f.Submit(f.ResolveRequest(depth,depth_output,true)); images.push_back(f.Read(depth_output));
  };
  const auto initial=f.renderer.statistics();
  submit({0.25f,0.5f,0.75f,1},false,origin);
  submit({0.75f,0.25f,0.5f,1},true,origin);
  auto queued=f.renderer.statistics();
  Check(queued.scene_admitted==2 && queued.scene_draws==0 && queued.scene_queued==2 && queued.scene_passes==0,
      "Admission created a render pass or encoded a primitive");
  Check(queued.scene_upload_bytes==initial.scene_upload_bytes &&
      queued.scene_geometry_upload_bytes==initial.scene_geometry_upload_bytes,
      "Unsealed input capture allocated provisional GPU uploads");
  Check(queued.pipeline_creations==initial.pipeline_creations,
      "Scene admission started Metal pipeline creation before publication");
  SetShaderCommand shader; shader.device=f.arena; shader.shader=2;
  shader.header={sizeof(shader),CommandType::kSetPixelShader}; f.Submit(shader);
  Check(f.renderer.statistics().scene_queued==2,"Producer state drained published records");
  submit({0.5f,0.75f,0.25f,1},false,origin);
  Constants(f,{0,0,0,0});
  std::memset(f.guest.Writable(draw.vertex_data,draw.vertex_data_size).data(),0,draw.vertex_data_size);
  capture::TaskCompleted task;
  task.closure=capture::kTaskClosure; task.producer_generation=context.producer_generation;
  task.arena_generation=context.arena_generation; task.command_execution=context.command_execution;
  task.origin_scope=origin.scope; task.executed_commands=3; task.terminal_serial=3;
  task.retail_phase=origin.retail_phase; task.ordinal=origin.ordinal;
  Check(f.renderer.CompleteSceneTask(task,origin,f.error),f.error);
  const auto sealed=f.renderer.statistics();
  Check(sealed.scene_draws==0 && sealed.scene_segments==1 && sealed.scene_task_segments==1 &&
      sealed.scene_passes==0 && sealed.scene_queued==3,
      "Task closure did not publish an independently consumable scene");
  Check(sealed.pipeline_creations==initial.pipeline_creations &&
      sealed.scene_upload_bytes==initial.scene_upload_bytes,
      "Task closure performed backend preparation before the frame consumer");
  Check(f.renderer.CompleteSceneTask(task,origin,f.error),"Duplicate completion receipt failed");
  Check(f.renderer.statistics().scene_draws==0,"A duplicate completion receipt replayed primitives");
  read();
  Check(f.renderer.statistics().scene_draws==3 && f.renderer.statistics().scene_upload_reuses!=0 &&
      f.renderer.statistics().scene_geometry_upload_reuses!=0,
      "Frame consumption lost grouped draws or repeated identical uploads");

  ++context.command_execution; ++origin.scope; draw=Geometry(f); scissor(false,true);
  const auto before_stress=f.renderer.statistics();
  constexpr uint32_t stress_draws=131;
  for(uint32_t i=0;i<stress_draws;++i) {
    Constants(f,{0.375f,0.625f,0.875f,1}); Submit(f,draw,context,origin);
    const auto current=f.renderer.statistics();
    Check(current.scene_upload_bytes==before_stress.scene_upload_bytes,
        "A sealed scene batch prepared uploads before frame consumption");
  }
  queued=f.renderer.statistics();
  Check(queued.scene_admitted-before_stress.scene_admitted==stress_draws && queued.scene_queued==stress_draws &&
      queued.scene_peak_segment==64,"Scene capacity did not produce bounded segments");
  read();
  auto completed=f.renderer.statistics();
  Check(completed.scene_draws-before_stress.scene_draws==stress_draws &&
      completed.scene_segments-before_stress.scene_segments==3 &&
      completed.scene_passes-before_stress.scene_passes==1 && completed.scene_queued==0,
      "Adjacent owned batches lost a draw or failed to share one compatible Metal pass");
  const auto previous_bytes=completed.scene_upload_bytes;
  Constants(f,{0.375f,0.625f,0.875f,1}); Submit(f,draw,context,origin);
  Check(f.renderer.statistics().scene_upload_bytes==previous_bytes,
      "A newly published scene prepared inputs before consumption");
  Check(f.renderer.Finish(f.error),f.error);
  Check(f.renderer.statistics().scene_upload_bytes>previous_bytes,
      "A new GPU submission reused upload storage belonging to an earlier frame slot");

  // An unproved origin stays unproved, but cannot select a legacy execution path.
  const auto before_mixed=f.renderer.statistics();
  submit({0.125f,0.25f,0.5f,1},false,origin);
  auto unproved=origin; unproved.source=GpuPassOriginSource::kMismatch;
  submit({0.875f,0.75f,0.625f,1},true,unproved);
  submit({0.625f,0.5f,0.375f,1},false,origin);
  Check(f.renderer.statistics().scene_queued==3 &&
      f.renderer.statistics().scene_draws==before_mixed.scene_draws,
      "Mixed provenance bypassed the sole scene consumer");
  read();
  Check(f.renderer.statistics().scene_draws-before_mixed.scene_draws==3,
      "Mixed provenance dropped or duplicated an occurrence");
  submit({1,1,1,1},false,origin);
  f.Clear(0x31,{0.25f,0.5f,0.75f,1},0.75,0x53);
  read();
  Check(f.renderer.Finish(f.error),f.error);
  const auto final=f.renderer.statistics();
  Check(final.scene_admitted==final.scene_draws && final.scene_queued==0 && final.scene_refused==0,
      "Completed scene retained or refused supported work");
  std::printf("scene_scheduler=passed admitted=%llu encoded=%llu segments=%llu task_segments=%llu passes=%llu max_segment=%zu upload_bytes=%llu upload_reuses=%llu geometry_upload_bytes=%llu images=%zu\n",
      (unsigned long long)final.scene_admitted,(unsigned long long)final.scene_draws,
      (unsigned long long)final.scene_segments,(unsigned long long)final.scene_task_segments,
      (unsigned long long)final.scene_passes,final.scene_peak_segment,(unsigned long long)final.scene_upload_bytes,
      (unsigned long long)final.scene_upload_reuses,(unsigned long long)final.scene_geometry_upload_bytes,images.size());
  return images;
}
}  // namespace scene_test
