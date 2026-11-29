// Modern sun lighting for GTA IV's deferred sun pass (deferred_lighting_ps0).
// The spatial filters also run when the renderer presents without TAA:
//  - liberty_sun_visibility: crisp sun shadows. A 3x3-texel tent on the
//    title's warped sun map, compared per texel against the receiver plane:
//    anisotropic integration along a screen pixel's projected long axis keeps
//    grazing edges stable and close silhouettes crisp. Plus a deterministic contact-shadow march for
//    detail the map cannot hold.
//  - liberty_sun_gtao: full-resolution GTAO with fixed angular slices, so it
//    is deterministic (no noise) and needs no blur: crisp like the art style.
//  - liberty_sun_resolve: the final RG16F mask (x = sun visibility including
//    contact shadows, micro-shadowing and the distance fade, y = ambient
//    occlusion), read by the stock pass through tools/metal/shader_archive.py's
//    sun-lighting transform.
//
// Reconstruction matches deferred_lighting_vs0/ps0 exactly:
//   ndc   = (2u - 1, 1 - 2v)
//   ray   = V2 - ndc.x * P.x * V0 - ndc.y * P.y * V1     (V = gViewInverse rows)
//   dist  = 1 / (depth * P.z + P.w)                        (P = gDeferredProjParams)
//   world = V3 + ray * dist.
// The title's sun map (SHADOW_MAP_DIR_ALIAS) stores z = 0.5 * c57.w * s.z with
// s = world * gShadowMatrix; texel uv = (0.5 + 0.5 px / (m + 2), 0.5 - 0.5 py / (m + 2))
// for p = s.xy * c57.z and m = max(|p|); a receiver is lit when stored >= its z.

struct LibertySunLightingConstants {
  float4 view_inverse[4];
  float4 projection;      // gDeferredProjParams
  float4 shadow_matrix[4];
  float4 shadow_params;   // gShadowParam0123
  float4 light_direction; // gDirectionalLight (travel direction)
  float2 screen_size;
  float2 shadow_size;
  uint shadow_anisotropy;
  float contact_length;   // metres; zero disables contact shadows
  float ao_radius;        // metres; zero disables GTAO
  float ao_strength;
  float fade_start;       // metres from the camera
  float fade_end;
  uint frame;
  uint flags;             // bit 0: camera forward is -gViewInverse[2]
  uint reserved[4];
};

// Signed distance along gViewInverse[2]; its sign is the camera's forward sign.
inline float liberty_view_distance(float depth, constant LibertySunLightingConstants& c) {
  const float denominator = depth * c.projection.z + c.projection.w;
  return 1.0f / (abs(denominator) > 1.0e-6f ? denominator : 1.0e-6f);
}

inline float liberty_forward_sign(constant LibertySunLightingConstants& c) {
  return (c.flags & 1u) ? -1.0f : 1.0f;
}

// View space here is (gViewInverse[0], gViewInverse[1], forward) with z the
// positive distance in front of the camera.
inline float liberty_view_depth(float depth, constant LibertySunLightingConstants& c) {
  return liberty_view_distance(depth, c) * liberty_forward_sign(c);
}

inline float2 liberty_ndc(float2 uv) { return float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f); }

inline float3 liberty_view_position(float2 uv, float depth, constant LibertySunLightingConstants& c) {
  const float2 ndc = liberty_ndc(uv);
  const float d = liberty_view_distance(depth, c);
  return float3(-ndc.x * c.projection.x * d, -ndc.y * c.projection.y * d, d * liberty_forward_sign(c));
}

// View-space direction through uv, scaled to z = 1.
inline float3 liberty_view_ray(float2 uv, constant LibertySunLightingConstants& c) {
  const float2 ndc = liberty_ndc(uv);
  const float s = liberty_forward_sign(c);
  return float3(-ndc.x * c.projection.x * s, -ndc.y * c.projection.y * s, 1.0f);
}

inline float2 liberty_view_to_uv(float3 view, constant LibertySunLightingConstants& c) {
  const float d = view.z * liberty_forward_sign(c);
  const float2 ndc = float2(-view.x / (d * c.projection.x), -view.y / (d * c.projection.y));
  return float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
}

