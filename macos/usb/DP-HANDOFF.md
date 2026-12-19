# hotdogg macOS 27: DP out over USB-C, handoff (2026-12-09)

Phone: OnePlus 7T Pro 5G McLaren (hotdogg, SM8150, SDE/MDP 5.0.1, ctl_rev 1.0.0 "active CTL").
Dock: ASUS USB-C dock (Parade PCON) -> XGIMI TV (EDID "XGIMI TV", DP 1.4, max HBR3).
Tool: `work/macos27-wt/userland/usb/dpaux.c` (+ `usb/dbgbus_sm8150.h`, generated from the phone kernel's
`drivers/gpu/drm/msm/sde_dbg.c` table `dbg_bus_sde_sm8150[]`). Kernel reference source (Qualcomm downstream SDE + DP):
`hotdogg-a16-kernel/source/oneplus-oos12/drivers/gpu/drm/msm/{sde,dp}`, dtsi `arch/arm64/boot/dts/qcom/sm8150-sde.dtsi`.

## Goal
Show the macOS desktop on the TV over DP, then unplug and get the picture back on the phone panel **without a reboot**.
The panel (Samsung DSC command-mode, 1440x3120) must keep working throughout.

## Status in one line
Everything works up to the display engine, and the display engine works in command mode (writeback). But **no CTL ever
starts a video-mode frame for a DP-type interface (INTF0 or INTF3)**. INTF0 runs its timing and sends its underflow
colour (blue) to the TV, and never receives a single pixel.

