namespace scene_test {
void PrepaidRetirementAtFullQuota(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(16777216,2),"Retirement fixture observation quota");
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0);f.Bind(surface,{});
  const auto draw=Geometry(f);Constants(f,{0.25f,0.5f,0.75f,1});
  Submit(f,draw,ContextFor(f),Origin());
  auto packet=std::dynamic_pointer_cast<const ScenePacket>(Last(f));
  Check(packet && !packet->ordered_inputs,"Retirement fixture is not independently owned");
  Check(f.renderer.Finish(f.error),f.error);
  auto image=std::dynamic_pointer_cast<const SceneTexture>(packet->colors[0].storage)->image;
  const auto expected=ReadColor(image,f.context);
  capture::ScenePublication publication;
  auto published=publication.Publish(*packet);Check(bool(published),"Retirement fixture publication");
  auto record=std::make_shared<SceneDrawRecord>();record->item=published.item;
  record->realization=static_cast<const SceneBindings&>(*packet);
  Check(ValidateSceneItem(*record->item,record->realization,record->inputs,f.error),f.error);
  auto commands=[f.context->queue commandBuffer];
  Check(commands!=nil,"Retirement command buffer");
  auto probe=std::make_shared<capture::Budget>(SIZE_MAX);
  auto ownership=SceneRetirement::Create(probe,commands);
  Check(bool(ownership),"Retirement owner admission");
  {
    SceneRetirement::Admission admission(ownership);
    Check(admission.Prepare(*record),"Retirement inputs were not admitted");
    admission.Commit(*record);
  }
  const size_t reserved=probe->live();
  Check(reserved==ownership->statistics().metadata_bytes,"Retirement metadata is not fully accounted");
  record->retirement.reset();record->retirement_slot=nullptr;ownership.reset();
  Check(probe->live()==0,"Reservation probe leaked");
  auto budget=std::make_shared<capture::Budget>(reserved);
  ownership=SceneRetirement::Create(budget,commands);
  Check(bool(ownership),"Exact-quota submission owner");
  {
    SceneRetirement::Admission admission(ownership);
    Check(admission.Prepare(*record),"Exact retirement quota refused its draw");
    admission.Commit(*record);
  }
  Check(budget->live()==reserved && !budget->Acquire(1),"Retirement fixture does not fill its quota");
  auto refused=std::make_shared<SceneDrawRecord>();
  refused->item=record->item;refused->realization=record->realization;refused->inputs=record->inputs;
  {
    SceneRetirement::Admission admission(ownership);
    Check(!admission.Prepare(*refused),"Completion admission ignored exhausted quota");
  }
  Check(!refused->retirement && ownership->statistics().draws==1 && budget->live()==reserved,
      "Failed completion admission changed accepted ownership");
  capture::SealEvidence evidence;evidence.last_occurrence=published.item->occurrence;
  const std::array<std::shared_ptr<const capture::SceneItem>,1> items{published.item};
  auto segment=publication.Seal(items,evidence);Check(bool(segment),"Retirement fixture seal");
  auto readback=[f.context->device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
  Check(readback!=nil,"Retirement readback allocation");
  ui::metal::UploadArena arena;ConstantUploadCache<ui::metal::UploadSlice> uploads(0);
  SceneUploadStatistics statistics;uint64_t passes=0;
  std::shared_ptr<const void> retirement;
  const std::array<std::shared_ptr<const SceneDrawRecord>,1> records{record};
  {
    auto foreign=[f.context->queue commandBuffer];
    SceneConsumer wrong(segment,foreign,passes,f.error);
    Check(!wrong.Prepare(records,arena,uploads,statistics,budget),
        "Submission ownership escaped into a foreign command buffer");
    Check(!record->retirement_prepared,"Foreign submission consumed the reservation");
    f.error.clear();
  }
  {
    SceneConsumer consumer(segment,commands,passes,f.error);
    Check(consumer.Prepare(records,arena,uploads,statistics,budget),
        "Accepted draw requested another completion admission at a full quota");
    Check(budget->live()==reserved && budget->peak()==reserved,
        "Consumer changed completion metadata capacity or quota");
    capture::Pass pass;pass.occurrence=published.item->occurrence;pass.payload=record;
    Check(consumer.Encode(pass)==capture::EncodeResult::kEncoded,f.error);
    retirement=consumer.RetirementPayload();Check(retirement==ownership,"Consumer rebuilt completion ownership");
  }
  {
    SceneConsumer duplicate(segment,commands,passes,f.error);
    Check(!duplicate.Prepare(records,arena,uploads,statistics,budget),"Completion slot was prepared twice");
    f.error.clear();
  }
  auto blit=[commands blitCommandEncoder];
  [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
      sourceSize:MTLSizeMake(16,16,1) toBuffer:readback destinationOffset:0
      destinationBytesPerRow:256 destinationBytesPerImage:4096];
  [blit endEncoding];
  record->retirement.reset();record->retirement_slot=nullptr;ownership.reset();
  record.reset();segment.reset();packet.reset();
  Check(budget->live()==reserved,"Submission owners vanished before GPU completion");
  [commands commit];[commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,
      commands.error?commands.error.localizedDescription.UTF8String:"retirement GPU completion");
  for(size_t y=0;y<16;++y)for(size_t x=0;x<16;++x) {
    uint32_t pixel;std::memcpy(&pixel,static_cast<const uint8_t*>(readback.contents)+y*256+x*4,sizeof(pixel));
    uint32_t reference;std::memcpy(&reference,expected.data()+(y*16+x)*sizeof(reference),sizeof(reference));
    Check(pixel==reference,"Admission-owned retirement changed the rendered gradient");
  }
  retirement.reset();
  Check(budget->live()==0,"Completed retirement kept its metadata");
  std::printf("scene_prepaid_retirement=passed reserved=%zu full_quota=true exact_pixels=true consumer_retirement_allocations=0 foreign_rejected=true duplicate_rejected=true\n",reserved);
}