inline float3 liberty_view_to_world_direction(float3 v, constant LibertySunLightingConstants& c) {
  return v.x * c.view_inverse[0].xyz + v.y * c.view_inverse[1].xyz +
         v.z * liberty_forward_sign(c) * c.view_inverse[2].xyz;
}

inline float3 liberty_world_to_view_direction(float3 w, constant LibertySunLightingConstants& c) {
  return float3(dot(w, c.view_inverse[0].xyz), dot(w, c.view_inverse[1].xyz),
                liberty_forward_sign(c) * dot(w, c.view_inverse[2].xyz));
}

inline float3 liberty_view_at(texture2d<float> depth, int2 p, constant LibertySunLightingConstants& c) {
  const int2 limit = int2(depth.get_width(), depth.get_height()) - 1;
  p = clamp(p, int2(0), limit);
  return liberty_view_position((float2(p) + 0.5f) / float2(limit + 1), depth.read(uint2(p)).x, c);
}

// View-space normal from depth, choosing the smaller neighbour difference on
// each axis so silhouettes do not smear.
inline float3 liberty_view_normal(texture2d<float> depth, int2 pixel, float3 center,
                                  constant LibertySunLightingConstants& c,
                                  thread float3& dx, thread float3& dy) {
  const float3 r = liberty_view_at(depth, pixel + int2(1, 0), c) - center;
  const float3 l = center - liberty_view_at(depth, pixel - int2(1, 0), c);
  const float3 d = liberty_view_at(depth, pixel + int2(0, 1), c) - center;
  const float3 u = center - liberty_view_at(depth, pixel - int2(0, 1), c);
  dx = pixel.x == 0 || (pixel.x + 1 < int(depth.get_width()) && abs(r.z) < abs(l.z)) ? r : l;
  dy = pixel.y == 0 || (pixel.y + 1 < int(depth.get_height()) && abs(d.z) < abs(u.z)) ? d : u;
  float3 n = normalize(cross(dy, dx));
  if (dot(n, center) > 0.0f) n = -n;  // face the camera
  return n;
}

inline float3 liberty_view_normal(texture2d<float> depth, int2 pixel, float3 center,
                                  constant LibertySunLightingConstants& c) {
  float3 dx, dy;
  return liberty_view_normal(depth, pixel, center, c, dx, dy);
}

// --- Sun shadow map helpers ---------------------------------------------------
inline float3 liberty_to_shadow(float3 p, constant LibertySunLightingConstants& c) {
  return p.x * c.shadow_matrix[0].xyz + p.y * c.shadow_matrix[1].xyz + p.z * c.shadow_matrix[2].xyz +
         c.shadow_matrix[3].xyz;
}

inline float3 liberty_shadow_direction(float3 d, constant LibertySunLightingConstants& c) {
  return d.x * c.shadow_matrix[0].xyz + d.y * c.shadow_matrix[1].xyz + d.z * c.shadow_matrix[2].xyz;
}

inline float2 liberty_shadow_uv(float2 s, constant LibertySunLightingConstants& c) {
  const float2 p = s * c.shadow_params.z;
  const float m = max(abs(p.x), abs(p.y));
  return float2(0.5f + 0.5f * p.x / (m + 2.0f), 0.5f - 0.5f * p.y / (m + 2.0f));
}

