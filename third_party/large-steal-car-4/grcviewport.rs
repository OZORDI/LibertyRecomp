//! RAGE's viewport (`grcViewport`): what the renderer draws a view through. Its owner sets its world and camera
//! matrices, its projection (a perspective one from a field of view, an orthographic one from four edges, or a matrix
//! given), its window on the render target and whether it draws mirrored; the viewport works out from those the
//! matrices the shaders take and its six clip planes.
//!
//! A [`GrcViewport`] is a plain value (the draw list's set-viewport command copies it whole). The matrices are rows in
//! GTA space: a point is a row times the matrix. The maths is plain single precision; where the exe fuses a
//! multiply-add (the matrix product, the projection's sums) it is fused here in the same order. The tangent is the
//! CRT's (0x82A02158, a double on a float).
//!
//! `renderready::grcviewporthost` is the test adapter: it lays a viewport out as the game keeps it, runs the
//! functions here and stores what they changed.
//!
//! Ports: 0x828BDDF0, 0x828BDAD8, 0x828BD1D8, 0x828BD770, 0x828BD310, 0x822707F8, 0x821ED2F0, 0x828BE238,
//! 0x828BE5A0, 0x821499C8 (a viewport copied whole: `Clone`)
//!
//! The viewport's other functions (the world setters 0x828BD250 / 0x828C2130 / 0x828C2118, the flip byte 0x828BD248)
//! are still the exe's over [`GrcViewports`] below, as before; the rest of `grcViewport` is not here yet.

use crate::viewports::ScreenShare;

/// Four floats: a matrix row, a plane (x, y, z and its offset).
pub type Vec4 = [f32; 4];
/// A matrix as four rows.
pub type Mat4 = [Vec4; 4];

const IDENTITY: Mat4 = [[1.0, 0.0, 0.0, 0.0], [0.0, 1.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0], [0.0, 0.0, 0.0, 1.0]];

/// Half a degree in radians: what the field of view is multiplied by before its tangent (the exe's 0x82018970).
const HALF_DEGREE: f32 = std::f32::consts::PI / 360.0;

/// The empty viewport's field of view (degrees) and depth range (0x82073D04, 1.0, 0x820BED28).
const DEFAULT_FOV: f32 = 60.0;
const DEFAULT_NEAR: f32 = 1.0;
const DEFAULT_FAR: f32 = 1000.0;

/// A viewport's window on its render target: its area as shares of the target (main's `viewports::ScreenShare`,
/// render-821's ruling) and its depth range. The two are kept together because every reader takes both: the window
/// set (0x828BE238), the drawn and the requested window, the screen matrix's depth row.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct WindowFractions {
    pub area: ScreenShare,
    pub depth: DepthRange,
}

/// A depth range, near to far (0 to 1 for the whole). One owner for the viewport's window and the web draw's
/// (draft-recomp2's webdraw `DepthRange` takes this one).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DepthRange {
    pub near: f32,
    pub far: f32,
}

impl WindowFractions {
    /// The whole target, depth 0 to 1.
    pub const WHOLE: WindowFractions = WindowFractions {
        area: ScreenShare { x: 0.0, y: 0.0, width: 1.0, height: 1.0 },
        depth: DepthRange { near: 0.0, far: 1.0 },
    };
}

/// An orthographic projection's edges.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Edges {
    pub left: f32,
    pub right: f32,
    pub bottom: f32,
    pub top: f32,
}

/// A viewport's six clip planes in the world, each facing in (a point inside has a plane value of 0 or more) and of
/// unit length: near, left, right, far, top, bottom.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct ClipPlanes {
    pub near: Vec4,
    pub left: Vec4,
    pub right: Vec4,
    pub far: Vec4,
    pub top: Vec4,
    pub bottom: Vec4,
}

