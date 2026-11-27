// Source: generated .13 sub_822CFC00/sub_822D10C0 and generated .66
// sub_828DA250/sub_828D8FB0/sub_828DA540. No guest memory escapes this scope.
namespace scene_postfx {
thread_local uint32_t active = 0;
thread_local bool audit = false;
struct Reduction {
  uint32_t view = 0, destination = 0, caller = 0;
  SurfaceDescriptor content;
};
thread_local Reduction pending;

inline bool AuditEnabled() {
  static const bool enabled = [] {
    const char* value = std::getenv("LIBERTY_POSTFX_DEPENDENCY_AUDIT");
    return value && std::strcmp(value,"1")==0;
  }();
  return enabled;
}
void Surface(uint8_t* base,const char* role,uint32_t surface) {
  if (!scene_host::Readable(base,surface,44)) return;
  const auto d=CaptureSurfaceDescriptor(base,surface);
  REXLOG_INFO("gta4-postfx-input: role={} surface={:08X} base={:08X} address={:08X} format={:08X} extent={}x{} samples={}",
      role,surface,d.base,d.address,d.format,d.width,d.height,d.sample_type);
}
void Wrapper(uint8_t* base,const char* role,uint32_t wrapper) {
  if (!scene_host::Readable(base,wrapper,76)) return;
  REXLOG_INFO("gta4-postfx-wrapper: role={} wrapper={:08X} vtable={:08X} type={} surface={:08X} texture={:08X} logical={}x{}",
      role,wrapper,LoadU32(base,wrapper),LoadU32(base,wrapper+20),
      LoadU32(base,wrapper+64),LoadU32(base,wrapper+72),
      LoadU16(base,wrapper+52),LoadU16(base,wrapper+54));
  Surface(base,role,LoadU32(base,wrapper+64));
}
class Scope {
 public:
  Scope(uint8_t* base,uint32_t postfx,uint32_t device) : previous_(active),previous_audit_(audit),previous_pending_(pending) {
    active=postfx;pending={};
    static std::atomic<uint64_t> count{0};
    audit=AuditEnabled() && count.fetch_add(1,std::memory_order_relaxed)<3;
    if (!audit || !scene_host::Readable(base,postfx,112)) return;
    const uint32_t factory=LoadU32(base,0x831C2DA8);
    REXLOG_INFO("gta4-postfx-begin: owner={:08X} device={:08X} factory={:08X}",postfx,device,factory);
    if (scene_host::Readable(base,device,kGuestDeviceSize))
      Surface(base,"entry-bound-color",LoadU32(base,device+12432));
    if (scene_host::Readable(base,factory,76)) {
      Wrapper(base,"factory-color",LoadU32(base,factory+60));
      Wrapper(base,"factory-depth",LoadU32(base,factory+64));
    }
    for (const uint32_t offset : {12u,16u,20u,24u,28u,32u,40u,76u,80u,84u}) {
      REXLOG_INFO("gta4-postfx-slot: offset={} wrapper={:08X}",offset,LoadU32(base,postfx+offset));
      Wrapper(base,"postfx-slot",LoadU32(base,postfx+offset));
    }
  }
  ~Scope() {active=previous_;audit=previous_audit_;pending=previous_pending_;}
 private:
  uint32_t previous_;
  bool previous_audit_;
  Reduction previous_pending_;
};
void Bind(uint8_t* base,uint32_t factory,uint32_t slot,uint32_t wrapper,uint32_t caller) {
  pending={};
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && active && slot==0 &&
      scene_host::Readable(base,active,112) && scene_host::Readable(base,wrapper,76)) {
    // These call sites bind a placement reinterpretation and immediately close
    // it without a draw. Ordinary fullscreen passes use sub_822CF300 instead.
    uint32_t requested_offset=0,content_offset=0;
    if (caller==0x822CFE1C) {requested_offset=12;content_offset=80;}
    else if (caller==0x822D003C) {requested_offset=28;content_offset=24;}
    else if (caller==0x822D0200) {requested_offset=40;content_offset=36;}
    if (requested_offset && wrapper==LoadU32(base,active+requested_offset)) {
      const uint32_t content_wrapper=LoadU32(base,active+content_offset);
      if (scene_host::Readable(base,content_wrapper,76)) {
        const auto source=CaptureSurfaceDescriptor(base,LoadU32(base,content_wrapper+64));
        const auto target=CaptureSurfaceDescriptor(base,LoadU32(base,wrapper+64));
        if (IsPostFxDownsampleView(source,target))
          pending={target.handle,LoadU32(base,wrapper+72),caller,source};
      }
    }
  }
  if (!audit) return;
  REXLOG_INFO("gta4-postfx-bind: owner={:08X} factory={:08X} slot={} caller={:08X}",active,factory,slot,caller);
  Wrapper(base,"bind",wrapper);
}
void Resolve(uint8_t* base,uint32_t wrapper,uint32_t caller) {
  if (!audit) return;
  const uint32_t device=LoadU32(base,0x831C22A4);
  REXLOG_INFO("gta4-postfx-resolve: owner={:08X} caller={:08X}",active,caller);
  Wrapper(base,"resolve",wrapper);
  if (scene_host::Readable(base,device,kGuestDeviceSize))
    Surface(base,"resolve-bound-color",LoadU32(base,device+12432));
}
void Apply(ResolveCommand& command) {
  if (!pending.view || command.source.handle!=pending.view ||
      command.destination_texture!=pending.destination || (command.flags&7u)!=0 ||
      !IsPostFxDownsampleView(pending.content,command.source)) return;
  const bool expected=pending.caller==0x822CFE1C
      ? command.trace_caller==0x828DA898 : command.trace_caller==0x828DA8E0;
  if (!expected) return;
  command.content_source=pending.content;
  command.content_mapping=ResolveContentMapping::kPostFxDownsample2x2;
  if (audit) REXLOG_INFO("gta4-postfx-publication: producer={:08X} view={:08X} destination={:08X} bind-caller={:08X}",
      command.content_source.handle,command.source.handle,command.destination_texture,pending.caller);
  pending={};
}
}  // namespace scene_postfx