// --- GTAO (Jimenez et al. 2016, XeGTAO structure), full resolution ------------
fragment float liberty_sun_gtao(float4 position [[position]],
    texture2d<float> depth [[texture(0)]],
    constant LibertySunLightingConstants& c [[buffer(0)]]) {
  if (c.ao_radius <= 0.0f) return 1.0f;
  const uint2 size = uint2(depth.get_width(), depth.get_height());
  const int2 pixel = int2(min(uint2(position.xy), size - 1));
  const float2 uv = (float2(pixel) + 0.5f) / float2(size);
  const float raw = depth.read(uint2(pixel)).x;
  const float3 v = liberty_view_position(uv, raw, c);
  if (!(v.z > 0.05f) || v.z > c.fade_end) return 1.0f;
  const float3 n = liberty_view_normal(depth, pixel, v, c);
  const float3 view_dir = normalize(-v);
  const float pixels_per_unit = 0.5f * float(size.y) / (abs(c.projection.y) * v.z);
  const float radius_px = clamp(c.ao_radius * pixels_per_unit, 3.0f, 0.06f * float(size.y));
  // Fixed directions remove screen-door noise with MSAA. Offset the radial
  // samples per slice to avoid six coincident sampling rings.
  const int kSlices = 6, kSteps = 5;
  float visibility = 0.0f, open_visibility = 0.0f;
  for (int slice = 0; slice < kSlices; ++slice) {
    const float phi = (float(slice) + 0.5f) * M_PI_F / float(kSlices);
    const float2 dir2 = float2(cos(phi), sin(phi));
    // View-space direction of +dir2 on screen at this depth (sign-safe).
    const float3 dir3 = normalize(liberty_view_position(uv + dir2 / float2(size), raw, c) - v);
    const float3 ortho = dir3 - dot(dir3, view_dir) * view_dir;
    const float3 axis = normalize(cross(ortho, view_dir));
    const float3 projected = n - axis * dot(n, axis);
    const float projected_length = max(length(projected), 1.0e-4f);
    const float cos_n = clamp(dot(projected, view_dir) / projected_length, -1.0f, 1.0f);
    const float sign_n = dot(ortho, projected) < 0.0f ? -1.0f : 1.0f;
    const float angle_n = sign_n * acos(cos_n);
    // XeGTAO: fall off toward the hemisphere horizon, not toward -1.
    const float low0 = cos(angle_n + M_PI_2_F), low1 = cos(angle_n - M_PI_2_F);
    float horizon[2];
    for (int side = 0; side < 2; ++side) {
      const float s = side == 0 ? 1.0f : -1.0f;
      const float low = side == 0 ? low0 : low1;
      float best = low;
      for (int step = 0; step < kSteps; ++step) {
        const float t = (float(step) + 0.5f + 0.2f * float(slice % 3)) / float(kSteps);
        const float2 offset = s * dir2 * max(radius_px * t * t, float(step) + 1.0f);
        const int2 sample_pixel = clamp(pixel + int2(round(offset)), int2(0), int2(size) - 1);
        const float3 sv = liberty_view_position((float2(sample_pixel) + 0.5f) / float2(size),
                                                depth.read(uint2(sample_pixel)).x, c);
        const float3 delta = sv - v;
        const float dist = length(delta);
        // Suppress self-occlusion from rounded offsets and quantized depth on flat receivers.
        const float clearance = smoothstep(0.001f, 0.009f, dot(delta, n));
        const float falloff = clearance * (1.0f - smoothstep(0.15f, 1.0f, dist / c.ao_radius));
        best = max(best, mix(low, dot(delta / max(dist, 1.0e-4f), view_dir), falloff));
      }
      horizon[side] = acos(clamp(best, -1.0f, 1.0f));
    }
    const float h0 = angle_n + max(-horizon[1] - angle_n, -M_PI_2_F);
    const float h1 = angle_n + min(horizon[0] - angle_n, M_PI_2_F);
    const float arc = 0.25f * (-cos(2.0f * h0 - angle_n) + cos_n + 2.0f * h0 * sin(angle_n)) +
                      0.25f * (-cos(2.0f * h1 - angle_n) + cos_n + 2.0f * h1 * sin(angle_n));
    visibility += projected_length * arc;
    // Integrate the unobstructed slice with the same directions. This keeps
    // a tilted, open plane at unit visibility even with finite angular sampling.
    open_visibility += projected_length * (cos_n + angle_n * sin(angle_n));
  }
  return pow(saturate(visibility / max(open_visibility, 1.0e-5f)), max(c.ao_strength, 0.0f));
}