/// A viewport.
#[derive(Clone, Debug, PartialEq)]
pub struct GrcViewport {
    /// The world matrix its owner sets (what the drawn objects are placed by), and the camera's (right, up, back, the
    /// position).
    pub world: Mat4,
    pub camera: Mat4,
    /// Its projection matrix, and whether it is a perspective one.
    pub projection: Mat4,
    pub perspective: bool,
    /// The field of view (degrees) a perspective projection is made from, the aspect (0: the window's), the depth
    /// range, the scales and offsets its x and y are taken by (a sub-window of the view: 1 and 0 for the whole), and
    /// an orthographic one's edges.
    pub fov: f32,
    pub aspect: f32,
    pub near: f32,
    pub far: f32,
    pub scale: [f32; 2],
    pub offset: [f32; 2],
    pub edges: Edges,
    /// The tangents of half the view's height and width, kept as the perspective projection works them out.
    pub tan_half_height: f32,
    pub tan_half_width: f32,
    /// Its window on the render target as drawn (clipped to the target), the window as its owner asked for it
    /// (which may reach past the target; its aspect is taken from this one), and the target's size in pixels.
    pub window: WindowFractions,
    pub requested_window: WindowFractions,
    pub target: (i32, i32),
    /// It draws mirrored (a reflection's): its depth runs from near (1) to far (0) and its draws cull the other way.
    pub flip: bool,
    /// Worked out: the world and camera matrices as drawn with (their axes' w 0, their position's 1), the view (the
    /// camera's inverse), world x view, world x view x projection, the projection space to the target's pixels, and
    /// the world to them.
    pub draw_world: Mat4,
    pub draw_camera: Mat4,
    pub view: Mat4,
    pub world_view: Mat4,
    pub world_view_projection: Mat4,
    pub screen: Mat4,
    pub world_to_screen: Mat4,
    /// Worked out: its clip planes.
    pub planes: ClipPlanes,
}

impl Default for GrcViewport {
    /// The empty viewport, with the field values the exe's empty viewport (0x828BE650, not ported here) gives it:
    /// every matrix the identity (the world's and the camera's position rows all 0), a 60 degree perspective view
    /// from 1 to 1000 m with the window's aspect, the whole target as its window with depth 0 to 1, the scales 1 and
    /// the offsets 0, not mirrored.
    fn default() -> Self {
        let no_position = [[1.0, 0.0, 0.0, 0.0], [0.0, 1.0, 0.0, 0.0], [0.0, 0.0, 1.0, 0.0], [0.0, 0.0, 0.0, 0.0]];
        GrcViewport {
            world: no_position,
            camera: no_position,
            projection: [[0.0; 4]; 4],
            perspective: true,
            fov: DEFAULT_FOV,
            aspect: 0.0,
            near: DEFAULT_NEAR,
            far: DEFAULT_FAR,
            scale: [1.0, 1.0],
            offset: [0.0, 0.0],
            edges: Edges::default(),
            tan_half_height: 0.0,
            tan_half_width: 0.0,
            window: WindowFractions::WHOLE,
            requested_window: WindowFractions::WHOLE,
            target: (0, 0),
            flip: false,
            draw_world: IDENTITY,
            draw_camera: IDENTITY,
            view: IDENTITY,
            world_view: [[0.0; 4]; 4],
            world_view_projection: [[0.0; 4]; 4],
            screen: IDENTITY,
            world_to_screen: [[0.0; 4]; 4],
            planes: ClipPlanes::default(),
        }
    }
}

/// 0x822707F8(into, a, b): the product `a` x `b` of row matrices (a point through `a`, then `b`): each row of the
/// product is `b`'s rows scaled by that row of `a`'s lanes, fused on in lane order.
pub fn product(a: &Mat4, b: &Mat4) -> Mat4 {
    std::array::from_fn(|i| {
        std::array::from_fn(|j| {
            let v = a[i];
            let s = made(b[0][j] * v[0], &[b[0][j], v[0]]);
            let s = fused(b[1][j], v[1], s);
            let s = fused(b[2][j], v[2], s);
            fused(b[3][j], v[3], s)
        })
    })
}