void SharedRetirementTransactions(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(16777216,2),"Shared retirement fixture quota");
  ConfigureGeometryFixture(f);
  auto surface=f.Surface(false,0);f.Bind(surface,{});
  Submit(f,Geometry(f),ContextFor(f),Origin());
  auto packet=std::dynamic_pointer_cast<const ScenePacket>(Last(f));
  Check(bool(packet),"Shared retirement packet");
  Check(f.renderer.Finish(f.error),f.error);
  capture::ScenePublication publication;
  auto published=publication.Publish(*packet);Check(bool(published),"Shared retirement publication");
  auto make_record=[&](uint64_t occurrence) {
    auto result=std::make_shared<SceneDrawRecord>();
    auto item=std::make_shared<capture::SceneItem>(*published.item);item->occurrence=occurrence;
    // A new content-version wrapper must still share its physical lifetime.
    auto target=std::dynamic_pointer_cast<const SceneTexture>(item->colors[0].storage);
    auto version=std::make_shared<SceneTexture>(*target);version->identity.owned_version=occurrence;
    item->colors[0].storage=std::move(version);
    result->item=std::move(item);result->realization=static_cast<const SceneBindings&>(*packet);
    Check(ValidateSceneItem(*result->item,result->realization,result->inputs,f.error),f.error);
    return result;
  };
  constexpr size_t limit=1048576, count=256;
  auto budget=std::make_shared<capture::Budget>(limit);
  auto commands=[f.context->queue commandBuffer];
  auto owner=SceneRetirement::Create(budget,commands);Check(bool(owner),"Shared retirement owner");
  std::vector<std::shared_ptr<SceneDrawRecord>> records;
  size_t initial_owners=0,initial_bytes=0;
  for(size_t i=0;i<count;++i) {
    auto record=make_record(i+1);
    const auto before=owner->statistics();const size_t live=budget->live();
    {
      SceneRetirement::Admission cancelled(owner);
      Check(cancelled.Prepare(*record),"Cancelled retirement staging");
      Check(owner->statistics().draws==before.draws && !record->retirement,
          "Staging transferred ownership before graph admission");
      SceneRetirement::Admission nested(owner);
      Check(!nested.Prepare(*record),"Overlapping ownership transactions were accepted");
    }
    Check(budget->live()==live && owner->statistics().draws==before.draws,
        "Cancelled ownership staging leaked quota or pins");
    {
      SceneRetirement::Admission accepted(owner);Check(accepted.Prepare(*record),"Shared completion admission");
      accepted.Commit(*record);
    }
    if(!i) {initial_owners=owner->statistics().unique_owners;initial_bytes=budget->live();}
    Check(owner->statistics().unique_owners==initial_owners,"Content versions duplicated physical retirement owners");
    Check(budget->live()==initial_bytes+i*sizeof(SceneRetirement::Slot),
        "Shared owners were charged again per draw");
    records.push_back(std::move(record));
  }
  auto growth=make_record(count+1);
  for(auto& resource:growth->inputs.resources) {
    resource=[f.context->device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    Check(resource!=nil,"Growth pressure fixture resource");
  }
  growth->inputs.resource_count=growth->inputs.resources.size();
  auto hold=budget->Acquire(limit-budget->live()-sizeof(SceneRetirement::Slot));
  Check(bool(hold),"Growth pressure quota");
  const size_t before=budget->live();
  {
    SceneRetirement::Admission denied(owner);
    Check(!denied.Prepare(*growth),"Owner-table growth exceeded available admission quota");
  }
  Check(budget->live()==before && !growth->retirement && owner->statistics().draws==count,
      "Failed owner-table growth damaged the existing submission");
  hold.reset();
  const size_t before_preparation=budget->live();
  std::vector<std::shared_ptr<const capture::SceneItem>> items;
  std::vector<std::shared_ptr<const SceneDrawRecord>> immutable_records;
  for (const auto& record : records) {items.push_back(record->item);immutable_records.push_back(record);}
  capture::SealEvidence evidence;evidence.last_occurrence=items.back()->occurrence;
  auto segment=publication.Seal(items,evidence);Check(bool(segment),"Shared ownership segment");
  {
    ui::metal::UploadArena arena;ConstantUploadCache<ui::metal::UploadSlice> cache(1048576);
    SceneUploadStatistics uploads;uint64_t passes=0;
    SceneConsumer consumer(segment,commands,passes,f.error);
    Check(consumer.Prepare(immutable_records,arena,cache,uploads,budget),f.error);
    Check(consumer.RetirementPayload()==owner,"Shared preparation built a second resource owner");
    const auto prepared=owner->statistics();
    Check(prepared.late_objects>0 && prepared.late_object_reuses>prepared.late_objects &&
        prepared.released_preparation_slots>0,"Resolved resources were retained once per draw instead of per submission");
    Check(before_preparation-budget->live()==prepared.released_preparation_slots*sizeof(SceneRetirement::Slot),
        "Shared preparation did not release its unused physical metadata allocations");
    for (const auto& record : records)
      Check(record->retirement_prepared && !record->retirement_slot,"Prepared record kept its scratch reservation");
  }
  const auto stats=owner->statistics();
  Check(stats.owner_reuses>stats.unique_owners && stats.metadata_bytes==budget->live(),
      "Completion sharing or byte accounting failed");
  records.clear();immutable_records.clear();owner.reset();
  Check(budget->live()==0,"Cancelled submission leaked shared completion owners");
  std::printf("scene_shared_retirement=passed draws=%zu unique_owners=%zu owner_reuses=%llu metadata=%zu rollback=true growth_failure=true physical_version_sharing=true resolved_objects_shared=true\n",
      count,stats.unique_owners,static_cast<unsigned long long>(stats.owner_reuses),stats.metadata_bytes);
}