// Compare each gathered depth at its own receiver-plane position before filtering.
inline float liberty_shadow_tent(texture2d<float> shadow, float2 sample_texel, float sample_depth,
                                 float2 gradient, float2 inv_size) {
  constexpr sampler point_sampler(coord::normalized, filter::nearest, address::clamp_to_edge);
  const float2 base = floor(sample_texel);
  const float2 f = sample_texel - base;
  float lit = 0.0f, total = 0.0f;
  for (int gy = 0; gy < 2; ++gy) {
    for (int gx = 0; gx < 2; ++gx) {
      const float2 o = float2(gx * 2 - 1, gy * 2 - 1);  // offset of the gather's (i0, j0) texel
      const float4 stored = shadow.gather(point_sampler, (base + o + 1.0f) * inv_size);
      // Metal gather order: x = (i0, j1), y = (i1, j1), z = (i1, j0), w = (i0, j0).
      const float4 dx = float4(o.x, o.x + 1.0f, o.x + 1.0f, o.x) - f.x;
      const float4 dy = float4(o.y + 1.0f, o.y + 1.0f, o.y, o.y) - f.y;
      const float4 plane = sample_depth + (dx * gradient.x + dy * gradient.y);
      const float4 weight = saturate(1.0f - abs(dx) * (1.0f / 1.5f)) * saturate(1.0f - abs(dy) * (1.0f / 1.5f));
      lit += dot(select(float4(0.0f), weight, stored >= plane), float4(1.0f));
      total += dot(weight, float4(1.0f));
    }
  }
  return lit / total;
}

// The excess variance along the principal axis of the projected screen pixel
// determines how far to extend the ordinary shadow tent. All lengths are in
// physical shadow texels. Sub-texel and round footprints use the original tent.
inline float liberty_shadow_pcf(texture2d<float> shadow, float2 texel, float receiver, float2 gradient,
                                float2 inv_size, float2 dx, float2 dy, uint max_samples) {
  const float2 u = float2(dx.x, dy.x), v = float2(dx.y, dy.y);
  const float diagonal = dot(u, u) - dot(v, v);
  const float cross_term = 2.0f * dot(u, v);
  const float spread_squared = length(float2(diagonal, cross_term));
  if (max_samples <= 1 || !(spread_squared > 4.0f) || !isfinite(spread_squared))
    return liberty_shadow_tent(shadow, texel, receiver, gradient, inv_size);

  // Choose the longer of the two equivalent eigenvector constructions.
  const float2 axis = normalize(diagonal >= 0.0f ? float2(spread_squared + diagonal, cross_term)
                                                 : float2(cross_term, spread_squared - diagonal));
  const float span = min(sqrt(spread_squared), 2.0f * float(max_samples));
  const float radius = 0.5f * span * smoothstep(2.0f, 4.0f, span);
  if (radius < 0.001f) return liberty_shadow_tent(shadow, texel, receiver, gradient, inv_size);
  float visibility = 0.0f;
  // Symmetric tap pairs make the result independent of the eigenvector sign.
  // A partial outer interval enters with zero weight as the footprint grows.
  for (uint i = 0; i < uint(ceil(radius * 0.5f)); ++i) {
    const float start = 2.0f * float(i);
    const float width = min(2.0f, radius - start);
    const float2 offset = axis * (start + 0.5f * width);
    const float dz = dot(offset, gradient);
    visibility += width * (liberty_shadow_tent(shadow, texel - offset, receiver - dz, gradient, inv_size) +
                           liberty_shadow_tent(shadow, texel + offset, receiver + dz, gradient, inv_size));
  }
  return visibility / (2.0f * radius);
}