/// An operation's result as the console gives it, `operands` in the exe's order: a NaN operand goes through, the
/// first that is one, quieted; a NaN made from numbers (an invalid operation: 0 x infinity, infinity less infinity,
/// 0 / 0) is the console's default NaN, +0x7FC00000, where the host's is negative. The NaN is picked here, not left
/// to the host's operation: the compiler may reorder a negation into a sum, which keeps the value but not a NaN's sign.
fn made(v: f32, operands: &[f32]) -> f32 {
    if !v.is_nan() {
        return v;
    }
    match operands.iter().find(|o| o.is_nan()) {
        Some(o) => f32::from_bits(o.to_bits() | 0x0040_0000),
        None => f32::from_bits(0x7FC0_0000),
    }
}

/// A multiply-add, `a` x `c` + `b` rounded once, as the console's vector unit gives it (vmaddfp): a NaN operand goes
/// through, quieted, the first of `a`, `b`, `c` that is one (the AltiVec order); a NaN made from numbers (0 x infinity
/// plus infinity less infinity) is the default NaN. The host's fused step makes its own NaN for 0 x infinity even
/// when the addend is already a NaN, which is why the operands are looked at first.
fn fused(a: f32, c: f32, b: f32) -> f32 {
    let quiet = |x: f32| f32::from_bits(x.to_bits() | 0x0040_0000);
    if a.is_nan() {
        quiet(a)
    } else if b.is_nan() {
        quiet(b)
    } else if c.is_nan() {
        quiet(c)
    } else {
        made(a.mul_add(c, b), &[])
    }
}

/// A matrix as drawn with: its axes' w 0 and its position's 1, the rest as it is.
fn as_drawn(m: &Mat4) -> Mat4 {
    let mut d = *m;
    for axis in &mut d[..3] {
        axis[3] = 0.0;
    }
    d[3][3] = 1.0;
    d
}

/// The view of a camera whose axes are at right angles and of length 1: its inverse, the axes turned into columns
/// and the position taken back along each (0 less its dot product with the axis). The dot is the exe's (vmsum3fp):
/// the three products exact, summed x + z, then y, and rounded to single once.
fn view_of(camera: &Mat4) -> Mat4 {
    let [x, y, z, p] = *camera;
    let dot = |a: Vec4| {
        let term = |k: usize| a[k] as f64 * p[k] as f64;
        made(((term(0) + term(2)) + term(1)) as f32, &[a[0], a[1], a[2], p[0], p[1], p[2]])
    };
    [[x[0], y[0], z[0], 0.0], [x[1], y[1], z[1], 0.0], [x[2], y[2], z[2], 0.0], [0.0 - dot(x), 0.0 - dot(y), 0.0 - dot(z), 1.0]]
}

impl GrcViewport {
    /// 0x821ED2F0: its aspect: the one set, else its requested window's share of its target (1 for a window of no
    /// height).
    pub fn aspect_ratio(&self) -> f32 {
        if self.aspect != 0.0 {
            return self.aspect;
        }
        let w = &self.requested_window.area;
        if w.height == 0.0 {
            return 1.0;
        }
        let (tw, th) = (self.target.0 as f32, self.target.1 as f32);
        // An empty target against an infinite share (a window asked of a 0-pixel target) is 0 x infinity.
        let (across, down) = (made(tw * w.width, &[tw, w.width]), made(th * w.height, &[th, w.height]));
        made(across / down, &[across, down])
    }

    /// 0x828BDDF0: its camera set: the matrix, the copy drawn with and the view (its inverse), then its matrices and
    /// planes worked out again.
    pub fn set_camera(&mut self, camera: Mat4) {
        self.camera = camera;
        self.draw_camera = as_drawn(&camera);
        self.view = view_of(&camera);
        self.recompute();
    }

