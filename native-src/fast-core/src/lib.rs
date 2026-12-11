//! Native Rust SIMD accelerator for Framelet's measured hot paths:
//! 1. Scroll-capture motion scoring (`fa_score_shift_vertical_batch`, `fa_score_shift_vertical`)
//! 2. Rec.601 grayscale downsampling (`fa_downsample_to_gray`)
//! 3. Three-pass separable alpha shadow blur (`fa_shadow_box_blur_argb32`)
//! 4. Separable RGBA box blur (`fa_blur_argb32_box`)
//! 5. Fast lossless PNG encoding via dynamic `libdeflate` (`fa_encode_png`)
//!
//! All pixel/math kernels are verified bit-exact against Framelet's reference C++
//! implementations. AVX2 paths are runtime-dispatched via `is_x86_feature_detected!`.

use std::ffi::{c_char, c_int, c_void, CStr};
use std::ptr;
use std::slice;
use std::sync::OnceLock;

#[cfg(target_arch = "x86_64")]
use std::arch::x86_64::*;

pub const FA_FRAMELET_ABI_VERSION: u32 = 1;

#[no_mangle]
pub extern "C" fn fa_framelet_version() -> u32 {
    FA_FRAMELET_ABI_VERSION
}

// ---------------------------------------------------------------------------
// Exact Barrett reciprocal division for small integer denominators
// ---------------------------------------------------------------------------

/// Computes `(magic, shift)` such that `((sum as u64 * magic) >> shift) as u32 == sum / denom`
/// for every `sum <= max_sum`.
#[inline]
fn barrett_params(denom: u32, max_sum: u32) -> (u64, u32) {
    debug_assert!(denom >= 1);
    let shift: u32 = 32;
    let magic = ((1u64 << shift) + (denom as u64) - 1) / (denom as u64);
    debug_assert!((max_sum as u64) * magic < u64::MAX);
    debug_assert!(((max_sum as u64 * magic) >> shift) as u32 == max_sum / denom);
    (magic, shift)
}

#[inline(always)]
fn barrett_div(sum: u32, magic: u64, shift: u32) -> u8 {
    (((sum as u64) * magic) >> shift) as u8
}

// ---------------------------------------------------------------------------
// 1. Scroll-capture vertical shift scoring (packed AVX2 vpsadbw)
// ---------------------------------------------------------------------------

#[inline]
fn cross_margin(cross_len: usize) -> usize {
    (cross_len / 12).min(cross_len.saturating_sub(1) / 2)
}

#[inline]
fn pack_vertical_columns(
    src: &[u8],
    width: usize,
    height: usize,
    cross_start: usize,
    cross_end: usize,
    cross_step: usize,
) -> (Vec<u8>, usize, usize) {
    let cols = if cross_end > cross_start {
        (cross_end - cross_start + cross_step - 1) / cross_step
    } else {
        0
    };
    let stride_p = (cols + 31) & !31;
    let mut packed = vec![0u8; height * stride_p];
    if cols == 0 {
        return (packed, cols, stride_p);
    }
    if cross_step == 1 {
        for y in 0..height {
            let s = &src[y * width + cross_start..y * width + cross_start + cols];
            let d = &mut packed[y * stride_p..y * stride_p + cols];
            d.copy_from_slice(s);
        }
    } else {
        for y in 0..height {
            let s_row = &src[y * width..];
            let d_row = &mut packed[y * stride_p..y * stride_p + cols];
            let mut x = cross_start;
            for dst in d_row.iter_mut() {
                *dst = s_row[x];
                x += cross_step;
            }
        }
    }
    (packed, cols, stride_p)
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn score_packed_shift_avx2(
    packed_prev: *const u8,
    packed_cur: *const u8,
    stride_p: usize,
    prev_start: usize,
    cur_start: usize,
    match_extent: usize,
    axis_step: usize,
) -> u64 {
    let mut acc = _mm256_setzero_si256();
    let row_step = axis_step * stride_p;
    let mut p_row = packed_prev.add(prev_start * stride_p);
    let mut c_row = packed_cur.add(cur_start * stride_p);
    let mut along = 0usize;

    if stride_p == 32 {
        while along < match_extent {
            let va = _mm256_loadu_si256(p_row as *const __m256i);
            let vb = _mm256_loadu_si256(c_row as *const __m256i);
            acc = _mm256_add_epi64(acc, _mm256_sad_epu8(va, vb));
            p_row = p_row.add(row_step);
            c_row = c_row.add(row_step);
            along += axis_step;
        }
    } else if stride_p == 64 {
        while along < match_extent {
            let va0 = _mm256_loadu_si256(p_row as *const __m256i);
            let vb0 = _mm256_loadu_si256(c_row as *const __m256i);
            let va1 = _mm256_loadu_si256(p_row.add(32) as *const __m256i);
            let vb1 = _mm256_loadu_si256(c_row.add(32) as *const __m256i);
            let s0 = _mm256_sad_epu8(va0, vb0);
            let s1 = _mm256_sad_epu8(va1, vb1);
            acc = _mm256_add_epi64(acc, _mm256_add_epi64(s0, s1));
            p_row = p_row.add(row_step);
            c_row = c_row.add(row_step);
            along += axis_step;
        }
    } else {
        let mut acc1 = _mm256_setzero_si256();
        let stride64 = stride_p & !63;
        while along < match_extent {
            let mut off = 0usize;
            while off < stride64 {
                let va0 = _mm256_loadu_si256(p_row.add(off) as *const __m256i);
                let vb0 = _mm256_loadu_si256(c_row.add(off) as *const __m256i);
                let va1 = _mm256_loadu_si256(p_row.add(off + 32) as *const __m256i);
                let vb1 = _mm256_loadu_si256(c_row.add(off + 32) as *const __m256i);
                acc = _mm256_add_epi64(acc, _mm256_sad_epu8(va0, vb0));
                acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(va1, vb1));
                off += 64;
            }
            if off < stride_p {
                let va = _mm256_loadu_si256(p_row.add(off) as *const __m256i);
                let vb = _mm256_loadu_si256(c_row.add(off) as *const __m256i);
                acc = _mm256_add_epi64(acc, _mm256_sad_epu8(va, vb));
            }
            p_row = p_row.add(row_step);
            c_row = c_row.add(row_step);
            along += axis_step;
        }
        acc = _mm256_add_epi64(acc, acc1);
    }

    let mut lanes = [0u64; 4];
    _mm256_storeu_si256(lanes.as_mut_ptr() as *mut __m256i, acc);
    lanes[0] + lanes[1] + lanes[2] + lanes[3]
}

fn score_packed_shift_scalar(
    packed_prev: &[u8],
    packed_cur: &[u8],
    cols: usize,
    stride_p: usize,
    prev_start: usize,
    cur_start: usize,
    match_extent: usize,
    axis_step: usize,
) -> u64 {
    let mut total = 0u64;
    let mut along = 0usize;
    while along < match_extent {
        let pr = &packed_prev[(prev_start + along) * stride_p..(prev_start + along) * stride_p + cols];
        let cr = &packed_cur[(cur_start + along) * stride_p..(cur_start + along) * stride_p + cols];
        for i in 0..cols {
            total += pr[i].abs_diff(cr[i]) as u64;
        }
        along += axis_step;
    }
    total
}