void CompletionPressureProgress(Fixture& f) {
  // A small CPU quota fills with completion-owned roots before the receipt
  // ring fills. Pixel storage is not charged to this CPU metadata quota.
  constexpr size_t quota=32768, draws=600;
  Check(f.renderer.ConfigureSceneLimits(quota,0),"Pressure capture quota");
  ConfigureGeometryFixture(f);
  const auto draw=Geometry(f);const auto context=ContextFor(f);const auto origin=Origin();
  Constants(f,{1,1,1,1});
  std::vector<SurfaceDescriptor> outputs;outputs.reserve(draws);
  for(size_t i=0;i<draws;++i) {
    outputs.push_back(f.Surface(false,0));
    outputs.back().address=uint32_t(i);f.Word(outputs.back().handle+28,outputs.back().address);
    f.Bind(outputs.back(),{});
    Check(f.renderer.Submit(Bytes(draw),f.error,nullptr,&origin,&context),
        "Pressure rejected unowned draw "+std::to_string(i)+": "+f.error);
  }
  Check(f.renderer.Finish(f.error),f.error);
  const auto stats=f.renderer.statistics();
  Check(stats.scene_admitted==draws && stats.scene_draws==draws && !stats.scene_queued,
      "Pressure recovery lost or duplicated draws");
  std::printf("pressure_probe storage_bytes=%zu peak=%zu attempts=%llu admitted=%llu\n",
      sizeof(SceneStorage),f.renderer.scene_statistics().peak_retained_bytes,
      static_cast<unsigned long long>(f.renderer.scene_statistics().attempted),
      static_cast<unsigned long long>(stats.scene_admitted));
  Check(stats.scene_pressure_waits>0 && stats.scene_pressure_waits<draws,
      "Pressure fixture did not exercise completion recovery");
  const auto output=f.MakeTexture(false,false,xenos::Endian::k8in32);
  for(const auto& surface:outputs)CheckGeometryPixels(f,surface,output,{1,1,1,1},"pressure retained output");
  Check(f.renderer.Finish(f.error),f.error);
  std::printf("scene_completion_pressure=passed quota=%zu draws=%zu completion_waits=%llu exact_outputs=true\n",
      quota,draws,static_cast<unsigned long long>(stats.scene_pressure_waits));
}