    /// 0x828BDAD8: its perspective projection from its field of view and aspect: the tangents kept; x and y scaled
    /// by the cotangent (x over the aspect too) and its scales, moved by its offsets; depth from near (0) to far (1), or the other way round, from near (1) to
    /// far (0), when it draws mirrored. Then its matrices and planes worked out again.
    pub fn set_perspective(&mut self) {
        let aspect = self.aspect_ratio();
        let tan = ((self.fov * HALF_DEGREE) as f64).tan() as f32;
        self.tan_half_height = tan;
        let cot = made(1.0 / tan, &[tan]);
        self.tan_half_width = made(tan * aspect, &[tan, aspect]);
        let (near, far) = (self.near, self.far);
        let depth = made(near - far, &[near, far]);
        let mut z = made(far / depth, &[far, depth]);
        let z_scale = if self.flip {
            z = -z;
            made(z - 1.0, &[z])
        } else {
            z
        };
        let x_scale = made(cot / aspect, &[cot, aspect]);
        self.projection = [
            [made(x_scale * self.scale[0], &[x_scale, self.scale[0]]), 0.0, 0.0, 0.0],
            [0.0, made(self.scale[1] * cot, &[self.scale[1], cot]), 0.0, 0.0],
            [self.offset[0], self.offset[1], z_scale, -1.0],
            [0.0, 0.0, made(z * near, &[z, near]), 0.0],
        ];
        self.recompute();
    }

    /// Its matrices and planes worked out again (each setter's last step).
    fn recompute(&mut self) {
        self.recompute_matrices();
        self.recompute_planes();
    }

    /// 0x828BD1D8: its combined matrices worked out again: world x view, that x the projection, that x the screen.
    /// (The exe then hands them to the shaders when it is the viewport drawn with, 0x828BCFA8: the renderer's.)
    pub fn recompute_matrices(&mut self) {
        self.world_view = product(&self.draw_world, &self.view);
        self.world_view_projection = product(&self.world_view, &self.projection);
        self.world_to_screen = product(&self.world_view_projection, &self.screen);
    }

    /// 0x828BD770: its clip planes worked out again ([`clip_planes`] from its view, projection and flip).
    pub fn recompute_planes(&mut self) {
        self.planes = clip_planes(&self.view, &self.projection, self.flip);
    }
}

/// 0x828BD770's planes: a viewport's six clip planes from its view and projection (for a mirrored one, its
/// projection's depth taken back to near 0 and far 1 first): in view x projection's columns, near the third, left the
/// fourth plus the first, right the fourth less the first, far the fourth less the third, top the fourth less the
/// second, bottom the fourth plus the second; each made unit by its x, y, z (all 0 for one whose length is not above
/// 0).
pub fn clip_planes(view: &Mat4, projection: &Mat4, flip: bool) -> ClipPlanes {
    let mut projection = *projection;
    if flip {
        projection[2][2] = -made(projection[2][2] + 1.0, &[projection[2][2]]);
        projection[3][2] = -projection[3][2];
    }
    let m = product(view, &projection);
    let col = |k: usize| -> Vec4 { [m[0][k], m[1][k], m[2][k], m[3][k]] };
    let (c0, c1, c2, c3) = (col(0), col(1), col(2), col(3));
    let add = |a: Vec4, b: Vec4| -> Vec4 { std::array::from_fn(|i| made(a[i] + b[i], &[a[i], b[i]])) };
    let sub = |a: Vec4, b: Vec4| -> Vec4 { std::array::from_fn(|i| made(a[i] - b[i], &[a[i], b[i]])) };
    let unit = |p: Vec4| -> Vec4 {
        let s = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
        // Not above 0 (but not a NaN, which goes on as one): no plane. An infinite length has no scale either: the
        // exe's Newton step meets infinity x 0 there and makes its default NaN.
        let k = if s <= 0.0 {
            0.0
        } else if s.is_infinite() {
            f32::from_bits(0x7FC0_0000)
        } else {
            1.0 / s.sqrt()
        };
        p.map(|v| made(v * k, &[v, k]))
    };
    ClipPlanes {
        near: unit(c2),
        left: unit(add(c0, c3)),
        right: unit(sub(c3, c0)),
        far: unit(sub(c3, c2)),
        top: unit(sub(c3, c1)),
        bottom: unit(add(c1, c3)),
    }
}

