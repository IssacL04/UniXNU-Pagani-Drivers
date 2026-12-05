# Ath12kWifi

Linux ath12k, mac80211 and cfg80211 on XNU, with userspace authentication
through wpa_supplicant 2.12. Board callbacks provide power, PCIe, BAR access,
MSI, DMA, firmware loading and the native network interface.

[Component documentation](https://unixnu.com/drivers/ath12k-wifi) describes
board integration; the [catalog](https://unixnu.com/reference/components)
records build inputs and dependencies.

## Runtime

`tools/source-lock.json` pins Linux v7.0.14, matching wireless headers,
FreeBSD headers and the supplicant archive. `tools/fetch-sources.sh` verifies
these inputs; generated sources and binaries live in `deps/` and `out/`.

Production startup initializes cfg80211/mac80211 before ath12k. The manifest
selects `src/nw_mainline.c`; the retired `nw_sta.c`, `nw_mac80211.c` and
`nw_crypto.c` remain available to legacy fixtures.

The native endpoint `org.unixnu.wifi.control` queues requests on the wireless
worker. `src/nw_cfg80211_control.c` maps scan, association, key, EAPOL and
radio commands to upstream interfaces. Owner IDs and connection generations
identify active requests. Radio off closes the interface; power-on waits
for a network selection from wifid. Owner teardown releases its interface.

`userspace/driver_sheng.c` connects the original supplicant SME/WPA state
machine to this endpoint. Settings supplies profiles through ADD/SET/
SELECT_NETWORK. The active profile lives in RAM; saved credentials come
from the OS. Supported profiles are open and WPA2-PSK with PMF.

Each accepted join has a 30-second deadline. Cancellation completes a
pending request once; success follows port authorization. Association RSSI
comes from the returned BSS. The worker refreshes cached peer RSSI once per
second and publishes changes of at least 3 dB.

Portable AES/CCM/GCM/CMAC/SIV providers come from the pinned supplicant.
`src/nw_crypto_mac80211.c` supplies mac80211 crypto interfaces; ath12k
hardware offload handles ordinary traffic.

## Packet handling

- TX retains the original mbuf until a direct copy into DMA; RX copies skb
  fragments into aligned mbufs and submits batches of up to 64 frames.
- skb clones and A-MSDU fragments share reference-counted DMA storage.
  Copy-on-write detaches writable storage. Six reuse classes cache up to 1 MiB.
- mac80211 supplies aggregation, reordering, FQ and AQL. IFF_NO_QUEUE
  enters its scheduler directly; bounded fallback queues retain busy frames.
- NAPI rotates through contexts with a 256-packet/2 ms budget. Work dispatch
  has a 64-item/2 ms budget, with bottom-half priority and ordinary-work fairness.
- MSI delivery wakes the worker; `nw_wifi_wait_ms` supplies timer deadlines.
  Monotonic clocks and hardware busy delays use board callbacks.
- Atomic locks protect shared state. The single wireless executor serializes
  mutex/RTNL work while completion queues and NAPI continue firmware progress.

`nw_wifi_buffer_stats_get` exposes allocation, copy, clone and reuse counters.
`nw_wifi_link_state` reads cached PHY rate, MCS, stream count, bandwidth and RSSI.
Both use existing driver state without firmware statistics requests.

## sheng integration

WifiProbe owns power, PCIe, MSI and the 128 MiB WCN7850 DMA window. WifiNet
binds en0 and Apple80211 to `include/nw_abi.h`. The board emits the 540-byte
24A446 asynchronous association result and the legacy result-query events.

The signed service runs as `/usr/libexec/unixnu-wpa_supplicant` with its
configuration under `/private/var/ngpu/etc/wifi/`. Packaging merges its own
job into the OS launchd cache, serializes it with Apple `plutil binary1`,
signs the cache and executable, and collects their trust hashes.

Firmware loads through VFS from
`/private/var/ngpu/firmware/ath12k/WCN7850/hw2.0/` after addon installation.
`package/WifiFirmware.h` in the board repository defines the loader/packer path;
a local manifest pins the firmware sizes and SHA-256 hashes.

## Build and verification

```sh
python3 tools/fetch-sources.py --check
python3 tools/build-supplicant.py --target ios
```

The daemon output is `out/wpa-ios/bin/wpa_supplicant`. The board builder signs
and packages it. The consuming kernel build compiles the production manifest.

| Check | Command |
| --- | --- |
| Core lifecycle, radio transitions, join deadlines, RSSI and packet ownership | `python3 tools/test-mainline-runtime.py` |
| Original SME/WPA handshake and rekey | `python3 tools/test-supplicant.py` |
| Native cfg80211 command mapping | `python3 tools/test-cfg80211-control.py` |
| Buffers, scheduling and locks | `python3 tools/test-buffers.py`, `python3 tools/test-runtime.py`, `python3 tools/test-locks.py` |
| Crypto and notification encoding | `python3 tools/test-crypto.py --kernel`, `python3 tools/test-wireless-events.py` |
| Exact production objects and XNU imports | `python3 tools/check-mainline-link.py --build-report FILE --kernel FILE` |

Host fixtures use ASan/UBSan with simulated radio operations. The lifecycle
check releases all 287 tracked allocations. The production audit covers
125 objects and 13 XNU imports, with zero missing imports or duplicate definitions.
Run checks affected by changes and retain their reports in `out/`.

On sheng with 24A446, device checks cover Wi-Fi toggling, SSID scanning,
WPA2 association, DHCP, traffic and join-result delivery. Current device
checks pending: cancellation/timeout completion, runtime signal display,
Data firmware startup, throughput, jitter and heat.

Pagani carries the Peach PCI 17cb:110e entry and calibration/restart hooks in `tools/peach.py`; board power, DMA, firmware and 21H461 Apple80211 bindings remain in PaganiWifi.

Pagani enables `ATH12K_DBG_BOOT` because the existing board crash reader consumes
the `MHI_CB_EE_RDDM` notification. With a zero debug mask that notification was
silent, and a crash before `QMI_FW_READY_COMPLETE` also bypassed the normal
reset/coredump path. Packet debug categories remain disabled. This makes the
existing crash diagnostics reachable; it does not repair the firmware crash.


The Pagani calibration report now sends zero downloaded bytes until a CALDB file
has actually been restored. Buffer capacity is not file content. Calibration
failure keeps the existing QMI failure flag set across repeated FW_READY and late
CAL_DONE indications. Before calibration, the board sends the vendor's antenna
switch and zero grant for a host without modem coexistence. IO7 on PKX110 returns
QMI error 94 (NOT_SUPPORTED) for antenna switch. Like the vendor CNSS2 calibration
caller, the candidate proceeds without the unsupported sharing operation: switch
error 94 skips the grant, and grant error 94 also allows calibration. Other
antenna failures and timeouts remain fatal; CAL_REPORT error 94 remains fatal.
SM8750 does not
advertise the non-Qualcomm HOST_CSTATE bit. AUX microcode is sent only when the
firmware capability mask advertises bit 2; only its previously observed state-90
reply is tolerated, while other errors and timeouts stop startup.

IO10 withdraws IO9's HOST_CAP DDR range and its board callback. The captured
Peach firmware checks that the maximum range end is 0xb0010000; the physical
pool ended at 0xc3000000 and caused a new assertion before calibration. CNSS2
advertises this range only with SMMU stage-1 enabled. IO10 uses bypass;
TLV 0x1f stays absent and the full-stack test rejects its presence. The original
IO8 host ELF-header transfer failure remains unresolved; removing this regression
does not establish calibration or radio operation.

IO11's board driver maps its physical pool into a 32-bit stage-1 window at
0x20000000, following piano's SM8750/Peach implementation. The QMI M3 request
synchronizes its buffer through the existing DMA interface and logs the exact
device address and size. DDR range remains absent, as in the working piano
request sequence. The full host suite passes; neither the mapping change nor
calibration/network operation has been tested on the 13T yet.

`tools/peach-sim.sh` covers WCN7850 and twenty-two Peach cases through the full MHI,
QRTR and QMI stack. It checks encoded antenna requests and host capabilities,
calibration ordering, rejected/timed-out requests, late completion, duplicate
notifications and the existing restart cases. The captured firmware assertion
still requires a new phone test; successful host simulation does not establish
radio operation.

The 2026-11-16 candidate ports upstream `8f34d54` and `5f7f5a8`. Packet metadata
and allocation-tree nodes reside in cached heap storage, while the DMA window
holds packet bytes. Pool ownership and clone lifetimes are unchanged. When
connected and receiving, the worker logs receive-ring counters every 30 seconds.
The new optional firmware-statistics switch in `nw_board` stays zero on Pagani.
These changes have host coverage; networking and throughput remain unverified on
PKX110.