void MaterialPoseGpuInputs(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(16777216,2),"Material/pose fixture observations");
  ConfigureGeometryFixture(f);const auto surface=f.Surface(false,0);f.Bind(surface,{});
  Constants(f,{1,1,1,1});Submit(f,Geometry(f),ContextFor(f),Origin());
  auto packet=std::dynamic_pointer_cast<const ScenePacket>(Last(f));
  Check(packet && !packet->ordered_inputs,"Material/pose fixture ownership");
  Check(f.renderer.Finish(f.error),f.error);
  capture::ScenePublication publication;
  auto first=publication.Publish(*packet);Check(bool(first),"Material/pose first publication");
  auto changed=*packet;changed.occurrence=2;
  auto source=packet->vertex_constants->values;
  float marker=0.375f;
  if (!std::memcmp(source.data(),&marker,sizeof(marker))) marker=1.375f;
  std::memcpy(source.data(),&marker,sizeof(marker));
  auto budget=std::make_shared<capture::Budget>(65536);
  changed.vertex_constants=capture::CopyBytes(budget,source);
  Check(changed.vertex_constants && changed.vertex_constants->values!=packet->vertex_constants->values,
      "Material/pose test did not alter vertex inputs");
  auto second=publication.Publish(changed);Check(bool(second),"Material/pose second publication");
  Check(second.item->material==first.item->material && second.item->pose!=first.item->pose,
      "Native material identity included per-instance pose inputs");
  std::fill(source.begin(),source.end(),0);
  changed.vertex_constants.reset();
  ui::metal::UploadArena arena;ConstantUploadCache<ui::metal::UploadSlice> cache(1048576);
  SceneUploadStatistics uploads;PreparedSceneDraw original,altered;
  Check(PrepareSceneItem(*first.item,*packet,f.context->device,arena,cache,uploads,original,f.error),f.error);
  Check(PrepareSceneItem(*second.item,*packet,f.context->device,arena,cache,uploads,altered,f.error),f.error);
  const auto& expected=second.item->pose->data.evaluated_vertex_constants->values;
  Check(!std::memcmp(altered.vertex.data,expected.data(),expected.size()),
      "Consumer uploaded another instance's vertex bank from a shared material");
  Check(std::memcmp(original.vertex.data,altered.vertex.data,expected.size())!=0,
      "Different pose banks shared an upload address with changed contents");
  Check(!std::memcmp(original.pixel.data,altered.pixel.data,packet->pixel_constants->values.size()),
      "Pose separation changed evaluated pixel material inputs");
  auto corrupt=*second.item;
  auto wrong=std::make_shared<capture::PoseVersion>(*corrupt.pose);wrong->data.vertex_shader=0;
  corrupt.pose=wrong;SceneInputBindings inputs;
  Check(!ValidateSceneItem(corrupt,*packet,inputs,f.error),"Foreign shader pose was accepted");
  corrupt.pose.reset();
  Check(!ValidateSceneItem(corrupt,*packet,inputs,f.error),"Missing pose input record was accepted");
  std::puts("scene_material_pose_gpu_inputs=passed shared_material=true owned_vertex_banks=true source_mutated=true shader_match=true");
}
}

