//! The Rust port of `util/bufferiszero.c`: safe Rust; `lib.rs` exports each function under its C name.
//!
//! Replace each `unimplemented!` with the port of the C function. C has no error channel:
//! return what the C code returns, and never panic (a panic aborts at the C boundary).

#![forbid(unsafe_code)]

use std::sync::atomic::{AtomicUsize, Ordering};

/// Number of accelerators in the x86_64 table: int_ge256, sse2, avx2 (CONFIG_AVX2_OPT).
const N_ACCEL: usize = 3;

/// Index of the currently selected accelerator, mirroring `accel_index`.
/// `best_accel()` on an AVX2 host starts at `N_ACCEL - 1` (2).
static ACCEL_INDEX: AtomicUsize = AtomicUsize::new(N_ACCEL - 1);

#[inline]
fn ldl_he_p(buf: &[u8], off: usize) -> u32 {
    let mut b = [0u8; 4];
    b.copy_from_slice(&buf[off..off + 4]);
    u32::from_ne_bytes(b)
}

#[inline]
fn ldq_he_p(buf: &[u8], off: usize) -> u64 {
    let mut b = [0u8; 8];
    b.copy_from_slice(&buf[off..off + 8]);
    u64::from_ne_bytes(b)
}

/// `QEMU_ALIGN_PTR_DOWN(p, 8)` as a byte offset into `buf`, using the real address.
#[inline]
fn align_down8(buf: &[u8], off: usize) -> usize {
    let addr = buf.as_ptr() as usize + off;
    (addr & !7usize) - buf.as_ptr() as usize
}

fn buffer_is_zero_int_lt256(buf: &[u8], len: usize) -> bool {
    if len <= 8 {
        return (ldl_he_p(buf, 0) | ldl_he_p(buf, len - 4)) == 0;
    }
    let mut t = ldq_he_p(buf, 0) | ldq_he_p(buf, len - 8);
    let mut p = align_down8(buf, 8);
    let e = align_down8(buf, len - 1);
    while p < e {
        t |= ldq_he_p(buf, p);
        p += 8;
    }
    t == 0
}

fn buffer_is_zero_int_ge256(buf: &[u8], len: usize) -> bool {
    let mut t = ldq_he_p(buf, 0) | ldq_he_p(buf, len - 8);
    let mut p = align_down8(buf, 8);
    let e = align_down8(buf, len - 1);

    for i in 1..=7 {
        t |= ldq_he_p(buf, e - 8 * i);
    }

    loop {
        if t != 0 {
            return false;
        }
        t = ldq_he_p(buf, p)
            | ldq_he_p(buf, p + 8)
            | ldq_he_p(buf, p + 16)
            | ldq_he_p(buf, p + 24)
            | ldq_he_p(buf, p + 32)
            | ldq_he_p(buf, p + 40)
            | ldq_he_p(buf, p + 48)
            | ldq_he_p(buf, p + 56);
        p += 64;
        if p >= e - 56 {
            break;
        }
    }
    t == 0
}

/// The accelerator entry: all three x86_64 implementations (int_ge256, sse2, avx2)
/// return whether every byte of `buf[..len]` is zero, so the result is accelerator-independent.
fn buffer_is_zero_accel(buf: &[u8], len: usize) -> bool {
    buffer_is_zero_int_ge256(buf, len)
}

/// Port of `bool buffer_is_zero_ool(const void *buf, size_t len)` (`util/bufferiszero.c:89`).
///
/// `buf`: the bytes the C code reads, as long as its length parameter says.
pub fn buffer_is_zero_ool(buf: &[u8]) -> bool {
    let len = buf.len();
    if len == 0 {
        return true;
    }
    if !buffer_is_zero_sample3(buf, len) {
        return false;
    }
    /* All bytes are covered for any len <= 3.  */
    if len <= 3 {
        return true;
    }
    if len >= 256 {
        return buffer_is_zero_accel(buf, len);
    }
    buffer_is_zero_int_lt256(buf, len)
}

/// Port of `bool buffer_is_zero_ge256(const void *buf, size_t len)` (`util/bufferiszero.c:108`).
///
/// `buf`: the bytes the C code reads, as long as its length parameter says.
pub fn buffer_is_zero_ge256(buf: &[u8]) -> bool {
    buffer_is_zero_accel(buf, buf.len())
}

/// Port of `bool test_buffer_is_zero_next_accel(void)` (`util/bufferiszero.c:113`).
pub fn test_buffer_is_zero_next_accel() -> bool {
    loop {
        let cur = ACCEL_INDEX.load(Ordering::Relaxed);
        if cur == 0 {
            return false;
        }
        if ACCEL_INDEX
            .compare_exchange(cur, cur - 1, Ordering::Relaxed, Ordering::Relaxed)
            .is_ok()
        {
            return true;
        }
    }
}

/// Port of `buffer_is_zero_sample3` (`include/qemu/cutils.h`): short-circuiting byte tests.
#[inline]
fn buffer_is_zero_sample3(buf: &[u8], len: usize) -> bool {
    buf[0] == 0 && buf[len - 1] == 0 && buf[len / 2] == 0
}