/// A value as the vector unit takes and gives it: a denormal is a zero of its sign (VMX's non-Java mode, which the
/// game runs in: 0x828BD310's vmaddfp / vaddfp / vsubfp).
fn vector_unit(v: f32) -> f32 {
    if v.is_subnormal() { 0.0f32.copysign(v) } else { v }
}

/// A plane's value at a point as 0x828BD310's vmaddfp steps make it: z by the plane's z plus its offset, then y and
/// x fused on, every operand and result as the vector unit has it.
fn plane_value(p: &Vec4, c: [f32; 3]) -> f32 {
    let f = vector_unit;
    let step = |x: f32, y: f32, z: f32| f(fused(f(x), f(y), f(z)));
    let v = step(c[2], p[2], p[3]);
    let v = step(c[1], p[1], v);
    step(c[0], p[0], v)
}

/// Where a sphere is against a viewport's clip planes, as the exe's test (0x828BD310) answers it: two tests made
/// apart, whether it touches the view (inside every plane by at least less its radius) and whether its centre is inside
/// every plane. For a radius of 0 or more the second implies the first; the exe adds the two (0, 1 or 2) either way.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SphereView {
    pub touches: bool,
    pub centre_inside: bool,
}

impl SphereView {
    /// The exe's answer: the two tests added.
    pub fn count(self) -> u32 {
        self.touches as u32 + self.centre_inside as u32
    }

    /// Either test passed (the answer not 0): what its callers take as seen.
    pub fn seen(self) -> bool {
        self.count() != 0
    }
}

impl ClipPlanes {
    /// The planes as the exe's sphere test takes them: near, left, right and a zero plane, then far, top, bottom and
    /// a zero plane.
    pub fn tested(&self) -> [Vec4; 8] {
        [self.near, self.left, self.right, [0.0; 4], self.far, self.top, self.bottom, [0.0; 4]]
    }

    /// 0x828BD310 (its form without a distance out): where a sphere is against the six planes: each plane's value at
    /// its centre (z first, fused on) at least less its radius for it to touch the view, at least 0 for its centre
    /// to be inside. The exe keeps two zero planes beside the six and tests them too ([`ClipPlanes::tested`]): they
    /// fail only a sphere of negative radius or a centre that is not finite. The values are the vector unit's
    /// ([`vector_unit`]): 0x828BD310 works them with vmaddfp (0x828BD3F4 on: three fused steps a plane) and takes
    /// the radius from 0 with vsubfp, which read and give a denormal as a zero.
    pub fn sphere_in_view(&self, centre: [f32; 3], radius: f32) -> SphereView {
        let d = self.tested().map(|p| plane_value(&p, centre));
        let less_radius = vector_unit(0.0 - vector_unit(radius));
        SphereView { touches: d.iter().all(|&v| v >= less_radius), centre_inside: d.iter().all(|&v| v >= 0.0) }
    }

    /// 0x828BD310 with a distance out: each plane's value at the centre plus the radius first; it touches the view
    /// when all of those are at least 0, and its centre is inside when all are at least the radius. Gives that and the
    /// near plane's value plus the radius (what the exe stores to its out).
    pub fn sphere_distance(&self, centre: [f32; 3], radius: f32) -> (SphereView, f32) {
        let radius = vector_unit(radius);
        let d = self.tested().map(|p| {
            let v = plane_value(&p, centre);
            vector_unit(made(v + radius, &[v, radius]))
        });
        (SphereView { touches: d.iter().all(|&v| v >= 0.0), centre_inside: d.iter().all(|&v| v >= radius) }, d[0])
    }
}

