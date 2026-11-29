//! The viewports' manager and the windows' sizes.
//!
//! The manager keeps the list of live viewports and remembers four of them by their role, so the frame can reach
//! them without a search: the game viewport (and where it sits in the list), the primary orthographic viewport (the
//! HUD's), the radar's and the frontend's 3D scene. Each viewport class answers whether it plays a role (its own
//! virtual tests; `CViewportGame` says yes to Game, `CViewportPrimaryOrtho` to PrimaryOrtho, `CViewportRadar` to
//! Radar, `CViewportFrontend3DScene` to FrontendScene; the rest say no). The picks are made again each time a
//! viewport is added.
//!
//! A window is kept as shares of the screen (x, y, width, height from 0 to 1); its size in pixels is its share of
//! the screen the running thread draws to.
//!
//! Ownership: the list and the picks are ours ([`ViewportManager`]); the viewports are the game's objects
//! ([`ViewportRoles::Viewport`]), asked for their roles through [`ViewportRoles`]. `renderready::viewports` is the
//! test adapter.
//!
//! Ports: 0x8222D828, 0x8222D8A8, 0x8222D928, 0x8222D9A8 (the four picks), 0x8222DA28 (the game viewport's place),
//! 0x8222E468 (the picks made again), 0x821406F8 (a viewport added), 0x82174C68 / 0x82174CE0 (a window's width /
//! height in pixels). Replaces `renderhooks2`'s find_viewport_vf5 .. find_viewport_index_vf5, rect_width_pixels and
//! rect_height_pixels, and `renderhooks`' update_viewports and add_viewport.

/// What a viewport can be to the manager.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ViewportRole {
    /// The game's own view of the world.
    Game,
    /// The HUD's orthographic viewport.
    PrimaryOrtho,
    /// The radar's.
    Radar,
    /// The frontend's 3D scene.
    FrontendScene,
}

/// What the picks ask of the game: whether a viewport plays a role (its class's answer).
pub trait ViewportRoles {
    type Viewport: Copy + PartialEq;
    fn plays(&mut self, viewport: Self::Viewport, role: ViewportRole) -> bool;
}

/// The manager: the live viewports in the order they were added, and the picks.
#[derive(Clone, Debug, PartialEq)]
pub struct ViewportManager<V> {
    pub viewports: Vec<V>,
    pub game: Option<V>,
    pub primary_ortho: Option<V>,
    pub radar: Option<V>,
    pub frontend_scene: Option<V>,
    /// Where the game viewport sits in the list.
    pub game_place: Option<usize>,
}

impl<V: Copy + PartialEq> ViewportManager<V> {
    /// The first viewport (its place) that plays `role`, asking each in turn.
    fn first_playing<W: ViewportRoles<Viewport = V>>(&self, w: &mut W, role: ViewportRole) -> Option<usize> {
        (0..self.viewports.len()).find(|&k| w.plays(self.viewports[k], role))
    }

    fn pick<W: ViewportRoles<Viewport = V>>(&self, w: &mut W, role: ViewportRole) -> Option<V> {
        self.first_playing(w, role).map(|k| self.viewports[k])
    }

    /// 0x8222D828: the game viewport picked.
    pub fn pick_game<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W) {
        self.game = self.pick(w, ViewportRole::Game);
    }

    /// 0x8222D8A8: the primary orthographic viewport picked.
    pub fn pick_primary_ortho<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W) {
        self.primary_ortho = self.pick(w, ViewportRole::PrimaryOrtho);
    }

    /// 0x8222D928: the radar's viewport picked.
    pub fn pick_radar<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W) {
        self.radar = self.pick(w, ViewportRole::Radar);
    }

    /// 0x8222D9A8: the frontend scene's viewport picked.
    pub fn pick_frontend_scene<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W) {
        self.frontend_scene = self.pick(w, ViewportRole::FrontendScene);
    }

    /// 0x8222DA28: where the game viewport sits in the list (none when there is none).
    pub fn find_game_place<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W) {
        self.game_place = self.first_playing(w, ViewportRole::Game);
    }

    /// 0x8222E468: the picks made again, in the game's order: the game viewport, the HUD's, the radar's, where the
    /// game viewport sits, the frontend scene's.
    pub fn update_picks<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W) {
        self.pick_game(w);
        self.pick_primary_ortho(w);
        self.pick_radar(w);
        self.find_game_place(w);
        self.pick_frontend_scene(w);
    }

    /// 0x821406F8 (the viewports' set-up 0x82168370): a viewport added to the list and the picks made again; the
    /// viewport back.
    pub fn add<W: ViewportRoles<Viewport = V>>(&mut self, w: &mut W, viewport: V) -> V {
        self.viewports.push(viewport);
        self.update_picks(w);
        viewport
    }
}

/// A screen's size in pixels.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ScreenSize {
    pub width: i32,
    pub height: i32,
}

/// What a window's pixel size asks of the game: the screen the running thread draws to (the render thread's when
/// it holds the device, else the update thread's).
pub trait Screens {
    fn drawing_screen(&mut self) -> ScreenSize;
}

/// A window as shares of the screen.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ScreenShare {
    pub x: f32,
    pub y: f32,
    pub width: f32,
    pub height: f32,
}

/// A share of `pixels`, truncated toward zero. Screen shares are always finite (set by the game's own layouts), so
/// there is no NaN case to keep.
fn share_of(share: f32, pixels: i32) -> i32 {
    (share * pixels as f32) as i32
}

impl ScreenShare {
    /// 0x82174C68: the window's width in pixels of the screen being drawn to.
    pub fn width_pixels<W: Screens>(&self, w: &mut W) -> i32 {
        share_of(self.width, w.drawing_screen().width)
    }

    /// 0x82174CE0: the window's height in pixels.
    pub fn height_pixels<W: Screens>(&self, w: &mut W) -> i32 {
        share_of(self.height, w.drawing_screen().height)
    }
}