## Build / run (on the Mac, from `userland`)
```
SDK=$(xcrun --sdk macosx --show-sdk-path); xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot $SDK -O2 -Wall -Wextra -Wno-unused-parameter -o out/macos/dpaux usb/dpaux.c wland/pmem.c -Iwland && codesign -f -s - out/macos/dpaux && scp -o HostName=192.168.0.69 out/macos/dpaux guacmac:/tmp/dpaux
ssh -o HostName=192.168.0.69 guacmac 'sudo /tmp/dpaux dock nopause notpg border 2>&1' | tee ~/Documents/Codex/2026-11-06/ok/work/ios-hotdogg/outputs/dpaux-run.log
ssh -o HostName=192.168.0.69 guacmac 'sudo /tmp/dpaux undock 2>&1 | tail -3'
```
- `/tmp/dpaux` is lost on every phone reboot: copy it again with the `scp`.
- Reboot the phone with exactly `ssh guacmac reboot`.
- `dpaux` writes `/var/local/dpaux.log` (fsync'd, crash-safe).

### dpaux modes and options (the ones that matter now)
- `dock [opts]`: PD/alt-mode check, FSA4480 SBU mux, combo PHY, AUX, DPCD/EDID, training (HBR2, falling back to HBR), then
  the MDP path CTL1 -> LM2 -> PP2 -> INTF0 (DMA0 reading the panel buffer 0x9c000000).
- `undock`: INTF0 off, CTL1 emptied, INTF0 unbound, then `link_off` (stream/TPG off, mainlink off, sink D3, link/pixel
  branches off, RCGs parked on XO while the PHY still runs, PHY PSR_PWRDN, DP_SW_RESET + DP_PHY_CTRL reset). Runs can be
  repeated with no reboot; this was fixed today and confirmed.
- `nopause`: never pause or resume the panel. **Always use it.** The panel pause/resume (INTF1 autorefresh off -> CTL0
  START -> on) was what froze the panel; with `nopause` the panel keeps running during DP bring-up.
- `notpg`: the DP controller never runs its BIST/TPG; it takes INTF0's stream from the start, as Android does.
- `border`: LM2 border colour only (no DMA0 fetch); memory-free and safe.
- `mdssreset`: pulse DISP_CC_MDSS_CORE_BCR (DISPCC+0x2000) first, as upstream `msm_mdss_reset` does. This wipes the panel
  (it freezes on its last frame because it has GRAM; reboot to recover).
- `ctltest`, `sweep`, `fine`, `after=N`, `intf1`, `intf3`, `wbtest`, `nodatahctl`, `nom3d`, `cmdkick`, `force`: experiments, see
  below.
- `peek ADDR...`, `poke ADDR VAL`, `regdiff`, `dbgbus TAG` (all 1043 SDE debug-bus test points ->
  `/var/local/dbgbus-TAG.txt`), `snap`, `smmu`.

## Addresses (mdss base 0x0ae00000, MDP base MDPB = 0x0ae01000; dtsi offsets are relative to mdss)
| block | address |
|---|---|
| CTL0..5 | 0xae02000 + 0x200*n (TOP +014, FLUSH +018, START +01c, SW_RESET +030, SW_RESET_OVERRIDE +060, status? +064, flush-pending? +094, PREPARE +0d0, MERGE_3D_ACTIVE +0e4, DSC_ACTIVE +0e8, WB_ACTIVE +0ec, INTF_ACTIVE +0f4, MERGE_3D_FLUSH +100, WB_FLUSH +108, INTF_FLUSH +110, PERIPH_FLUSH +128, INTF_MASTER +134) |
| LM0..5 | 0xae45000 + 0x1000*n (OUT_SIZE +04, BORDER +08/+10, MISR_CTRL +310, MISR_SIG +314; MISR done = ctrl bit 9) |
| PP0..5 | 0xae71000 + 0x800*n |
| MERGE_3D_0..2 | 0xae84000 + 0x100*n (MUX +0, MODE +4); PP2/3 -> MERGE_3D_1 |
| INTF0 (DP), INTF1 (DSI0, panel), INTF2 (DSI1), INTF3 (DP) | 0xae6b000, 0xae6b800, 0xae6c000, 0xae6c800 |
| DMA0 / VIG0 | 0xae25000 / 0xae05000 |
| WB2 | 0xae66000 (xin 6) |
| DSC_CTL (DSC0..3 -> PP select) | 0xae82800 .. 0xae8280c |
| CWB ctrl n | 0xae83000 + 0x100*n |
| MDP INTR_STATUS / CLEAR | 0xae01014 / 0xae01018 (bit 24 INTF0 underrun, 25 INTF0 vsync, 30/31 INTF3, 8-13 PP0-5 done, 4 WB2 done) |
| DP_PHY_INTF_SEL | TOP +0x460 = 0x41 |
| VBIF | 0xaeb0000 (+204 xin idle bits) |
| DISPCC | 0xaf00000 (link RCG +2178, link CBCR +2040, link intf +2044, pixel RCG +21ac, pixel CBCR +204c, pixel1 CBCR +2050, MDP RCG +20c8, MDSS core BCR +2000) |
| DP controller | AHB 0xae90000 (SW_RESET +10, PHY_CTRL +14), AUX +200, LINK +400, P0 +a00 |

Panel path from the bootloader: CTL0 (command mode, TOP 0x20000), LM0/LM1, VIG0/VIG1, DSC0/1 bound to PP0/PP1,
INTF1 with INTF-based tear check + autorefresh (+2b4 = 0x80000001).

## Proven working
1. AUX, EDID, DPCD; link training HBR2 x2 (falls back to HBR once in a while); the DP TPG shows on the TV.
2. Re-running without a reboot: `link_off` plus a DP_SW_RESET right before training. The downstream `dp_ctrl.c` comment
   explains it: the controller sits in PUSH_IDLE until a software reset.
3. With `nopause` the panel keeps running while CTL1/LM2/PP2/INTF0 are set up and INTF0 is on.
4. **Writeback (`wbtest`): CTL1 (command mode) -> LM2 border -> PP2 -> WB2 -> memory works.** LM2 MISR done, PP2 done
   (INTR bit 10), WB2 done (bit 4), and the buffer at 0x9d200000 is written. So CTL1, LM2, PP2, MERGE_3D_1 and the
   blend/flush programming are all good.
5. INTF0 timing: every register reads back as programmed. Downstream DP timing moves the front porches into the back
   porches: 2200x1125, display v 99280.., active h 280..2199. It counts frames, raises vsync, and its output reaches the
   TV (the underflow colour 0xff shows as blue). INTF0's own MISR completes.
6. CTL1 flushes (CTL/LM2/INTF/MERGE_3D) latch on INTF0's vsync once set up cleanly (+094 clears), so CTL1 does see
   INTF0's vsync.

## The failure, precisely
- Video mode, CTL1 owns INTF0 (INTF_ACTIVE bit 0, INTF flush applied): **CTL1 status (+064) stays 0x1 (idle) forever.**
  LM2 never finishes a frame (MISR ctrl stays 0x80000101, signature 0), DMA0 never fetches (VBIF xin1 idle), INTF0
  underruns every frame, and the TV is blue.
- Command mode, CTL1 owns INTF0: START is consumed and CTL1 still stays idle (0x1).
- Command mode, CTL1 does **not** own INTF0 (INTF0 mux -> PP2, timing running): CTL1 goes busy (0x30), so LM2 starts,
  but the frame never completes. Nothing consumes PP2's output. With WB2 as the consumer it completes.
- The same happens with **INTF3** (the other DP-type INTF, clocked from DP pixel1, which `intf3` copies from pixel0):
  runs, vsyncs, underruns, CTL idle.
- The same happens after a full `mdssreset` (clean hardware), for every CTL0/1/2 x LM0/2/3/4/5 combination tried, and
  for the panel's own CTL0/LM0/PP0 driving INTF0.
- MDP debug bus while stuck: LM2 test points 1 and 4 read 0x3f (vs LM0 running: changing data, test 7 = 0xa4000000);
  INTF_0 test points read 0x2800183b / 0x280183d0 (0x183d0 = display_v_start). INTF0 +1f0 and +268 hold
  0x183d0/0x183d1 (other INTFs 0xffffffff). INTF0 +1c4 reads 0x600 while running (INTF1 read 0x800 while the panel
  ran). No decoding docs.

So: **a DP-type interface never gives a CTL its frame start, and never pulls pixels from a PP.**

## Ruled out (each tried live; the results are in `outputs/*.log`)
- The register sequence matches downstream `sde_encoder_phys_vid` / `sde_hw_intf` / `sde_hw_ctl` (intf_cfg_v1) and
  upstream `dpu_encoder_phys_vid` / `dpu_hw_intf`. That includes upstream's DATA_HCTL_EN (INTF_CONFIG2 bit 4 +
  DISPLAY/ACTIVE_DATA_HCTL), which is now the default in dpaux.
