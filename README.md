# asix-usb-nic-linux-driver

> Drafted with AI assistance; treat this README as machine-assisted.

## Overview
* Fork of `ASIXElectronics/asix-usb-nic-linux-driver` for personal hardware, kept public in case it helps someone.
* Non-profit. Upstream behavior is not preserved.

## Development
* Cautious AI-assisted editing backed by manual review and hardware testing. Not blind vibecoding.

## Changes and Scope
* Bug fixes, Linux 7.0+ adjustments, offload/RX/URB/PTP fixes, legacy/compat pruning, and code simplification.
* Supported: 7.0+. Older kernels: untested. Newer kernels: may break. Primary testing target: 7.0.
* Intended for standard Linux hosts. Embedded setups are not targeted and may fail (unverified).

## Hardware
* Tested only on AX88179B, likely will work on AX88179A too. Other ASIX chips are unverified with no plans to add them.
* Requires USB 3.2. Expected to fail on USB 1.1 and 2.0 (relies on USB 3.2 advanced features; untested).

## Build and Install
* `Makefile` and DKMS config present; DKMS ideally requires a custom script not in the repo (easy to write or vibecode yourself).
* Clang is the primary/supported compiler. GCC is not recommended and may be unstable.
* First-time user paths and install scripts are unverified and may be broken.

## Driver Statistics
* Run `ethtool -S <interface>` to view 231 alphabetically sorted counters, gauges, rates, and latency summaries.
* Counters are cumulative since device initialization; `*_current`, `*_max`, feature flags, queue depths, coalescing values, and link state are gauges. Rates are packets/s and decimal Mbit/s, sampled every 50 ms while adaptive RX coalescing is enabled and every second otherwise.
* `*_bytes` values are bytes. `*_urb_bytes` count transferred USB payload bytes, including driver headers and alignment padding; `rx_urb_size` is the configured receive transfer size.
* `*_ns_avg`, `*_ns_max`, and `*_ns_p50/p95/p99` report driver-observed latency in nanoseconds; matching `*_ns_samples` counters show their sample counts where the older `tx_urb_comp_count` does not already provide it. Percentiles are approximate, based on log2 microsecond buckets that saturate above 32.768 ms. URB latency includes USB scheduling/completion delay, and synchronous control latency includes runtime-PM acquisition overhead.
* `rx_crc_errors` counts frames without the device's RX-OK indication. `rx_checksum_errors` counts distinct checksum status flags (`CE`, L3 error, or L4 error); these are not the same condition. `rx_csum_hw_verified` counts packets marked `CHECKSUM_UNNECESSARY`. `rx_csum_sw_fallback` means the packet was left with `CHECKSUM_NONE` for later stack processing; it does not claim software verification has already happened.
* `rx_bad_*` counters isolate malformed USB RX framing, header, packet-length, and PTP-timestamp cases. `rx_hw_drop_*` distinguishes flagged frames passed under RXALL from frames actually discarded. `rx_queue_overflow_*` counts packet-level drops from the driver's software backlog.
* `bulkin_*`, `bulkout_*`, and `bulkint_*` are successful/error completions for RX bulk, TX bulk, and interrupt-in URBs, respectively.
* `eee_status_errors` distinguishes failed EEE status reads from an inactive EEE link; `eee_apply_errors` counts failed EEE configuration or renegotiation. EEE advertisement changes are rejected; `ethtool --set-eee` can only toggle EEE using the current advertised modes.
* Adaptive-coalescing counters show target-band samples, applied changes, direction, failed writes, and hardware-timer saturation samples. `rx_coalesce_timer_ticks` is the applied hardware timer value; `rx_coalesce_usecs` is the cached microsecond setting.
* PTP counters remain zero when hardware timestamping is unavailable. Flow-control values report whether RX/TX pause is enabled on the active link; the hardware does not expose pause-frame totals here.

## Support
* Best-effort, no SLA. May stay alive for a very long time if there is something to do, the adapter is kept, and burnout does not hit; stops otherwise.

## License
* License terms follow the upstream repository's license files; check there before redistribution.
