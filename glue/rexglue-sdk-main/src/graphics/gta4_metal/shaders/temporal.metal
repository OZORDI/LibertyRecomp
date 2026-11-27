#include <metal_stdlib>
using namespace metal;
struct DepthMotionDraw {
  float2 extent,jitter,previous_jitter;
  uint valid,reactive,ui_mode;float reactive_scale;uint padding1,padding2;
};
struct DepthMotionInput {
  float4 current [[user(LIBERTY_CURRENT_CLIP)]];
  float4 previous [[user(LIBERTY_PREVIOUS_CLIP)]];
};
struct DepthMotionOutput {
  float2 motion [[color(4)]];
  float reactive [[color(5)]];
  float previous_depth [[color(6)]];
};
// Depth-only prepasses must produce the same object motion as their color
// passes. Runs only when the original draw has no pixel shader or alpha test.
// Reactivity is color instability only; missing motion is carried by the -1
// expected previous depth and resolved by liberty_temporal_finalize_inputs.
fragment DepthMotionOutput liberty_temporal_depth_motion(DepthMotionInput input [[stage_in]],
    constant DepthMotionDraw& c [[buffer(6)]]) {
  bool valid=c.valid&&all(isfinite(input.current))&&all(isfinite(input.previous))&&
      input.current.w>1.0e-6f&&input.previous.w>1.0e-6f;
  float2 velocity=valid?(input.previous.xy/input.previous.w-input.current.xy/input.current.w)*
      c.extent*float2(0.5f,-0.5f):float2(0);
  valid=valid&&all(isfinite(velocity))&&all(abs(velocity)<=65504.0f);
  const float z=valid?input.previous.z/input.previous.w:-1.0f;
  return {valid?velocity:float2(0),c.reactive?clamp(c.reactive_scale,0.0f,1.0f):0.0f,
          isfinite(z)&&z>=0&&z<=1?z:-1.0f};
}
// Motion quality, R8Unorm: 0 exact object/infinite-environment motion,
// 0.5 camera-only estimate from depth, 1 no usable correspondence.
constant uint kFinalizeBackground=1u;
constant uint kFinalizeCamera=2u;
struct FinalizeConstants {
  float4x4 background,camera;
  float2 jitter,half_pixel;
  uint2 extent;
  uint reversed,flags;
  float estimated_reactive,padding0;
  float2 padding1;
};
// Completes every pixel exactly once, after all scene draws. Pixels drawn
// with object history keep that motion. Clear depth receives the
// translation-free environment transform. Other opaque pixels (uncaptured,
// ambiguous or newly keyed geometry) receive a camera-only estimate from depth,
// marked so frame generation still rejects it and AA treats it cautiously.
kernel void liberty_temporal_finalize_inputs(
    texture2d<float,access::read> depth [[texture(0)]],
    texture2d<float,access::write> motion [[texture(1)]],
    texture2d<float,access::read_write> previous_depth [[texture(2)]],
    texture2d<float,access::read_write> reactive [[texture(3)]],
    texture2d<float,access::write> quality [[texture(4)]],
    constant FinalizeConstants& c [[buffer(0)]],
    uint2 pixel [[thread_position_in_grid]]) {
  if(any(pixel>=c.extent))return;
  float mask=reactive.read(pixel).r;
  mask=(as_type<uint>(mask)&0x7f800000u)==0x7f800000u?1.0f:clamp(mask,0.0f,1.0f);
  const float prior=previous_depth.read(pixel).r;
  if(isfinite(prior)&&prior>=0&&prior<=1){
    quality.write(float4(0),pixel);reactive.write(float4(mask),pixel);return;
  }
  const float z=depth.read(pixel).r;
  const float far_depth=c.reversed?0.0f:1.0f;
  const bool background=z==far_depth;
  const bool usable=isfinite(z)&&z>=0&&z<=1&&
      (background?(c.flags&kFinalizeBackground)!=0:(c.flags&kFinalizeCamera)!=0);
  if(usable){
    const float2 uv=(float2(pixel)+0.5f-c.jitter)/float2(c.extent);
    const float2 current=(uv*2-1)*float2(1,-1)-c.half_pixel;
    const float4 previous=(background?c.background:c.camera)*float4(current,z,1);
    if(all(isfinite(previous))&&previous.w>1.0e-6f){
      const float2 velocity=(previous.xy/previous.w-current)*float2(c.extent)*float2(0.5f,-0.5f);
      const float pz=background?far_depth:previous.z/previous.w;
      if(all(isfinite(velocity))&&all(abs(velocity)<=65504.0f)&&isfinite(pz)&&pz>=0&&pz<=1){
        motion.write(float4(velocity,0,0),pixel);
        previous_depth.write(float4(pz),pixel);
        quality.write(float4(background?0.0f:0.5f),pixel);
        reactive.write(float4(background?mask:max(mask,c.estimated_reactive)),pixel);
        return;
      }
    }
  }
  motion.write(float4(0),pixel);
  quality.write(float4(1),pixel);
  reactive.write(float4(1),pixel);
}
struct TemporalConstants {
  uint2 extent;float2 jitter;
  float near_plane,far_plane,history_weight,previous_pre_exposure;
  float current_pre_exposure;uint reset,reversed,flags;
  float previous_near_plane,previous_far_plane;float2 padding2;
};
constant uint kTemporalHasQuality=1u;
constant uint kTemporalHasExposure=2u;
constant uint kTemporalHasLock=4u;
// Thin-feature locks (after FSR 2): a 1-pixel luminance ridge on a static,
// exactly tracked pixel protects its history from neighborhood clipping, so a
// sub-pixel detail missed by this frame's jitter keeps its accumulated
// coverage instead of collapsing to the background. Locks decay each frame
// and clear on motion, disocclusion, camera-only estimates and reactivity.
constant float kLockDecay=0.9f;
constant float kLockRidge=0.03f;
bool temporal_ridge(float center,float a,float b){
 return (center-a)*(center-b)>0&&min(abs(center-a),abs(center-b))>kLockRidge;
}
float3 temporal_ycocg(float3 c){return float3(dot(c,float3(0.25,0.5,0.25)),0.5*(c.r-c.b),dot(c,float3(-0.25,0.5,-0.25)));}
float3 temporal_rgb(float3 c){return float3(c.x+c.y-c.z,c.x+c.z,c.x-c.y-c.z);}
float temporal_view_depth(float z,float near_plane,float far_plane,bool reversed){z=reversed?1-z:z;return near_plane*far_plane/max(far_plane-z*(far_plane-near_plane),1.0e-8f);}
bool temporal_valid_depth(float z){return isfinite(z) && z>=0 && z<=1;}
// History is invalid only where it shows a surface IN FRONT of where this
// pixel's surface was expected to be: that is an occluder which has moved
// away (disocclusion). History BEHIND the expected surface is coverage
// variation of sub-pixel detail (a distant pole or wire hit by one jitter
// phase and missed by the previous one). Rejecting it would reset the pixel to
// the raw aliased sample on alternate frames, which is temporal flicker.
bool temporal_history_visible(float history_z,float expected,float near_plane,float far_plane,bool reversed){
 if(!temporal_valid_depth(history_z) || !temporal_valid_depth(expected))return false;
 const float history_view=temporal_view_depth(history_z,near_plane,far_plane,reversed);
 const float expected_view=temporal_view_depth(expected,near_plane,far_plane,reversed);
 return history_view>=expected_view-max(0.005f,0.02f*expected_view);
}
float4 temporal_finite(float4 c){return select(clamp(c,0.0f,65504.0f),float4(0),!isfinite(c));}
float temporal_luma(float3 c){return max(dot(c,float3(0.2126f,0.7152f,0.0722f)),0.0f);}
// Reversible HDR compression with the title's own adaptation gain. Filtering,
// clipping and blending in this domain weights each sample by its displayed
// contribution, so isolated HDR highlights cannot flicker through history.
float3 temporal_compress(float3 c,float gain){return c/(1+gain*temporal_luma(c));}
// A YCoCg box corner can exceed every real sample's luma. Bounding the
// denominator by the brightest neighborhood sample keeps expansion from
// turning such a corner into an HDR firefly.
float3 temporal_expand(float3 c,float gain,float brightest){
 return max(c,0.0f)/max(1-gain*temporal_luma(c),1/(1+gain*brightest));
}
uint2 temporal_tap(int2 p,uint2 extent){return uint2(clamp(p,int2(0),int2(extent)-1));}
float temporal_exposure_gain(texture2d<float> exposure){
 const float value=exposure.read(uint2(0)).r;
 return isfinite(value)&&value>0?clamp(value,1.0e-4f,1.0e4f):1.0f;
}
// Five bilinear taps evaluating a 4x4 Catmull-Rom kernel. Bilinear history
// resampling low-passes the image every frame; this preserves converged detail.
float3 temporal_history(texture2d<float> history,sampler s,float2 uv,float2 size){
 const float2 position=uv*size,center=floor(position-0.5f)+0.5f,f=position-center,f2=f*f,f3=f2*f;
 const float2 w0=-0.5f*f3+f2-0.5f*f,w1=1.5f*f3-2.5f*f2+1.0f,w2=-1.5f*f3+2.0f*f2+0.5f*f,w3=0.5f*f3-0.5f*f2;
 const float2 w12=w1+w2,t0=(center-1)/size,t3=(center+2)/size,t12=(center+w2/w12)/size;
 const float a=w12.x*w0.y,b=w0.x*w12.y,m=w12.x*w12.y,d=w3.x*w12.y,e=w12.x*w3.y;
 const float3 sum=temporal_finite(history.sample(s,float2(t12.x,t0.y))).rgb*a+
     temporal_finite(history.sample(s,float2(t0.x,t12.y))).rgb*b+
     temporal_finite(history.sample(s,t12)).rgb*m+
     temporal_finite(history.sample(s,float2(t3.x,t12.y))).rgb*d+
     temporal_finite(history.sample(s,float2(t12.x,t3.y))).rgb*e;
 return max(sum/max(a+b+m+d+e,1.0e-6f),0.0f);
}
kernel void liberty_temporal_aa(texture2d<float> color [[texture(0)]],texture2d<float> depth [[texture(1)]],
 texture2d<float> motion [[texture(2)]],texture2d<float> reactive [[texture(3)]],
 texture2d<float> history [[texture(4)]],texture2d<float> history_depth [[texture(5)]],
 texture2d<float,access::write> result [[texture(6)]],texture2d<float,access::write> result_depth [[texture(7)]],
 texture2d<float> expected_previous_depth [[texture(8)]],texture2d<float> quality [[texture(9)]],
 texture2d<float> exposure [[texture(10)]],texture2d<float> history_lock [[texture(11)]],
 texture2d<float,access::write> result_lock [[texture(12)]],
 constant TemporalConstants& c [[buffer(0)]],uint2 id [[thread_position_in_grid]]) {
 if(any(id>=c.extent))return;
 const bool has_lock=(c.flags&kTemporalHasLock)!=0;
 constexpr sampler linear_sampler(coord::normalized,address::clamp_to_edge,filter::linear);
 const bool has_quality=(c.flags&kTemporalHasQuality)!=0;
 const float gain=(c.flags&kTemporalHasExposure)?temporal_exposure_gain(exposure):1.0f;
 // Reconstruct the unjittered pixel from its raw samples. Sample o holds
 // unjittered position o-jitter relative to this pixel center. A tent kernel
 // is exact at zero jitter (no added blur) and equals bilinear unjittering,
 // but runs in the compressed HDR domain and reports its exact footprint.
 const int2 p=int2(id);
 float3 filtered=0,mean=0,second=0,lower=INFINITY,upper=-INFINITY;
 float total=0,alpha=0,reactive_value=0,brightest=0;
 const float z=depth.read(id).r,own_prior=expected_previous_depth.read(id).r;
 // Dilate motion to the nearest surface in the neighborhood so silhouette
 // pixels follow the foreground that dominates their reconstruction. The
 // center wins ties, so coplanar neighbors never displace its own motion.
 const bool center_usable=temporal_valid_depth(z)&&temporal_valid_depth(own_prior)&&
     (!has_quality||quality.read(id).r<0.75f);
 float closest=center_usable?(c.reversed?z:-z):-INFINITY;
 int2 nearest=p;
 float ridge_luma[3][3];
 for(int y=-1;y<=1;++y)for(int x=-1;x<=1;++x){
  const uint2 tap=temporal_tap(p+int2(x,y),c.extent);
  const float4 raw=temporal_finite(color.read(tap));
  brightest=max(brightest,temporal_luma(raw.rgb));
  const float3 value=temporal_ycocg(temporal_compress(raw.rgb,gain));
  const float2 offset=abs(float2(x,y)-c.jitter);
  const float weight=max(1-offset.x,0.0f)*max(1-offset.y,0.0f);
  if(weight>0){
   // The reconstructed sample is as reactive as its weighted contributors:
   // a translucent neighbor's share passes through without discarding the
   // history of a stable silhouette (e.g. geometry against the sky).
   const float tap_reactive=reactive.read(tap).r;
   reactive_value+=weight*(isfinite(tap_reactive)?clamp(tap_reactive,0.0f,1.0f):1.0f);
  }
  filtered+=value*weight;alpha+=raw.a*weight;total+=weight;
  mean+=value;second+=value*value;lower=min(lower,value);upper=max(upper,value);
  ridge_luma[y+1][x+1]=value.x;
  if(x==0&&y==0)continue;
  const float tap_z=depth.read(tap).r,tap_prior=expected_previous_depth.read(tap).r;
  const bool usable=temporal_valid_depth(tap_z)&&temporal_valid_depth(tap_prior)&&
      (!has_quality||quality.read(tap).r<0.75f);
  const float closeness=c.reversed?tap_z:-tap_z;
  if(usable&&closeness>closest){closest=closeness;nearest=int2(tap);}
 }
 filtered/=max(total,1.0e-6f);alpha/=max(total,1.0e-6f);reactive_value/=max(total,1.0e-6f);
 const float4 current=temporal_finite(float4(temporal_expand(temporal_rgb(filtered),gain,brightest),alpha));
 result_depth.write(float4(temporal_valid_depth(z)?z:-1.0f),id);
 // A raw center sample brighter or darker than both horizontal, or both
 // vertical, neighbors by a clear margin is a 1-pixel ridge (thin feature).
 const bool thin=temporal_ridge(ridge_luma[1][1],ridge_luma[1][0],ridge_luma[1][2])||
     temporal_ridge(ridge_luma[1][1],ridge_luma[0][1],ridge_luma[2][1]);
 if(c.reset || !temporal_valid_depth(z) || closest==-INFINITY){
  if(has_lock)result_lock.write(float4(0),id);
  result.write(current,id);return;
 }
 const float2 velocity=motion.read(uint2(nearest)).xy;
 const float2 uv=(float2(id)+0.5f)/float2(c.extent),previous_uv=uv+velocity/float2(c.extent);
 if(!all(isfinite(velocity)) || any(previous_uv<0) || any(previous_uv>1)){
  if(has_lock)result_lock.write(float4(0),id);
  result.write(current,id);return;
 }
 // Disocclusion, per history texel: a texel is valid history for this pixel
 // unless it held a surface in front of where this pixel's own surface, or the
 // dilated foreground surface, was expected to be in that frame. A fully valid
 // footprint uses the sharp Catmull-Rom history; a partial one resamples only
 // valid texels, so a vanished occluder's color never bleeds in.
 const float dilated_prior=expected_previous_depth.read(uint2(nearest)).r;
 // Camera-only estimates use a tighter color box than exact object motion.
 const bool estimated=has_quality&&quality.read(uint2(nearest)).r>0.25f;
 const float stillness=1-clamp(length(velocity),0.0f,1.0f);
 // A static, exactly tracked pixel that recently held a thin feature keeps
 // its history even where that history is in front of the surface this
 // jitter phase sampled: the feature is still there, merely missed.
 const bool lock_eligible=has_lock&&!estimated&&stillness>0.75f&&reactive_value<0.1f;
 constexpr sampler nearest_sampler(coord::normalized,address::clamp_to_edge,filter::nearest);
 const float prior_lock=lock_eligible?clamp(history_lock.sample(nearest_sampler,previous_uv).r,0.0f,1.0f):0.0f;
 const bool locked=prior_lock>0.5f;
 const float2 history_pixel=previous_uv*float2(c.extent)-0.5f;
 const int2 history_base=int2(floor(history_pixel));
 const float2 history_part=history_pixel-float2(history_base);
 float3 masked=0;float masked_weight=0;bool complete=true;
 for(int y=0;y<2;++y)for(int x=0;x<2;++x){
  const uint2 tap=temporal_tap(history_base+int2(x,y),c.extent);
  const float history_z=history_depth.read(tap).r;
  const bool valid=(locked&&temporal_valid_depth(history_z))||
      temporal_history_visible(history_z,dilated_prior,c.previous_near_plane,c.previous_far_plane,c.reversed)||
      temporal_history_visible(history_z,own_prior,c.previous_near_plane,c.previous_far_plane,c.reversed);
  const float weight=(x?history_part.x:1-history_part.x)*(y?history_part.y:1-history_part.y);
  if(weight<=0)continue;
  complete=complete&&valid;
  if(valid){masked+=temporal_finite(history.read(tap)).rgb*weight;masked_weight+=weight;}
 }
 if(masked_weight<=1.0e-4f){
  if(has_lock)result_lock.write(float4(0),id);
  result.write(current,id);return;
 }
 const float3 history_color=complete?temporal_history(history,linear_sampler,previous_uv,float2(c.extent)):
     masked/masked_weight;
 // A stationary exactly-tracked pixel gets a wider box: jitter changes its
 // 3x3 neighborhood every frame, and re-clipping converged history to that
 // moving box is itself a source of flicker on fine static detail.
 const float gamma=estimated?1.0f:mix(1.25f,2.0f,stillness);
 mean/=9;const float3 deviation=sqrt(max(second/9-mean*mean,0.0f));
 lower=max(lower,mean-gamma*deviation);upper=min(upper,mean+gamma*deviation);
 const float3 unclipped=temporal_ycocg(temporal_compress(history_color*c.current_pre_exposure/c.previous_pre_exposure,gain));
 const float3 center=(lower+upper)*0.5f,extent=max((upper-lower)*0.5f,float3(1.0e-6f)),delta=unclipped-center;
 const float largest=max(max(abs(delta.x)/extent.x,abs(delta.y)/extent.y),abs(delta.z)/extent.z);
 float3 previous=center+delta/max(1.0f,largest);
 // Locks only ever protect static, exactly tracked, opaque history whose
 // whole footprint is valid (directly, or through an existing lock).
 const bool trusted=lock_eligible&&complete;
 const float lock=trusted?max(prior_lock*kLockDecay,thin?1.0f:0.0f):0.0f;
 if(has_lock)result_lock.write(float4(lock),id);
 // A live lock fully protects history from clipping; its value is only the
 // remaining lifetime (decaying per frame unless the ridge is seen again).
 if(lock>0.5f){
  previous=unclipped;
  // Protected history is a real value, not a box corner: let it bound the
  // HDR expansion too, or a missed feature would be darkened on this frame.
  brightest=max(brightest,temporal_luma(history_color*c.current_pre_exposure/c.previous_pre_exposure));
 }
 float weight=c.history_weight*(1-clamp(reactive_value,0.0f,1.0f));
 weight*=mix(1.0f,0.8f,clamp(length(velocity)/8,0.0f,1.0f));
 result.write(temporal_finite(float4(temporal_expand(temporal_rgb(mix(filtered,previous,weight)),gain,brightest),current.a)),id);
}

