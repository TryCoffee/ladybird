/*
 * Copyright (c) 2026, The Browser developers
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

//! Protection from fingerprinting. Each top-level site gets a random number, another one in each run of the browser, and
//! what its pages, frames and workers read is changed a little by it. The same input always gives the same output, so
//! asking again and averaging does not reveal the true value.

use core::ffi::c_void;

use libgfx_rust::image_frame::ImageFrameHandle;

use crate::bindings::environment_settings_object::CppEnvironmentSettingsObject;

unsafe extern "C" {
    /// The number for the top-level site of the settings object, or 0 if it gets the true values.
    fn web_html_fingerprint_token(settings: *mut c_void) -> u64;

    /// A copy of the frame, allocated with new for the caller to take over, whose pixels were lent to change for the
    /// call, or null if the frame does not have four bytes for each pixel, the last one of them alpha.
    fn web_canvas_frame_with_changed_pixels(
        frame: *const c_void,
        context: *mut c_void,
        change: unsafe extern "C" fn(*mut c_void, *mut u8, usize, i32, usize, bool),
    ) -> *mut c_void;
}

/// The random number for the top-level site of the settings object, or None if it gets the true values.
pub(crate) fn token(settings: &CppEnvironmentSettingsObject) -> Option<u64> {
    // SAFETY: The settings object is live.
    match unsafe { web_html_fingerprint_token(settings.as_ptr()) } {
        0 => None,
        token => Some(token),
    }
}

/// The finalizer of splitmix64.
fn mix(token: u64, value: u64) -> u64 {
    let mut x = token ^ value.wrapping_mul(0x9e37_79b9_7f4a_7c15);
    x = (x ^ (x >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    x = (x ^ (x >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    x ^ (x >> 31)
}

/// Reads of this many pixels are left alone: Pages look up single pixels to find out what is under the pointer, and
/// compare them exactly.
const EXACT_PIXELS: usize = 64;

/// Changes colors by one step, only where neighboring pixels differ: What tells computers apart is in the edges, and
/// plain areas stay exact. A pixel is four bytes, the last one of which is alpha and stays.
pub(crate) fn noise_pixels(token: u64, pixels: &mut [u8], width: usize, pitch: usize, premultiplied: bool) {
    let row_size = width * 4;
    if width == 0 || pitch < row_size || pixels.len() < row_size {
        return;
    }
    let rows = (pixels.len() - row_size) / pitch + 1;
    if width * rows <= EXACT_PIXELS {
        return;
    }
    let at = |pixels: &[u8], i: usize| u32::from_le_bytes([pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3]]);
    // From the last pixel to the first, so that the neighbors that a pixel is compared with are still the true ones.
    for y in (0..rows).rev() {
        for x in (0..width).rev() {
            let i = y * pitch + x * 4;
            let pixel = at(pixels, i);
            let left = if x > 0 { at(pixels, i - 4) } else { pixel };
            let top = if y > 0 { at(pixels, i - pitch) } else { pixel };
            if (pixel == left && pixel == top) || pixel >> 24 == 0 {
                continue;
            }
            let mut random = mix(
                token
                    ^ u64::from(left).wrapping_mul(0xd6e8_feb8_6659_fd93)
                    ^ u64::from(top).wrapping_mul(0xa076_1d64_78bd_642f).rotate_left(32),
                u64::from(pixel),
            );
            let most = if premultiplied { pixels[i + 3] } else { u8::MAX };
            for channel in &mut pixels[i..i + 3] {
                // A step up, a step down, or none half of the time. At the ends it goes the other way.
                *channel = match random & 3 {
                    1 if *channel < most => *channel + 1,
                    1 => channel.saturating_sub(1),
                    2 if *channel > 0 => *channel - 1,
                    2 if *channel < most => *channel + 1,
                    _ => *channel,
                };
                random >>= 2;
            }
        }
    }
}

/// The frame as the pages of the settings object get to see it.
pub(crate) fn frame_for(settings: &CppEnvironmentSettingsObject, frame: ImageFrameHandle) -> ImageFrameHandle {
    unsafe extern "C" fn change(
        token: *mut c_void,
        pixels: *mut u8,
        size: usize,
        width: i32,
        pitch: usize,
        premultiplied: bool,
    ) {
        // SAFETY: The token is that of the caller, and LibWeb lends the pixels of the new bitmap for the call.
        let (token, pixels) = unsafe { (*token.cast::<u64>(), ak::slice_from_raw_parts_mut(pixels, size)) };
        noise_pixels(token, pixels, usize::try_from(width).unwrap_or(0), pitch, premultiplied);
    }

    let Some(mut token) = token(settings) else {
        return frame;
    };
    // SAFETY: The frame and the token are live for the call. LibWeb hands over a frame that it allocated, or null.
    unsafe {
        let changed = web_canvas_frame_with_changed_pixels(frame.as_raw(), (&raw mut token).cast(), change);
        if changed.is_null() {
            frame
        } else {
            ImageFrameHandle::adopt(changed)
        }
    }
}

/// Sound: more than 80 dB below the sample itself.
pub(crate) fn noise_samples(token: u64, samples: &mut [f32]) {
    for sample in samples.iter_mut().filter(|sample| sample.is_finite()) {
        // Between -1 and 1.
        let part = (mix(token, u64::from(sample.to_bits())) >> 32) as u32 as i32 as f32 / 2_147_483_648.0;
        *sample *= 1.0 + part / 16384.0;
    }
}

/// Another graphics card of the same maker, instead of the exact model and driver. Not one card for every site: It would
/// tell our browser apart.
pub(crate) fn other_gpu(token: u64, renderer: &str) -> Option<String> {
    const NVIDIA: [&str; 14] = [
        "GTX 1050 Ti",
        "GTX 1060 6GB",
        "GTX 1070",
        "GTX 1080",
        "GTX 1650",
        "GTX 1660 SUPER",
        "RTX 2060",
        "RTX 2070 SUPER",
        "RTX 3060",
        "RTX 3060 Ti",
        "RTX 3070",
        "RTX 3080",
        "RTX 4060",
        "RTX 4070",
    ];
    const AMD: [&str; 6] = [
        "RX 580 Series (radeonsi, polaris10",
        "RX 5700 XT (radeonsi, navi10",
        "RX 6600 (radeonsi, navi23",
        "RX 6700 XT (radeonsi, navi22",
        "RX 6800 XT (radeonsi, navi21",
        "RX 7800 XT (radeonsi, navi32",
    ];
    const INTEL: [&str; 6] = [
        "HD Graphics 520 (SKL GT2)",
        "HD Graphics 530 (SKL GT2)",
        "HD Graphics 620 (KBL GT2)",
        "UHD Graphics 620 (KBL GT2)",
        "UHD Graphics 630 (CFL GT2)",
        "Xe Graphics (TGL GT2)",
    ];
    // NB: On macOS the chip says little: There are few of them.
    if !cfg!(target_os = "linux") {
        return None;
    }
    let one_of = |names: &[&'static str]| names[(mix(token, 1) % names.len() as u64) as usize];
    // ANGLE names the interface that it uses, which follows from the desktop.
    let embedded = renderer.contains("OpenGL ES");
    let interface = |other| if embedded { "OpenGL ES 3.2" } else { other };
    if renderer.contains("NVIDIA") {
        let (card, interface) = (one_of(&NVIDIA), interface("OpenGL 4.5.0"));
        Some(format!("ANGLE (NVIDIA Corporation, NVIDIA GeForce {card}/PCIe/SSE2, {interface})"))
    } else if renderer.contains("AMD") || renderer.contains("Radeon") {
        let (card, interface) = (one_of(&AMD), interface("OpenGL 4.6"));
        Some(format!("ANGLE (AMD, AMD Radeon {card}, LLVM 15.0.7, DRM 3.57), {interface})"))
    } else if renderer.contains("Intel") {
        let (card, interface) = (one_of(&INTEL), interface("OpenGL 4.6"));
        Some(format!("ANGLE (Intel, Mesa Intel(R) {card}, {interface})"))
    } else {
        None
    }
}

/// At most the true number, and not much below what pages make use of.
pub(crate) fn other_threads(token: u64, threads: u64) -> u64 {
    const LEAST: u64 = 6;
    let most = threads.min(16) & !1;
    if most <= LEAST {
        return threads;
    }
    LEAST + 2 * (mix(token, 2) % ((most - LEAST) / 2 + 1))
}
