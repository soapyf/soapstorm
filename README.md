<img align="left" width="100" height="100" src="doc/soapstorm_256.png" alt="Logo of Soapstorm viewer"/>

# Soapstorm Viewer

**[Soapstorm](https://github.com/soapyf/soapstorm) is an experimental fork of the [Firestorm Viewer](https://www.firestormviewer.org) for 3D virtual worlds such as Second Life and OpenSim.**

<br clear="left"/>

> [!IMPORTANT]
> **Looking for official Firestorm?**  
> This is a personal fork for experimenting and prototyping custom features, not an official Firestorm release. Download official builds from the [Firestorm Website](https://www.firestormviewer.org/choose-your-platform/).
---
> [!NOTE]
> **Windows Antivirus / VirusTotal Note:** Soapstorm uses [Velopack](https://velopack.io) for differential updates. Some AV scanners (notably Bitdefender-based engines) may flag Velopack's unsigned Rust `ExecutionStub.exe` as a generic false positive—this is a known upstream Velopack issue ([velopack/velopack#1059](https://github.com/velopack/velopack/issues/1059)), while the viewer executable itself is clean.
---

## Features & Attributions

### Soap Frenzy (`soapyf`)
- **Script Editor — Typography & Minimap:** Inconsolata Medium (`10.5pt`), 3× scroll speed, and a syntax-colored code minimap.
- **Script Editor — Tabs & Split View:** Multi-tab host with drag-reordering, tear-off/cross-window docking, and 50/50 split panes (`Ctrl+\`).
- **Script Editor — Box Selection:** Middle-mouse column selection with blinking multi-line carets and per-line clamping.
- **Script Editor — Folding & Visual Aids:** Collapsible `{ ... }` blocks with gutter chevrons, bracket pair colorization, indent guides, current line highlight, bracket matching, and word occurrence highlights.
- **Script Editor — Smart Editing & Hints:** Auto-closing pairs, smart `Enter` indent, keyword/function autocomplete (`Tab`/`Enter`), and live `PRIM_*` parameter hints.
- **Script Editor — Errors & Themes:** Inline red error squiggles/minimap ticks mapped to the Script tab, throttled syntax retries, and a theme selector (**Default**, **VS Code Dark+**, and custom themes).
- **Photography & Snapshots:** Holdout alpha transparent captures, Blender-style ortho toggle, portrait aspect swap & 90° roll, selective capture scopes, and 16:9 / 4:3 presets up to 8K.
- **Mouselook & UI:** Smooth mouselook zoom, mouselook right-mouse event tracking, settings importer, deeded-object chat blocking by group, IM sync indicator, and Velopack auto-updates.
- **Stability & Crash Fixes:** Numerous crash fixes and other improvements.

### Martin Pitt (`Martin-Pitt`)
- **Squeeze BC7f & Alpha Mask Discard:** Binomial `bc7f` BC7 backend and early blended-alpha skip for mostly opaque textures.
- **Camera, Audio & Queues:** Rez Queue, View Distance enhancements, extended Alt-Cam reach over void water, HUD anti-aliasing, and Long Sound Upload.
- **Stability Fixes:** Remember joystick state and ghost temp attachment fixes.

### squeedledorf/GunMetal-DX (`<GMDX>`)
- **VATs Animation & Rigging Editor:** In-viewer pose/animation/retarget editor, `Ctrl+B` world edit, `10%`–`1000%` skeleton scaling, silent rig `.dae` export, textured `.glb`/`.fbx` bodies, SL upload validation, hand push-out, and mocap cleanup/loop tools.
- **OTS Camera & Combat:** Over-the-shoulder camera enhancments(fair-fire aim convergence, custom crosshairs, shoulder swap, collision and later fixes), hitmarkers, hit reports, LSL kill feed, and sound emitter blacklist.
- **Game Controls:** Controller integration and mouselook overlay enhancements built on Linden Lab's `project/game-control`.
- **Sharing:** Outfit/Loadout, Game Control sharing, and custom 3D Region Capture/Minimap.
- **Platform & Stability:** SDL3 Linux window backend, custom login splash, background APR pool shutdown fix, UI mipmap support, and robustness fixes.

### Magapahit
- **Group Nameplate Tinting:** Group-based avatar nameplate tinting.
- **Over The Shoulder Camera:** Third person shoulder camera mouselook replacement

---

## Build Instructions

See the platform build guides in [`doc/`](doc/): [Windows](doc/building_windows.md) · [macOS](doc/building_macos.md) · [Linux](doc/building_linux.md)

> [!NOTE]
> For official compiler support and community help, visit the [Firestorm Self Compilers Group](https://tinyurl.com/firestorm-self-compilers).

---

## Upstream & Licensing

- **Upstream:** Derived from [Firestorm Viewer](https://github.com/FirestormViewer/phoenix-firestorm) and Linden Lab's [Second Life Viewer](https://github.com/secondlife/viewer). All upstream contributor commits are preserved in the git history.
- **License:** [GNU Lesser General Public License (LGPL)](doc/LGPL-license.txt) · Guided by Linden Lab's [TPV Policy](https://secondlife.com/corporate/third-party-viewers) & [Code of Conduct](https://github.com/secondlife/viewer?tab=coc-ov-file).

---

## Code Signing Policy

Free code signing provided by [SignPath.io](https://signpath.io/), certificate by [SignPath Foundation](https://signpath.org/).

### Team Roles
- **Committers and Reviewers:** [soapyf](https://github.com/soapyf)
- **Approvers:** [soapyf](https://github.com/soapyf)

### Privacy Policy
Soapstorm does not collect, track, or transmit personal data to third-party servers beyond the standard network connections required to interact with Second Life, OpenSim, and GitHub-hosted update checks (via Velopack). All source code is publicly auditable in this repository.