namespace scene_test {
void SharedMaterialArgumentTables(Fixture& f) {
  SceneArgumentTables store;
  SceneArgumentTable table{};
  const size_t exact = sizeof(capture::Bytes) + sizeof(table);
  auto budget = std::make_shared<capture::Budget>(exact);
  auto first = store.Capture(table, budget);
  Check(first && budget->live() == exact, "Argument table admission accounting");
  Check(store.Capture(table, budget) == first, "Full quota could not reuse an identical material table");
  table[0][0] = 1;
  Check(!store.Capture(table, budget), "Changed material table bypassed its full quota");
  table[0][0] = 0;
  Check(store.Capture(table, budget) == first, "Failed table admission replaced an owned version");
  Check(!std::memcmp(first->values.data(), table.data(), sizeof(table)), "Table snapshot observed source mutation");
  std::weak_ptr<const capture::Bytes> lifetime = first;
  first.reset();
  Check(lifetime.expired() && budget->live() == 0, "Table index pinned an abandoned material version");

  // More distinct tuples than slots force an index collision without changing
  // the production hash or installing a test-only identity shortcut.
  auto roomy = std::make_shared<capture::Budget>(1048576);
  std::array<std::shared_ptr<const capture::Bytes>, SceneArgumentTables::kSlots> originals{};
  bool collided = false;
  for (size_t i = 0; i <= originals.size(); ++i) {
    table[0][0] = i;
    const size_t bucket = XXH3_64bits(table.data(), sizeof(table)) % originals.size();
    const auto previous = originals[bucket];
    auto value = store.Capture(table, roomy);
    Check(bool(value), "Argument collision fixture admission");
    if (previous) {
      Check(value != previous && std::memcmp(value->values.data(), previous->values.data(), sizeof(table)),
          "A material-table index collision substituted a different binding tuple");
      Check(store.Capture(table, roomy) == value, "Colliding table could not reuse its own bytes");
      collided = true; break;
    }
    originals[bucket] = value;
  }
  Check(collided, "Argument-table collision fixture did not collide");
  originals = {}; store.Clear();
  Check(roomy->live() == 0, "Argument-table collision handling leaked admission storage");

  Check(f.renderer.ConfigureSceneLimits(16777216, 2), "Argument table GPU fixture observations");
  ConfigureGeometryFixture(f);
  const auto surface = f.Surface(false, 0); f.Bind(surface, {});
  const auto draw = Geometry(f);
  Constants(f, {0.25f,0.5f,0.75f,1}); Submit(f,draw,ContextFor(f),Origin());
  auto a = std::dynamic_pointer_cast<const ScenePacket>(Last(f));
  Constants(f, {1,1,1,1}); Submit(f,draw,ContextFor(f),Origin());
  auto b = std::dynamic_pointer_cast<const ScenePacket>(Last(f));
  Check(a && b && a->argument_table && a->argument_table == b->argument_table,
      "Actual draws copied identical material argument tables");
  Check(a->pixel_constants != b->pixel_constants, "Shared bindings merged independent material constants");
  Check(f.renderer.Finish(f.error),f.error);
  const auto output = f.MakeTexture(false,false,xenos::Endian::k8in32);
  CheckGeometryPixels(f,surface,output,{1,1,1,1},"shared material arguments");
  capture::ScenePublication publication; auto item = publication.Publish(*b);
  Check(bool(item), "Material table validation publication");
  auto invalid = static_cast<const SceneBindings&>(*b); invalid.argument_table.reset();
  SceneInputBindings inputs;
  Check(!ValidateSceneItem(*item.item,invalid,inputs,f.error), "Missing material table admitted");
  const auto stats=store.statistics();
  std::printf("scene_shared_argument_tables=passed table_bytes=%zu record_bytes=%zu prepared_bytes=%zu reused=%llu full_quota=true source_mutation=true collisions=true gpu_pixels=true\n",
      sizeof(table),sizeof(SceneDrawRecord),sizeof(PreparedSceneDraw),static_cast<unsigned long long>(stats.reused));
}
}

