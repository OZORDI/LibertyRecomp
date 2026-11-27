// Explicit native postfx reductions recovered from sub_822CFC00. The caller
// supplies the produced image, not a placeholder with matching placement bits.
inline float4 pack_resolve_color(float4 color, constant CopyDepthConstants& c) {
  int exponent=int((c.flags>>8u)&31u)-int((c.flags>>8u)&32u);
  // All signed-six-bit exponents are normal IEEE-754 powers of two. Fast exp2
  // is approximate even at -1 and changes UNORM/FP16 rounding on the M1 Pro.
  color*=as_type<float>(uint(127+exponent)<<23u);
  if(c.flags&1u)
    color=select(clamp(color,float4(-65504.0f),float4(65504.0f)),float4(0),isnan(color));
  return color;
}
fragment float4 liberty_postfx_downsample_2x2(float4 position [[position]],
    texture2d<float> source [[texture(0)]],
    constant CopyDepthConstants& c [[buffer(0)]]) {
  uint2 p=uint2(c.source_origin)+(uint2(position.xy)-uint2(c.destination_origin))*2u;
  float4 color;
  if(c.sample_select<=3u)
    color=source.read(p+uint2((c.sample_select>>1u)&1u,c.sample_select&1u));
  else if(c.sample_select==4u)
    color=(source.read(p)+source.read(p+uint2(0,1)))*0.5f;
  else if(c.sample_select==5u)
    color=(source.read(p+uint2(1,0))+source.read(p+uint2(1,1)))*0.5f;
  else
    color=(source.read(p)+source.read(p+uint2(0,1))+
           source.read(p+uint2(1,0))+source.read(p+uint2(1,1)))*0.25f;
  return pack_resolve_color(color,c);
}

// A physical-resolution override changes sample footprints, not the logical
// crop. Integrate the covered physical texels without stretching an odd edge.
inline float4 postfx_filter_region(texture2d<float> source,float2 lo,float2 hi) {
  int2 limit=int2(source.get_width(),source.get_height())-1;
  int2 first=clamp(int2(floor(lo)),int2(0),limit);
  int2 last=clamp(int2(ceil(hi))-1,int2(0),limit);
  float4 sum=0;float weight_sum=0;
  for(int y=first.y;y<=last.y;++y) {
    float wy=max(0.0f,min(hi.y,float(y+1))-max(lo.y,float(y)));
    for(int x=first.x;x<=last.x;++x) {
      float wx=max(0.0f,min(hi.x,float(x+1))-max(lo.x,float(x)));
      float weight=wx*wy;
      sum+=source.read(uint2(x,y))*weight;weight_sum+=weight;
    }
  }
  return weight_sum>0?sum/weight_sum:
      source.read(uint2(clamp(int2(floor((lo+hi)*0.5f)),int2(0),limit)));
}
fragment float4 liberty_postfx_downsample_scaled(float4 position [[position]],
    texture2d<float> source [[texture(0)]],
    constant CopyDepthConstants& c [[buffer(0)]]) {
  float2 relative=float2(uint2(position.xy)-uint2(c.destination_origin));
  float2 scale=float2(c.source_extent)/float2(c.destination_extent);
  float2 lo=float2(c.source_origin)+relative*scale;
  float2 sample_extent=scale*0.5f;
  float4 color=0;uint count=0;
  for(uint index=0;index<4;++index) {
    bool selected=c.sample_select<=3u?index==c.sample_select:
        c.sample_select==4u?index<2u:c.sample_select==5u?index>=2u:true;
    if(!selected)continue;
    float2 sample_lo=lo+float2((index>>1u)&1u,index&1u)*sample_extent;
    color+=postfx_filter_region(source,sample_lo,sample_lo+sample_extent);++count;
  }
  return pack_resolve_color(color/float(count),c);
}