kernel void liberty_temporal_ui_over(texture2d<float,access::read> scene [[texture(0)]],
 texture2d<float,access::read> overlay [[texture(1)]],texture2d<float,access::write> result [[texture(2)]],
 uint2 id [[thread_position_in_grid]]) {
 if(id.x>=result.get_width() || id.y>=result.get_height())return;
 float4 ui=temporal_finite(overlay.read(id));ui.a=clamp(ui.a,0.0f,1.0f);
 result.write(ui+temporal_finite(scene.read(id))*(1-ui.a),id);
}

kernel void liberty_temporal_ui_over_inplace(texture2d<float,access::read_write> image [[texture(0)]],
 texture2d<float,access::read> overlay [[texture(1)]],uint2 id [[thread_position_in_grid]]) {
 if(id.x>=image.get_width() || id.y>=image.get_height())return;
 float4 ui=temporal_finite(overlay.read(id));ui.a=clamp(ui.a,0.0f,1.0f);
 image.write(ui+temporal_finite(image.read(id))*(1-ui.a),id);
}

kernel void liberty_temporal_export_depth(depth2d<float,access::read> input [[texture(0)]],
 texture2d<float,access::write> output [[texture(1)]],uint2 id [[thread_position_in_grid]]) {
 if(id.x>=output.get_width()||id.y>=output.get_height())return;
 output.write(float4(input.read(id)),id);
}
kernel void liberty_temporal_copy_color(texture2d<float> input [[texture(0)]],
 texture2d<float,access::write> output [[texture(1)]],constant float2& offset [[buffer(0)]],uint2 id [[thread_position_in_grid]]) {
 if(id.x>=output.get_width()||id.y>=output.get_height())return;
 constexpr sampler s(coord::normalized,address::clamp_to_edge,filter::linear);
 float2 uv=(float2(id)+0.5f)/float2(output.get_width(),output.get_height())+offset/float2(input.get_width(),input.get_height());
 output.write(temporal_finite(input.sample(s,uv)),id);
}
kernel void liberty_temporal_affine_ui(texture2d<float> scene [[texture(0)]],texture2d<float> add [[texture(1)]],
 texture2d<float> transmit [[texture(2)]],texture2d<float,access::write> output [[texture(3)]],uint2 id [[thread_position_in_grid]]) {
 if(id.x>=output.get_width()||id.y>=output.get_height())return;
 constexpr sampler s(coord::normalized,address::clamp_to_edge,filter::linear);
 float2 uv=(float2(id)+0.5f)/float2(output.get_width(),output.get_height());
 output.write(temporal_finite(float4(scene.sample(s,uv).rgb*transmit.sample(s,uv).rgb+add.sample(s,uv).rgb,1)),id);
}

kernel void liberty_temporal_affine_ui_inplace(texture2d<float,access::read_write> image [[texture(0)]],
 texture2d<float> add [[texture(1)]],texture2d<float> transmit [[texture(2)]],uint2 id [[thread_position_in_grid]]) {
 if(id.x>=image.get_width()||id.y>=image.get_height())return;
 constexpr sampler s(coord::normalized,address::clamp_to_edge,filter::linear);
 float2 uv=(float2(id)+0.5f)/float2(image.get_width(),image.get_height());
 image.write(temporal_finite(float4(image.read(id).rgb*transmit.sample(s,uv).rgb+add.sample(s,uv).rgb,1)),id);
}

#include "temporal_exposure.metal"
#include "temporal_motion_coverage.metal"
