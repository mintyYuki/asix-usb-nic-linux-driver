# ASIX USB to 2.5G/Gigabit/Fast Ethernet Linux driver (`ax_usb_nic.ko`) — AX88179B Low-CPU / 64 KiB Batching & Kernel Stability Fork

> **Hardware Scope — AX88179B ONLY:** This fork is built and tested **exclusively on the ASIX AX88179B** (`0B95:1790`, `bcdDevice 0x0200`). All other controllers in the tree (`AX88279A`, `AX88279`, `AX88179A`, `AX88178A`, `AX88772E/D`) are **completely untested** and will likely be stripped out in future cleanups along with unused `#ifdef` blocks and extra config clutter so the codebase stays simple and easy to follow.

> **Warning / Use at Your Own Risk:** This is an experimental, fun niche fork tuned for maximum USB 3.2 URB packing and minimal CPU load on weak hosts. It **can panic/crash your kernel** if things go wrong—**do not** run this in production or anywhere uptime matters and crashes are unacceptable. That said, in personal testing it has been running stable.

## What Changed vs Upstream ASIX `4.1.0`

### 1. Throughput, 64 KiB URB Batching & Adaptive Coalescing (`AX88179B`)
- **64 KiB TX & RX URB Batching (`TX_CASECADES_SIZE = 64 KiB`, `AX88179A_BUF_RX_SIZE = 66 KiB`, HW watermark `0x1F`):**
  - Packs ~41 standard 1500-byte frames per USB 3.2 Bulk URB (`~62.6 KiB` RX / `~65–67 KiB` TX) instead of flushing small 12–16 KiB chunks, hitting the single-TRB 64 KiB xHCI sweet spot.
  - Cuts xHCI interrupts and NAPI/softirq overhead dramatically—dropping gigabit RX CPU usage on an old, weak CPU from **~50% down to ~10–20%** with slightly higher raw throughput.
- **Adaptive RX Interrupt Coalescing (`ethtool -C <iface> adaptive-rx on/off`):**
  - Adds standard `ethtool` `adaptive-rx` support (`on` by default) driven by a 50 ms `delayed_work` telemetry loop (`ax88179a_adaptive_rx_work`) that adjusts `AX_RX_BULKIN_QTIMR_LOW` without shrinking buffers:
    - **Idle (`< 800 pps` & `< 5 Mbps`):** `1 µs` (`timer = 1` tick / `800 ns`) for instant short-packet flushes and lowest possible idle ping.
    - **Light burst (`< 5,000 pps` & `< 50 Mbps`):** `250 µs`.
    - **High-PPS / small frames (`>= 15,000 pps` & `< 300 Mbps`, e.g. 50–100 Mbps @ MSS 128):** `2400 µs` (keeps interrupts around ~900–1000/s even at 100k+ PPS).
    - **Medium-high bulk (`50–650 Mbps`):** `1600 µs`.
    - **Line-rate bulk (`>= 650 Mbps`):** `800 µs`.
  - Ramps up immediately (50 ms) on traffic spikes and uses 3-sample (150 ms) hysteresis on ramp-down. Manual override works via `ethtool -C <iface> adaptive-rx off rx-usecs <N>`.
- **Configurable TX Coalescing & In-Flight Self-Clocking (`ethtool -C <iface> tx-usecs <N> tx-frames <M>`):**
  - Adds per-queue `hrtimer` TX coalescing (default `100 µs` / `128` frames) with in-flight USB URB self-clocking (`tx_inflight`) so small non-GSO packets batch into multi-packet URBs instead of firing 1 URB per packet.
  - Immediately flushes GSO superpackets (`skb_is_gso`) and large frames (`>= 4096` bytes) with `0 µs` timer delay so TCP TSO and UDP GSO (`UDP_SEGMENT`) hit full gigabit line rate.
  - Exposes 18 granular TX/RX batching, GSO, and NAPI profiling counters in `ethtool -S <iface>` (`tx_urb_submits`, `tx_hrtimer_fires`, `tx_gso_pkts`, `tx_non_gso_pkts`, `tx_max_batch_pkts`, `tx_max_batch_bytes`, etc.).

