//! C ABI shared by the Linux C++ module and browser WebAssembly smoke tests.

use std::mem::{MaybeUninit, size_of};
use std::slice;
use std::sync::Mutex;

use rubylight_pacing::PacingSession;

const OK: u32 = 0;
const INVALID_BUFFER: u32 = 1;

/// Returns the revision of the Rust interop ABI.
// SAFETY: This crate owns the unique `hermes_rust_abi_version` symbol.
#[unsafe(no_mangle)]
pub extern "C" fn hermes_rust_abi_version() -> u32 {
    1
}

/// Returns the forward distance in ticks between 32-bit RTP timestamps.
///
/// The subtraction wraps at 2³². The caller determines packet ordering.
// SAFETY: This crate owns the unique `hermes_rust_rtp_timestamp_distance` symbol.
#[unsafe(no_mangle)]
pub extern "C" fn hermes_rust_rtp_timestamp_distance(earlier: u32, later: u32) -> u32 {
    hermes_rtp::timestamp_distance(earlier, later)
}

/// Writes each forward distance from `earlier` to the caller's output buffer.
///
/// Status 0 means success. The counts must match and are measured in elements.
/// Equal zero counts succeed without accessing the pointers. Status 1 means an
/// invalid count, null or misaligned nonempty pointer, or overlapping range.
/// The function returns before writing any output on error.
///
/// # Safety
///
/// For nonempty buffers that pass validation, each pointer must designate a
/// range within one live allocation. The input must contain initialized
/// values and remain immutable throughout the call. The caller must grant
/// exclusive access to the writable output range, which may be uninitialized.
/// Both buffers remain caller-owned. The function retains neither pointer.
// SAFETY: This crate owns the unique `hermes_rust_rtp_timestamp_distances` symbol.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn hermes_rust_rtp_timestamp_distances(
    earlier: u32,
    later: *const u32,
    later_count: usize,
    distances: *mut u32,
    distance_count: usize,
) -> u32 {
    if later_count != distance_count {
        return INVALID_BUFFER;
    }
    if later_count == 0 {
        return OK;
    }
    if later.is_null() || distances.is_null() || !later.is_aligned() || !distances.is_aligned() {
        return INVALID_BUFFER;
    }

    let Some(byte_count) = later_count
        .checked_mul(size_of::<u32>())
        .filter(|&bytes| bytes <= isize::MAX as usize)
    else {
        return INVALID_BUFFER;
    };
    let (input_start, output_start) = (later.addr(), distances.addr());
    let (Some(input_end), Some(output_end)) = (
        input_start.checked_add(byte_count),
        output_start.checked_add(byte_count),
    ) else {
        return INVALID_BUFFER;
    };
    if input_start < output_end && output_start < input_end {
        return INVALID_BUFFER;
    }

    // SAFETY: Both pointers are aligned, non-null and have bounded, disjoint
    // ranges. The caller guarantees allocation validity and the documented
    // access rules. MaybeUninit permits writing without reading the output.
    let (later, distances) = unsafe {
        (
            slice::from_raw_parts(later, later_count),
            slice::from_raw_parts_mut(distances.cast::<MaybeUninit<u32>>(), distance_count),
        )
    };
    for (output, distance) in distances
        .iter_mut()
        .zip(hermes_rtp::timestamp_distances(earlier, later))
    {
        output.write(distance);
    }
    OK
}

/// Opaque thread-safe handle to a per-session Rubylight pacing controller.
pub struct HermesPacingSession {
    inner: Mutex<PacingSession>,
}

/// C-compatible pacing decision returned for one video frame.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct HermesPacingDecision {
    pub rate_bps: u64,
    pub batch_packets: u32,
    pub throttled: u8,
}

/// Create a per-session pacing controller. Free with [`hermes_rust_pacing_destroy`].
// SAFETY: This crate owns the unique `hermes_rust_pacing_create` symbol.
#[unsafe(no_mangle)]
pub extern "C" fn hermes_rust_pacing_create(
    configured_kbps: u32,
    stream_bitrate_kbps: u32,
    host_link_bps: u64,
    wifi_hint: u8,
    client_link_bps: u64,
) -> *mut HermesPacingSession {
    let session = PacingSession::new(
        configured_kbps,
        stream_bitrate_kbps,
        host_link_bps,
        wifi_hint != 0,
        client_link_bps,
    );
    Box::into_raw(Box::new(HermesPacingSession {
        inner: Mutex::new(session),
    }))
}

/// Destroy a pacing controller created by [`hermes_rust_pacing_create`].
///
/// # Safety
/// `session` must be either null or a pointer returned by [`hermes_rust_pacing_create`]
/// that has not already been destroyed and is no longer accessed concurrently.
// SAFETY: This crate owns the unique `hermes_rust_pacing_destroy` symbol.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn hermes_rust_pacing_destroy(session: *mut HermesPacingSession) {
    if !session.is_null() {
        // SAFETY: Caller guarantees unique ownership of a live handle from `Box::into_raw`.
        unsafe {
            drop(Box::from_raw(session));
        }
    }
}