/// A rectangle of the render target in pixels.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PixelRect {
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
}

/// A share of a pixel count, cut toward zero as the exe's conversion does.
fn pixels(count: i32, share: f32) -> i32 {
    (count as f32 * share) as i32
}

impl GrcViewport {
    /// The screen matrix for a pixel rectangle: x and y from -1..1 to the rectangle's pixels (half its width and,
    /// turned over, half its height as scales, its middle as the offset), depth from the depth range's near end.
    fn screen_for(&mut self, r: PixelRect, z_near: f32) {
        let m = &mut self.screen;
        m[0] = [(r.width >> 1) as f32, 0.0, 0.0, 0.0];
        m[1] = [0.0, ((-r.height) >> 1) as f32, 0.0, 0.0];
        m[3] = [((r.width >> 1) + r.x) as f32, ((r.height >> 1) + r.y) as f32, z_near, 1.0];
    }

    /// 0x828BE238(viewport, x, y, width, height, z near, z far): its window set in pixels with a depth range. The
    /// window drawn is the rectangle clipped to the target; the requested one (which the aspect is taken from) is the
    /// rectangle as asked. The screen matrix maps to the clipped rectangle (depth over the range); the projection's
    /// scales and offsets take the view back to the requested rectangle (the asked size over the clipped one, and the
    /// part cut off over the clipped size, turned to the side it was cut from). A perspective projection is worked out
    /// again. (The exe then hands the window to the device when it is the viewport drawn with, 0x828BFF18: the
    /// renderer's.)
    pub fn set_window_pixels(&mut self, asked: PixelRect, z_near: f32, z_far: f32) {
        let (tw, th) = self.target;
        let mut r = asked;
        if r.x < 0 {
            r.width += r.x;
            r.x = 0;
        }
        if r.x + r.width > tw {
            r.width = tw - r.x;
        }
        if r.y < 0 {
            r.height += r.y;
            r.y = 0;
        }
        if r.y + r.height > th {
            r.height = th - r.y;
        }
        r.width = r.width.max(0);
        r.height = r.height.max(0);
        let (fw, fh) = (tw as f32, th as f32);
        // A pixel count's share of the target (an empty target gives 0 / 0: the console's NaN).
        let share = |pixels: i32, of: f32| made(pixels as f32 / of, &[of]);
        let depth = DepthRange { near: z_near, far: z_far };
        self.window = WindowFractions {
            area: ScreenShare {
                x: share(r.x, fw),
                y: share(r.y, fh),
                width: share(r.width, fw),
                height: share(r.height, fh),
            },
            depth,
        };
        self.requested_window = WindowFractions {
            area: ScreenShare {
                x: share(asked.x, fw),
                y: share(asked.y, fh),
                width: share(asked.width, fw),
                height: share(asked.height, fh),
            },
            depth,
        };
        self.screen_for(r, z_near);
        self.screen[2] = [0.0, 0.0, z_far - z_near, 0.0];
        let fit = |asked: i32, clipped: i32| -> (f32, f32) {
            if clipped == 0 {
                return (1.0, 0.0);
            }
            let k = 1.0 / clipped as f32;
            (asked as f32 * k, (asked - clipped) as f32 * k)
        };
        let (sx, ox) = fit(asked.width, r.width);
        let (sy, oy) = fit(asked.height, r.height);
        // The offsets turned round for a rectangle asked to start past the target's left edge (x above 0), and for
        // one asked to start above its top (y below 0), as the exe turns them.
        self.scale = [sx, sy];
        self.offset = [if asked.x > 0 { -ox } else { ox }, if asked.y < 0 { -oy } else { oy }];
        if self.perspective {
            self.set_perspective();
        }
    }