### 2. Empirically Verified Offloads (`ethtool -k` & QEMU USB Passthrough Testing)
- **Full Offload Suite Enabled by Default:** Enables `NETIF_F_HW_CSUM`, `TSO6`, `TSO_ECN`, `TSO_MANGLEID`, `GSO_ACCECN`, `RXCSUM`, `HIGHDMA`, `NTUPLE`, `RXHASH`, `GSO_ROBUST`, `GSO_PARTIAL`, `GRO_HW`, `GRO_FRAGLIST`, `GSO_FRAGLIST`, `GSO_IPXIP4/6`, `GSO_GRE`, `GSO_GRE_CSUM`, `GSO_UDP_TUNNEL`, `GSO_UDP_TUNNEL_CSUM`, `GSO_TUNNEL_REMCSUM`, `GSO_SCTP`, `SCTP_CRC`, `GSO_ESP`, `GSO_UDP_L4`, `HW_TC`, `RX_UDP_TUNNEL_PORT`, `LOOPBACK`, `HW_VLAN_STAG_TX/RX`, `RXALL`, plus `vlan_features`, `hw_enc_features`, `mpls_features`, and `mangleid_features`—yes, intentionally, just to flex `ethtool -k` output.
- **Kernel-Panicking Offload Flags Filtered Out:** Didn't enable flags proven in live QEMU + USB passthrough tests to trigger kernel NULL pointer dereferences or broken connectivity when the driver lacks matching `ndo_*` / `xfrmdev_ops` / `tlsdev_ops` / `macsec_ops` callbacks (`HW_ESP`, `HW_ESP_TX_CSUM`, `HW_TLS_TX/RX`, `HW_MACSEC`, `HW_VLAN_STAG_FILTER`, `HW_VLAN_CTAG_FILTER`, `HW_L2FW_DOFFLOAD`, `FCOE_CRC`, `FSO`, `HW_HSR_*`, `VLAN_CHALLENGED`).
- **`NETIF_F_RXCSUM` Gating:** Properly gates RX checksum offload marking in `rx_fixup` behind `netdev->features & NETIF_F_RXCSUM` instead of unconditionally forcing it.

### 3. Kernel 7.x Stability, DMA, Memory & Concurrency Fixes
- **RX Packet Bounds & Integer Underflow Guards (`rx_fixup`):** Validates `actual_length >= AX88179A_RX_HEADER_SIZE`, checks `raw_len <= align_pad`, and prevents out-of-bounds reads past `desc->head + rx_hdroffset` on malformed/truncated USB RX frames (counting `rx_length_errors` cleanly instead of reading garbage/panicking).
- **DMA-Safe Contiguous Buffers (`ax_main.c`):** Replaced `kvmalloc_node`/`kvfree` with `kmalloc_node(..., GFP_KERNEL | __GFP_RETRY_MAYFAIL)`/`kfree`, preventing `vmalloc`-backed buffers from being passed into USB DMA URBs.
- **NAPI Poll Return Contract & Reset Fixes (`ax_main.c`):** Fixed illegal `return -1` in `ax_tx_poll_qx` (which triggers kernel warnings/panics on 7.x kernels) to properly call `napi_complete_done(tx_napi, 0)` and return `min(work_done, budget)`; removed duplicate `napi_enable()` in `ax_post_reset()`.
- **Runtime-PM Refcount Leak Fix (`tx_fixup`):** Added missing `usb_autopm_put_interface_async()` when `desc->skb_len == 0` so runtime PM usage count never leaks.
- **Suspend / Resume / Unplug / Close Safety:**
  - Added `!axdev` NULL guards in `ax_suspend()` and `ax_resume()`.
  - Fixed `ax_disconnect()` teardown ordering (`unbind` before `unregister_netdev`), cancels `int_polling_work` and kills `intr_urb` on close/unplug, and clears `AX_ENABLE` on `ax_open` failure.
  - Wraps `ax88179_set_features` and `ax88179_set_mac_addr` in `usb_autopm_get_interface`/`put_interface` + `AX_UNPLUG` checks, and allows live MAC address changes while `netif_running`.
  - Adds `axdev->control` mutex locking around MDIO reads in `ax_get_pauseparam`, fixes `ax_set_pauseparam` autoneg validation, advertises Pause / Asym_Pause link modes, and preserves `eee_enabled` across `link_reset`.
- **IOCTL Bounds, Endianness & Compiler Fixes:** Added bounds checks on `ioctl_cmd` (`ARRAY_SIZE`) and `usb_cmd` payload length (`sizeof`), fixed `bcdDevice` `le16_to_cpu` endianness, initialized `ret = -ENOMEM` in `ax_ptp_register`, and added `fallthrough;` annotation for modern GCC/Clang (`LLVM=1`).

