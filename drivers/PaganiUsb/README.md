# PaganiUsb

The third image reaches `s13 d8 irq0 c1` with changing DSTS and FSR `0x400`. DMA setup and controller publication now pass, but `d8` is `kIOPMNotYetInitialized`; the worker incorrectly called a power API. Exact 21H461 disassembly also identifies slot 227 as `ioGated`, not a desired-power getter, and the original USB family has no `standardMuxOnly` personality. The next candidate preserves slot 227, uses gated cable-connect/disconnect slots 204/205, records the result of goOnBus (slot 177), and selects the verified `standardBringup` AppleUSBMux configuration. Build qualification checks those slots, instruction witnesses, on-bus field and personality. Fourth and fifth images subsequently enumerate as 05AC:12AB; the captured fifth-image log confirms High Speed (480 Mbps), configuration 1 and AppleUSBMux activation. Pairing and data service remain unverified.

The second local image reports `s-7 d3 p6 r814 v80000040 x5`: a second exact SID 0x40 entry at SMR offset 0x814 references bank 5. The next candidate accepts duplicate exact USB entries after stopping the controller. Under AppsSmmuLock it invalidates and reads back every exact USB entry before installing one mapping to a free bank; old banks and unrelated streams remain untouched. Masked overlaps still fail. A refused invalidation returns DMA detail 9. The scan retains the 128-group limit because extra Qualcomm groups have firmware-dependent access semantics. The old implementation fails the duplicate-route regression; the correction passes it, preservation checks and invalidation failure checks under ASan/UBSan. USB enumeration remains unverified.

The 2026-11-08 local-io phone test still stops at `s-7 d3`, so the 36-bit correction did not resolve every SMMU planning condition. The next candidate shows `USB s… d… p… r… v… x…` on planner failure: `p` is the reason, `r` the register offset, `v` its value and `x` the related value. Reasons are 1 unsupported stage/granule, 2 invalid layout, 3 address width, 4 invalid bank reference, 5 masked SID overlap, 6 duplicate SID, 7 no stream slot, 8 no free bank. It preserves all ownership checks and makes no SMMU writes when planning fails. Models cover each reason; actual rejection details await the next phone test.

PKX110 USB 2.0 device mode for SM8750 and iPadOS 17.7.11 (21H461). The board adapter supplies the register window, IRQ, clocks, M31 PHY, PMIH010x repeater and power hooks to the original AppleUSBXDCI. IOUSBDeviceFamily and AppleUSBDeviceMux provide the endpoint and USBMux protocols. USB 2.0 enumeration has phone evidence; host/OTG and USB 3 are not implemented.