/// Notify the controller of an unrecoverable frame loss reported by the client.
///
/// # Safety
/// `session` must be null or a live pointer from [`hermes_rust_pacing_create`].
// SAFETY: This crate owns the unique `hermes_rust_pacing_on_frame_loss` symbol.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn hermes_rust_pacing_on_frame_loss(
    session: *mut HermesPacingSession,
    frame_index: u32,
    frame_period_ns: u64,
    now_ns: u64,
) {
    let Some(handle) = (unsafe { session.as_ref() }) else {
        return;
    };
    if let Ok(mut guard) = handle.inner.lock() {
        guard.on_frame_loss(frame_index, frame_period_ns, now_ns);
    }
}

/// Compute pacing rate and batch size for a frame about to be sent.
///
/// # Safety
/// `session` must be null or a live pointer from [`hermes_rust_pacing_create`].
// SAFETY: This crate owns the unique `hermes_rust_pacing_on_frame_send` symbol.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn hermes_rust_pacing_on_frame_send(
    session: *mut HermesPacingSession,
    frame_index: u32,
    is_keyframe: u8,
    now_ns: u64,
    fec_percentage: u32,
    packet_payload_bytes: u32,
    is_ipv6: u8,
) -> HermesPacingDecision {
    let Some(handle) = (unsafe { session.as_ref() }) else {
        return HermesPacingDecision {
            rate_bps: 800_000_000,
            batch_packets: 46,
            throttled: 0,
        };
    };
    let Ok(mut guard) = handle.inner.lock() else {
        return HermesPacingDecision {
            rate_bps: 800_000_000,
            batch_packets: 46,
            throttled: 0,
        };
    };
    let decision = guard.on_frame_send(
        frame_index,
        is_keyframe != 0,
        now_ns,
        fec_percentage,
        packet_payload_bytes,
        is_ipv6 != 0,
    );
    HermesPacingDecision {
        rate_bps: decision.rate_bps,
        batch_packets: decision.batch_packets,
        throttled: u8::from(decision.throttled),
    }
}

/// Compute byte-accurate nanosecond pacing offset for `bytes_sent` at `rate_bps`.
// SAFETY: This crate owns the unique `hermes_rust_pacing_offset_ns` symbol.
#[unsafe(no_mangle)]
pub extern "C" fn hermes_rust_pacing_offset_ns(bytes_sent: u64, rate_bps: u64) -> u64 {
    rubylight_pacing::pacing_offset_ns(bytes_sent, rate_bps)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr::{null, null_mut, without_provenance};

    #[test]
    fn reports_abi_revision() {
        assert_eq!(hermes_rust_abi_version(), 1);
    }

    #[test]
    fn measures_forward_rtp_timestamp_distance() {
        assert_eq!(hermes_rust_rtp_timestamp_distance(u32::MAX - 1, 1), 3);
    }

    #[test]
    fn writes_distances_to_caller_storage() {
        let timestamps = [u32::MAX - 1, u32::MAX, 0, 1, 0x7fff_fffe];
        let mut output = [MaybeUninit::<u32>::uninit(); 5];

        // SAFETY: Both buffers are live and disjoint. The output is writable.
        let status = unsafe {
            hermes_rust_rtp_timestamp_distances(
                u32::MAX - 1,
                timestamps.as_ptr(),
                timestamps.len(),
                output.as_mut_ptr().cast(),
                output.len(),
            )
        };

        assert_eq!(status, OK);
        // SAFETY: A successful call initializes every output element.
        let output = output.map(|distance| unsafe { distance.assume_init() });
        assert_eq!(output, [0, 1, 2, 3, 0x8000_0000]);
    }

    #[test]
    fn empty_accepts_null_buffers() {
        // SAFETY: The zero counts allow null pointers.
        let status = unsafe { hermes_rust_rtp_timestamp_distances(0, null(), 0, null_mut(), 0) };
        assert_eq!(status, OK);
    }

    #[test]
    fn rejects_malformed_ranges_before_writing() {
        let timestamps = [1_u32, 2, 3];
        let mut output = [42_u32; 3];
        let input = timestamps.as_ptr();
        let output_pointer = output.as_mut_ptr();
        let misaligned = input.cast::<u8>().wrapping_add(1).cast();
        let wrapping = without_provenance::<u32>(usize::MAX & !3);
        let oversized = isize::MAX as usize / size_of::<u32>() + 1;

        for (input, input_count, output, output_count) in [
            (input, 2, output_pointer, 3),
            (null(), 3, output_pointer, 3),
            (input, 3, null_mut(), 3),
            (misaligned, 3, output_pointer, 3),
            (wrapping, 3, output_pointer, 3),
            (input, oversized, output_pointer, oversized),
            (input, usize::MAX, output_pointer, usize::MAX),
        ] {
            // SAFETY: Each invalid range fails validation without pointer access.
            let status = unsafe {
                hermes_rust_rtp_timestamp_distances(0, input, input_count, output, output_count)
            };
            assert_eq!(status, INVALID_BUFFER);
        }
        assert_eq!(output, [42; 3]);
    }

    #[test]
    fn rejects_overlap_before_writing() {
        let mut timestamps = [1_u32, 2, 3, 4];
        let input = timestamps.as_mut_ptr();
        let overlap = input.wrapping_add(1);
        // SAFETY: The overlapping live ranges are rejected before pointer access.
        let status = unsafe { hermes_rust_rtp_timestamp_distances(0, input, 3, overlap, 3) };
        assert_eq!(status, INVALID_BUFFER);
        assert_eq!(timestamps, [1, 2, 3, 4]);
    }
}
