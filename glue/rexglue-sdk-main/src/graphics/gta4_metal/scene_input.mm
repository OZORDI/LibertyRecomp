#include "renderer_state.h"
#include <rex/logging.h>
#include <algorithm>
#include <cstring>

namespace rex::graphics::gta4_metal {

bool Renderer::State::UseSceneLayout(const std::shared_ptr<const scene::LayoutInput>& version,std::string& error) {
  const auto& input = *version;
  if(!input.handle || !input.count || input.count>input.elements.size() ||
      input.maximum_stream>=gta4_native::kVertexStreamCount) {
    error="Invalid scene geometry layout";return false;
  }
  const auto found=declarations.find(input.handle);
  if (found != declarations.end() && found->second.identity == last_scene_layout_identity &&
      last_scene_layout.lock() == version) return true;
  bool same=found!=declarations.end() && found->second.elements.size()==input.count;
  if(same)for(size_t i=0;i<input.count;++i) {
    const auto& a=found->second.elements[i];const auto& b=input.elements[i];
    same &= a.stream==b.stream && a.offset==b.offset && a.type==b.type &&
        a.method==b.method && a.usage==b.usage && a.usage_index==b.usage_index;
  }
  if (same) {
    // This is a draw-time lookup. Only repeated registration increments the
    // declaration reuse counter.
    last_scene_layout = version;
    last_scene_layout_identity = found->second.identity;
    return true;
  }
  if (next_declaration == UINT64_MAX) { error="Scene layout identity exhausted"; return false; }
  VertexDeclaration value;value.identity=next_declaration++;
  value.elements.assign(input.elements.begin(),input.elements.begin()+input.count);
  const auto identity = value.identity;
  declarations.insert_or_assign(input.handle,std::move(value));++declaration_definitions;
  last_scene_layout = version;
  last_scene_layout_identity = identity;
  return true;
}

bool Renderer::CaptureScene(const gta4_native::scene::Input& input,std::string& error,
                            const scene::DrawableInstance* instance) {
  if(input.has_temporal_instance) {
    if(input.temporal_instance.event!=gta4_native::TemporalEvent::kInstance) {
      error="Scene source carries a non-instance temporal operation";return false;
    }
    if(!Submit(std::as_bytes(std::span(&input.temporal_instance,1)),error))return false;
  }
  ScopedSceneFrameRecording recording(state_->frame_scene);
  ++state_->diagnostic_command;
  state_->diagnostic_point="scene.capture";
  state_->fire_context=input.fire?*input.fire:gta4_native::FireTraceContext{};
  state_->execution_origin=input.origin;
  state_->scene_context=input.context;
  if (!instance) instance = input.drawable_instance.get();
  if (instance) instance->Apply(state_->scene_context);
  error.clear();
  bool result=false;
  try {result=state_->CaptureSceneInput(input,error);} catch(const std::exception& e) {
    error=std::string("Scene input capture failed: ")+e.what();
  } catch(...) {error="Scene input capture failed";}
  if(!state_->scene_failure.empty()){error=state_->scene_failure;result=false;}
  if(!result)state_->frame_qos.End();
  state_->fire_context={};state_->execution_origin={};state_->scene_context={};
  return result;
}

bool Renderer::SubmitSceneOperation(std::span<const std::byte> bytes,
    const scene::ViewInput& view,const gta4_native::GpuPassOrigin& origin,std::string& error) {
  struct Restore {
    const scene::ViewInput*& field;const scene::ViewInput* old;
    ~Restore(){field=old;}
  } restore{state_->operation_view,state_->operation_view};
  state_->operation_view=&view;
  return Submit(bytes,error,nullptr,&origin);
}

template<class Action>
bool Renderer::SubmitSceneAttachment(const Action& action, const scene::ViewInput& view,
                                     const gta4_native::GpuPassOrigin& origin, std::string& error) {
  @autoreleasepool {
    auto& s = *state_;
    const ScopedSceneFrameRecording recording(s.frame_scene);
    ++s.diagnostic_command;
    s.diagnostic_point = "scene.attachment";
    s.diagnostic_texture_stage = UINT32_MAX;
    s.diagnostic_texture_handle = 0;
    s.execution_origin = origin;
    auto* previous = s.operation_view;
    s.operation_view = &view;
    error.clear();
    bool ok = false;
    if (!s.ready) error = "Renderer unavailable for scene attachment";
    else if (s.scene_failure.empty()) {
      if constexpr (std::is_same_v<Action, gta4_native::ClearCommand>)
        ok = s.scene_renderer.Boundary(scene::Boundary::kClear, error) && s.Clear(action, error);
      else {
        static_assert(std::is_same_v<Action, gta4_native::ResolveCommand>);
        ok = s.ResolveWithTemporal(action, error);
      }
    }
    if (!s.scene_failure.empty()) { error = s.scene_failure; ok = false; }
    if (!ok) {
      s.TraceCommandFailure(std::as_bytes(std::span(&action, 1)), error);
      s.frame_qos.End();
    }
    s.operation_view = previous;
    s.execution_origin = {};
    return ok;
  }
}
template bool Renderer::SubmitSceneAttachment(const gta4_native::ClearCommand&, const scene::ViewInput&,
    const gta4_native::GpuPassOrigin&, std::string&);
template bool Renderer::SubmitSceneAttachment(const gta4_native::ResolveCommand&, const scene::ViewInput&,
    const gta4_native::GpuPassOrigin&, std::string&);

// Only explicit legacy/test callers use this adapter. Normal title geometry,
// material and procedural capture enters CaptureScene with resolved inputs.
bool Renderer::State::CaptureLegacyDraw(const gta4_native::CommandHeader& header,
    std::span<const std::byte> bytes,std::string& error) {
  using namespace gta4_native;
  scene::Input input;
  if(header.type==CommandType::kDrawPrimitive) {
    DrawPrimitiveCommand c;std::memcpy(&c,bytes.data(),sizeof(c));
    input.device=c.device;input.lighting=c.lighting;
    input.primitive.topology=c.primitive_type;input.primitive.first=c.start_vertex;input.primitive.count=c.vertex_count;
  }else if(header.type==CommandType::kDrawPrimitiveUp) {
    DrawPrimitiveUpCommand c;std::memcpy(&c,bytes.data(),sizeof(c));
    input.device=c.device;input.lighting=c.lighting;
    input.primitive.source=scene::PrimitiveInput::Source::kInline;
    input.primitive.topology=c.primitive_type;input.primitive.count=c.vertex_count;
    input.primitive.inline_stride=c.stride;input.primitive.inline_vertices=memory.Read(c.vertex_data,c.vertex_data_size);
  }else {
    DrawIndexedPrimitiveCommand c;std::memcpy(&c,bytes.data(),sizeof(c));
    input.device=c.device;input.lighting=c.lighting;
    input.primitive.source=scene::PrimitiveInput::Source::kIndexed;
    input.primitive.topology=c.primitive_type;input.primitive.count=c.index_count;
    input.primitive.first=c.start_index;input.primitive.base_vertex=c.base_vertex;
    input.primitive.restart=c.primitive_restart_enabled;input.primitive.restart_index=c.primitive_restart_index;
  }
  if(!input.primitive.count)return true;
  const auto guest=memory.Read(input.device,kGuestDeviceSize);
  if(guest.empty()){error="Unmapped legacy fixture device state";return false;}
  input.material.raster=DecodeFixedState(guest);
  input.material.vertex_program=vertex_shader;input.material.pixel_program=pixel_shader;
  input.material.vertex_constants=guest.subspan(0x780,0x1000);
  input.material.pixel_constants=guest.subspan(0x1780,0xE00);
  input.material.vertex_booleans=GuestWord(guest,0x2780);input.material.pixel_booleans=GuestWord(guest,0x2790);
  auto bindings = std::make_shared<scene::TextureBindings>();
  input.material.textures = bindings;
  for(size_t i=0;i<bindings->size();++i) {
    auto& texture=(*bindings)[i];texture.handle=GuestWord(guest,12536+i*sizeof(uint32_t));
    for(size_t j=0;j<texture.fetch.size();++j)texture.fetch[j]=GuestWord(guest,1152+i*sizeof(texture.fetch)+j*sizeof(uint32_t));
  }
  const auto found=declarations.find(declaration);
  if(found==declarations.end()){error="Legacy fixture has no geometry layout";return false;}
  auto layout=std::make_shared<scene::LayoutInput>();layout->handle=declaration;
  layout->count=uint32_t(found->second.elements.size());
  std::copy(found->second.elements.begin(),found->second.elements.end(),layout->elements.begin());
  for(const auto& element:found->second.elements)layout->maximum_stream=std::max(layout->maximum_stream,uint32_t(element.stream));
  input.geometry.layout=std::move(layout);
  input.geometry.indices=GuestWord(guest,12428);
  for(size_t i=0;i<input.geometry.streams.size();++i)
    input.geometry.streams[i]={GuestWord(guest,12452+i*sizeof(uint32_t)),streams[i].offset,streams[i].stride};
  auto view = std::make_shared<scene::ViewInput>();
  input.view = view;
  for(size_t i=0;i<view->colors.size();++i)view->colors[i]=memory.Surface(GuestWord(guest,12432+i*sizeof(uint32_t)));
  view->depth=memory.Surface(GuestWord(guest,12448));
  input.context=scene_context;input.origin=execution_origin;input.diagnostic_device=guest;
  return CaptureSceneInput(input,error);
}
}  // namespace rex::graphics::gta4_metal
