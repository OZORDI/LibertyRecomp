//! The game supplies its current viewport and instance transform in big-endian
//! storage. The matrix math is the same code the Rust rewrite uses.
#![allow(dead_code)]
#[path = "../../../../third_party/large-steal-car-4/viewports.rs"]
mod viewports;
#[path = "../../../../third_party/large-steal-car-4/grcviewport.rs"]
mod grcviewport;

use grcviewport::{GrcViewport, Mat4};
use std::ptr;

unsafe fn read_matrix(rows: *const u8) -> Mat4 {
    let words = unsafe { ptr::read_unaligned(rows.cast::<[[u32; 4]; 4]>()) };
    words.map(|row| row.map(|v| f32::from_bits(u32::from_be(v))))
}

unsafe fn write_matrix(rows: *mut u8, matrix: Mat4) {
    let words = matrix.map(|row| row.map(|v| v.to_bits().to_be()));
    unsafe { ptr::write_unaligned(rows.cast::<[[u32; 4]; 4]>(), words) }
}

/// Both pointers address complete VMX rows. Copies occur in the same order
/// as the title so a source aliasing the destination is also supported.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn liberty_scene_set_world(view: *mut u8, source: *const u8) {
    for row in 0..4 {
        unsafe { ptr::copy(source.add(row * 16), view.add(row * 16), 16) };
    }
    let world = unsafe { read_matrix(view) };
    unsafe { write_matrix(view.add(128), grcviewport::draw_world_matrix(&world)) };
}

/// The game and the native renderer both consume the resulting matrices.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn liberty_scene_update_matrices(view: *mut u8) {
    let mut camera = GrcViewport {
        draw_world: unsafe { read_matrix(view.add(128)) },
        view: unsafe { read_matrix(view.add(384)) },
        projection: unsafe { read_matrix(view.add(448)) },
        screen: unsafe { read_matrix(view.add(576)) },
        ..GrcViewport::default()
    };
    camera.recompute_matrices();
    unsafe {
        write_matrix(view.add(192), camera.world_view);
        write_matrix(view.add(256), camera.world_view_projection);
        write_matrix(view.add(512), camera.world_to_screen);
    }
}
