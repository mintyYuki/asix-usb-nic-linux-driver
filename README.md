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

## Support
* Best-effort, no SLA. May stay alive for a very long time if there is something to do, the adapter is kept, and burnout does not hit; stops otherwise.

## License
* License terms follow the upstream repository's license files; check there before redistribution.