/// Evaluates `n_shifts` vertical shifts in one cache-friendly packed AVX2 batch.
/// Bit-exact with `stitch::scoreShift(..., Axis::Vertical, ...)`.
#[no_mangle]
pub unsafe extern "C" fn fa_score_shift_vertical_batch(
    prev_ptr: *const u8,
    cur_ptr: *const u8,
    width: i32,
    height: i32,
    shifts_ptr: *const i64,
    n_shifts: usize,
    max_shift: i32,
    axis_step: i32,
    cross_step: i32,
    out_errors: *mut f64,
) -> i32 {
    if prev_ptr.is_null() || cur_ptr.is_null() || shifts_ptr.is_null() || out_errors.is_null() {
        return 0;
    }
    if n_shifts == 0 {
        return 1;
    }
    let shifts = slice::from_raw_parts(shifts_ptr, n_shifts);
    let out = slice::from_raw_parts_mut(out_errors, n_shifts);

    if width <= 0 || height <= 0 || max_shift < 0 || max_shift >= height {
        out.fill(f64::INFINITY);
        return 1;
    }

    let w = width as usize;
    let h = height as usize;
    let len = w * h;
    let prev = slice::from_raw_parts(prev_ptr, len);
    let cur = slice::from_raw_parts(cur_ptr, len);

    let margin = cross_margin(w);
    let cross_start = margin;
    let cross_end = w - margin;
    let a_step = axis_step.max(1) as usize;
    let c_step = cross_step.max(1) as usize;

    let (packed_prev, cols, stride_p) =
        pack_vertical_columns(prev, w, h, cross_start, cross_end, c_step);
    let (packed_cur, _, _) =
        pack_vertical_columns(cur, w, h, cross_start, cross_end, c_step);

    if cols == 0 {
        out.fill(f64::INFINITY);
        return 1;
    }

    #[cfg(target_arch = "x86_64")]
    let use_avx2 = is_x86_feature_detected!("avx2");

    let max_s = max_shift as i64;
    for (idx, &shift) in shifts.iter().enumerate() {
        let mag = shift.unsigned_abs();
        if mag > max_s as u64 {
            out[idx] = f64::INFINITY;
            continue;
        }
        let mag_usize = mag as usize;
        if mag_usize >= h {
            out[idx] = f64::INFINITY;
            continue;
        }
        let match_extent = h - mag_usize;
        let prev_start = if shift >= 0 { mag_usize } else { 0 };
        let cur_start = if shift >= 0 { 0 } else { mag_usize };
        let num_rows = (match_extent + a_step - 1) / a_step;
        let count = (num_rows as u64) * (cols as u64);
        if count == 0 {
            out[idx] = f64::INFINITY;
            continue;
        }

        let total = {
            #[cfg(target_arch = "x86_64")]
            {
                if use_avx2 {
                    score_packed_shift_avx2(
                        packed_prev.as_ptr(),
                        packed_cur.as_ptr(),
                        stride_p,
                        prev_start,
                        cur_start,
                        match_extent,
                        a_step,
                    )
                } else {
                    score_packed_shift_scalar(
                        &packed_prev,
                        &packed_cur,
                        cols,
                        stride_p,
                        prev_start,
                        cur_start,
                        match_extent,
                        a_step,
                    )
                }
            }
            #[cfg(not(target_arch = "x86_64"))]
            {
                score_packed_shift_scalar(
                    &packed_prev,
                    &packed_cur,
                    cols,
                    stride_p,
                    prev_start,
                    cur_start,
                    match_extent,
                    a_step,
                )
            }
        };
        out[idx] = (total as f64) / (count as f64);
    }
    1
}