namespace scene_test {
void WholeFrameRecordAdmission(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(16777216,2), "Whole-frame fixture observations");
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0); f.Bind(surface,{});
  Constants(f,{0.25f,0.5f,0.75f,1}); Submit(f,Geometry(f),ContextFor(f),Origin());
  auto source=std::dynamic_pointer_cast<const ScenePacket>(Last(f));
  Check(source && !source->ordered_inputs,"Whole-frame fixture requires independent inputs");
  Check(f.renderer.Finish(f.error),f.error);
  const auto image=std::dynamic_pointer_cast<const SceneTexture>(source->colors[0].storage)->image;
  const auto expected=ReadColor(image,f.context);
  auto commands=[f.context->queue commandBuffer];
  ui::metal::UploadArena arena;
  ConstantUploadCache<ui::metal::UploadSlice> uploads(1048576);
  const SceneFrameExecution execution{commands,&arena,&uploads};
  auto recording=std::make_shared<SceneFrameRecording>(execution,std::make_shared<capture::Budget>(67108864));
  SceneRenderer renderer;
  constexpr size_t draws=4096;
  {
    const ScopedSceneFrameRecording scope(recording);
    auto packet=*source;
    packet.pass_actions.colors[0]=MTLLoadActionLoad;
    uint64_t serial=packet.colors[0].after_serial;
    for(size_t i=0;i<draws;++i) {
      packet.occurrence=i+1;
      packet.colors[0].before_serial=serial;
      const auto next=capture::PlanOutputVersions(packet,serial,1,false,0);
      Check(bool(next),"Whole-frame output version reservation");
      Check(renderer.Queue(packet,commands,arena,f.error)==SceneAdmission::kAccepted,
          "Default execution budget refused the complete frame at "+std::to_string(i)+": "+f.error);
      serial=*next;
    }
    Check(renderer.Boundary(capture::Boundary::kPresent,f.error),f.error);
  }
  const auto admitted=renderer.statistics();
  Check(admitted.admitted==draws && admitted.encoded==0 && admitted.refused==0,
      "Whole-frame admission encoded early or lost exclusive ownership");
  Check(recording->statistics().pressure_cutoffs==0,"Whole-frame test hid an early pressure consumption");
  auto publication=recording->Publish(ScenePublicationPoint::kPresent,1,f.error);
  Check(bool(publication),"Whole-frame publication");
  recording.reset(); source.reset();
  Check(RenderFrameScene(*publication,execution,f.error),f.error);
  Check(renderer.statistics().encoded==draws,"Published frame did not execute every admitted draw");
  Check(!RenderFrameScene(*publication,execution,f.error),"Published frame executed twice");
  publication.reset();
  [commands commit]; [commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,
      commands.error?commands.error.localizedDescription.UTF8String:"Whole-frame completion");
  Check(renderer.CollectCompleted(f.error),f.error);
  Check(renderer.statistics().graph.retained==0,"Whole-frame completion retained pass receipts");
  Check(ReadColor(image,f.context)==expected,"Whole-frame input sharing changed exact output pixels");
  std::printf("scene_whole_frame_admission=passed draws=%zu refused=0 early_encoding=0 pressure_cutoffs=0 record_bytes=%zu prepared_bytes=%zu execution_peak=%zu exact_pixels=true source_released=true duplicate_rejected=true\n",
      draws,sizeof(SceneDrawRecord),sizeof(PreparedSceneDraw),admitted.peak_retained_bytes);
}
}