// --- Sun visibility (full resolution) -----------------------------------------
// Output: x = shadow-map visibility, y = unused, z = contact shadow, w = 1 for
// valid receivers.
fragment float4 liberty_sun_visibility(float4 position [[position]],
    texture2d<float> depth [[texture(0)]],
    texture2d<float> shadow [[texture(1)]],
    constant LibertySunLightingConstants& c [[buffer(0)]]) {
  constexpr sampler point_sampler(coord::normalized, filter::nearest, address::clamp_to_edge);
  const uint2 size = uint2(depth.get_width(), depth.get_height());
  const int2 pixel = int2(min(uint2(position.xy), size - 1));
  const float2 uv = (float2(pixel) + 0.5f) / float2(size);
  const float3 v = liberty_view_position(uv, depth.read(uint2(pixel)).x, c);
  if (!(v.z > 0.05f) || v.z > c.fade_end || c.shadow_size.x <= 0.0f) return float4(1.0f, 0.0f, 1.0f, 0.0f);

  float3 view_dx, view_dy;
  const float3 n_view = liberty_view_normal(depth, pixel, v, c, view_dx, view_dy);
  const float3 n_world = liberty_view_to_world_direction(n_view, c);
  const float3 to_sun = normalize(-c.light_direction.xyz);
  const float3 world = c.view_inverse[3].xyz + liberty_view_to_world_direction(v, c);
  const float n_dot_l = saturate(dot(n_world, to_sun));

  // Local warp Jacobian: metres in shadow space per shadow-map uv.
  const float3 s0 = liberty_to_shadow(world, c);
  const float2 uv0 = liberty_shadow_uv(s0.xy, c);
  const float kStep = 0.05f;
  const float2 du_dsx = (liberty_shadow_uv(s0.xy + float2(kStep, 0.0f), c) - uv0) / kStep;
  const float2 du_dsy = (liberty_shadow_uv(s0.xy + float2(0.0f, kStep), c) - uv0) / kStep;
  const float determinant = du_dsx.x * du_dsy.y - du_dsy.x * du_dsx.y;
  if (abs(determinant) < 1.0e-12f) return float4(1.0f, 0.0f, 1.0f, 1.0f);
  // Inverse Jacobian columns: d(s.xy)/du and d(s.xy)/dv.
  const float2 ds_du = float2(du_dsy.y, -du_dsx.y) / determinant;
  const float2 ds_dv = float2(-du_dsy.x, du_dsx.x) / determinant;
  const float texel_metres = sqrt(abs(1.0f / determinant)) / c.shadow_size.x;

  // Normal offset grows as the surface turns edge-on to the sun (normal-offset
  // shadows), then receiver-plane depth bias for the kernel taps. Without the
  // growth, building sides, railings and ped silhouettes show streaky acne.
  const float3 offset_world = world + n_world * (texel_metres * (0.5f + 2.0f * (1.0f - n_dot_l)));
  const float3 s = liberty_to_shadow(offset_world, c);
  const float2 center = liberty_shadow_uv(s.xy, c);
  if (any(center <= 0.0f) || any(center >= 1.0f)) return float4(1.0f, 0.0f, 1.0f, 1.0f);
  const float depth_scale = 0.5f * c.shadow_params.w;  // stored units per shadow-space metre
  const float receiver = depth_scale * s.z;
  const float3 n_shadow = liberty_shadow_direction(n_world, c);
  const float n_z = abs(n_shadow.z) < 0.04f ? (n_shadow.z < 0.0f ? -0.04f : 0.04f) : n_shadow.z;
  const float2 dz_ds = clamp(-n_shadow.xy / n_z, float2(-24.0f), float2(24.0f));
  const float2 dstored_duv = depth_scale * float2(dot(dz_ds, ds_du), dot(dz_ds, ds_dv));
  const float bias = abs(depth_scale) * (0.03f + 0.35f * texel_metres);

  const float2 inv_size = 1.0f / c.shadow_size;
  const float3 shadow_dx = liberty_shadow_direction(liberty_view_to_world_direction(view_dx, c), c);
  const float3 shadow_dy = liberty_shadow_direction(liberty_view_to_world_direction(view_dy, c), c);
  const float2 texel_dx = (du_dsx * shadow_dx.x + du_dsy * shadow_dx.y) * c.shadow_size;
  const float2 texel_dy = (du_dsx * shadow_dy.x + du_dsy * shadow_dy.y) * c.shadow_size;
  const float visibility = liberty_shadow_pcf(shadow, center * c.shadow_size - 0.5f, receiver - bias,
      dstored_duv * inv_size, inv_size, texel_dx, texel_dy, c.shadow_anisotropy);

  // Deterministic screen-space contact shadows toward the sun. Like Bend
  // Studio's screen-space shadows, the march advances about one pixel per step
  // so thin features are never skipped, and an occluder must cover two
  // consecutive steps (alpha-tested foliage edges and single-pixel depth
  // spikes do not cast). An occluder must also stand in front of the
  // receiver's tangent plane: curved surfaces such as car paint fall away
  // behind that plane and never shadow themselves. Nearer occluders shadow
  // more strongly.
  float contact = 1.0f;
  if (c.contact_length > 0.0f && visibility > 0.0f && v.z < 60.0f) {
    const float3 l_view = normalize(liberty_world_to_view_direction(to_sun, c));
    const float length_metres = c.contact_length * (1.0f + v.z * 0.01f);
    const float3 start = v + n_view * (0.004f * v.z);
    float3 finish = start + l_view * length_metres;
    if (finish.z < 0.06f) finish = start + l_view * (length_metres * (start.z - 0.06f) / max(start.z - finish.z, 1.0e-4f));
    const float2 start_px = liberty_view_to_uv(start, c) * float2(size);
    const float2 finish_px = liberty_view_to_uv(finish, c) * float2(size);
    const int steps = clamp(int(ceil(length(finish_px - start_px))), 2, 48);
    // Crisp: a ray blocked on two consecutive steps is fully shadowed.
    bool previous_hit = false, blocked = false;
    for (int step = 1; step <= steps && !blocked; ++step) {
      const float t = float(step) / float(steps);
      const float3 ray = mix(start, finish, t);
      const float2 ray_uv = liberty_view_to_uv(ray, c);
      if (any(ray_uv <= 0.0f) || any(ray_uv >= 1.0f)) break;
      const float scene = liberty_view_depth(depth.sample(point_sampler, ray_uv).x, c);
      const float delta = ray.z - scene;
      const float3 view_ray = liberty_view_ray(ray_uv, c);
      const float facing = dot(n_view, view_ray);
      const float plane = abs(facing) > 1.0e-3f ? dot(n_view, v) / facing : scene + 1.0e6f;
      const bool hit = delta > 0.01f + 0.002f * ray.z && delta < 0.1f + 0.01f * ray.z &&
                       plane - scene > 0.01f + 0.003f * scene;
      blocked = hit && previous_hit;
      previous_hit = hit;
    }
    const float occlusion = blocked ? 1.0f : 0.0f;
    contact = 1.0f - occlusion * saturate((60.0f - v.z) / 20.0f);
  }
  return float4(visibility, 0.0f, contact, 1.0f);
}