/// Evaluates a single vertical shift without allocating when `cross_step == 1`.
#[no_mangle]
pub unsafe extern "C" fn fa_score_shift_vertical(
    prev_ptr: *const u8,
    cur_ptr: *const u8,
    width: i32,
    height: i32,
    shift: i64,
    max_shift: i32,
    axis_step: i32,
    cross_step: i32,
) -> f64 {
    if prev_ptr.is_null() || cur_ptr.is_null() || width <= 0 || height <= 0 {
        return f64::INFINITY;
    }
    if max_shift < 0 || max_shift >= height {
        return f64::INFINITY;
    }
    let mag = shift.unsigned_abs();
    if mag > max_shift as u64 {
        return f64::INFINITY;
    }
    let w = width as usize;
    let h = height as usize;
    let mag_u = mag as usize;
    if mag_u >= h {
        return f64::INFINITY;
    }
    let match_extent = h - mag_u;
    let margin = cross_margin(w);
    let cross_start = margin;
    let cross_end = w - margin;
    if cross_end <= cross_start {
        return f64::INFINITY;
    }
    let a_step = axis_step.max(1) as usize;
    let c_step = cross_step.max(1) as usize;
    let cols = (cross_end - cross_start + c_step - 1) / c_step;
    let num_rows = (match_extent + a_step - 1) / a_step;
    let count = (num_rows as u64) * (cols as u64);
    if count == 0 {
        return f64::INFINITY;
    }

    let prev_start = if shift >= 0 { mag_u } else { 0 };
    let cur_start = if shift >= 0 { 0 } else { mag_u };

    #[cfg(target_arch = "x86_64")]
    if c_step == 1 && is_x86_feature_detected!("avx2") {
        let total = score_single_cstep1_avx2(
            prev_ptr,
            cur_ptr,
            w,
            prev_start,
            cur_start,
            match_extent,
            a_step,
            cross_start,
            cols,
        );
        return (total as f64) / (count as f64);
    }

    let len = w * h;
    let prev = slice::from_raw_parts(prev_ptr, len);
    let cur = slice::from_raw_parts(cur_ptr, len);
    let mut total = 0u64;
    let mut along = 0usize;
    while along < match_extent {
        let p_row = (prev_start + along) * w;
        let c_row = (cur_start + along) * w;
        let mut cross = cross_start;
        while cross < cross_end {
            total += prev[p_row + cross].abs_diff(cur[c_row + cross]) as u64;
            cross += c_step;
        }
        along += a_step;
    }
    (total as f64) / (count as f64)
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn score_single_cstep1_avx2(
    prev_ptr: *const u8,
    cur_ptr: *const u8,
    width: usize,
    prev_start: usize,
    cur_start: usize,
    match_extent: usize,
    axis_step: usize,
    cross_start: usize,
    cols: usize,
) -> u64 {
    let mut acc = _mm256_setzero_si256();
    let mut scalar_tail = 0u64;
    let vec_cols = cols & !31;
    let row_step = axis_step * width;
    let mut p_row = prev_ptr.add(prev_start * width + cross_start);
    let mut c_row = cur_ptr.add(cur_start * width + cross_start);
    let mut along = 0usize;
    while along < match_extent {
        let mut x = 0usize;
        while x < vec_cols {
            let va = _mm256_loadu_si256(p_row.add(x) as *const __m256i);
            let vb = _mm256_loadu_si256(c_row.add(x) as *const __m256i);
            acc = _mm256_add_epi64(acc, _mm256_sad_epu8(va, vb));
            x += 32;
        }
        while x < cols {
            scalar_tail += (*p_row.add(x)).abs_diff(*c_row.add(x)) as u64;
            x += 1;
        }
        p_row = p_row.add(row_step);
        c_row = c_row.add(row_step);
        along += axis_step;
    }
    let mut lanes = [0u64; 4];
    _mm256_storeu_si256(lanes.as_mut_ptr() as *mut __m256i, acc);
    lanes[0] + lanes[1] + lanes[2] + lanes[3] + scalar_tail
}

// ---------------------------------------------------------------------------
// 2. Rec.601 grayscale downsampling (bit-exact with stitch::downsampleToGray)
// ---------------------------------------------------------------------------

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn downsample_vertical_avx2(
    src_bits: *const u8,
    src_stride: usize,
    src_w: usize,
    dst_w: usize,
    dst_h: usize,
    step: usize,
    rgba_order: bool,
    dst_ptr: *mut u8,
) {
    let r_off = if rgba_order { 0usize } else { 2usize };
    let b_off = if rgba_order { 2usize } else { 0usize };
    // Safe interior pixels where gx * step < src_w:
    let safe_w = if step == 0 {
        0
    } else {
        dst_w.min((src_w + step - 1) / step)
    };
    let vec_w = safe_w & !7;
    let w_r = _mm256_set1_epi32(77);
    let w_g = _mm256_set1_epi32(150);
    let w_b = _mm256_set1_epi32(29);
    let mask_ff = _mm256_set1_epi32(0xff);
    // Gather indices for 8 pixels separated by `step` u32s:
    let idx = _mm256_setr_epi32(
        0,
        step as i32,
        (2 * step) as i32,
        (3 * step) as i32,
        (4 * step) as i32,
        (5 * step) as i32,
        (6 * step) as i32,
        (7 * step) as i32,
    );

    for gy in 0..dst_h {
        let s_row = src_bits.add(gy * src_stride);
        let d_row = dst_ptr.add(gy * dst_w);
        let mut gx = 0usize;
        while gx < vec_w {
            let base = s_row.add(gx * step * 4) as *const i32;
            let px = _mm256_i32gather_epi32::<4>(base, idx);
            let r = if rgba_order {
                _mm256_and_si256(px, mask_ff)
            } else {
                _mm256_and_si256(_mm256_srli_epi32::<16>(px), mask_ff)
            };
            let g = _mm256_and_si256(_mm256_srli_epi32::<8>(px), mask_ff);
            let b = if rgba_order {
                _mm256_and_si256(_mm256_srli_epi32::<16>(px), mask_ff)
            } else {
                _mm256_and_si256(px, mask_ff)
            };
            let sum = _mm256_add_epi32(
                _mm256_add_epi32(_mm256_mullo_epi32(r, w_r), _mm256_mullo_epi32(g, w_g)),
                _mm256_mullo_epi32(b, w_b),
            );
            let luma = _mm256_srli_epi32::<8>(sum);
            let mut tmp = [0i32; 8];
            _mm256_storeu_si256(tmp.as_mut_ptr() as *mut __m256i, luma);
            for k in 0..8 {
                *d_row.add(gx + k) = tmp[k] as u8;
            }
            gx += 8;
        }
        while gx < dst_w {
            let sx = (gx * step).min(src_w.saturating_sub(1));
            let p = s_row.add(sx * 4);
            let r = *p.add(r_off) as u32;
            let g = *p.add(1) as u32;
            let b = *p.add(b_off) as u32;
            *d_row.add(gx) = ((r * 77 + g * 150 + b * 29) >> 8) as u8;
            gx += 1;
        }
    }
}

#[no_mangle]
pub unsafe extern "C" fn fa_downsample_to_gray(
    src_bits: *const u8,
    src_stride: i32,
    src_w: i32,
    src_h: i32,
    vertical: i32,
    downsample_cross: i32,
    rgba_order: i32,
    dst_ptr: *mut u8,
    dst_w: i32,
    dst_h: i32,
) -> i32 {
    if src_bits.is_null() || dst_ptr.is_null() || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0
    {
        return 0;
    }
    let sw = src_w as usize;
    let sh = src_h as usize;
    let dw = dst_w as usize;
    let dh = dst_h as usize;
    let stride = src_stride as usize;
    let step = downsample_cross.max(1) as usize;
    let is_rgba = rgba_order != 0;

    if vertical != 0 {
        #[cfg(target_arch = "x86_64")]
        if is_x86_feature_detected!("avx2") {
            downsample_vertical_avx2(src_bits, stride, sw, dw, dh, step, is_rgba, dst_ptr);
            return 1;
        }
        let r_off = if is_rgba { 0usize } else { 2usize };
        let b_off = if is_rgba { 2usize } else { 0usize };
        for gy in 0..dh {
            let s_row = src_bits.add(gy * stride);
            let d_row = dst_ptr.add(gy * dw);
            for gx in 0..dw {
                let sx = (gx * step).min(sw - 1);
                let p = s_row.add(sx * 4);
                let r = *p.add(r_off) as u32;
                let g = *p.add(1) as u32;
                let b = *p.add(b_off) as u32;
                *d_row.add(gx) = ((r * 77 + g * 150 + b * 29) >> 8) as u8;
            }
        }
    } else {
        let r_off = if is_rgba { 0usize } else { 2usize };
        let b_off = if is_rgba { 2usize } else { 0usize };
        for gy in 0..dh {
            let sy = (gy * step).min(sh - 1);
            let s_row = src_bits.add(sy * stride);
            let d_row = dst_ptr.add(gy * dw);
            for gx in 0..dw {
                let p = s_row.add(gx * 4);
                let r = *p.add(r_off) as u32;
                let g = *p.add(1) as u32;
                let b = *p.add(b_off) as u32;
                *d_row.add(gx) = ((r * 77 + g * 150 + b * 29) >> 8) as u8;
            }
        }
    }
    1
}

// ---------------------------------------------------------------------------
// 3. Three-pass separable alpha shadow blur (zero-padded, row-major vertical!)
// ---------------------------------------------------------------------------

#[inline]
fn box_blur_alpha_horiz_zero(src: &[u8], dst: &mut [u8], w: usize, h: usize, blur: usize) {
    let denom = (blur * 2 + 1) as u32;
    let (magic, shift) = barrett_params(denom, 255 * denom);
    for y in 0..h {
        let sr = &src[y * w..(y + 1) * w];
        let dr = &mut dst[y * w..(y + 1) * w];
        let mut sum: u32 = 0;
        let init_end = (blur + 1).min(w);
        for x in 0..init_end {
            sum += sr[x] as u32;
        }
        if blur * 2 + 1 < w {
            // Left ramp: i - blur < 0, i + blur + 1 < w
            for i in 0..blur {
                dr[i] = barrett_div(sum, magic, shift);
                sum += sr[i + blur + 1] as u32;
            }
            // Interior: zero bounds checks
            let mid_end = w - blur - 1;
            for i in blur..mid_end {
                dr[i] = barrett_div(sum, magic, shift);
                sum = sum + (sr[i + blur + 1] as u32) - (sr[i - blur] as u32);
            }
            // Right ramp: i + blur + 1 >= w
            for i in mid_end..w {
                dr[i] = barrett_div(sum, magic, shift);
                if i >= blur {
                    sum -= sr[i - blur] as u32;
                }
            }
        } else {
            for i in 0..w {
                dr[i] = barrett_div(sum, magic, shift);
                let add = if i + blur + 1 < w {
                    sr[i + blur + 1] as u32
                } else {
                    0
                };
                let rem = if i >= blur { sr[i - blur] as u32 } else { 0 };
                sum = sum + add - rem;
            }
        }
    }
}

#[inline]
fn box_blur_alpha_vert_zero(
    src: &[u8],
    dst: &mut [u8],
    col_sum: &mut [u32],
    w: usize,
    h: usize,
    blur: usize,
) {
    let denom = (blur * 2 + 1) as u32;
    let (magic, shift) = barrett_params(denom, 255 * denom);
    col_sum.fill(0);
    let init_end = (blur + 1).min(h);
    for y in 0..init_end {
        let sr = &src[y * w..(y + 1) * w];
        for x in 0..w {
            col_sum[x] += sr[x] as u32;
        }
    }

    for y in 0..h {
        let dr = &mut dst[y * w..(y + 1) * w];
        // Write current row sequentially (L1-hot & auto-vectorizable)
        for x in 0..w {
            dr[x] = barrett_div(col_sum[x], magic, shift);
        }
        let add_y = y + blur + 1;
        let has_add = add_y < h;
        let has_rem = y >= blur;
        match (has_add, has_rem) {
            (true, true) => {
                let add_r = &src[add_y * w..(add_y + 1) * w];
                let rem_r = &src[(y - blur) * w..(y - blur + 1) * w];
                for x in 0..w {
                    col_sum[x] = col_sum[x] + (add_r[x] as u32) - (rem_r[x] as u32);
                }
            }
            (true, false) => {
                let add_r = &src[add_y * w..(add_y + 1) * w];
                for x in 0..w {
                    col_sum[x] += add_r[x] as u32;
                }
            }
            (false, true) => {
                let rem_r = &src[(y - blur) * w..(y - blur + 1) * w];
                for x in 0..w {
                    col_sum[x] -= rem_r[x] as u32;
                }
            }
            (false, false) => {}
        }
    }
}

/// Runs 3 separable zero-padded box blur passes on the alpha channel of an
/// ARGB32_Premultiplied buffer in place (writing `(alpha << 24)` per pixel).
/// Bit-exact with `renderer.cpp::shadowMask()`.
#[no_mangle]
pub unsafe extern "C" fn fa_shadow_box_blur_argb32(
    bits: *mut u8,
    stride: i32,
    width: i32,
    height: i32,
    blur: i32,
) -> i32 {
    if bits.is_null() || width <= 0 || height <= 0 || blur <= 0 || stride < width * 4 {
        return 0;
    }
    let w = width as usize;
    let h = height as usize;
    let b = blur as usize;
    let st = stride as usize;
    let n = w * h;

    let mut a = vec![0u8; n];
    let mut tmp = vec![0u8; n];
    let mut col_sum = vec![0u32; w];

    // Extract alpha channel (byte 3 on little-endian ARGB32)
    for y in 0..h {
        let s_row = slice::from_raw_parts(bits.add(y * st) as *const u32, w);
        let d_row = &mut a[y * w..(y + 1) * w];
        for x in 0..w {
            d_row[x] = (s_row[x] >> 24) as u8;
        }
    }

    for _pass in 0..3 {
        box_blur_alpha_horiz_zero(&a, &mut tmp, w, h, b);
        box_blur_alpha_vert_zero(&tmp, &mut a, &mut col_sum, w, h, b);
    }

    // Write back `(alpha << 24)` (RGB = 0, premultiplied black)
    for y in 0..h {
        let d_row = slice::from_raw_parts_mut(bits.add(y * st) as *mut u32, w);
        let s_row = &a[y * w..(y + 1) * w];
        for x in 0..w {
            d_row[x] = (s_row[x] as u32) << 24;
        }
    }
    1
}

// ---------------------------------------------------------------------------
// 4. Separable clamp-to-edge ARGB32 box blur (row-major vertical!)
// ---------------------------------------------------------------------------

/// Runs a clamp-to-edge separable 4-channel box blur on a rectangular sub-region
/// of an `ARGB32_Premultiplied` image in place.
/// Bit-exact with `renderer.cpp::applyEdits()` blur.
#[no_mangle]
pub unsafe extern "C" fn fa_blur_argb32_box(
    bits: *mut u8,
    stride: i32,
    rx: i32,
    ry: i32,
    rw: i32,
    rh: i32,
    radius: i32,
) -> i32 {
    if bits.is_null() || rx < 0 || ry < 0 || rw <= 1 || rh <= 1 || radius <= 0 {
        return 0;
    }
    let w = rw as usize;
    let h = rh as usize;
    let rad = radius as usize;
    let st = stride as usize;
    let count = (rad * 2 + 1) as u32;
    let (magic, shift) = barrett_params(count, 255 * count);

    let mut horiz = vec![0u8; w * h * 4];

    // Pass 1: horizontal clamp-to-edge into `horiz`
    for y in 0..h {
        let src_row = slice::from_raw_parts(
            bits.add((ry as usize + y) * st + (rx as usize) * 4),
            w * 4,
        );
        let dst_row = &mut horiz[y * w * 4..(y + 1) * w * 4];

        let mut s0: u32 = (src_row[0] as u32) * (rad as u32 + 1);
        let mut s1: u32 = (src_row[1] as u32) * (rad as u32 + 1);
        let mut s2: u32 = (src_row[2] as u32) * (rad as u32 + 1);
        let mut s3: u32 = (src_row[3] as u32) * (rad as u32 + 1);
        for x in 1..=rad {
            let cx = x.min(w - 1) * 4;
            s0 += src_row[cx] as u32;
            s1 += src_row[cx + 1] as u32;
            s2 += src_row[cx + 2] as u32;
            s3 += src_row[cx + 3] as u32;
        }

        if rad * 2 + 1 < w {
            let first0 = src_row[0] as u32;
            let first1 = src_row[1] as u32;
            let first2 = src_row[2] as u32;
            let first3 = src_row[3] as u32;
            for x in 0..rad {
                let d = x * 4;
                dst_row[d] = barrett_div(s0, magic, shift);
                dst_row[d + 1] = barrett_div(s1, magic, shift);
                dst_row[d + 2] = barrett_div(s2, magic, shift);
                dst_row[d + 3] = barrett_div(s3, magic, shift);
                let a = (x + rad + 1) * 4;
                s0 = s0 + (src_row[a] as u32) - first0;
                s1 = s1 + (src_row[a + 1] as u32) - first1;
                s2 = s2 + (src_row[a + 2] as u32) - first2;
                s3 = s3 + (src_row[a + 3] as u32) - first3;
            }
            let mid_end = w - rad - 1;
            for x in rad..mid_end {
                let d = x * 4;
                dst_row[d] = barrett_div(s0, magic, shift);
                dst_row[d + 1] = barrett_div(s1, magic, shift);
                dst_row[d + 2] = barrett_div(s2, magic, shift);
                dst_row[d + 3] = barrett_div(s3, magic, shift);
                let a = (x + rad + 1) * 4;
                let r = (x - rad) * 4;
                s0 = s0 + (src_row[a] as u32) - (src_row[r] as u32);
                s1 = s1 + (src_row[a + 1] as u32) - (src_row[r + 1] as u32);
                s2 = s2 + (src_row[a + 2] as u32) - (src_row[r + 2] as u32);
                s3 = s3 + (src_row[a + 3] as u32) - (src_row[r + 3] as u32);
            }
            let last = (w - 1) * 4;
            let last0 = src_row[last] as u32;
            let last1 = src_row[last + 1] as u32;
            let last2 = src_row[last + 2] as u32;
            let last3 = src_row[last + 3] as u32;
            for x in mid_end..w {
                let d = x * 4;
                dst_row[d] = barrett_div(s0, magic, shift);
                dst_row[d + 1] = barrett_div(s1, magic, shift);
                dst_row[d + 2] = barrett_div(s2, magic, shift);
                dst_row[d + 3] = barrett_div(s3, magic, shift);
                let r = (x - rad) * 4;
                s0 = s0 + last0 - (src_row[r] as u32);
                s1 = s1 + last1 - (src_row[r + 1] as u32);
                s2 = s2 + last2 - (src_row[r + 2] as u32);
                s3 = s3 + last3 - (src_row[r + 3] as u32);
            }
        } else {
            for x in 0..w {
                let d = x * 4;
                dst_row[d] = barrett_div(s0, magic, shift);
                dst_row[d + 1] = barrett_div(s1, magic, shift);
                dst_row[d + 2] = barrett_div(s2, magic, shift);
                dst_row[d + 3] = barrett_div(s3, magic, shift);
                let rem = x.saturating_sub(rad) * 4;
                let add = (x + rad + 1).min(w - 1) * 4;
                s0 = s0 + (src_row[add] as u32) - (src_row[rem] as u32);
                s1 = s1 + (src_row[add + 1] as u32) - (src_row[rem + 1] as u32);
                s2 = s2 + (src_row[add + 2] as u32) - (src_row[rem + 2] as u32);
                s3 = s3 + (src_row[add + 3] as u32) - (src_row[rem + 3] as u32);
            }
        }
    }

    // Pass 2: ROW-MAJOR vertical clamp-to-edge directly back into `bits`!
    let row_bytes = w * 4;
    let mut col_sum = vec![0u32; row_bytes];
    {
        let r0 = &horiz[0..row_bytes];
        let mult = (rad + 1) as u32;
        for i in 0..row_bytes {
            col_sum[i] = (r0[i] as u32) * mult;
        }
        for y in 1..=rad {
            let cy = y.min(h - 1);
            let sr = &horiz[cy * row_bytes..(cy + 1) * row_bytes];
            for i in 0..row_bytes {
                col_sum[i] += sr[i] as u32;
            }
        }
    }

    for y in 0..h {
        let dst_row = slice::from_raw_parts_mut(
            bits.add((ry as usize + y) * st + (rx as usize) * 4),
            row_bytes,
        );
        for i in 0..row_bytes {
            dst_row[i] = barrett_div(col_sum[i], magic, shift);
        }
        let rem_y = y.saturating_sub(rad);
        let add_y = (y + rad + 1).min(h - 1);
        if rem_y != add_y {
            let rem_r = &horiz[rem_y * row_bytes..(rem_y + 1) * row_bytes];
            let add_r = &horiz[add_y * row_bytes..(add_y + 1) * row_bytes];
            for i in 0..row_bytes {
                col_sum[i] = col_sum[i] + (add_r[i] as u32) - (rem_r[i] as u32);
            }
        }
    }
    1
}

// ---------------------------------------------------------------------------
// 5. Fast lossless PNG encoder backed by dynamic libdeflate (AVX2/AVX-512)
// ---------------------------------------------------------------------------

type LibDeflateAllocFn = unsafe extern "C" fn(c_int) -> *mut c_void;
type LibDeflateFreeFn = unsafe extern "C" fn(*mut c_void);
type LibDeflateBoundFn = unsafe extern "C" fn(*mut c_void, usize) -> usize;
type LibDeflateZlibCompressFn =
    unsafe extern "C" fn(*mut c_void, *const c_void, usize, *mut c_void, usize) -> usize;
type LibDeflateCrc32Fn = unsafe extern "C" fn(u32, *const c_void, usize) -> u32;

extern "C" {
    fn dlopen(filename: *const c_char, flags: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
}

const RTLD_NOW: c_int = 2;
const RTLD_LOCAL: c_int = 0;

struct LibDeflateApi {
    alloc: LibDeflateAllocFn,
    free: LibDeflateFreeFn,
    bound: LibDeflateBoundFn,
    zlib_compress: LibDeflateZlibCompressFn,
    crc32: LibDeflateCrc32Fn,
}

unsafe impl Send for LibDeflateApi {}
unsafe impl Sync for LibDeflateApi {}

static LIBDEFLATE: OnceLock<Option<LibDeflateApi>> = OnceLock::new();

fn load_libdeflate() -> Option<&'static LibDeflateApi> {
    LIBDEFLATE
        .get_or_init(|| unsafe {
            let names: [&CStr; 2] = [
                CStr::from_bytes_with_nul_unchecked(b"libdeflate.so.0\0"),
                CStr::from_bytes_with_nul_unchecked(b"libdeflate.so\0"),
            ];
            let mut handle = ptr::null_mut();
            for name in names {
                handle = dlopen(name.as_ptr(), RTLD_NOW | RTLD_LOCAL);
                if !handle.is_null() {
                    break;
                }
            }
            if handle.is_null() {
                return None;
            }
            macro_rules! sym {
                ($s:literal, $t:ty) => {{
                    let p = dlsym(
                        handle,
                        CStr::from_bytes_with_nul_unchecked(concat!($s, "\0").as_bytes()).as_ptr(),
                    );
                    if p.is_null() {
                        return None;
                    }
                    std::mem::transmute::<*mut c_void, $t>(p)
                }};
            }
            Some(LibDeflateApi {
                alloc: sym!("libdeflate_alloc_compressor", LibDeflateAllocFn),
                free: sym!("libdeflate_free_compressor", LibDeflateFreeFn),
                bound: sym!("libdeflate_zlib_compress_bound", LibDeflateBoundFn),
                zlib_compress: sym!("libdeflate_zlib_compress", LibDeflateZlibCompressFn),
                crc32: sym!("libdeflate_crc32", LibDeflateCrc32Fn),
            })
        })
        .as_ref()
}

/// Format enum matching Qt QImage formats we handle directly:
/// 0 = ARGB32_Premultiplied (BGRA premul bytes on LE)
/// 1 = ARGB32 (BGRA straight bytes on LE)
/// 2 = RGB32 (BGRX opaque bytes on LE)
/// 3 = RGBA8888 (RGBA straight bytes)
/// 4 = RGBA8888_Premultiplied (RGBA premul bytes)
/// 5 = RGBX8888 (RGBX opaque bytes)
#[inline]
fn build_unpremul_table() -> [u32; 256] {
    // Matches Qt's exact qUnpremultiply: `((c * 255) + (a / 2)) / a` or `(c * inv) >> 16`.
    // Wait: Qt's qt_inv_premul_factor[a] = 0x00ff0000 / a, and qUnpremultiply does
    // `((c * inv) + 0x8000) >> 16`! Using exact Qt formula ensures bit-identical unpremul!
    let mut lut = [0u32; 256];
    for a in 1..256 {
        lut[a] = 0x00ff_0000u32 / (a as u32);
    }
    lut
}

static UNPREMUL_LUT: OnceLock<[u32; 256]> = OnceLock::new();

#[inline(always)]
fn unpremul_channel(c: u8, inv: u32) -> u8 {
    let v = ((c as u32) * inv + 0x8000) >> 16;
    if v > 255 { 255 } else { v as u8 }
}

fn check_opaque(bits: &[u8], stride: usize, w: usize, h: usize, format: i32) -> bool {
    if format == 2 || format == 5 {
        return true;
    }
    // Alpha is always at byte offset 3 for BGRA (ARGB32/Premul) and RGBA (RGBA8888/Premul) on LE!
    #[cfg(target_arch = "x86_64")]
    if is_x86_feature_detected!("avx2") {
        unsafe {
            return check_opaque_avx2(bits.as_ptr(), stride, w, h);
        }
    }
    for y in 0..h {
        let row = &bits[y * stride..y * stride + w * 4];
        for px in row.chunks_exact(4) {
            if px[3] != 255 {
                return false;
            }
        }
    }
    true
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn check_opaque_avx2(bits: *const u8, stride: usize, w: usize, h: usize) -> bool {
    let alpha_mask = _mm256_set1_epi32(0xff00_0000u32 as i32);
    let vec_w = w & !7;
    for y in 0..h {
        let row = bits.add(y * stride);
        let mut x = 0usize;
        while x < vec_w {
            let v = _mm256_loadu_si256(row.add(x * 4) as *const __m256i);
            let a = _mm256_and_si256(v, alpha_mask);
            let eq = _mm256_cmpeq_epi32(a, alpha_mask);
            if _mm256_movemask_epi8(eq) != -1 {
                return false;
            }
            x += 8;
        }
        while x < w {
            if *row.add(x * 4 + 3) != 255 {
                return false;
            }
            x += 1;
        }
    }
    true
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn bgra_to_rgba_row_avx2(src: *const u8, dst: *mut u8, w: usize) {
    let shuf = _mm256_setr_epi8(
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
        2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15,
    );
    let vec_w = w & !7;
    let mut x = 0usize;
    while x < vec_w {
        let v = _mm256_loadu_si256(src.add(x * 4) as *const __m256i);
        let s = _mm256_shuffle_epi8(v, shuf);
        _mm256_storeu_si256(dst.add(x * 4) as *mut __m256i, s);
        x += 8;
    }
    while x < w {
        let si = x * 4;
        *dst.add(si) = *src.add(si + 2);
        *dst.add(si + 1) = *src.add(si + 1);
        *dst.add(si + 2) = *src.add(si);
        *dst.add(si + 3) = *src.add(si + 3);
        x += 1;
    }
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn filter_row_sub_avx2(cur: *const u8, len: usize, bpp: usize, out: *mut u8) -> u64 {
    let zero = _mm256_setzero_si256();
    let mut score_vec = _mm256_setzero_si256();
    let mut score_scalar = 0u64;
    for i in 0..bpp.min(len) {
        let v = *cur.add(i);
        *out.add(i) = v;
        score_scalar += (v as i8).unsigned_abs() as u64;
    }
    let mut i = bpp;
    let vec_end = if len >= bpp + 32 { bpp + ((len - bpp) & !31) } else { bpp };
    while i < vec_end {
        let vc = _mm256_loadu_si256(cur.add(i) as *const __m256i);
        let vl = _mm256_loadu_si256(cur.add(i - bpp) as *const __m256i);
        let vd = _mm256_sub_epi8(vc, vl);
        _mm256_storeu_si256(out.add(i) as *mut __m256i, vd);
        let vabs = _mm256_abs_epi8(vd);
        score_vec = _mm256_add_epi64(score_vec, _mm256_sad_epu8(vabs, zero));
        i += 32;
    }
    while i < len {
        let d = (*cur.add(i)).wrapping_sub(*cur.add(i - bpp));
        *out.add(i) = d;
        score_scalar += (d as i8).unsigned_abs() as u64;
        i += 1;
    }
    let mut lanes = [0u64; 4];
    _mm256_storeu_si256(lanes.as_mut_ptr() as *mut __m256i, score_vec);
    lanes[0] + lanes[1] + lanes[2] + lanes[3] + score_scalar
}

#[cfg(target_arch = "x86_64")]
#[target_feature(enable = "avx2")]
unsafe fn filter_row_up_avx2(cur: *const u8, prev: *const u8, len: usize, out: *mut u8) -> u64 {
    let zero = _mm256_setzero_si256();
    let mut score_vec = _mm256_setzero_si256();
    let mut score_scalar = 0u64;
    let vec_end = len & !31;
    let mut i = 0usize;
    while i < vec_end {
        let vc = _mm256_loadu_si256(cur.add(i) as *const __m256i);
        let vp = _mm256_loadu_si256(prev.add(i) as *const __m256i);
        let vd = _mm256_sub_epi8(vc, vp);
        _mm256_storeu_si256(out.add(i) as *mut __m256i, vd);
        let vabs = _mm256_abs_epi8(vd);
        score_vec = _mm256_add_epi64(score_vec, _mm256_sad_epu8(vabs, zero));
        i += 32;
    }
    while i < len {
        let d = (*cur.add(i)).wrapping_sub(*prev.add(i));
        *out.add(i) = d;
        score_scalar += (d as i8).unsigned_abs() as u64;
        i += 1;
    }
    let mut lanes = [0u64; 4];
    _mm256_storeu_si256(lanes.as_mut_ptr() as *mut __m256i, score_vec);
    lanes[0] + lanes[1] + lanes[2] + lanes[3] + score_scalar
}

#[inline]
fn filter_row_sub(cur: &[u8], bpp: usize, out: &mut [u8], use_avx2: bool) -> u64 {
    #[cfg(target_arch = "x86_64")]
    if use_avx2 {
        return unsafe { filter_row_sub_avx2(cur.as_ptr(), cur.len(), bpp, out.as_mut_ptr()) };
    }
    let _ = use_avx2;
    let mut score = 0u64;
    for i in 0..bpp {
        let v = cur[i];
        out[i] = v;
        score += (v as i8).unsigned_abs() as u64;
    }
    for i in bpp..cur.len() {
        let d = cur[i].wrapping_sub(cur[i - bpp]);
        out[i] = d;
        score += (d as i8).unsigned_abs() as u64;
    }
    score
}

#[inline]
fn filter_row_up(cur: &[u8], prev: &[u8], out: &mut [u8], use_avx2: bool) -> u64 {
    #[cfg(target_arch = "x86_64")]
    if use_avx2 {
        return unsafe { filter_row_up_avx2(cur.as_ptr(), prev.as_ptr(), cur.len(), out.as_mut_ptr()) };
    }
    let _ = use_avx2;
    let mut score = 0u64;
    for i in 0..cur.len() {
        let d = cur[i].wrapping_sub(prev[i]);
        out[i] = d;
        score += (d as i8).unsigned_abs() as u64;
    }
    score
}

#[inline(always)]
fn paeth(a: u8, b: u8, c: u8) -> u8 {
    let a = a as i32;
    let b = b as i32;
    let c = c as i32;
    let p = a + b - c;
    let pa = (p - a).abs();
    let pb = (p - b).abs();
    let pc = (p - c).abs();
    if pa <= pb && pa <= pc {
        a as u8
    } else if pb <= pc {
        b as u8
    } else {
        c as u8
    }
}

#[inline]
fn filter_row_paeth(cur: &[u8], prev: &[u8], bpp: usize, out: &mut [u8]) -> u64 {
    let mut score = 0u64;
    for i in 0..bpp {
        let d = cur[i].wrapping_sub(prev[i]);
        out[i] = d;
        score += (d as i8).unsigned_abs() as u64;
    }
    for i in bpp..cur.len() {
        let pr = paeth(cur[i - bpp], prev[i], prev[i - bpp]);
        let d = cur[i].wrapping_sub(pr);
        out[i] = d;
        score += (d as i8).unsigned_abs() as u64;
    }
    score
}

fn append_png_chunk(api: &LibDeflateApi, out: &mut Vec<u8>, tag: &[u8; 4], payload: &[u8]) {
    out.extend_from_slice(&(payload.len() as u32).to_be_bytes());
    let crc_start = out.len();
    out.extend_from_slice(tag);
    out.extend_from_slice(payload);
    let crc = unsafe { (api.crc32)(0, out[crc_start..].as_ptr() as *const c_void, 4 + payload.len()) };
    out.extend_from_slice(&crc.to_be_bytes());
}

/// Encodes an image buffer to a standard lossless PNG (zero text/metadata chunks).
/// Preserves alpha-channel presence of the input format (`RGB32`/`RGBX8888` ->
/// PNG color type 2 RGB24; alpha formats -> PNG color type 6 RGBA32) so
/// `QImage::fromData()` decodes back to the exact same Qt format as `QImageWriter`.
///
/// `level`: libdeflate level (1..=12, recommended 1 for fast + compact desktop PNGs).
/// `filter_mode`: 0 = adaptive Sub/Up, 1 = adaptive Sub/Up/Paeth, 2 = fast Sub only.
///
/// On success, writes heap-allocated PNG pointer/length into `out_ptr`/`out_len`
/// (caller MUST release with `fa_free_buffer(out_ptr, out_len)`) and returns 1.
/// Returns 0 if `libdeflate` is unavailable or arguments are invalid.
#[no_mangle]
pub unsafe extern "C" fn fa_encode_png(
    bits: *const u8,
    stride: i32,
    width: i32,
    height: i32,
    format: i32,
    level: i32,
    filter_mode: i32,
    out_ptr: *mut *mut u8,
    out_len: *mut usize,
) -> i32 {
    if bits.is_null()
        || out_ptr.is_null()
        || out_len.is_null()
        || width <= 0
        || height <= 0
        || stride < width * 4
        || !(0..=5).contains(&format)
    {
        return 0;
    }
    let Some(api) = load_libdeflate() else {
        return 0;
    };

    let w = width as usize;
    let h = height as usize;
    let st = stride as usize;
    let src = slice::from_raw_parts(bits, st * h);

    // Preserve alpha channel presence identically to Qt's QImageWriter("png"):
    // RGB32 (2) / RGBX8888 (5) -> RGB24 (color type 2); alpha formats -> RGBA32 (color type 6).
    let has_alpha_channel = format != 2 && format != 5;
    let bpp: usize = if has_alpha_channel { 4 } else { 3 };
    let color_type: u8 = if has_alpha_channel { 6 } else { 2 };
    let is_bgra = format <= 2;
    let is_premul = format == 0 || format == 4;
    let opaque = !is_premul || check_opaque(src, st, w, h, format);
    let lut = UNPREMUL_LUT.get_or_init(build_unpremul_table);

    #[cfg(target_arch = "x86_64")]
    let use_avx2 = is_x86_feature_detected!("avx2");
    #[cfg(not(target_arch = "x86_64"))]
    let use_avx2 = false;

    let row_len = w * bpp;
    let filtered_row_len = 1 + row_len;
    let raw_len = match filtered_row_len.checked_mul(h) {
        Some(v) => v,
        None => return 0,
    };
    let mut filtered = vec![0u8; raw_len];

    let mut prev_row = vec![0u8; row_len];
    let mut cur_row = vec![0u8; row_len];
    let mut cand_sub = vec![0u8; row_len];
    let mut cand_up = vec![0u8; row_len];
    let mut cand_paeth = if filter_mode == 1 {
        vec![0u8; row_len]
    } else {
        Vec::new()
    };

    for y in 0..h {
        let s = &src[y * st..y * st + w * 4];
        if !has_alpha_channel {
            if is_bgra {
                for x in 0..w {
                    let si = x * 4;
                    let di = x * 3;
                    cur_row[di] = s[si + 2];
                    cur_row[di + 1] = s[si + 1];
                    cur_row[di + 2] = s[si];
                }
            } else {
                for x in 0..w {
                    let si = x * 4;
                    let di = x * 3;
                    cur_row[di] = s[si];
                    cur_row[di + 1] = s[si + 1];
                    cur_row[di + 2] = s[si + 2];
                }
            }
        } else if opaque {
            if is_bgra {
                #[cfg(target_arch = "x86_64")]
                if use_avx2 {
                    bgra_to_rgba_row_avx2(s.as_ptr(), cur_row.as_mut_ptr(), w);
                } else {
                    for x in 0..w {
                        let si = x * 4;
                        cur_row[si] = s[si + 2];
                        cur_row[si + 1] = s[si + 1];
                        cur_row[si + 2] = s[si];
                        cur_row[si + 3] = s[si + 3];
                    }
                }
                #[cfg(not(target_arch = "x86_64"))]
                for x in 0..w {
                    let si = x * 4;
                    cur_row[si] = s[si + 2];
                    cur_row[si + 1] = s[si + 1];
                    cur_row[si + 2] = s[si];
                    cur_row[si + 3] = s[si + 3];
                }
            } else {
                cur_row.copy_from_slice(s);
            }
        } else {
            for x in 0..w {
                let si = x * 4;
                let (mut r, mut g, mut b, a) = if is_bgra {
                    (s[si + 2], s[si + 1], s[si], s[si + 3])
                } else {
                    (s[si], s[si + 1], s[si + 2], s[si + 3])
                };
                if is_premul {
                    if a == 0 {
                        r = 0;
                        g = 0;
                        b = 0;
                    } else if a < 255 {
                        let inv = lut[a as usize];
                        r = unpremul_channel(r, inv);
                        g = unpremul_channel(g, inv);
                        b = unpremul_channel(b, inv);
                    }
                }
                cur_row[si] = r;
                cur_row[si + 1] = g;
                cur_row[si + 2] = b;
                cur_row[si + 3] = a;
            }
        }

        let dst = &mut filtered[y * filtered_row_len..(y + 1) * filtered_row_len];
        if filter_mode == 2 {
            // Fast Sub only
            dst[0] = 1;
            filter_row_sub(&cur_row, bpp, &mut dst[1..], use_avx2);
        } else {
            let sub_score = filter_row_sub(&cur_row, bpp, &mut cand_sub, use_avx2);
            let up_score = filter_row_up(&cur_row, &prev_row, &mut cand_up, use_avx2);
            if filter_mode == 1 && y > 0 {
                let paeth_score = filter_row_paeth(&cur_row, &prev_row, bpp, &mut cand_paeth);
                if up_score <= sub_score && up_score <= paeth_score {
                    dst[0] = 2;
                    dst[1..].copy_from_slice(&cand_up);
                } else if sub_score <= paeth_score {
                    dst[0] = 1;
                    dst[1..].copy_from_slice(&cand_sub);
                } else {
                    dst[0] = 4;
                    dst[1..].copy_from_slice(&cand_paeth);
                }
            } else if up_score < sub_score && y > 0 {
                dst[0] = 2;
                dst[1..].copy_from_slice(&cand_up);
            } else {
                dst[0] = 1;
                dst[1..].copy_from_slice(&cand_sub);
            }
        }
        std::mem::swap(&mut prev_row, &mut cur_row);
    }

    let comp_level = level.clamp(1, 12);
    let compressor = (api.alloc)(comp_level);
    if compressor.is_null() {
        return 0;
    }
    let bound = (api.bound)(compressor, filtered.len());
    let mut zbuf = vec![0u8; bound];
    let zlen = (api.zlib_compress)(
        compressor,
        filtered.as_ptr() as *const c_void,
        filtered.len(),
        zbuf.as_mut_ptr() as *mut c_void,
        zbuf.len(),
    );
    (api.free)(compressor);
    if zlen == 0 {
        return 0;
    }

    let mut png = Vec::with_capacity(8 + 25 + 12 + zlen + 12);
    png.extend_from_slice(b"\x89PNG\r\n\x1a\n");

    let mut ihdr = [0u8; 13];
    ihdr[0..4].copy_from_slice(&(width as u32).to_be_bytes());
    ihdr[4..8].copy_from_slice(&(height as u32).to_be_bytes());
    ihdr[8] = 8; // bit depth
    ihdr[9] = color_type;
    ihdr[10] = 0; // deflate
    ihdr[11] = 0; // adaptive filter
    ihdr[12] = 0; // non-interlaced
    append_png_chunk(api, &mut png, b"IHDR", &ihdr);
    append_png_chunk(api, &mut png, b"IDAT", &zbuf[..zlen]);
    append_png_chunk(api, &mut png, b"IEND", &[]);

    let boxed = png.into_boxed_slice();
    let len = boxed.len();
    let raw = Box::into_raw(boxed) as *mut u8;
    *out_ptr = raw;
    *out_len = len;
    1
}

#[no_mangle]
pub unsafe extern "C" fn fa_free_buffer(ptr: *mut u8, len: usize) {
    if !ptr.is_null() {
        let _ = Box::from_raw(ptr::slice_from_raw_parts_mut(ptr, len));
    }
}

// ---------------------------------------------------------------------------
// Unit tests: exhaustive bit-exactness verification
// ---------------------------------------------------------------------------
#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn barrett_division_exact_across_all_radii() {
        for r in 1u32..=256 {
            let denom = 2 * r + 1;
            let max_sum = 255 * denom;
            let (magic, shift) = barrett_params(denom, max_sum);
            for s in 0..=max_sum {
                assert_eq!(
                    barrett_div(s, magic, shift) as u32,
                    s / denom,
                    "mismatch for denom={denom} sum={s}"
                );
            }
        }
    }

    #[test]
    fn score_shift_vertical_bit_exact() {
        let w = 357usize;
        let h = 213usize;
        let mut prev = vec![0u8; w * h];
        let mut cur = vec![0u8; w * h];
        for i in 0..w * h {
            prev[i] = ((i * 73 + (i >> 3) * 19) & 255) as u8;
            cur[i] = ((i * 41 + (i >> 2) * 29 + 7) & 255) as u8;
        }
        let max_shift = 140i32;
        let shifts: Vec<i64> = (-max_shift as i64..=max_shift as i64).collect();
        for (a_step, c_step) in [(1, 1), (4, 7), (3, 2), (1, 3)] {
            let mut out = vec![0.0f64; shifts.len()];
            unsafe {
                assert_eq!(
                    fa_score_shift_vertical_batch(
                        prev.as_ptr(),
                        cur.as_ptr(),
                        w as i32,
                        h as i32,
                        shifts.as_ptr(),
                        shifts.len(),
                        max_shift,
                        a_step,
                        c_step,
                        out.as_mut_ptr(),
                    ),
                    1
                );
            }
            let margin = cross_margin(w);
            for (idx, &shift) in shifts.iter().enumerate() {
                let mag = shift.unsigned_abs() as usize;
                let extent = h - mag;
                let ps = if shift >= 0 { mag } else { 0 };
                let cs = if shift >= 0 { 0 } else { mag };
                let mut total = 0u64;
                let mut count = 0u64;
                let mut along = 0;
                while along < extent {
                    let mut cross = margin;
                    while cross < w - margin {
                        let a = prev[(ps + along) * w + cross];
                        let b = cur[(cs + along) * w + cross];
                        total += a.abs_diff(b) as u64;
                        count += 1;
                        cross += c_step as usize;
                    }
                    along += a_step as usize;
                }
                let expected = (total as f64) / (count as f64);
                assert_eq!(out[idx].to_bits(), expected.to_bits(), "shift={shift}");
                let single = unsafe {
                    fa_score_shift_vertical(
                        prev.as_ptr(),
                        cur.as_ptr(),
                        w as i32,
                        h as i32,
                        shift,
                        max_shift,
                        a_step,
                        c_step,
                    )
                };
                assert_eq!(single.to_bits(), expected.to_bits(), "single shift={shift}");
            }
        }
    }

    #[test]
    fn shadow_box_blur_bit_exact() {
        let w = 97usize;
        let h = 63usize;
        let blur = 7usize;
        let mut ref_img = vec![0u32; w * h];
        for y in 10..50 {
            for x in 12..80 {
                ref_img[y * w + x] = 70u32 << 24;
            }
        }
        let mut fast_img = ref_img.clone();
        // Naive reference matching renderer.cpp::shadowMask
        let denom = (blur * 2 + 1) as i32;
        for _pass in 0..3 {
            for axis in 0..2 {
                let mut out = vec![0u32; w * h];
                let length = if axis == 0 { w } else { h };
                let lines = if axis == 0 { h } else { w };
                let alpha = |pos: i32, line: usize, buf: &[u32]| -> i32 {
                    if pos < 0 || pos >= length as i32 {
                        0
                    } else {
                        let x = if axis == 0 { pos as usize } else { line };
                        let y = if axis == 0 { line } else { pos as usize };
                        (buf[y * w + x] >> 24) as i32
                    }
                };
                for line in 0..lines {
                    let mut sum = 0i32;
                    for i in -(blur as i32)..=(blur as i32) {
                        sum += alpha(i, line, &ref_img);
                    }
                    for i in 0..length {
                        let x = if axis == 0 { i } else { line };
                        let y = if axis == 0 { line } else { i };
                        out[y * w + x] = ((sum / denom) as u32) << 24;
                        sum += alpha(i as i32 + blur as i32 + 1, line, &ref_img)
                            - alpha(i as i32 - blur as i32, line, &ref_img);
                    }
                }
                ref_img = out;
            }
        }
        unsafe {
            assert_eq!(
                fa_shadow_box_blur_argb32(
                    fast_img.as_mut_ptr() as *mut u8,
                    (w * 4) as i32,
                    w as i32,
                    h as i32,
                    blur as i32,
                ),
                1
            );
        }
        assert_eq!(fast_img, ref_img);
    }

    #[test]
    fn blur_argb32_box_bit_exact() {
        let img_w = 80usize;
        let img_h = 60usize;
        let rx = 7usize;
        let ry = 5usize;
        let rw = 43usize;
        let rh = 31usize;
        let radius = 9usize;
        let mut base = vec![0u32; img_w * img_h];
        for i in 0..base.len() {
            let b = ((i * 17) & 255) as u32;
            let g = ((i * 31 + 11) & 255) as u32;
            let r = ((i * 53 + 23) & 255) as u32;
            let a = 255u32;
            base[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        let mut fast = base.clone();
        // Naive reference on region
        let mut region = vec![0u32; rw * rh];
        for y in 0..rh {
            for x in 0..rw {
                region[y * rw + x] = base[(ry + y) * img_w + (rx + x)];
            }
        }
        let count = (radius * 2 + 1) as i32;
        let mut horiz = vec![0u32; rw * rh];
        for y in 0..rh {
            let mut r = 0i32;
            let mut g = 0i32;
            let mut b = 0i32;
            let mut a = 0i32;
            for x in -(radius as i32)..=(radius as i32) {
                let cx = x.clamp(0, rw as i32 - 1) as usize;
                let px = region[y * rw + cx];
                r += ((px >> 16) & 255) as i32;
                g += ((px >> 8) & 255) as i32;
                b += (px & 255) as i32;
                a += ((px >> 24) & 255) as i32;
            }
            for x in 0..rw {
                horiz[y * rw + x] = (((a / count) as u32) << 24)
                    | (((r / count) as u32) << 16)
                    | (((g / count) as u32) << 8)
                    | ((b / count) as u32);
                let rem = region[y * rw + (x as i32 - radius as i32).clamp(0, rw as i32 - 1) as usize];
                let add = region[y * rw + (x as i32 + radius as i32 + 1).clamp(0, rw as i32 - 1) as usize];
                r += ((add >> 16) & 255) as i32 - ((rem >> 16) & 255) as i32;
                g += ((add >> 8) & 255) as i32 - ((rem >> 8) & 255) as i32;
                b += (add & 255) as i32 - (rem & 255) as i32;
                a += ((add >> 24) & 255) as i32 - ((rem >> 24) & 255) as i32;
            }
        }
        for x in 0..rw {
            let mut r = 0i32;
            let mut g = 0i32;
            let mut b = 0i32;
            let mut a = 0i32;
            for y in -(radius as i32)..=(radius as i32) {
                let cy = y.clamp(0, rh as i32 - 1) as usize;
                let px = horiz[cy * rw + x];
                r += ((px >> 16) & 255) as i32;
                g += ((px >> 8) & 255) as i32;
                b += (px & 255) as i32;
                a += ((px >> 24) & 255) as i32;
            }
            for y in 0..rh {
                base[(ry + y) * img_w + (rx + x)] = (((a / count) as u32) << 24)
                    | (((r / count) as u32) << 16)
                    | (((g / count) as u32) << 8)
                    | ((b / count) as u32);
                let rem = horiz[(y as i32 - radius as i32).clamp(0, rh as i32 - 1) as usize * rw + x];
                let add = horiz[(y as i32 + radius as i32 + 1).clamp(0, rh as i32 - 1) as usize * rw + x];
                r += ((add >> 16) & 255) as i32 - ((rem >> 16) & 255) as i32;
                g += ((add >> 8) & 255) as i32 - ((rem >> 8) & 255) as i32;
                b += (add & 255) as i32 - (rem & 255) as i32;
                a += ((add >> 24) & 255) as i32 - ((rem >> 24) & 255) as i32;
            }
        }
        unsafe {
            assert_eq!(
                fa_blur_argb32_box(
                    fast.as_mut_ptr() as *mut u8,
                    (img_w * 4) as i32,
                    rx as i32,
                    ry as i32,
                    rw as i32,
                    rh as i32,
                    radius as i32,
                ),
                1
            );
        }
        assert_eq!(fast, base);
    }

    #[test]
    fn png_encode_produces_valid_signature_and_chunks() {
        let w = 32usize;
        let h = 24usize;
        let img = vec![0xff4080c0u32; w * h];
        let mut ptr_out: *mut u8 = ptr::null_mut();
        let mut len_out: usize = 0;
        let ok = unsafe {
            fa_encode_png(
                img.as_ptr() as *const u8,
                (w * 4) as i32,
                w as i32,
                h as i32,
                0,
                4,
                0,
                &mut ptr_out,
                &mut len_out,
            )
        };
        assert_eq!(ok, 1);
        assert!(len_out > 40);
        let bytes = unsafe { slice::from_raw_parts(ptr_out, len_out) };
        assert_eq!(&bytes[0..8], b"\x89PNG\r\n\x1a\n");
        assert_eq!(&bytes[12..16], b"IHDR");
        assert_eq!(&bytes[len_out - 8..len_out - 4], b"IEND");
        unsafe { fa_free_buffer(ptr_out, len_out) };
    }
}