The controller structure follows [QcomDwc3 e4efe95](https://github.com/UniXNU/QcomDwc3/tree/e4efe95). Hardware values come from the PKX110 live DT, the existing PaganiBattery USB survey and the vendor M31 PHY sequence. The SM8550 PHY and iPadOS 27 ABI are not reused. The builder requires the pinned 21H461 kernelcache and checks its hash, the 267-slot base vtable, all inherited/overridden slots, constructor instructions and private-field access witnesses before emitting original bindings. The base instance size is 0x2440.

`pagani-usb=1` starts the worker three seconds after Stage7Probe. Other values leave the hardware alone. The Metal candidate explicitly selects this mode and the AppleUSBXDCI/AppleUSBDeviceMux prelink roots. The worker brings up rails and clocks before touching the PHY or controller, sets device role, claims only SID 0x40 under the shared apps-SMMU lock, and publishes its classes after the original base kext loads. A conflicting stream rule or missing free context bank fails initialization. Cable status comes from PMIC 0x729. IO10 requires three consecutive valid 250 ms polls before notifying a connection change; an opposite sample or read failure restarts confirmation and preserves the current bus state. Raw `cable` and accepted `stable` states appear separately in the snapshot. Role switching and PD remain outside this driver.

`USB s… d… irq… on… dc… ev… f…` below the CPU row reports the stage, goOnBus result, IRQ count, on-bus flag, DCTL, event count and SMMU fault bits. FSR format bits 10:9 are excluded: `0x400` alone is not a fault. Cable and DSTS remain in the RAM snapshot. Stages: 1 worker; 2 map; 3 rails; 4 clocks; 5 repeater; 6 PHY; 7 core reset; 8 DMA; 9 hardware ready; 10 original kext; 11 publish; 12 disconnected; 13 cable detected; 14 cable notification. Existing failure codes -1..-7 cover map/rails/clocks/repeater/PHY/core/DMA; -9 kext, -10 metaclass, -11 publication. Detailed `[usb]` lines go to BootProgress RAM traces and IOLog; changed controller snapshots are emitted at most once a second. No additional MMIO is attempted after a failed bring-up.

With `sheng-log=1`, independent quiet bit 7 pauses the UFS writer around bring-up, after a stage breadcrumb and the existing drain delay. Returned failures release only this bit. IO10 removes this blocking hold from routine cable notifications: IO9 waited 4.5 seconds and then acted on an old PMIC sample. Confirmed transitions now execute immediately after the final sample. The sixth image enumerates and USBMux lists it and accepts a connection to port 62078, but QueryType times out while SpringBoard repeatedly aborts. The next candidate withdraws the inconsistent statfs-only root-volume identity rewrite; board identity and ephemeral no-passcode state remain. Actual Trust and service traffic await testing.

Snapshot comparison ignores only DSTS SOF frame bits 16:3, which otherwise generate a log every second on an idle connection. All other DSTS bits, cable/IRQ/power changes, event counts and SMMU faults remain visible; the full raw DSTS value is printed when a snapshot changes. The host check verifies the frame-only case and preservation of every other bit.

Run 42 reports `s-7 d0`, before publishing AppleUSBXDCI. The phone's captured SMMU `IDR0=0x4c017e84 IDR1=0x60000053 IDR2=0x5111` exposes 36-bit addresses. The old planner incorrectly required 40-bit output addresses. The candidate accepts 36-bit hardware, sets TCR2.PASize to 36 bits and checks the table address against the same limit. The actual-ID regression fails before the fix and passes afterward; hardware enumeration remains unverified. At stage -7, `d` now distinguishes map (1), shared lock (2), SMMU plan (3), allocation (4), prepare (5), table address (6), TLB timeout (7) and readback (8).

Run `python3 Test/check-pagani-usb-host.py` for ASan/UBSan checks of clock-before-core ordering, PHY/reset failures, VBUS, conflicting SMMU streams and the shared lock. In a prepared build tree, run `python3 drivers/PaganiUsb/scripts/build-pagani-usb.py --tree . --kernelcache <21H461 kernelcache>` for actual ARM64 compilation and ABI validation. The component recipe appends the qualified objects to the existing A830 archive and rejects duplicate strong symbols. Full kernel prelink and manual cable/USBMux tests are separate checks.

IO7 on 2026-11-16 reaches the desktop, enumerates at 480 Mbps and accepts USBMux
Connect to port 62078, but lockdown QueryType times out. The IO8 device patch
`phone-usb-service-trace.patch` logs lockdownd's BSD socket/read/write/wait entry
and return metadata with `pagani-usb=1`, up to 512 records per boot. It includes
continuation returns, preserves syscall results and does not read packet contents.
An unmatched entry can identify a blocked operation; absence of a trace cannot
exclude a Mach IPC or userspace initialization stall. The exact syscall numbers
come from XNU 10063.141.1. Pairing behavior is unchanged and needs a new phone test.
The new QcomDwc3 UCSI data-host interface at `a3bb375` is not used by this device-mode
adapter.


The IO9 capture has 22 disconnect decisions and 23 connect decisions, including
initial attachment. IO10 host tests cover isolated and alternating samples,
read failures during confirmation, stable unplug/replug, and initial absence.
These checks do not determine whether the underlying PMIC variation is real
VBUS/PD behavior or a read problem. Stable USB operation, Trust and i4Tools
still require a phone test; IO10 has not been booted.