// --- Final mask ----------------------------------------------------------------
// x = visibility * contact * micro-shadowing * distance fade, y = upsampled AO. Micro-shadowing (Uncharted 4, Chan 2018) lets strong
// ambient occlusion also attenuate grazing direct light, which grounds cars
// and wall bases in sunlight: saturate(|N.L| + 2 AO^2 - 1).
fragment float2 liberty_sun_resolve(float4 position [[position]],
    texture2d<float> depth [[texture(0)]],
    texture2d<float> source [[texture(1)]],
    texture2d<float> ao [[texture(2)]],
    constant LibertySunLightingConstants& c [[buffer(0)]]) {
  const uint2 size = uint2(depth.get_width(), depth.get_height());
  const int2 pixel = int2(min(uint2(position.xy), size - 1));
  const float2 uv = (float2(pixel) + 0.5f) / float2(size);
  const float z = liberty_view_depth(depth.read(uint2(pixel)).x, c);
  if (!(z > 0.05f)) return float2(1.0f, 1.0f);

  const float4 sun = source.read(uint2(pixel));
  const float contact = sun.z;
  const float occlusion = c.ao_radius > 0.0f ? ao.read(uint2(pixel)).x : 1.0f;
  float micro = 1.0f;
  if (c.ao_radius > 0.0f && occlusion < 0.999f) {
    const float3 v = liberty_view_position(uv, depth.read(uint2(pixel)).x, c);
    const float3 n = liberty_view_to_world_direction(liberty_view_normal(depth, pixel, v, c), c);
    const float n_dot_l = abs(dot(n, normalize(-c.light_direction.xyz)));
    micro = saturate(n_dot_l + 2.0f * occlusion * occlusion - 1.0f);
  }
  const float fade = 1.0f - smoothstep(c.fade_start, c.fade_end, z);
  return float2(mix(1.0f, saturate(sun.x) * contact * micro, fade), occlusion);
}