- Bootloader state: the same failure after `mdssreset`.
- LM blend-stage registers (copied LM0's 0x400 / 0x00ff0000).
- MERGE_3D_1: ACTIVE in CTL, flush, MUX 0/1 (a 1-bit field), MODE 0.
- DSC_CTL binds (DSC2/3 = 7), CWB src sel (all 7 = off), PPB2/PPB3_CNTL (0x370/0x374).
- MDP_VSYNC_SEL (0x414) per-PP fields (INTF0 source = 3, watchdog = 0xf).
- HDMI_DP_CORE_SELECT (0x408 = 1), DP_PHY_INTF_SEL 0x41 (as downstream).
- CTL TOP bits 4-12 (legacy INTF select / reset value 0x1f00), INTF_MASTER, CTL_PREPARE, SW_RESET_OVERRIDE (clears
  +094 but nothing starts), CTL SW reset while running, PERIPH_FLUSH (+128 bit0 + flush bit 30).
- INTF0 CONFIG bit 23 cleared, bit 31 prog fetch with several PROG_FETCH_START values (bits 29/30 read-only), CONFIG2
  0x100/0x10/0, +1c4 = 0x800, tear regs 0x280/0x284 = 0, INTF_MUX upper field (read-only), mux to PP0..PP5.
- The DP controller BIST/TPG on vs off (`notpg`), and DP_SW_RESET.
- Clocks: all DISPCC branches on, MDP core about 341 MHz (PLL0 L=0x47, /4), the force-on bits in the TOP clock-control banks.
- SMMU (no faults, all banks bypass), VBIF limits (xin1 0x20 like xin0).

## Leads not yet chased (for Codex)
1. **Does video mode work on this MDP at all?** Every frame seen so far was command mode (panel, writeback). Bring
   INTF1 (DSI0) up in video mode, e.g. after `mdssreset` re-init the DSI0 controller (0x0ae94000) in video mode with
   pclk0/byte0 running, and repeat `intf1` (CTL1/LM2 -> INTF1). Works -> DP-interface specific. Fails -> global video mode.
2. What gates a DP-type INTF's "frame start / data request" to the CTL/PP. Candidates: a DP-controller-side handshake
   (P0 0xae90a00 registers other than the TPG ones; MMSS_DP_ASYNC_FIFO_CONFIG +0x88 is written by downstream when
   MAINLINK_CTRL bit 8 is set), INTF0 +1c0..+1cc / +1f0 / +268 semantics, or a DP-INTF-only enable that neither driver
   needs because the firmware or ABL does it on Android. One UI DP works only about half the time, so Android may have the
   same race.
3. Ground truth without touching Android: the user rejects postmarketOS and Android kernel modules. Find another way to
   see a working DP register state, or a document of the SM8150 MDP INTF/CTL registers (+064, +094, INTF +1c4/+1f0/+268,
   the debug-bus test points).
4. Workaround idea: command mode can push frames when something consumes PP output. If a DP INTF can be made to consume in
   command mode, PP autorefresh could drive DP like the panel.

## After DP works (already prepared)
- The kernel `SweetFramebuffer.cpp` (ios-sweet-latest xnu-12377, macOS-only `#if XNU_TARGET_OS_OSX`) has
  `kern.sweet_fb_dp`/`kern.sweet_fb_dp_on` and DP buffers at 0x9d200000 / 0x9d9f0000 (1920x1080x4). `fbdp_present()`
  still flips VIG0/CTL0 and **must be moved to DMA0 SRC (0xae25014) + CTL1 flush** before it is enabled.
- Unplug: `undock` + `link_off` already return cleanly with the panel untouched (when `nopause` is used).
- Separate bug seen today: a boot can stall on the Apple logo (WindowServer gets "vsyncs sent 0" from SweetFramebuffer
  and stops). Killing WindowServer does not recover it, because a stale IOMobileFramebuffer user client stays behind.

## Display modes (2026-12-14)
The DP desktop is no longer a fixed 1920x1080@60 for the whole boot, and the phone panel is no longer a stretched
1920x1080 when undocked.
- Undocked, macOS gets the panel's own mode: 1440x3120, drawn 1:1 (boot-args `sweetfb_rot=0 sweetfb_div=1`); System
  Settings > Displays offers macOS's scaled "looks like" sizes (720x1560 at 2x is the sharp one).
- `dpaux dock` lists every EDID mode it can drive (detailed timings and the CTA VICs it knows the full timing of; pixel
  clock up to `maxpclk=` kHz, default 300000; what the link carries at 24 bpp; up to 18 MB a frame, about 2560x1600),
  writes them to the kernel (`kern.sweet_fb_dp_modes`, the default marked `*`) and trains the default: the EDID's
  preferred resolution at the highest refresh it can drive. `mode=WxH@Hz` picks another. Before `kern.sweet_fb_dp_on=1`
  it writes the mode to `kern.sweet_fb_dp_mode` ("W H mHz"); the kernel lays its DP buffers out for it
  (`kern.sweet_fb_dp` shows them; two in the splash region's upper half when they fit, else the second one in the
  panel's memory, which nothing shows while docked).
- On `kern.sweet_fb_dp_on=1` the kernel's desktop takes the DP size, the panel's mode list is replaced by the
  monitor's (IOMobileFramebuffer `TimingElements`: IDs from 100, the default Score 90, the others 10, at each mode's
  refresh; `ColorElements`), and WindowServer gets a hotplug notification (type 0, values 1, 0). On `=0` the panel's
  mode and a hotplug again.
- A mode picked in System Settings > Displays reaches the kernel as SetDigitalOutMode (selector 0x17); one that is not
  on the link shows in `kern.sweet_fb_dp_want` ("ID W H mHz"), and relish-dockd runs `dpaux retime`: the kernel holds
  its frames (`kern.sweet_fb_dp_mode` written while on), the DP path goes off and the dock runs again at that mode, and
  `kern.sweet_fb_dp_on=1` ends the hold (no hotplug: WindowServer asked for it). `dpaux retime mode=WxH@Hz` by hand.
- The kernel's present timer runs at the DP mode's refresh. `kern.sweet_fb_hotplug="A0 A1"` republishes the modes and
  sends a hotplug notification with those values (a test).
- What macOS reads, from macOS 27.2's own frameworks (no Apple code here): modes are the registry arrays
  `TimingElements` (ID, Score, IsVirtual, HorizontalAttributes/VerticalAttributes with Active and PreciseSyncRate, Hz
  in 16.16) and `ColorElements` (ID, PixelEncoding, Depth, Colorimetry, EOTF, DynamicRange); SetDigitalOutMode is user
  client selector 0x17 [timing ID, color ID]; hotplug is notification type 0 (vsync is 5); SetClamshellState is 0x59.

## Rules from the user (keep)
- Give exact commands every time, with output shown via `tee`. Test tools must be re-runnable with no phone reboot
  between tests. Batch tests, with extended logging.
- Never suggest a rollback. No EDL. No Android kernel modifications (that includes modules). Never ask for SSH on a boot
  where the screen does not work.
- macOS work goes on the macos27 branch, never ios27. Commit only when asked.
- Flash with `fastboot flash boot_b IMG` then `fastboot reboot` (Power+VolDown for the bootloader). Reboot from macOS
  with exactly `ssh guacmac reboot`.