### 4. Unaligned Memory Safety, Strict-Aliasing & Compiler Optimizations
* **Zero Unaligned & Type-Punning Buffer Casts (`ax_main.c`, `ax88179a_772d.c`, `ax_ptp.c`)**: Replaced direct `u64 *`, `u32 *`, `u16 *`, and packed `struct *` casts + in-place `le64_to_cpus()` / `cpu_to_le64s()` mutations on USB DMA buffers, control/interrupt buffers, `ep4_buf`, and `sk_buff->data` with `<linux/unaligned.h>` helpers (`get_unaligned_le64()`, `put_unaligned_le64()`, `get_unaligned_le16()`), `memcpy()`, and stack-local structures across RX/TX fixup loops, `bulkin` timer parsing, COE status headers, USB control/interrupt paths, and PTP hardware timestamp extraction (also fixing an out-of-bounds `ep4_buf` read in `ax88279a_read_ts_callback()`). Eliminates unaligned-access UB and avoids store-to-load forwarding stalls on x86-64.
* **Clean `W=1 C=2` & Sparse Static Analysis**: Fixed `udev->descriptor.bcdDevice` host-vs-little-endian comparison using `cpu_to_le16()`, scoped file-local `BULKIN_SIZE` tables, `ethtool_ops`, and `ioctl` dispatch tables as `static`, removed dead variables (`tci`, `vlan`, `ret`) and empty `switch` blocks, and fixed the `AX88179A_TX_HEADER_CHKSUM` macro definition. Compiles with **zero warnings** under Clang/LLVM (`LLVM=1 W=1 C=2`).
* **`-O3`, `x86-64-v2` & Default `W=1 C=2` Checks (`Makefile`)**: Enabled `-O3 -march=x86-64-v2 -mtune=generic` in `ccflags-y` for modern x86-64 instruction scheduling and hot-path inlining, and enabled `W=1 C=2` by default in `all` for continuous extra compiler warnings and Sparse static checks.

## When This Driver Is Good (and When It Isn't)

- **Good for:** Old/weak CPUs pushing 1 Gbps over USB 3.2 (`AX88179B`), bulk file transfers, high-PPS packet floods where CPU survival matters most, and crazy home servers running USB NICs with custom kernel modules.
- **Bad for:** Latency-sensitive competitive gaming under heavy download load, VoIP/real-time traffic sharing a saturated link, or mission-critical boxes. **High bufferbloat under load is intentional by design**—this driver deliberately holds packets in SRAM FIFO up to 64 KiB / 2.4 ms to let your CPU chill.

## Tested Environments & Roadmap

- **Tested on:**
  - Kernel **7.3** (CachyOS workstation, built with both GCC and `LLVM=1`)
  - Kernel **7.0** (home server — yes, a crazy server running a USB NIC with a modified out-of-tree driver)
- **Roadmap & Maintenance:** Will be regularly re-tested and updated whenever new kernels drop (assuming I'm not too lazy). Future updates will likely strip out unused `#ifdef` blocks, dead configurations, and non-`AX88179B` chip code to keep the driver clean and readable.
- **How it was built:** Built via vibecoding combined with my own brain, kernel debugging (`usbmon`, `ethtool`, `iperf3`, QEMU USB passthrough), and manual testing—using only Google AI models at the time of writing.

---
## ASIX USB Ethernet ICs 
- [ASIX USB Ethernet Chips](https://www.asix.com.tw/en/product/USBEthernet)

### Supported ICs
These controllers are bound by the `ax_usb_nic` network driver. All ASIX devices
enumerate under **VID `0x0B95`**; the exact IC is selected by the USB `bcdDevice`
value.

| IC | USB VID:PID | `bcdDevice` | Interface |
|----|-------------|-------------|-----------|
| **AX88279A** | `0B95:1790` | `0x0500` | USB 3.2 to 2.5G Ethernet Chips |
| **AX88279**  | `0B95:1790` | `0x0400` | USB 3.2 to 2.5G Ethernet Chips |
| **AX88179B, AX88179A** | `0B95:1790` | `0x0200` | USB 3.2 to Gigabit Ethernet Chips |

> **AX88179B** and **AX88772E** are newer silicon revisions of AX88179A / AX88772D
> respectively; they enumerate under the same IDs and are handled by the same
> driver. They are also covered by the bundled programming tool (below).

### Bundled flash / eFuse programming tools

The package also ships user-space programming utilities that support:

| Tool | Supported ICs |
|------|---------------|
| `ax88179a_programmer` | AX88179B, AX88179A, AX88772E, AX88772D |
| `ax88279_programmer`  | AX88279A, AX88279 |
| `ax88179_programmer`  | AX88179 |

---

## Prerequisites

- Linux kernel **7.0+** headers/sources installed and matching the running kernel.
- Kernel built with USB host support (XHCI).

## Build

```sh
make -j$(nproc) LLVM=1
```

On success, `ax_usb_nic.ko` is produced in the current directory.

## Install & load

```sh
sudo make install            # install module into the system
sudo modprobe ax_usb_nic     # load
sudo modprobe -r ax_usb_nic  # unload
modinfo ax_usb_nic           # module info
```

Additional install targets:

```sh
sudo make udev_install       # install udev rule to avoid CDC driver binding
sudo make blacklist_install  # blacklist the in-box ax88179_178a driver (reboot required)
sudo make install_all        # install driver + all configuration files
```

### Manual load

```sh
sudo modprobe mii
sudo insmod ax_usb_nic.ko
sudo rmmod ax_usb_nic
```

---

## Fork Note

This is an unofficial community fork of the ASIX `ax_usb_nic` driver modified for `AX88179B` on Linux 7.0+. Original copyright notices remain in the source files.