    /// 0x828BE5A0(viewport, x, y, width, height, z near, z far): its window set from shares of its target (each the
    /// share of the target's pixels, cut toward zero), then as [`GrcViewport::set_window_pixels`].
    pub fn set_window(&mut self, f: WindowFractions) {
        let (tw, th) = self.target;
        let a = f.area;
        let rect = PixelRect { x: pixels(tw, a.x), y: pixels(th, a.y), width: pixels(tw, a.width), height: pixels(th, a.height) };
        self.set_window_pixels(rect, f.depth.near, f.depth.far);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A perspective viewport takes its near clip to depth 0 and its far one to 1 (row vectors: depth = (z * d + w) /
    /// -d for a point d in front).
    #[test]
    fn perspective_maps_near_and_far() {
        let mut v = GrcViewport { fov: 90.0, aspect: 1.0, near: 1.0, far: 100.0, target: (100, 100), ..Default::default() };
        v.set_perspective();
        let (z, w) = (v.projection[2][2], v.projection[3][2]);
        let ndc = |d: f32| (z * -d + w) / d;
        assert!(ndc(1.0).abs() < 1e-6);
        assert!((ndc(100.0) - 1.0).abs() < 1e-5);
    }
}

// The world setters and the flip byte over the game's memory (as on main; not yet finished).

/// A matrix as the game lays it out: four rows (x, y and z axes, then the position) of x, y, z, w.
pub type Matrix = [[f32; 4]; 4];

/// What the viewport functions ask of the game. Viewports are the game's words.
pub trait GrcViewports {
    /// The viewport the renderer draws with now (the word 0x831C2200).
    fn current_viewport(&mut self) -> u32;
    /// The game's identity matrix (0x82B08280).
    fn identity(&mut self) -> Matrix;
    /// The viewport's world matrix (+0) and the copy it draws with (+128) set.
    fn set_world_matrix(&mut self, viewport: u32, m: &Matrix);
    fn set_draw_world_matrix(&mut self, viewport: u32, m: &Matrix);
    /// Its combined matrices worked out again from the world one (0x828BD1D8).
    fn recompute_matrices(&mut self, viewport: u32);
    /// The viewport's camera matrix (+64), the copy it draws with (+320) and its view matrix (+384, the camera's
    /// inverse) set.
    fn set_camera_matrix(&mut self, viewport: u32, m: &Matrix);
    fn set_draw_camera_matrix(&mut self, viewport: u32, m: &Matrix);
    fn set_view_matrix(&mut self, viewport: u32, m: &Matrix);
    /// Its clip planes worked out again from the view and projection matrices (0x828BD770).
    fn recompute_planes(&mut self, viewport: u32);
}

/// 0x828BD248: the viewport's flip byte (+0x3E0), as it is: not 0 when it draws mirrored.
pub fn flip(flip_byte: u8) -> u8 {
    flip_byte
}

/// The world matrix as the viewport draws with it: the axes' w 0 and the position's 1, every other lane kept as it
/// is (the exe masks the lanes, so their bits pass through).
pub fn draw_world_matrix(m: &Matrix) -> Matrix {
    let mut d = *m;
    for axis in &mut d[..3] {
        axis[3] = 0.0;
    }
    d[3][3] = 1.0;
    d
}

/// 0x828BD250: the viewport's world matrix set to `m`, with the copy it draws with, and its combined matrices worked
/// out again.
pub fn set_world<G: GrcViewports>(g: &mut G, viewport: u32, m: &Matrix) {
    g.set_world_matrix(viewport, m);
    g.set_draw_world_matrix(viewport, &draw_world_matrix(m));
    g.recompute_matrices(viewport);
}

/// 0x828C2130: the current viewport's world matrix set to `m`.
pub fn set_current_world<G: GrcViewports>(g: &mut G, m: &Matrix) {
    let viewport = g.current_viewport();
    set_world(g, viewport, m);
}

/// 0x828C2118: the current viewport's world matrix set to the identity (drawing in world space).
pub fn set_current_world_identity<G: GrcViewports>(g: &mut G) {
    let viewport = g.current_viewport();
    let identity = g.identity();
    set_world(g, viewport, &identity);
}
