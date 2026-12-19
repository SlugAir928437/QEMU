//! C ABI for `util/bufferiszero.c`: drop-in replacements with the original names and signatures, generated
//! by rust-anything from `rust-anything.json`. All of the crate's `unsafe` code lives in this file.

pub mod port;

mod __rust_anything_c_abi {

    /// A `const` byte pointer and its length as a slice; empty for `NULL` or a zero length.
    pub(super) fn bytes<'a>(ptr: *const u8, len: usize) -> &'a [u8] {
        if ptr.is_null() || len == 0 || len > isize::MAX as usize {
            return &[];
        }

        // SAFETY: the C API passes `len` readable bytes at `ptr` that stay valid for the call;
        // NULL and lengths above `isize::MAX` are handled above.
        unsafe { std::slice::from_raw_parts(ptr, len) }
    }

    /// A C length as `usize`; a negative length is zero.
    pub(super) fn len<T: TryInto<usize>>(n: T) -> usize {
        n.try_into().unwrap_or(0)
    }
}

/// `bool buffer_is_zero_ool(const void *buf, size_t len)` (`util/bufferiszero.c:89`).
#[cfg(not(feature = "shadow"))]
// SAFETY: exported under the C name it replaces: link it instead of the original object.
#[unsafe(no_mangle)]
pub extern "C" fn buffer_is_zero_ool(buf: *const std::ffi::c_void, len: usize) -> bool {
    port::buffer_is_zero_ool(crate::__rust_anything_c_abi::bytes(
        buf.cast::<u8>(),
        crate::__rust_anything_c_abi::len(len),
    ))
}

/// `buffer_is_zero_ool` as `rust_anything_buffer_is_zero_ool`, for shadow builds beside the original.
// SAFETY: a name no C code defines.
#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_buffer_is_zero_ool(
    buf: *const std::ffi::c_void,
    len: usize,
) -> bool {
    port::buffer_is_zero_ool(crate::__rust_anything_c_abi::bytes(
        buf.cast::<u8>(),
        crate::__rust_anything_c_abi::len(len),
    ))
}

/// `bool buffer_is_zero_ge256(const void *buf, size_t len)` (`util/bufferiszero.c:108`).
#[cfg(not(feature = "shadow"))]
// SAFETY: exported under the C name it replaces: link it instead of the original object.
#[unsafe(no_mangle)]
pub extern "C" fn buffer_is_zero_ge256(buf: *const std::ffi::c_void, len: usize) -> bool {
    port::buffer_is_zero_ge256(crate::__rust_anything_c_abi::bytes(
        buf.cast::<u8>(),
        crate::__rust_anything_c_abi::len(len),
    ))
}

/// `buffer_is_zero_ge256` as `rust_anything_buffer_is_zero_ge256`, for shadow builds beside the original.
// SAFETY: a name no C code defines.
#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_buffer_is_zero_ge256(
    buf: *const std::ffi::c_void,
    len: usize,
) -> bool {
    port::buffer_is_zero_ge256(crate::__rust_anything_c_abi::bytes(
        buf.cast::<u8>(),
        crate::__rust_anything_c_abi::len(len),
    ))
}

/// `bool test_buffer_is_zero_next_accel(void)` (`util/bufferiszero.c:113`).
#[cfg(not(feature = "shadow"))]
// SAFETY: exported under the C name it replaces: link it instead of the original object.
#[unsafe(no_mangle)]
pub extern "C" fn test_buffer_is_zero_next_accel() -> bool {
    port::test_buffer_is_zero_next_accel()
}

/// `test_buffer_is_zero_next_accel` as `rust_anything_test_buffer_is_zero_next_accel`, for shadow builds beside the original.
// SAFETY: a name no C code defines.
#[unsafe(no_mangle)]
pub extern "C" fn rust_anything_test_buffer_is_zero_next_accel() -> bool {
    port::test_buffer_is_zero_next_accel()
}
