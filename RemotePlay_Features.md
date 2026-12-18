# RemotePlay — Requirements Analysis & Feature Implementation Specification

> **Baseline Architecture Reference:** [RemotePlay_Project_Architecture.md](RemotePlay_Project_Architecture.md)  
> **Document Type:** Engineering Requirements Analysis & Feature Backlog  
> **Project Status:** Active (`5 / 54` features implemented — **Phase 0 complete**: `FND-001` through `FND-005`)  
> **Primary Platform:** Windows-first (C++20/23, SDL3 + Dear ImGui, Direct3D 11/12, FFmpeg + Direct NVENC), cross-platform-ready interfaces for Linux & macOS

---

## 1. Requirements Analysis

This section analyzes the core project goals from [RemotePlay_Project_Architecture.md](RemotePlay_Project_Architecture.md) together with three overriding engineering mandates:

1. **Very Performant** — ultra-low glass-to-glass latency, minimal Host game FPS impact, high refresh rates, lock-free execution.
2. **No Quality Loss** — pixel-accurate, full-chroma, full-dynamic-range video, lossless audio capability, and lossless input fidelity with zero silent quality degradation.
3. **Dual-Mode Application (Host & Guest)** — a single unified desktop application capable of operating seamlessly as either **Host** or **Guest** (or switching roles at runtime).

---

### 1.1 Architectural Delta: Unified Dual-Mode Application

In [RemotePlay_Project_Architecture.md](RemotePlay_Project_Architecture.md), Section 1 describes one application operating in two modes, whereas Sections 3 and 29 sketch two separate executables (`apps/host` and `apps/guest`). To satisfy the dual-mode requirement cleanly without sacrificing security isolation or performance:

- **Single Unified Executable (`RemotePlay`):** Ships as one desktop application with a clean mode switcher (**Host Mode** / **Guest Mode**), shared settings, shared cryptographic device identity, and CLI launch flags (`--mode=host`, `--mode=guest`, `--headless-host`, `--profile=<name>` for local loopback testing).
- **Strict Engine Isolation:** Inside the unified binary, `rp_protocol`, `rp_host`, and `rp_guest` remain strictly decoupled libraries (`rp_session` coordinates switching between them). Host capture, input injection, and listening sockets are **completely inactive** while in Guest-only mode unless Host mode is explicitly armed, and a future headless Host daemon can link `rp_host` without `SDL3`/`ImGui`.
- **Privilege Separation for Windows Security:** A lightweight, optional Windows helper service (`RemotePlayService`) handles elevated operations required only in Host mode (UIPI/UAC `SendInput` injection into Administrator-elevated games and Virtual HID controller management) so the interactive GUI process never runs unnecessarily elevated.
- **Separate Infrastructure Service:** The **Signaling Server** (`server/signaling`) remains a lightweight standalone network service (plus optional `coturn` TURN relay) for Internet device rendezvous and NAT traversal. Direct LAN connections require **zero external servers**.

---

### 1.2 Performance Analysis ("Very Performant")

Real-time game streaming fails if encoding stalls the Host GPU, adds perceptible input lag, or drops frames during motion. Every hot path must follow real-time systems discipline:

#### End-to-End Glass-to-Glass Latency Budget

| Pipeline Stage | LAN Target (1080p60–240 / 4K60) | WAN Target (Overhead over RTT) | Key Architectural Mechanism |
| :--- | :---: | :---: | :--- |
| **Host Capture** | `<= 1.5 ms` | `<= 1.5 ms` | Event-driven DXGI Desktop Duplication (`AcquireNextFrame`), zero CPU copy |
| **GPU Color/Pre-Process** | `<= 0.5 ms` | `<= 0.5 ms` | D3D11/D3D12 compute shader directly in VRAM |
| **Hardware Encode** | `<= 2.5 ms` | `<= 2.5 ms` | NVENC / AMF / QSV Ultra-Low-Latency (`B=0`, single-frame VBV, intra-refresh) |
| **Transport & Network** | `<= 1.5 ms` | `RTT / 2 + <= 2.0 ms` | Direct UDP/SRTP P2P, paced packetization, no jitter-buffer bloat |
| **Hardware Decode** | `<= 2.0 ms` | `<= 2.0 ms` | D3D11VA / NVDEC / AMF / QSV zero-copy to GPU texture |
| **Guest Presentation** | `<= 2.0 ms` | `<= 2.0 ms` | Direct3D 11/12 Flip-Model swapchain, `ALLOW_TEARING` / VRR, waitable handle |
| **Total Video Latency** | **`<= 10.0 ms`** | **`RTT / 2 + <= 10.5 ms`** | Measured continuously via end-to-end pipeline telemetry |
| **Input Pipeline Overhead** | **`<= 2.0 ms`** | **`RTT / 2 + <= 2.0 ms`** | `WM_INPUT` 1000 Hz+ capture, compact binary packets, unordered relative deltas |

#### Core Performance Mandates

- **100% Zero-Copy GPU Video Path:** Frames never leave VRAM on the Host (Desktop Duplication texture → GPU CSC shader → Hardware Encoder) or on the Guest (Hardware Decoder texture → Direct3D/Vulkan SwapChain rendered directly via SDL3 + Dear ImGui). Zero `ReadPixels` / staging-texture readbacks on the hot path.
- **Minimal Host Game Impact:** Host CPU usage `< 5%` on a modern 8-core CPU; GPU encode uses dedicated hardware silicon (NVENC/VCN/QuickSync) rather than shading cores, with compute pre-processing kept under `0.5 ms`.
- **Real-Time Concurrency Discipline:** Dedicated threads per stage elevated via Windows MMCSS (`AvSetMmThreadCharacteristicsW` — `"Games"` / `"Pro Audio"`), lock-free SPSC ring buffers between stages, and pre-allocated memory pools (zero heap allocations per video frame or input event).
- **Transport Stack Decision (`libdatachannel` + Custom High-Bitrate SRTP/FEC vs. Stock `libwebrtc`):**
  - Stock Google `libwebrtc` is optimized for browser video conferencing: its congestion controller, bitrate ceilings, playout jitter buffers, and 4:2:0 8-bit SDR assumptions actively fight lossless 4:4:4, 10-bit HDR, and 100–500+ Mbps LAN streaming.
  - **Recommended Strategy:** Use **`libdatachannel`** for standards-compliant ICE, STUN, TURN, DTLS, and SCTP DataChannels, paired with a **custom zero-copy SRTP media transport + FEC/NACK/RPI engine** over the negotiated ICE/DTLS transport. This retains turnkey NAT traversal and mandatory end-to-end encryption while unlocking arbitrary high bitrates, 4:4:4 lossless codecs, and sub-millisecond buffer control.
- **Split Input Transport Semantics:** Relative mouse movement (`dx, dy`) and continuous gamepad state snapshots travel over an **unreliable, unordered** DataChannel with monotonic sequence numbers (preventing TCP/SCTP head-of-line blocking under packet loss), while discrete key/button transitions, control commands, and periodic state reconciliations use a **reliable, ordered** channel.
- **Multi-Guest Single-Encode Fan-Out:** When multiple guests join (up to 3 remote guests + 1 local host = 4 players), the Host encodes **once per unique quality tier** and fans out compressed bitstreams to all matching peers rather than multiplying GPU encoder load.

---

### 1.3 Quality Analysis ("Ensure No Quality Loss")

"No quality loss" spans **video, color fidelity, transport integrity, audio, and input precision**. In real-world networking, mathematically lossless video also faces physical bandwidth limits—so the architecture must guarantee **true bit-exact losslessness where bandwidth permits** and **strictly guarded visual losslessness everywhere else**, with **zero silent quality degradation**.

#### Five Dimensions of Zero Quality Loss

1. **Spatial Fidelity (1:1 Pixel Mapping):**
   - Native desktop resolution capture and rendering (`1080p`, `1440p`, `4K`, ultrawide) with full DPI awareness.
   - Strict 1:1 pixel presentation without unintended bilinear downscaling or OS compositor resampling; optional crisp integer scaling or Host Virtual Display matching when Guest aspect ratio differs.
2. **Chromatic & Tonal Fidelity (No Subsampling or Banding):**
   - **Full YUV 4:4:4 / RGB Support:** Standard 4:2:0 chroma subsampling blurs red/blue UI text and fine HUD elements. True no-quality-loss streaming requires **4:4:4 chroma** end-to-end.
   - **10-Bit Color Depth & HDR10 Passthrough:** Full support for `10-bit` pipelines (`P010` / `Y410` / `R10G10B10A2_UNORM` / `R16G16B16A16_FLOAT`) and HDR10 (`BT.2020` + `ST.2084 PQ`) metadata passthrough from Host DXGI output through codec VUI/SEI headers to Guest DXGI swapchain.
   - **Exact Color Range Preservation:** Full-range (`0–255` / `0–1023`) end-to-end with verified color matrix coefficients (`BT.709` / `BT.2020`), preventing washed-out blacks or double color-space conversion.
3. **Tiered Zero-Degradation Compression Policy:**

| Quality Tier | Video Configuration | Audio Configuration | Typical Bitrate (1080p60 / 4K60) | Target Environment |
| :--- | :--- | :--- | :--- | :--- |
| **Tier 1: Bit-Exact Lossless** | Hardware Lossless (`QP=0`, YUV 4:4:4 / RGB via NVENC H.264/HEVC Lossless) | Lossless 24-bit / 48 kHz Raw PCM | `150–450 Mbps` / `600–1400+ Mbps` | 1GbE / 2.5GbE / 10GbE LAN, Fiber |
| **Tier 2: Visually Lossless (Default High-Fidelity)** | HEVC RExt / AV1 **10-bit 4:4:4**, CQP low-QP (`QP 12–16`) or High-Bitrate VBR-HQ | Lossless Raw PCM or 512 kbps Fullband Opus | `40–100 Mbps` / `100–250 Mbps` | Gigabit LAN, Wi-Fi 6E/7, Fast WAN |
| **Tier 3: Constrained WAN High-Fidelity** | HEVC / AV1 10-bit (4:4:4 if HW decode available, else 4:2:0 10-bit), explicit quality floor | 256–512 kbps Fullband Opus (2.5–5 ms) | `15–50 Mbps` | Home Broadband / Mobile / TURN |

   - **No Silent Degradation Guarantee:** RemotePlay must **never** quietly drop resolution, chroma subsampling (4:4:4 → 4:2:0), or bitrate below the user's configured fidelity floor. If available bandwidth cannot sustain the selected tier, the system immediately surfaces a clear HUD/Host warning and only steps down if the user explicitly enabled automatic fallback.
4. **Transport Integrity (Zero Macroblocking / Artifact Smearing):**
   - Adaptive **Forward Error Correction (FEC — Reed-Solomon / FlexFEC)** absorbs isolated packet loss with zero retransmission latency.
   - **Fast NACK** + **Reference Picture Invalidation (RPI)** / instantaneous IDR recovery ensures lost packets never cause multi-second visual corruption.
5. **Audio & Input Losslessness:**
   - **Audio:** Bit-exact WASAPI loopback & per-process capture (`48 kHz`, `24-bit` / `32-bit float`) with **Lossless Raw PCM** transport mode (`0 ms` codec delay, only `~1.5–2.3 Mbps` stereo) plus 512 kbps fullband Opus (`2.5 ms` frames, CELT, zero speech-filtering/DTX) for constrained WAN.
   - **Input:** Unaccelerated Raw Input (`WM_INPUT`) preserving exact mouse deltas at `1000+ Hz` (if coalesced on extreme polling rates, deltas are summed losslessly with zero sub-pixel drift), hardware scancode keyboard mapping (layout-agnostic), and full 16-bit gamepad axis/trigger precision plus bidirectional force-feedback rumble.

---

### 1.4 Key Engineering Risks & Mitigations

| Risk | Impact | Mitigation Built Into Feature Plan |
| :--- | :--- | :--- |
| **GPU 4:4:4 / Lossless Hardware Asymmetry** | Not all GPUs support 4:4:4 hardware decode/encode (e.g., some AMD/Intel generations lack HEVC 4:4:4 HW decode). | `ENC-001`, `DEC-002`, `SES-001` perform runtime capability probing and negotiate the highest hardware-accelerated zero-copy profile supported by both peers, warning clearly before any fallback. |
| **Windows UIPI Blocking Input to Elevated Games** | Non-elevated `SendInput` fails silently whenever an Administrator game or UAC prompt has focus. | `INP-003` pairs user-mode injection with an optional privilege-separated signed elevation helper / Windows Service. |
| **Virtual Gamepad Driver Compatibility & Signing** | Generic VHF/HID gamepads are ignored by XInput-only Windows games, and custom drivers require EV/WHQL signing. | `INP-005` uses a clean `IVirtualGamepad` interface supporting both an XInput-compatible virtual controller backend (for immediate 100% Windows game compatibility) and a modern Windows **VHF/UMDF2** driver path (signed in `XPL-001`). |
| **Bit-Exact Lossless Exceeding Wi-Fi / WAN Capacity** | 4K60 bit-exact lossless can exceed 1 Gbps, causing severe packet drops if blindly enabled over Wi-Fi/WAN. | `SES-001`, `ENC-005`, `TEL-002` continuously measure link capacity/loss and enforce the explicit 3-tier Quality Policy with user-visible alerts. |
| **Recursive Local Capture Loop in Dual-Mode App** | Connecting Guest to Host on the same machine without isolation creates an infinite mirror loop. | `FND-003` & `CAP-004` detect loopback/self-window capture and apply `WDA_EXCLUDEFROMCAPTURE` where appropriate, with dedicated `--profile` support for safe developer loopback testing. |

---

### 1.5 Updated Unified Repository Layout

Reflecting the unified dual-mode desktop application plus standalone signaling server:

```text
RemotePlay/
├── CMakeLists.txt
├── CMakePresets.json
├── vcpkg.json
├── apps/
│   └── remoteplay/              # Unified dual-mode SDL3 + ImGui desktop app (Host + Guest)
│       ├── main.cpp
│       └── service/             # Optional elevated Windows Host helper service (UIPI/VHF)
├── include/remoteplay/
│   ├── core/                    # Config, Logging, Threading, MemoryPool, ModeManager
│   ├── media/                   # VideoCapture, ColorSpace, VideoEncoder/Decoder, Audio
│   ├── network/                 # PeerConnection, RtpFecTransport, DataChannel, LanDiscovery
│   ├── input/                   # BinaryProtocol, InputCapture, InputInjector, VirtualGamepad
│   ├── security/                # Identity, Pairing, Auth, Permissions, KillSwitch
│   ├── session/                 # HostSession, GuestSession, Negotiator, MultiGuestFanout
│   └── telemetry/               # PipelineTracer, MetricsAggregator, QualityGuard
├── src/
│   ├── core/
│   ├── media/
│   ├── network/
│   ├── input/
│   ├── security/
│   ├── session/
│   ├── telemetry/
│   ├── ui/                      # Unified SDL3 + Dear ImGui views (Shell, Host, Guest, HUD, Settings)
│   └── platform/
│       ├── windows/             # DXGI, WGC, NVENC, AMF, QSV, D3D11/12, WASAPI, RawInput, SendInput, VHF
│       ├── linux/               # Future: PipeWire, VA-API/NVENC, Vulkan, uinput
│       └── macos/               # Future: ScreenCaptureKit, VideoToolbox, Metal, CoreAudio
├── drivers/
│   └── windows/vhf_gamepad/     # UMDF2 Virtual HID Framework gamepad driver
├── server/
│   └── signaling/               # Standalone WebSocket signaling & ICE broker service
├── tests/                       # GoogleTest unit, protocol, integration & quality benchmarks
└── docs/
```

---

## 2. Codename Convention & Status Legend

Every implementable feature uses a strictly formatted **`AAA-NNN`** codename (`3-letter domain prefix` + `3-digit sequence number`).

### Domain Prefixes

| Prefix | Domain | Scope |
| :---: | :--- | :--- |
| **`FND`** | Foundation & Dual-Mode Core | Build system, shared models, unified Host/Guest runtime, lock-free concurrency, CI/tests |
| **`CAP`** | Host Zero-Copy Screen Capture | DXGI Desktop Duplication, high-refresh/cursor tracking, HDR/4:4:4 GPU prep, WGC fallback |
| **`ENC`** | Hardware Video Encoding | Encoder abstraction, NVENC (lossless/4:4:4), AMD AMF, Intel QSV, rate/quality guard |
| **`DEC`** | Guest Decode & Rendering | Hardware zero-copy decoding, 4:4:4/10-bit/HDR10 decode, D3D11/12 flip renderer, 1:1/VRR |
| **`AUD`** | Lossless & Low-Latency Audio | WASAPI loopback/per-app capture, Lossless Raw PCM & Opus, A/V sync renderer, surround/mic |
| **`NET`** | Networking & NAT Traversal | `libdatachannel` ICE/DTLS/SCTP, high-bitrate SRTP+FEC, DataChannels, LAN, Signaling, TURN |
| **`INP`** | Input Protocol & Virtual HID | Binary protocol, Raw Input capture, `SendInput`/UIPI, Gamepad capture, VHF driver, co-op sync |
| **`SEC`** | Security & Permissions | Ed25519 identity, pairing codes, Host approval, live permissions, emergency kill switch |
| **`SES`** | Session & Multi-Guest Co-Op | Session state machine & negotiation, local co-op, 4-player fan-out, virtual display |
| **`UIX`** | Unified Desktop UI & HUD | SDL3 + Dear ImGui dual-mode shell, Host Control Center, Guest viewport, quality settings, GPU HUD |
| **`TEL`** | Telemetry & Quality Verification | Pipeline latency profiler, real-time alerts, automated bit-exact/PSNR/VMAF/latency suite |
| **`XPL`** | Packaging & Cross-Platform | Windows MSIX/MSI & signing, Linux backend, macOS backend |

### Status Legend

| Status | Meaning |
| :--- | :--- |
| `Not Started` | Specification complete; implementation has not begun. |
| `In Progress` | Actively being designed, coded, or tested. |
| `Blocked` | Cannot proceed due to an unresolved external impediment or failing dependency. |
| `In Review` | Implementation complete; undergoing code review, profiling, or quality verification. |
| `Done` | Implemented, verified against acceptance criteria, and merged. |

> **Ready to Start Immediately (Zero Dependencies):** `FND-001` is the root prerequisite that unlocks the rest of the graph.

---

## 3. Master Feature Tracker

| Codename | Feature Title | Mode | Phase | Priority | Dependencies | Status |
| :---: | :--- | :---: | :---: | :---: | :--- | :---: |
| `FND-001` | Project Scaffolding, CMake Build System & Dependency Management | Shared | Phase 0 | P0 | None | `Done` |
| `FND-002` | Shared Core Domain Models, Logging, Config & Platform Interfaces | Shared | Phase 0 | P0 | `FND-001` | `Done` |
| `FND-003` | Unified Dual-Mode Application Runtime (Host & Guest Mode Engine) | Dual-Mode | Phase 0 | P0 | `FND-002` | `Done` |
| `FND-004` | Lock-Free Real-Time Concurrency, Memory Pools & Thread Priority | Shared | Phase 0 | P0 | `FND-001` | `Done` |
| `FND-005` | Automated Test Harness, Benchmarks & CI Pipeline | Shared | Phase 0 | P0 | `FND-001` | `Done` |
| `CAP-001` | Windows DXGI Desktop Duplication Zero-Copy Capture | Host | Phase 1 | P0 | `FND-002`, `FND-004` | `Not Started` |
| `CAP-002` | High-Refresh, Dirty-Rect, Cursor Metadata & Display Recovery | Host | Phase 3 | P1 | `CAP-001` | `Not Started` |
| `CAP-003` | HDR10 & Full-Color-Space GPU Surface Pre-Processing (4:4:4 / 10-bit) | Host | Phase 1 | P0 | `CAP-001` | `Not Started` |
| `CAP-004` | Windows Graphics Capture (WGC) Fallback & Monitor/Window Picker | Host | Phase 3 | P2 | `CAP-001`, `FND-002` | `Not Started` |
| `ENC-001` | Video Encoder Abstraction, Capability Registry & Fidelity Profiles | Host | Phase 1 | P0 | `FND-002`, `FND-004` | `Not Started` |
| `ENC-002` | NVIDIA NVENC Zero-Copy Encoder (H.264/HEVC/AV1, 4:4:4 & Lossless) | Host | Phase 1 | P0 | `ENC-001`, `CAP-003` | `Not Started` |
| `ENC-003` | AMD AMF Zero-Copy Hardware Encoder (H.264/HEVC/AV1, 10-bit) | Host | Phase 3 | P1 | `ENC-001`, `CAP-003` | `Not Started` |
| `ENC-004` | Intel QuickSync / oneVPL Zero-Copy Hardware Encoder | Host | Phase 3 | P1 | `ENC-001`, `CAP-003` | `Not Started` |
| `ENC-005` | Dynamic Rate Control, Intra-Refresh & Zero-Degradation Quality Guard | Host | Phase 3 | P0 | `ENC-001`, `ENC-002`, `NET-002` | `Not Started` |
| `DEC-001` | Hardware Video Decoder Abstraction & D3D11VA/NVDEC Zero-Copy Decode | Guest | Phase 1 | P0 | `FND-002`, `FND-004`, `ENC-001` | `Not Started` |
| `DEC-002` | 4:4:4 Chroma, 10-Bit Color Depth & HDR10 Passthrough Decode Pipeline | Guest | Phase 1 | P0 | `DEC-001` | `Not Started` |
| `DEC-003` | Ultra-Low-Latency Direct3D 11/12 Flip-Model Zero-Copy Renderer | Guest | Phase 1 | P0 | `DEC-001` | `Not Started` |
| `DEC-004` | 1:1 Pixel-Perfect Scaling, VRR/Tearing Present & Hardware Cursor Overlay | Guest | Phase 3 | P0 | `DEC-002`, `DEC-003` | `Not Started` |
| `AUD-001` | Host WASAPI Loopback & Per-Process Low-Latency Audio Capture | Host | Phase 2 | P0 | `FND-002`, `FND-004` | `Not Started` |
| `AUD-002` | Lossless Raw PCM & High-Bitrate Fullband Opus Audio Codec Engine | Shared | Phase 2 | P0 | `FND-002`, `FND-004` | `Not Started` |
| `AUD-003` | Guest Ultra-Low-Latency WASAPI Audio Renderer & A/V Drift Sync | Guest | Phase 2 | P0 | `AUD-002`, `DEC-003`, `NET-002` | `Not Started` |
| `AUD-004` | Surround Sound (5.1/7.1) & Optional Bidirectional Voice Channel | Dual-Mode | Phase 7 | P2 | `AUD-001`, `AUD-002`, `AUD-003`, `NET-002` | `Not Started` |
| `NET-001` | ICE / DTLS / SRTP / SCTP Peer Connection Engine (`libdatachannel`) | Shared | Phase 1 | P0 | `FND-002`, `FND-004` | `Not Started` |
| `NET-002` | High-Bitrate Lossless-Capable RTP Media Transport with FEC, NACK & RPI | Shared | Phase 1 | P0 | `NET-001` | `Not Started` |
| `NET-003` | Multi-Channel DataChannel Multiplexing (Input, Control, Telemetry) | Shared | Phase 1 | P0 | `NET-001` | `Not Started` |
| `NET-004` | Direct LAN Discovery (mDNS/UDP) & Zero-Server LAN Handshake | Dual-Mode | Phase 1 | P0 | `NET-001` | `Not Started` |
| `NET-005` | Signaling Server (WebSocket Rendezvous, Auth & ICE Exchange) | Server | Phase 5 | P0 | `FND-001`, `FND-002` | `Not Started` |
| `NET-006` | Internet NAT Traversal (STUN / coturn TURN Relay & Fast Reconnect) | Shared | Phase 5 | P0 | `NET-001`, `NET-005` | `Not Started` |
| `INP-001` | Compact Binary Input Wire Protocol & Periodic State Synchronization | Shared | Phase 2 | P0 | `FND-002` | `Not Started` |
| `INP-002` | Guest High-Polling Raw Input Capture (Scancodes & Relative/Abs Mouse) | Guest | Phase 2 | P0 | `INP-001`, `FND-004` | `Not Started` |
| `INP-003` | Host Keyboard & Mouse Injector (`SendInput` + UIPI Elevation Helper) | Host | Phase 2 | P0 | `INP-001`, `SEC-004` | `Not Started` |
| `INP-004` | Guest Gamepad Capture (XInput/HID) & Haptic Rumble Playback | Guest | Phase 4 | P0 | `INP-001`, `FND-004` | `Not Started` |
| `INP-005` | Host Virtual Gamepad Abstraction & Modern Windows VHF/UMDF2 HID Driver | Host | Phase 4 | P0 | `INP-001`, `SEC-004` | `Not Started` |
| `INP-006` | Simultaneous Local + Remote Input Arbitrator & Stuck-Input Failsafe | Host | Phase 4 | P0 | `INP-003`, `INP-005`, `SEC-005` | `Not Started` |
| `SEC-001` | Cryptographic Device Identity (Ed25519 Keys, Cert Pinning & Keystore) | Shared | Phase 1 | P0 | `FND-002` | `Not Started` |
| `SEC-002` | Expiring Pairing Code Flow & Trusted Device Management | Dual-Mode | Phase 1 | P0 | `SEC-001`, `NET-004` | `Not Started` |
| `SEC-003` | Explicit Host Session Approval, Mutual Auth & Session Expiration | Dual-Mode | Phase 6 | P0 | `SEC-001`, `SEC-002`, `NET-003` | `Not Started` |
| `SEC-004` | Host-Enforced Fine-Grained Runtime Permission Engine | Host | Phase 2 | P0 | `FND-002`, `NET-003` | `Not Started` |
| `SEC-005` | Global Hotkey Emergency Input Kill Switch & Instant Termination | Host | Phase 2 | P0 | `SEC-004`, `FND-003` | `Not Started` |
| `SES-001` | Dual-Mode Session State Machine & Hardware Codec/Fidelity Negotiation | Dual-Mode | Phase 1 | P0 | `FND-003`, `CAP-001`, `ENC-001`, `DEC-001`, `NET-002`, `NET-003`, `NET-004` | `Not Started` |
| `SES-002` | Local Cooperative Gaming Mode (Host P1 + Guest P2 Virtual Slot Routing) | Host | Phase 4 | P0 | `SES-001`, `INP-004`, `INP-005`, `INP-006`, `SEC-004` | `Not Started` |
| `SES-003` | Multi-Guest Session Architecture (Up to 4 Players) & Single-Encode Fan-Out | Host | Phase 7 | P1 | `SES-002`, `ENC-005`, `SEC-003` | `Not Started` |
| `SES-004` | Host Virtual Display & Auto-Resolution/Refresh Matching | Host | Phase 7 | P2 | `CAP-002`, `SES-001` | `Not Started` |
| `UIX-001` | Unified SDL3 + Dear ImGui Shell, Host/Guest Mode Switcher & Tray | Dual-Mode | Phase 1 | P0 | `FND-003` | `Not Started` |
| `UIX-002` | Host Control Center UI (Guests, Approvals, Live Permissions, Kill Switch) | Host | Phase 2 | P0 | `UIX-001`, `SES-001`, `SEC-004`, `SEC-005` | `Not Started` |
| `UIX-003` | Guest Stream Viewport (Embedded DXGI Surface, Fullscreen & Input Grab) | Guest | Phase 1 | P0 | `UIX-001`, `SES-001`, `DEC-003` | `Not Started` |
| `UIX-004` | Quality & Performance Settings Panel (Lossless/4:4:4/HDR/Audio Profiles) | Dual-Mode | Phase 3 | P1 | `UIX-001`, `SES-001`, `AUD-002`, `ENC-001` | `Not Started` |
| `UIX-005` | Real-Time In-Stream Telemetry HUD & Quality Degradation Warnings | Guest | Phase 3 | P1 | `UIX-003`, `TEL-001`, `TEL-002` | `Not Started` |
| `TEL-001` | Stage-by-Stage Pipeline Timestamping & Glass-to-Glass Latency Profiler | Dual-Mode | Phase 3 | P0 | `CAP-001`, `ENC-001`, `DEC-001`, `NET-003` | `Not Started` |
| `TEL-002` | Real-Time Telemetry Aggregator & Network/Quality Alerting Engine | Dual-Mode | Phase 3 | P1 | `TEL-001`, `NET-002` | `Not Started` |
| `TEL-003` | Automated Visual & Audio Quality Verification Suite (Bit-Exact/VMAF/Latency) | Shared | Phase 3 | P0 | `FND-005`, `ENC-002`, `DEC-002`, `AUD-002`, `TEL-001` | `Not Started` |
| `XPL-001` | Windows Packaging (MSIX/MSI), Code Signing, VHF Driver Bundle & Updater | Dual-Mode | Phase 8 | P1 | `UIX-002`, `UIX-003`, `UIX-004`, `INP-005`, `SEC-001` | `Not Started` |
| `XPL-002` | Linux Platform Backend (PipeWire, VA-API/NVENC, Vulkan, uinput) | Dual-Mode | Phase 8 | P2 | `FND-002`, `SES-001` | `Not Started` |
| `XPL-003` | macOS Platform Backend (ScreenCaptureKit, VideoToolbox, Metal, CoreAudio) | Dual-Mode | Phase 8 | P2 | `FND-002`, `SES-001` | `Not Started` |

---

## 4. Dependency Graph & Phased Execution Plan

### 4.1 Critical Path & Subsystem Dependencies

```mermaid
flowchart TD
    FND001["FND-001 Build & Deps"] --> FND002["FND-002 Core Models & Interfaces"]
    FND001 --> FND004["FND-004 Lock-Free & Pools"]
    FND001 --> FND005["FND-005 Tests & CI"]
    FND002 --> FND003["FND-003 Unified Dual-Mode Runtime"]

    FND002 --> CAP001["CAP-001 DXGI Capture"]
    FND004 --> CAP001
    CAP001 --> CAP003["CAP-003 HDR/4:4:4 GPU CSC"]
    CAP001 --> CAP002["CAP-002 High-Hz & Recovery"]

    FND002 --> ENC001["ENC-001 Encoder Abstraction"]
    ENC001 --> ENC002["ENC-002 NVENC Lossless/4:4:4"]
    CAP003 --> ENC002
    ENC001 --> ENC003["ENC-003 AMD AMF"]
    ENC001 --> ENC004["ENC-004 Intel QSV"]

    ENC001 --> DEC001["DEC-001 HW Decoder"]
    DEC001 --> DEC002["DEC-002 4:4:4/10-bit/HDR Decode"]
    DEC001 --> DEC003["DEC-003 D3D11/12 Flip Renderer"]
    DEC002 --> DEC004["DEC-004 1:1 Scaling & VRR"]
    DEC003 --> DEC004

    FND002 --> NET001["NET-001 libdatachannel ICE/DTLS"]
    NET001 --> NET002["NET-002 High-Bitrate SRTP+FEC"]
    NET001 --> NET003["NET-003 Multi-Channel DataChannels"]
    NET001 --> NET004["NET-004 LAN Discovery & Handshake"]
    FND002 --> NET005["NET-005 Signaling Server"]
    NET005 --> NET006["NET-006 STUN/TURN & Reconnect"]

    FND003 --> SES001["SES-001 Session & Fidelity Negotiator"]
    CAP001 --> SES001
    ENC001 --> SES001
    DEC001 --> SES001
    NET002 --> SES001
    NET003 --> SES001
    NET004 --> SES001

    NET002 --> ENC005["ENC-005 Rate & Quality Guard"]
    ENC002 --> ENC005

    FND002 --> AUD001["AUD-001 WASAPI Capture"]
    FND002 --> AUD002["AUD-002 Lossless PCM & Opus"]
    AUD002 --> AUD003["AUD-003 Guest Audio & A/V Sync"]
    DEC003 --> AUD003
    NET002 --> AUD003

    FND002 --> SEC001["SEC-001 Ed25519 Identity"]
    SEC001 --> SEC002["SEC-002 Pairing Codes"]
    NET004 --> SEC002
    NET003 --> SEC004["SEC-004 Runtime Permissions"]
    SEC004 --> SEC005["SEC-005 Emergency Kill Switch"]
    SEC002 --> SEC003["SEC-003 Host Approval & Auth"]

    FND002 --> INP001["INP-001 Binary Input Protocol"]
    INP001 --> INP002["INP-002 Guest Raw Input"]
    INP001 --> INP003["INP-003 Host SendInput + UIPI"]
    SEC004 --> INP003
    INP001 --> INP004["INP-004 Guest Gamepad & Rumble"]
    INP001 --> INP005["INP-005 Host VHF Virtual Gamepad"]
    SEC004 --> INP005
    INP003 --> INP006["INP-006 Co-Op Arbitrator & Failsafe"]
    INP005 --> INP006
    SEC005 --> INP006

    SES001 --> SES002["SES-002 Local Co-Op Mode"]
    INP006 --> SES002
    SEC004 --> SES002
    SES002 --> SES003["SES-003 Multi-Guest Fan-Out"]
    ENC005 --> SES003
    SEC003 --> SES003

    FND003 --> UIX001["UIX-001 Unified SDL3+ImGui Shell"]
    UIX001 --> UIX002["UIX-002 Host Control Center"]
    UIX001 --> UIX003["UIX-003 Guest Stream Viewport"]
    SES001 --> UIX003
    DEC003 --> UIX003

    TEL001["TEL-001 Latency Profiler"] --> TEL002["TEL-002 Telemetry & Alerts"]
    TEL002 --> UIX005["UIX-005 In-Stream HUD"]
    TEL001 --> TEL003["TEL-003 Quality Verification Suite"]
```

### 4.2 Phased Implementation Milestones

| Phase | Milestone Goal | Features Included |
| :---: | :--- | :--- |
| **Phase 0** | **Foundation & Unified Core** — buildable C++20 repo, dual-mode skeleton, lock-free primitives, CI | `FND-001`, `FND-002`, `FND-003`, `FND-004`, `FND-005` |
| **Phase 1** | **LAN Zero-Copy Lossless Video Streaming** — Host captures & encodes lossless/4:4:4 over LAN to Guest DXGI viewport | `CAP-001`, `CAP-003`, `ENC-001`, `ENC-002`, `DEC-001`, `DEC-002`, `DEC-003`, `NET-001`, `NET-002`, `NET-003`, `NET-004`, `SEC-001`, `SEC-002`, `SES-001`, `UIX-001`, `UIX-003` |
| **Phase 2** | **MVP Cutline: Audio, Remote KBM & Host Control** — lossless audio, Raw Input KBM, live permissions, kill switch, Host UI | `AUD-001`, `AUD-002`, `AUD-003`, `INP-001`, `INP-002`, `INP-003`, `SEC-004`, `SEC-005`, `UIX-002` |
| **Phase 3** | **Performance, Multi-Vendor GPU & Quality Proof** — profiler, HUD, AMD/Intel encoders, 1:1/VRR, quality guard, automated VMAF/bit-exact tests | `CAP-002`, `CAP-004`, `ENC-003`, `ENC-004`, `ENC-005`, `DEC-004`, `UIX-004`, `UIX-005`, `TEL-001`, `TEL-002`, `TEL-003` |
| **Phase 4** | **Remote Gamepad & Cooperative Play** — Guest gamepad + rumble, Windows VHF virtual controller, simultaneous Host + Guest play | `INP-004`, `INP-005`, `INP-006`, `SES-002` |
| **Phase 5** | **Internet Connectivity & NAT Traversal** — WebSocket signaling server, STUN, `coturn` TURN relay, CGNAT & auto-reconnect | `NET-005`, `NET-006` |
| **Phase 6** | **Internet-Grade Security Hardening** — explicit Host approval dialogs, mutual Ed25519 auth, session expiry, audit logs | `SEC-003` *(plus full WAN wiring of `SEC-002` & `UIX-002`)* |
| **Phase 7** | **Multi-Guest Co-Op & Premium Media** — up to 4 players with single-encode fan-out, virtual display matching, 5.1/7.1 & voice | `SES-003`, `SES-004`, `AUD-004` |
| **Phase 8** | **Production Release & Cross-Platform** — signed MSIX/MSI + VHF driver bundle, Linux & macOS backends | `XPL-001`, `XPL-002`, `XPL-003` |

---

## 5. Detailed Feature Specifications

---

### Domain `FND` — Foundation & Unified Dual-Mode Architecture

#### `FND-001` — Project Scaffolding, CMake Build System & Dependency Management
- **Status:** `Done`
- **Mode:** `Shared` | **Phase:** `Phase 0` | **Priority:** `P0`
- **Dependencies:** `None`
- **What Needs to Be Done:**
  - Create modular target-based `CMakeLists.txt` (CMake 3.25+) and `CMakePresets.json` (`windows-msvc-debug`, `windows-msvc-relwithdebinfo`, `windows-msvc-release-lto`, `windows-asan`).
  - Author `vcpkg.json` manifest pinning exact dependencies: `sdl3`, `imgui[sdl3-binding,dx11-binding,dx12-binding,docking-experimental]`, `ffmpeg[avcodec,nvcodec,qsv]` (default-features disabled), `libdatachannel`, `openssl`, `opus`, `spdlog`, `gtest`, `benchmark`, `nlohmann-json` (for config/signaling only — never hot-path input).
  - Configure strict compiler warnings (`/W4 /WX`, `-Wall -Wextra -Werror`), C++20/23 standard, Link-Time Optimization (IPO/LTO) for Release, and `.clang-format` / `.clang-tidy`.
  - Establish clean directory hierarchy (`apps/remoteplay`, `include/remoteplay`, `src`, `server/signaling`, `drivers`, `tests`) with decoupled `rp_core`, `rp_protocol`, `rp_security`, `rp_media`, `rp_network`, `rp_input`, `rp_host`, `rp_guest`, `rp_session`, and `rp_ui` targets.
- **Requirements & Acceptance Criteria:**
  - Clean single-command configure & build via `cmake --preset windows-msvc-release-lto && cmake --build`.
  - Zero circular target dependencies between `rp_core`, `rp_media`, `rp_network`, `rp_input`, `rp_security`, `rp_session`, `rp_ui`.
  - Release build enables AVX2/SSE4.2 optimizations and LTO while keeping PDB debug symbols for profiling.

#### `FND-002` — Shared Core Domain Models, Logging, Config & Platform Interfaces
- **Status:** `Done`
- **Mode:** `Shared` | **Phase:** `Phase 0` | **Priority:** `P0`
- **Dependencies:** `FND-001`
- **What Needs to Be Done:**
  - Define canonical C++20 data types: `DeviceId`, `SessionId`, `PermissionFlags`, `ColorSpaceInfo` (primaries, transfer, range, bit depth, chroma subsampling), `VideoProfile`, `AudioProfile`, `QualityPolicy`, `ErrorCode` (`std::expected`-based error handling).
  - Define abstract platform interfaces (`IVideoCapture`, `IVideoEncoder`, `IVideoDecoder`, `IVideoRenderer`, `IAudioCapture`, `IAudioRenderer`, `IInputInjector`, `IVirtualGamepad`).
  - Implement asynchronous, lock-free structured logging (never blocking capture/encode/input threads) and atomic versioned JSON/TOML settings persistence.
- **Requirements & Acceptance Criteria:**
  - All OS-specific types (`HWND`, `ID3D11Texture2D`, `HANDLE`) are strictly isolated behind opaque native handles or platform translation units.
  - Logging overhead `< 500 ns` on hot paths; zero allocations when log level is filtered out.

#### `FND-003` — Unified Dual-Mode Application Runtime (Host & Guest Mode Engine)
- **Status:** `Done`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 0` | **Priority:** `P0`
- **Dependencies:** `FND-002`
- **What Needs to Be Done:**
  - Build `ApplicationController` managing runtime transitions across `Idle`, `HostMode`, and `GuestMode` inside the single `RemotePlay` executable.
  - Implement CLI flags (`--mode=host`, `--mode=guest`, `--headless-host`, `--profile=<id>`, `--connect=<code>`) and single-instance IPC (with explicit multi-instance override via `--profile` for same-machine loopback testing).
  - Enforce strict lifecycle teardown: leaving Host Mode immediately releases capture devices, hardware encoders, virtual gamepads, and listening sockets; leaving Guest Mode releases decoders, swapchains, and input hooks.
  - Add self-loop protection (warning/guard if a Guest attempts to connect to its own Host session without developer loopback flag).
- **Requirements & Acceptance Criteria:**
  - Switching between Host Mode and Guest Mode completes in `< 500 ms` with zero memory/VRAM/handle leaks (verified over 50 consecutive mode switches).
  - While in Guest Mode, zero Host listening sockets or capture handles exist in the process.

#### `FND-004` — Lock-Free Real-Time Concurrency, Memory Pools & Thread Priority Framework
- **Status:** `Done`
- **Mode:** `Shared` | **Phase:** `Phase 0` | **Priority:** `P0`
- **Dependencies:** `FND-001`
- **What Needs to Be Done:**
  - Implement bounded lock-free SPSC (Single-Producer Single-Consumer) ring buffers and MPSC command queues with cache-line padding (`alignas(64)`) for compressed network packets and discrete reliable events.
  - Implement a **1-Slot Overwriting Mailbox (Latest-Frame-Wins triple-buffered GPU texture swap)** specifically for video **Capture → Encode** and **Decode → Render** handoffs so brief stalls immediately drop stale frames instead of queuing permanent input lag.
  - Implement fixed-block slab/arena memory pools for encoded bitstream packets, RTP buffers, audio frames, and input events.
  - Implement high-resolution monotonic clock utilities (`QueryPerformanceCounter` / `std::chrono::steady_clock`) and Windows MMCSS thread priority wrappers (`"Games"`, `"Pro Audio"`, `"DisplayPostProcessing"`).
  - Implement cooperative cancellation (`std::jthread` / `std::stop_token`) for clean pipeline shutdown.
- **Requirements & Acceptance Criteria:**
  - Zero dynamic heap allocations (`new`/`malloc`) during steady-state video/audio/input frame processing (verified via custom allocation counter test).
  - SPSC queue push/pop latency `< 100 ns` under contention benchmarks; TSan/Helgrind clean on all queue tests.

#### `FND-005` — Automated Test Harness, Benchmarks & CI Pipeline
- **Status:** `Done` *(GitHub Actions CI deferred per user request; local verification automated via `scripts/verify.ps1`)*
- **Mode:** `Shared` | **Phase:** `Phase 0` | **Priority:** `P0`
- **Dependencies:** `FND-001`
- **What Needs to Be Done:**
  - Integrate GoogleTest / GoogleMock for unit & protocol fuzz/property tests, and Google Benchmark for hot-path serialization, queue, and FEC micro-benchmarks.
  - Configure GitHub Actions workflows for Windows MSVC build, unit tests, static analysis (`clang-tidy`), formatting verification (`clang-format`), and AddressSanitizer/UBSan test runs.
- **Requirements & Acceptance Criteria:**
  - Every PR runs build + full unit test suite automatically in `< 10 minutes`.
  - Protocol parsers and ring buffers pass ASan/UBSan with zero warnings or leaks.

---

### Domain `CAP` — Host Zero-Copy Screen Capture

#### `CAP-001` — Windows DXGI Desktop Duplication Zero-Copy Capture
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `FND-004`
- **What Needs to Be Done:**
  - Implement `DxgiDesktopDuplication` using `IDXGIOutput5::DuplicateOutput1` (supporting both SDR `BGRA8` and HDR `R16G16B16A16_FLOAT` / `R10G10B10A2_UNORM` surfaces).
  - Create a **single authoritative Host `GpuContext`** (`ID3D11Device` with `D3D11_CREATE_DEVICE_VIDEO_SUPPORT` and `ID3D11Multithread`) bound to the exact `IDXGIAdapter` owning the captured monitor, shared directly across capture, GPU CSC, and hardware encoding without cross-device `IDXGIKeyedMutex` stalls.
  - Output captured GPU frames directly as shared/keyed `ID3D11Texture2D` references with QPC capture timestamps (`FrameTimestampUs`) and zero CPU staging copies.
- **Requirements & Acceptance Criteria:**
  - Average capture latency `<= 1.5 ms` at `1080p60` and `4K60`; `0 bytes` copied to system RAM per frame.
  - Captures borderless windowed and fullscreen exclusive (FSE) DirectX/Vulkan games reliably.

#### `CAP-002` — High-Refresh, Dirty-Rect, Cursor Metadata & Display Mode Change Recovery
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 3` | **Priority:** `P1`
- **Dependencies:** `CAP-001`
- **What Needs to Be Done:**
  - Drive capture cadence directly from desktop present notifications (supporting 60 / 120 / 144 / 240 Hz and VRR games without frame doubling or polling spin).
  - Extract `DXGI_OUTDUPL_MOVE_RECT` and dirty rectangles to skip redundant encoding on static desktop frames (optional frame-pacing heartbeat for smooth VFR).
  - Capture hardware cursor shape, hotspot, visibility, and position (`GetFramePointerShape`) separately from desktop texture so Guest can render a zero-latency local cursor overlay.
  - Automatically recover in `< 200 ms` from `DXGI_ERROR_ACCESS_LOST` (resolution change, UAC/secure desktop switch, Alt-Tab from FSE, HDR toggle, GPU TDR reset).
- **Requirements & Acceptance Criteria:**
  - Seamless recovery across 20 consecutive Alt-Tab / resolution-switch / HDR-toggle transitions without dropping the active RemotePlay session.
  - Supports `120+ FPS` sustained capture with `< 1%` CPU usage.

#### `CAP-003` — HDR10 & Full-Color-Space GPU Surface Pre-Processing (4:4:4 / 10-bit CSC)
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `CAP-001`
- **What Needs to Be Done:**
  - Write high-precision HLSL compute shaders (D3D11/D3D12) converting captured `BGRA8` / `RGBA16F` / `RGB10A2` directly in VRAM into exact encoder input formats:
    - **YUV 4:4:4 8-bit Full-Range** (`AYUV` / planar `YUV444P` BT.709) for SDR lossless & visually lossless.
    - **YUV 4:4:4 10-bit Full-Range** (`Y410` / planar `YUV444P10` BT.709 & BT.2020 PQ) for HDR10 and banding-free SDR.
    - **NV12 / P010** only when negotiating Tier 3 fallback for legacy Guest decoders.
  - Read authoritative output color metadata via `IDXGIOutput6::GetDesc1` (`ColorSpace`, `MinLuminance`, `MaxLuminance`, `MaxFullFrameLuminance`) and attach exact `ColorSpaceInfo` to every frame.
  - Support **Direct NVENC BGRA8 / ABGR10 Bypass**: when encoding on NVIDIA Turing+ GPUs at native resolution, pass `DXGI_FORMAT_B8G8R8A8_UNORM` / `R10G10B10A2_UNORM` directly to NVENC silicon (which performs hardware RGB→YUV 4:4:4 conversion internally at `0.0 ms` shader cost), falling back to the HLSL compute CSC pass for non-NVENC encoders, 4:2:0 fallback, or explicit scaling.
  - Support native-resolution pass-through (zero scaling shader pass when native 1:1 is active) and high-quality Lanczos/bicubic GPU scaling only when explicitly requested.
- **Requirements & Acceptance Criteria:**
  - GPU compute conversion time `<= 0.5 ms` at `4K` on mid-range GPUs.
  - Zero color-range clamping (`0–255` and `0–1023` preserved bit-accurately); verified against synthetic RGB/ramp test patterns with zero delta error in lossless mode.

#### `CAP-004` — Windows Graphics Capture (WGC) Fallback & Per-Monitor / Per-Window Selection
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 3` | **Priority:** `P2`
- **Dependencies:** `CAP-001`, `FND-002`
- **What Needs to Be Done:**
  - Implement Windows Graphics Capture (`Windows.Graphics.Capture` Direct3D11CaptureFramePool) backend as a zero-copy alternative for multi-GPU laptops (Optimus/Hybrid graphics) and single-window streaming.
  - Provide monitor enumeration (multi-monitor selector) and optional single-application capture with `IsBorderRequired(false)` where supported.
  - Exclude RemotePlay's own overlay/control windows from capture (`SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`) when configured.
- **Requirements & Acceptance Criteria:**
  - Works seamlessly on Optimus/hybrid-GPU laptops where DXGI Desktop Duplication may bind to the integrated GPU.
  - Monitor switching during an active session reconfigures encoder cleanly in `< 250 ms`.

---

### Domain `ENC` — Host Hardware Lossless & High-Fidelity Video Encoding

#### `ENC-001` — Video Encoder Abstraction, Capability Registry & Fidelity Profiles
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `FND-004`
- **What Needs to Be Done:**
  - Define `IVideoEncoder` accepting GPU texture handles directly (`Encode(GpuFrameHandle, EncodeHints)` -> `EncodedPacket` with NAL/OBU units, IDR flag, color VUI metadata, encode timestamps).
  - Build startup GPU capability probing enumerating supported codecs (`H.264`, `HEVC`, `AV1`), chroma formats (`4:4:4`, `4:2:0`), bit depths (`8-bit`, `10-bit`), hardware lossless (`QP=0`), and max resolution/FPS.
  - Define the 3 explicit fidelity profiles: `BitExactLossless`, `VisuallyLossless_444_10bit`, and `ConstrainedHighFidelity`.
- **Requirements & Acceptance Criteria:**
  - Accurately detects hardware capabilities without crashing on driver quirks or multi-GPU machines.
  - Embeds complete VUI/SPS/HDR10 SEI metadata into every IDR keyframe so Guests reproduce exact colors on join or recovery.

#### `ENC-002` — NVIDIA NVENC Zero-Copy D3D11/D3D12 Encoder (H.264 / HEVC / AV1, 4:4:4 & Bit-Exact Lossless)
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `ENC-001`, `CAP-003`
- **What Needs to Be Done:**
  - Integrate NVENC SDK directly on the shared Host `GpuContext` D3D11/D3D12 textures (`nvEncRegisterResource` / `nvEncMapInputResource`, dynamically loaded `nvEncodeAPI64.dll`) with zero CPU staging copies and direct `BGRA8`/`ABGR10` input bypass when applicable.
  - Implement **Bit-Exact Lossless Mode** (`NV_ENC_TUNING_INFO_LOSSLESS`, `NV_ENC_PARAMS_RC_CONSTQP`, `QP=0`, YUV 4:4:4 H.264 Hi444PP / HEVC RExt lossless).
  - Implement **Visually Lossless Ultra-Low-Latency Mode** (`NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`, `B=0`, single-frame VBV, HEVC 10-bit 4:4:4, AV1 10-bit, H.264 4:4:4).
  - Support instantaneous on-demand IDR insertion, intra-refresh, and Reference Picture Invalidation (RPI) for seamless packet-loss recovery.
- **Requirements & Acceptance Criteria:**
  - Encode latency `<= 2.5 ms` at `1080p60/120` and `<= 4.0 ms` at `4K60`.
  - In `BitExactLossless` mode, decoded YUV 4:4:4 output matches encoder input **bit-for-bit (`PSNR = infinity`, `0` differing pixels)**.

#### `ENC-003` — AMD AMF Zero-Copy Hardware Encoder (H.264 / HEVC / AV1, High-Fidelity & 10-bit)
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 3` | **Priority:** `P1`
- **Dependencies:** `ENC-001`, `CAP-003`
- **What Needs to Be Done:**
  - Integrate AMD Advanced Media Framework (AMF) directly consuming D3D11/D3D12 textures via `AMFSurface` zero-copy wrapping.
  - Configure Ultra-Low-Latency usage (`AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY`), zero B-frames, CQP/VBR high-bitrate modes for H.264, HEVC 10-bit (HDR10), and AV1 (RDNA 3+).
  - Expose accurate capability flags (reporting 4:4:4 vs. 4:2:0 hardware constraints cleanly to the session negotiator).
- **Requirements & Acceptance Criteria:**
  - Encode latency `<= 3.5 ms` at `1080p60` and `<= 5.0 ms` at `4K60` on Radeon RX 6000/7000+ GPUs.
  - Zero CPU texture readbacks; full HDR10 BT.2020 PQ metadata injection verified.

#### `ENC-004` — Intel QuickSync / oneVPL Zero-Copy Hardware Encoder
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 3` | **Priority:** `P1`
- **Dependencies:** `ENC-001`, `CAP-003`
- **What Needs to Be Done:**
  - Integrate Intel oneVPL / MediaSDK with D3D11 surface sharing (`MFX_IOPATTERN_IN_VIDEO_MEMORY`), targeting Intel Arc dGPUs and 11th+ Gen iGPUs.
  - Enable low-delay (`AsyncDepth=1`, `GopRefDist=1`) H.264, HEVC 10-bit (4:4:4 where supported on Xe/Arc), and AV1 10-bit encoding.
- **Requirements & Acceptance Criteria:**
  - Encode latency `<= 3.5 ms` at `1080p60` on Intel Arc / Iris Xe with zero system-RAM surface copies.

#### `ENC-005` — Dynamic Rate Control, Intra-Refresh & Zero-Degradation Quality Guard
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 3` | **Priority:** `P0`
- **Dependencies:** `ENC-001`, `ENC-002`, `NET-002`
- **What Needs to Be Done:**
  - Connect transport feedback (`NET-002`: RTT, packet loss, delivery rate, NACK/PLI/RPI events) to encoder controller.
  - Implement **Zero-Degradation Quality Guard**: enforce a strict user-configured minimum quality floor (never silently dropping 4:4:4 → 4:2:0, native resolution, or below min-QP/bitrate threshold).
  - Emit structured `QualityAlert` events to both Host and Guest when network throughput drops below lossless requirements, with optional user-selectable policy (`Hold Quality & Warn`, `Step Down to Visually Lossless`, or `Reduce FPS Before Quality`).
  - Implement periodic intra-refresh and RPI signaling to eliminate periodic IDR bitrate spikes while recovering from packet loss cleanly.
- **Requirements & Acceptance Criteria:**
  - Recovers from 2% simulated packet loss in `< 100 ms` with zero multi-second smear artifacts.
  - Never silently drops resolution or chroma subsampling without explicit user policy opt-in.

---

### Domain `DEC` — Guest Hardware Decoding & Zero-Copy Rendering

#### `DEC-001` — Hardware Video Decoder Abstraction & D3D11VA / DXVA2 / NVDEC Zero-Copy Decoder
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `FND-004`, `ENC-001`
- **What Needs to Be Done:**
  - Implement `IVideoDecoder` outputting GPU-resident textures (`ID3D11Texture2D` / `ID3D12Resource`) directly on the Guest display adapter.
  - Implement zero-copy hardware decoders via **FFmpeg (`libavcodec` + `libavutil`)** backed by D3D11VA (`AV_PIX_FMT_D3D11`, initialized with the Guest's **single authoritative `ID3D11Device`** via `AVD3D11VADeviceContext` to avoid cross-device sync stalls) and **CUDA/NVDEC** (required for NVIDIA 4:4:4 & lossless H.264/HEVC decode on Windows where standard DXVA/D3D11VA may lack 4:4:4 profiles), outputting GPU textures with zero CPU copy.
  - Configure zero display-reordering delay (`max_num_reorder_frames = 0`, immediate frame emit as soon as decode finishes).
- **Requirements & Acceptance Criteria:**
  - Decode latency `<= 2.0 ms` at `1080p60/120` and `<= 3.5 ms` at `4K60`.
  - Zero frame buffering lag (decode outputs frame `N` immediately upon receiving last slice/packet of frame `N`).

#### `DEC-002` — 4:4:4 Chroma, 10-Bit Color Depth & HDR10 Passthrough Decode Pipeline
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `DEC-001`
- **What Needs to Be Done:**
  - Support full hardware decode of **H.264 Hi444PP Lossless**, **HEVC RExt 4:4:4 (8-bit & 10-bit & Lossless)**, and **AV1 10-bit (4:4:4 / 4:2:0)** where GPU silicon supports it.
  - Parse SPS/VUI/HDR10 SEI color metadata from the incoming bitstream and propagate exact `ColorSpaceInfo` (BT.709 vs. BT.2020, full-range vs. limited, PQ ST.2084, mastering display luminance) to the renderer.
  - Provide multi-threaded SIMD software fallback **only** if user explicitly insists on 4:4:4 lossless on a Guest GPU lacking 4:4:4 HW decode, with clear performance telemetry warning.
- **Requirements & Acceptance Criteria:**
  - Decoded 4:4:4 lossless frames reproduce exact RGB/YUV pixels with zero chroma bleed on 1-pixel red/blue text tests.
  - HDR10 metadata properly activates Windows HDR swapchain (`DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`) on HDR-capable displays.

#### `DEC-003` — Ultra-Low-Latency Direct3D 11/12 Flip-Model Zero-Copy Video Renderer
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `DEC-001`
- **What Needs to Be Done:**
  - Create a native Direct3D 11/12 renderer using `DXGI_SWAP_EFFECT_FLIP_DISCARD`, `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT` (`SetMaximumFrameLatency(1)`), and `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING`.
  - Write high-precision HLSL pixel/compute shaders converting decoded GPU textures (`YUV444`, `Y410`, `P010`, `NV12`) directly to swapchain RGB (`R8G8B8A8_UNORM` or `R10G10B10A2_UNORM` / `R16G16B16A16_FLOAT` for 10-bit/HDR) using exact stream color matrix & range.
  - Drive the native DXGI swapchain directly inside the SDL3 window (`SDL_GetPointerProperty(..., SDL_PROP_WINDOW_WIN32_HWND_POINTER)`), rendering Dear ImGui overlays in the same D3D11/12 pass with zero extra compositor copies.
- **Requirements & Acceptance Criteria:**
  - Presentation latency `<= 2.0 ms` from decode completion to flip submission.
  - Supports 10-bit SDR and HDR10 swapchain output with zero color banding.

#### `DEC-004` — 1:1 Pixel-Perfect Scaling, VRR/Tearing Present, Frame Pacing & Hardware Cursor Overlay
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 3` | **Priority:** `P0`
- **Dependencies:** `DEC-002`, `DEC-003`
- **What Needs to Be Done:**
  - Implement DPI-aware **1:1 Native Pixel Mode** (bypassing filtering shaders when stream resolution matches viewport pixel dimensions) plus high-quality Lanczos scaling and integer scaling options.
  - Support VRR (G-Sync / FreeSync) and lowest-latency immediate present (`DXGI_PRESENT_ALLOW_TEARING`), alongside optional smooth frame pacing for fixed-refresh displays.
  - Render Host hardware cursor metadata (`CAP-002`) locally as a GPU sprite / native OS cursor for instant visual pointer responsiveness without waiting for video round-trip.
- **Requirements & Acceptance Criteria:**
  - 1:1 native pixel mode passes pixel-exact checkerboard & subpixel text inspection with zero blur.
  - Sustained `120–240 FPS` rendering with `< 0.5 ms` frame-time jitter on LAN.

---

### Domain `AUD` — Lossless & Ultra-Low-Latency Audio Pipeline

#### `AUD-001` — Host WASAPI Loopback & Per-Process Low-Latency Audio Capture
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `FND-004`
- **What Needs to Be Done:**
  - Implement event-driven WASAPI shared loopback capture (`AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK`) at native `48 kHz` (`32-bit float` / `24-bit` PCM) with `<= 5 ms` capture buffer slices.
  - Support Windows 10 2004+ **Per-Process Audio Loopback** (`ActivateAudioInterfaceAsync` + `AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK`) so Host can optionally stream only the game's audio without leaking Host voice calls/notifications.
  - Handle default audio endpoint hot-swaps (`IMMNotificationClient`) and silence insertion seamlessly.
- **Requirements & Acceptance Criteria:**
  - Audio capture latency `<= 5 ms`; zero glitches or crackling under 95% Host GPU load.
  - Recovers automatically within `< 300 ms` if Host switches headphones/speakers mid-session.

#### `AUD-002` — Lossless Raw PCM & High-Bitrate Fullband Opus Audio Codec Engine
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `FND-004`
- **What Needs to Be Done:**
  - Implement pluggable `IAudioEncoder` / `IAudioDecoder` supporting:
    - **Uncompressed Lossless PCM** (`24-bit` / `16-bit`, `48 kHz`, `2.5–5 ms` packets) — zero codec latency, bit-exact (`~1.5–2.3 Mbps` stereo).
    - **High-Bitrate Fullband Opus** (`256–512 kbps`, `OPUS_APPLICATION_AUDIO`, `2.5 ms` / `5 ms` frames, DTX disabled, in-band FEC enabled) for constrained WAN links.
  - Ensure bit-exact float/int conversion without unintended dither corruption or sample-rate resampling when endpoints match `48 kHz`.
- **Requirements & Acceptance Criteria:**
  - Lossless Raw PCM mode passes bit-exact round-trip equality (`0` sample difference) on 24-bit/48 kHz test streams with `0 ms` codec algorithmic delay.
  - Opus codec processing time `< 0.5 ms` per audio frame.

#### `AUD-003` — Guest Ultra-Low-Latency WASAPI Audio Renderer & A/V Drift Synchronization
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `AUD-002`, `DEC-003`, `NET-002`
- **What Needs to Be Done:**
  - Implement event-driven WASAPI low-latency playback (`IAudioClient3::InitializeSharedAudioStream` using minimum device period, plus optional Exclusive Mode for bit-exact audiophile DACs).
  - Build a minimal adaptive audio jitter buffer (`5–15 ms` target on LAN) with high-precision clock-drift compensation (sub-cent resampling or imperceptible splice only when crystal drift exceeds threshold) tied to video presentation timestamps (`DEC-003`).
- **Requirements & Acceptance Criteria:**
  - End-to-end LAN audio latency `<= 15 ms`; A/V lip-sync skew stays within `+/- 8 ms` over a 4-hour continuous session.
  - Zero buffer underruns/clicks during normal LAN or stable WAN play.

#### `AUD-004` — Surround Sound (5.1 / 7.1) & Optional Bidirectional Voice / Microphone Channel
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 7` | **Priority:** `P2`
- **Dependencies:** `AUD-001`, `AUD-002`, `AUD-003`, `NET-002`
- **What Needs to Be Done:**
  - Support discrete 5.1 and 7.1 multi-channel capture, lossless Raw PCM & Opus multistream coding, and surround playback on Guest.
  - Add optional bidirectional voice chat / Guest microphone passthrough (strictly gated by a dedicated Host permission) with optional push-to-talk and echo cancellation.
- **Requirements & Acceptance Criteria:**
  - Discrete 5.1/7.1 channel mapping verified without LFE/center swap.
  - Voice channel can be toggled independently without affecting game audio quality or latency.

---

### Domain `NET` — P2P Networking, Transport, NAT Traversal & Signaling

#### `NET-001` — ICE / DTLS / SRTP / SCTP Peer Connection Engine (`libdatachannel`)
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `FND-004`
- **What Needs to Be Done:**
  - Wrap `libdatachannel` behind a clean C++20 `PeerConnection` abstraction supporting ICE candidate gathering/trickling, DTLS 1.2/1.3 mutual fingerprint verification, SRTP key derivation, and SCTP DataChannels.
  - Support dual-stack IPv4/IPv6, LAN host-candidate prioritization, and socket buffer tuning (`SO_SNDBUF` / `SO_RCVBUF >= 8–16 MB` to prevent UDP kernel drops during 200+ Mbps lossless video bursts).
- **Requirements & Acceptance Criteria:**
  - All peer-to-peer traffic (media + input + control) is unconditionally encrypted via DTLS/SRTP.
  - Zero kernel UDP receive drops during `500 Mbps` sustained LAN burst tests.

#### `NET-002` — High-Bitrate Lossless-Capable RTP Media Transport with FEC, NACK & RPI
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `NET-001`
- **What Needs to Be Done:**
  - Implement custom zero-copy RTP/SRTP packetization and depacketization for H.264, HEVC, AV1 (including 4:4:4/lossless large frames), and Lossless Raw PCM / Opus audio (`<= 1200–1400 bytes` MTU per UDP datagram to avoid IP fragmentation).
  - Add a **high-resolution Microsecond Packet Pacer** (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`) spreading lossless frame bursts evenly across `~50–65%` of the frame interval (preempting video immediately whenever Input/Control/Rumble packets arrive) plus **DSCP / Windows QoS2** tagging (`EF` for Input/Audio, `AF41` for Video) to prevent router/Wi-Fi keyframe bufferbloat.
  - Implement adaptive **Reed-Solomon / FlexFEC** shard generation and recovery so isolated packet loss heals in zero RTT.
  - Implement **Fast NACK** selective retransmission (with strict latency deadline cutoff) and **RPI / PLI** signaling back to the Host encoder (`ENC-005`).
  - Include lightweight delay-gradient bandwidth estimation for telemetry and optional WAN adaptation without artificial browser bitrate caps.
- **Requirements & Acceptance Criteria:**
  - Sustains `>= 500 Mbps` encrypted SRTP throughput over Gigabit/2.5GbE LAN with `< 1.0 ms` packetization/reassembly overhead.
  - Recovers 100% of frames cleanly under `1–3%` random UDP packet loss when FEC is active, with zero visual corruption.

#### `NET-003` — Multi-Channel DataChannel Multiplexing (Input, Control, Telemetry)
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `NET-001`
- **What Needs to Be Done:**
  - Establish four purpose-built SCTP DataChannels per session:
    1. `input-realtime` (**Unordered, Unreliable**, `maxRetransmits = 0`) — relative mouse deltas, continuous gamepad analog snapshots.
    2. `input-reliable` (**Ordered, Reliable**) — discrete key down/up, mouse button down/up, gamepad digital transitions, periodic state sync.
    3. `control` (**Ordered, Reliable**) — session commands, codec/fidelity negotiation, permission updates, heartbeats, immediate disconnect.
    4. `telemetry` (**Unordered, Unreliable**) — latency, FPS, bitrate, packet loss, and quality health reports.
  - Enforce channel prioritization and strict max-message-size bounds to prevent DoS or bufferbloat from malformed peers.
- **Requirements & Acceptance Criteria:**
  - Simulated 5% loss on `input-realtime` introduces **zero** head-of-line delay to subsequent mouse movement packets.
  - Heartbeat detects dead peer connections within `<= 2.0 seconds` and triggers immediate Host input reset.

#### `NET-004` — Direct LAN Discovery (mDNS / UDP) & Zero-Server LAN Handshake
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `NET-001`
- **What Needs to Be Done:**
  - Implement local network Host discovery via mDNS (`_remoteplay._udp.local`) / UDP multicast broadcast displaying online Hosts in Guest UI automatically (no IP typing required).
  - Implement lightweight TLS/DTLS direct LAN signaling handshake with a **`ConnectionPolicy::LanDirectOnly` fast-path** (host ICE candidates only, skipping STUN/TURN gathering timeouts) so Host and Guest on the same LAN connect in `< 300 ms` with **zero Internet dependency**.
- **Requirements & Acceptance Criteria:**
  - Guest discovers a LAN Host within `< 1.5 seconds` and reaches live video streaming in `< 2.5 seconds` completely offline from the Internet.

#### `NET-005` — Signaling Server (WebSocket Rendezvous, Session Broker & ICE Exchange)
- **Status:** `Not Started`
- **Mode:** `Server` | **Phase:** `Phase 5` | **Priority:** `P0`
- **Dependencies:** `FND-001`, `FND-002`
- **What Needs to Be Done:**
  - Build lightweight, stateless-friendly Signaling Server (`server/signaling`) over WSS (TLS WebSockets) handling:
    - Host online registration with Ed25519 device identity proof.
    - Short-lived pairing code registry (e.g., `8F4K-92LM`, cryptographic random, 5-minute TTL, brute-force rate-limited).
    - SDP Offer/Answer and trickled ICE candidate relay between authenticated peers.
    - Ephemeral TURN credential vending (RFC 8489 / coturn REST time-limited HMAC secrets).
  - Enforce zero-authority design: signaling server cannot inspect media/input, cannot grant permissions, and cannot authorize sessions without Host cryptographic consent.
- **Requirements & Acceptance Criteria:**
  - Supports `>= 5,000` concurrent idle Hosts on a single small server instance (`< 512 MB` RAM); signaling round-trip overhead `< 20 ms`.
  - Strict rate limiting (`<= 5` failed pairing attempts per IP/minute) and automatic expiry of stale pairing tokens.

#### `NET-006` — Internet NAT Traversal (STUN / coturn TURN Relay, CGNAT Resilience & Fast Reconnect)
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 5` | **Priority:** `P0`
- **Dependencies:** `NET-001`, `NET-005`
- **What Needs to Be Done:**
  - Configure STUN server discovery and automatic fallback to authenticated `coturn` TURN relay (UDP, TCP/443, and TLS/443 for restrictive corporate/school firewalls).
  - Implement ICE restart and fast session resumption when a Guest switches networks (e.g., Wi-Fi → hotspot) or experiences transient ISP blips.
  - Display clear P2P Direct vs. TURN Relayed connection indicator in both Host and Guest UIs (with bandwidth warning when relayed).
- **Requirements & Acceptance Criteria:**
  - Verified end-to-end across all 6 network scenarios: Same LAN, Different LAN, Home Internet, Mobile Hotspot, CGNAT, and Restrictive Symmetric NAT.
  - Direct P2P succeeds whenever NAT topology permits; TURN fallback activates automatically within `< 5 seconds` when direct UDP fails.

---

### Domain `INP` — Low-Latency Input Protocol, KBM Injection & Virtual Gamepad

#### `INP-001` — Compact Binary Input Wire Protocol & Periodic Full-State Synchronization
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `FND-002`
- **What Needs to Be Done:**
  - Design tightly packed, versioned, little-endian binary structs (zero JSON, zero heap allocations) for:
    - `KeyEvent` (`type`, `seq`, `timestamp_us`, `scancode`, `flags[down/extended]`) — `<= 12 bytes`.
    - `MouseMoveRel` (`type`, `seq`, `timestamp_us`, `dx`, `dy`) — `<= 16 bytes`.
    - `MouseMoveAbs` (`type`, `seq`, `timestamp_us`, `norm_x_u16`, `norm_y_u16`, `monitor_id`).
    - `MouseButton` & `MouseWheel` (vertical + horizontal high-res wheel).
    - `GamepadState` (bitmask buttons, 16-bit signed `LX/LY/RX/RY`, 16-bit `LT/RT`, controller slot) — `<= 24 bytes`.
    - `GamepadRumble` (Host → Guest: low-freq, high-freq, trigger rumble motors, duration).
    - `InputStateSync` (periodic full bitset of currently held keys/buttons for drift & stuck-key elimination).
  - Write fuzz-tested serializer/deserializer with strict bounds checking.
- **Requirements & Acceptance Criteria:**
  - Serialization + deserialization `< 200 ns` per packet; passes 1M-iteration fuzz test with zero crashes or out-of-bounds reads.

#### `INP-002` — Guest High-Polling Raw Input Capture (Keyboard Scancodes & Relative/Absolute Mouse)
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `INP-001`, `FND-004`
- **What Needs to Be Done:**
  - Capture raw hardware mouse deltas via **SDL3 Relative Mouse Mode** (`SDL_SetWindowRelativeMouseMode`, backed by Win32 `WM_INPUT` on Windows) at `1000–8000 Hz` bypassing pointer ballistics/acceleration, with **Automatic Relative/Absolute Mode Switching** driven by Host DXGI cursor visibility (`CAP-002`: absolute + local cursor when Host cursor is visible on desktop/menus; instant relative raw mouse-look when a game hides/captures the cursor).
  - Capture hardware keyboard **SDL3 scancodes** (layout-independent so AZERTY/QWERTY/QWERTZ mismatches never break WASD) and intercept system shortcuts (`Alt+Tab`, `Win` key) when Guest viewport has exclusive keyboard grab (`SDL_SetWindowKeyboardGrab`), reserving a configurable local escape chord (e.g., `Ctrl+Alt+Shift+G` to release grab / exit fullscreen).
  - Implement lossless high-polling coalescing: if mouse reports exceed network dispatch cadence (e.g., `4000–8000 Hz`), accumulate exact `dx/dy` sums over `1 ms` windows so zero movement counts are ever lost.
- **Requirements & Acceptance Criteria:**
  - Exact 1:1 mouse count fidelity (`sum(sent_dx) == sum(raw_dx)`) at `1000 Hz+` mouse polling with `< 0.5 ms` capture-to-send overhead.
  - Local escape hotkey always works reliably to release input capture.

#### `INP-003` — Host Platform-Abstracted Keyboard & Mouse Injector (Windows `SendInput` + UIPI Elevation Helper)
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `INP-001`, `SEC-004`
- **What Needs to Be Done:**
  - Implement `WindowsInputInjector` using `SendInput` with `KEYEVENTF_SCANCODE` (and `KEYEVENTF_EXTENDEDKEY`), `MOUSEEVENTF_MOVE` (raw relative deltas), `MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK` (absolute mode), side buttons (`XBUTTON1/2`), and fine wheel deltas.
  - Gate **every single injected event** directly through `PermissionManager` (`SEC-004`) inside the Host engine (zero trust in Guest), with an optional **Foreground Game Window Guard** (restricting remote input injection to the active game window during co-op so remote input never leaks into Host desktop apps).
  - Build optional privilege-separated Host helper service (`RemotePlayService`) communicating over a DACL-locked Windows Named Pipe (`SYSTEM` + authenticated interactive Host user SID + caller PID/signature verification) so remote input works cleanly inside Administrator-elevated games and UAC prompts.
- **Requirements & Acceptance Criteria:**
  - End-to-end Host receive-to-OS-injection latency `< 0.5 ms`.
  - Works reliably in DirectInput/RawInput FPS games (mouse-look) as well as elevated game launchers when elevation helper is installed.

#### `INP-004` — Guest Gamepad Capture (XInput / HID) & Haptic Rumble Playback
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 4` | **Priority:** `P0`
- **Dependencies:** `INP-001`, `FND-004`
- **What Needs to Be Done:**
  - Implement low-latency gamepad capture using **`SDL3` (`SDL_Gamepad` + HIDAPI)** supporting Xbox, PlayStation DualSense/DualShock 4, Switch Pro, and generic HID gamepads with community-maintained mappings and event-driven polling (`<= 1–2 ms`).
  - Preserve full 16-bit analog precision with zero unwanted deadzone distortion (pass raw deadzone-free values so the Host game controls deadzones accurately).
  - Receive `GamepadRumble` feedback packets from the Host and drive local Guest controller motors (`SDL_RumbleGamepad` / `SDL_RumbleGamepadTriggers`).
- **Requirements & Acceptance Criteria:**
  - Supports hot-plugging Guest controllers mid-session without reconnecting.
  - Full 16-bit stick/trigger fidelity and working rumble feedback with `< 2 ms` local capture overhead.

#### `INP-005` — Host Virtual Gamepad Abstraction & Modern Windows VHF/UMDF2 HID Virtual Controller
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 4` | **Priority:** `P0`
- **Dependencies:** `INP-001`, `SEC-004`
- **What Needs to Be Done:**
  - Implement `IVirtualGamepad` backends on Windows: a pluggable XInput-compatible virtual controller backend (ensuring immediate 100% compatibility with XInput-only Steam/Windows games) alongside a modern **Virtual HID Framework (VHF)** UMDF2 driver path (`drivers/windows/vhf_gamepad`).
  - Emulate standard XInput-compatible / HID gamepads with full 16-bit axes, triggers, D-pad, guide button, and force-feedback/rumble output report forwarding back to the Guest.
  - Enforce `Permission::Gamepad` and clean virtual device unplugging immediately upon permission revocation, session end, or Host crash (via driver handle-close cleanup).
- **Requirements & Acceptance Criteria:**
  - Host OS and games detect the virtual controller natively as a standard independent gamepad (`Player 2`, `Player 3`, `Player 4`) with `< 1 ms` injection latency.
  - Virtual controller automatically disconnects within `< 100 ms` if the Host application terminates unexpectedly.

#### `INP-006` — Simultaneous Local + Remote Input Arbitrator & Stuck-Input Failsafe
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 4` | **Priority:** `P0`
- **Dependencies:** `INP-003`, `INP-005`, `SEC-005`
- **What Needs to Be Done:**
  - Coordinate Host local input (`Player 1`) alongside Guest virtual devices (`Player 2..N`) so the Host never loses local control of keyboard, mouse, or physical controllers.
  - Track per-Guest active remote key/button/axis state tables on the Host; reconcile against Guest `InputStateSync` heartbeats every `250 ms` to immediately release any missed `KEY_UP` / `BUTTON_UP` events.
  - On disconnect, heartbeat timeout, permission revocation, or Emergency Kill Switch (`SEC-005`), deterministically emit `KeyUp` / `MouseButtonUp` and neutral gamepad axes/unplug for all remote-held inputs without disturbing Host's locally pressed keys.
  - Implement **Crash-Safe OS State Watchdog**: bind virtual devices to kernel-lifetime handles and have `RemotePlayService` monitor the Host PID (`WaitForSingleObject`) so an unexpected Host crash releases all injected inputs and restores original display topology (`SES-004`) within `< 50 ms`.
- **Requirements & Acceptance Criteria:**
  - Physically unplugging Guest network cable while holding `W + Shift + LeftClick + Gamepad RightTrigger` results in all remote inputs cleanly released on Host within `<= 2.0 seconds` (and `< 10 ms` on clean disconnect or kill switch).

---

### Domain `SEC` — Security, Identity, Pairing, Permissions & Emergency Controls

#### `SEC-001` — Cryptographic Device Identity (Ed25519 Keys, Cert Pinning & Secure Keystore)
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-002`
- **What Needs to Be Done:**
  - Generate a persistent per-device Ed25519 identity keypair and self-signed X.509 DTLS certificate on first launch.
  - Store private keys encrypted at rest using Windows DPAPI (`CryptProtectData`) / OS credential vault (Keychain / libsecret on future platforms).
  - Expose deterministic human-verifiable device fingerprint (short visual hash) and enforce DTLS fingerprint pinning during WebRTC/ICE setup.
- **Requirements & Acceptance Criteria:**
  - Private keys are never written to plaintext files or logs.
  - MitM attempt altering DTLS fingerprints fails handshake 100% of the time.

#### `SEC-002` — Expiring Pairing Code Flow & Trusted Device Management
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `SEC-001`, `NET-004` *(extends seamlessly to `NET-005` in Phase 5)*
- **What Needs to Be Done:**
  - Generate cryptographically random single-use pairing codes (e.g., `8F4K-92LM`, `5-minute` default TTL, instant manual regeneration/invalidation) using an unambiguous alphabet (`0/O`, `1/I/L` excluded).
  - Perform authenticated key exchange (SPAKE2 / PAKE or signed challenge-response bound to the pairing code) over LAN (`NET-004`) or Signaling (`NET-005`) so even a compromised signaling server cannot impersonate either peer.
  - Maintain a local Host Trusted Devices list allowing optional one-click reconnect for known devices and instant revocation of any previously paired Guest.
- **Requirements & Acceptance Criteria:**
  - Expired or already-used pairing codes are rejected unconditionally.
  - Revoking a trusted Guest immediately drops any active session and blocks future reconnects until re-paired.

#### `SEC-003` — Explicit Host Session Approval, Mutual Auth & Session Expiration Enforcement
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 6` | **Priority:** `P0`
- **Dependencies:** `SEC-001`, `SEC-002`, `NET-003`
- **What Needs to Be Done:**
  - Require explicit Host Accept/Reject confirmation for every incoming connection (showing Guest device name, fingerprint, IP/LAN/WAN badge, and initial permission preset), with configurable unattended-access opt-in strictly limited to explicitly marked personal trusted devices.
  - Enforce mutual cryptographic challenge-response before any media capture or input channel activates.
  - Implement configurable session time limits and idle timeouts, plus append-only security audit logging (connect/reject/permission change/kill-switch/disconnect events).
- **Requirements & Acceptance Criteria:**
  - Zero frames captured and zero input events accepted before explicit Host approval completes.
  - Session expiration cleanly terminates stream, revokes tokens, and resets remote inputs automatically.

#### `SEC-004` — Host-Enforced Fine-Grained Runtime Permission Engine
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `FND-002`, `NET-003`
- **What Needs to Be Done:**
  - Implement per-Guest bitmask permissions enforced exclusively on the Host: `ViewScreen`, `Audio`, `Keyboard`, `Mouse`, `Gamepad`, `Clipboard` (default off), `Voice` (default off).
  - Provide quick presets (`Co-Op Gaming: Screen+Audio+Gamepad`, `Full Remote Gaming: All`, `Spectator Only: Screen+Audio`, `Remote Admin: Screen+Audio+KBM`).
  - Support live hot-toggling during an active session: revoking `ViewScreen` immediately stops sending video frames (and blanks Guest canvas); revoking `Keyboard`/`Mouse`/`Gamepad` immediately drops packets and releases held inputs; revoking `Audio` mutes audio track at Host capture/send boundary.
  - Broadcast updated permission state to Guest over `control` DataChannel so Guest UI reflects granted capabilities accurately.
- **Requirements & Acceptance Criteria:**
  - Revoking any permission takes effect on Host within `< 10 ms` regardless of Guest cooperation or malicious Guest packet flooding.

#### `SEC-005` — Global Hardware-Hotkey Emergency Input Kill Switch & Instant Session Termination
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `SEC-004`, `FND-003`
- **What Needs to Be Done:**
  - Register a customizable OS-level global hotkey on the Host (e.g., `Ctrl+Alt+Shift+Pause` / `Ctrl+Alt+F12`) that works even when a fullscreen game has focus.
  - Pressing the kill switch atomically sets an atomic `g_remoteInputKilled` flag checked on the input hot path: immediately disables all remote keyboard, mouse, and gamepad input, releases all remote-held keys/buttons, and triggers an audible/visual confirmation toast.
  - Provide a secondary instant-terminate action (`Terminate All Sessions`) closing all peer connections, stopping capture/encode, and unplugging virtual gamepads immediately.
- **Requirements & Acceptance Criteria:**
  - Kill switch halts remote input injection in `< 5 ms` from physical keypress, even under 100% Host CPU/GPU load or fullscreen exclusive games.

---

### Domain `SES` — Dual-Mode Session Orchestration, Co-Op & Multi-Guest

#### `SES-001` — Dual-Mode Session State Machine & Hardware Codec / Fidelity Negotiation
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-003`, `CAP-001`, `ENC-001`, `DEC-001`, `NET-002`, `NET-003`, `NET-004`
- **What Needs to Be Done:**
  - Implement explicit Host and Guest session state machines (`Idle → Discovering/Signaling → Handshaking → Negotiating → Streaming → Reconnecting → Terminated`).
  - Exchange full Host encoder capabilities & Guest decoder/display capabilities (resolution, refresh rate, HDR10 support, 4:4:4 & lossless HW decode support, audio formats) over `control` DataChannel and deterministically select the highest-fidelity zero-copy pipeline matching the user's `QualityPolicy`.
  - Wire capture → GPU CSC → encoder → SRTP/FEC transport → decoder → renderer (plus optional audio tracks when `AUD-001`/`AUD-003` are enabled) into clean start/stop/reconfigure lifecycles.
- **Requirements & Acceptance Criteria:**
  - Automatically negotiates `BitExactLossless` or `VisuallyLossless_444_10bit` when both sides support it, and surfaces an explicit explanation if hardware mismatch requires a different codec.
  - Clean session teardown leaves zero lingering threads, GPU resources, or network handles.

#### `SES-002` — Local Cooperative Gaming Mode (Host P1 + Guest P2 Virtual Slot Management)
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 4` | **Priority:** `P0`
- **Dependencies:** `SES-001`, `INP-004`, `INP-005`, `INP-006`, `SEC-004`
- **What Needs to Be Done:**
  - Orchestrate cooperative play where the Host's local physical controller (or KBM) maps to **Player 1** and the Guest's controller spawns an independent virtual HID controller mapped to **Player 2**.
  - Support manual controller slot assignment / swap (`P1/P2/P3/P4`), automatic Co-Op permission preset (`Screen + Audio + Gamepad`, KBM denied by default so Guest cannot disrupt Host OS), and independent rumble routing per player slot.
- **Requirements & Acceptance Criteria:**
  - Tested end-to-end on real local multiplayer / split-screen Windows games with Host and Guest playing simultaneously without input conflicts or cursor stealing.

#### `SES-003` — Multi-Guest Session Architecture (Up to 4 Players / 3 Remote Guests) & Single-Encode Fan-Out
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 7` | **Priority:** `P1`
- **Dependencies:** `SES-002`, `ENC-005`, `SEC-003`
- **What Needs to Be Done:**
  - Extend Host `SessionManager` to support up to **3 simultaneous remote Guests** (`P2`, `P3`, `P4`) alongside the local Host (`P1`), each with independent `PeerConnection`, `PermissionFlags`, `VirtualGamepad` slot, and telemetry stream.
  - Implement **Single-Encode Multi-Peer Fan-Out**: capture and encode video/audio **once** (or once per unique negotiated fidelity tier if Guests have differing codecs/bandwidths) and reference-count encoded packets across peer SRTP senders without copying payload buffers.
  - Isolate per-Guest packet loss recovery (individual NACK/FEC queues so one slow Guest does not stall lossless delivery to LAN Guests).
- **Requirements & Acceptance Criteria:**
  - Adding Guests 2 and 3 on identical codec tiers increases Host GPU encode load by `0%` and CPU overhead by `< 2%` per additional peer.
  - Each Guest independently controls their assigned player slot with isolated permissions and individual kick/mute controls.

#### `SES-004` — Host Virtual Display & Auto-Resolution / Refresh Matching
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 7` | **Priority:** `P2`
- **Dependencies:** `CAP-002`, `SES-001`
- **What Needs to Be Done:**
  - Integrate optional Windows Indirect Display Driver (IDD) / Display Settings switcher allowing Host to automatically match Guest's exact native resolution, aspect ratio (e.g., 16:10 laptop or ultrawide), refresh rate, and HDR state during remote gaming sessions, and cleanly restore original Host display topology on disconnect.
  - Support headless Host operation (streaming even when the physical home monitor is powered off).
- **Requirements & Acceptance Criteria:**
  - Enables true 1:1 pixel mapping with zero black bars even when Host and Guest monitors have different aspect ratios; original Host display settings restore 100% reliably on disconnect or reboot.

---

### Domain `UIX` — Unified SDL3 + Dear ImGui Desktop Application UI & In-Stream Overlays

#### `UIX-001` — Unified SDL3 + Dear ImGui Shell, Mode Switcher (Host / Guest) & System Tray Integration
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `FND-003`
- **What Needs to Be Done:**
  - Build a clean, dark-mode-first **SDL3 + Dear ImGui** desktop shell rendered directly on Direct3D 11/12 with top-level **Host Mode** / **Guest Mode** switcher, device identity header, settings drawer, and native Windows system tray icon (`Shell_NotifyIconW`) for background Host readiness and instant tray Kill Switch / Disconnect.
  - Ensure all UI operations run strictly off capture/encode/input threads via lock-free state snapshots so UI rendering never adds frame jitter.
- **Requirements & Acceptance Criteria:**
  - Cold startup time `< 1.0 second`; idle memory footprint `< 100 MB`.
  - Clear visual distinction between Host Mode and Guest Mode at all times.

#### `UIX-002` — Host Control Center UI (Guests, Approvals, Live Permissions & Kill Switch)
- **Status:** `Not Started`
- **Mode:** `Host` | **Phase:** `Phase 2` | **Priority:** `P0`
- **Dependencies:** `UIX-001`, `SES-001`, `SEC-004`, `SEC-005` *(wires `SEC-003` approval dialogs in Phase 6)*
- **What Needs to Be Done:**
  - Build the Host dashboard displaying: online/offline toggle, active expiring pairing code with countdown & copy/regenerate buttons, discovered/trusted devices, active Guest cards (session timer, P2P/TURN badge, player slot, live stats).
  - Provide live per-Guest checkboxes for `Screen`, `Audio`, `Keyboard`, `Mouse`, `Gamepad` plus one-click preset buttons (`Co-Op`, `Spectator`, `Full Control`).
  - Provide prominent **Emergency Disable Remote Input** toggle and **Terminate Connection** controls, plus modal/toast incoming connection approval dialog.
- **Requirements & Acceptance Criteria:**
  - Every permission toggle and disconnect action reflects immediately in UI and triggers Host enforcement in `< 10 ms`.

#### `UIX-003` — Guest Stream Viewport (Native Embedded DXGI Surface, Fullscreen & Input Grab)
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 1` | **Priority:** `P0`
- **Dependencies:** `UIX-001`, `SES-001`, `DEC-003` *(integrates `DEC-004` & `INP-002` as completed)*
- **What Needs to Be Done:**
  - Build Guest connection view (LAN auto-discovered Hosts list + Pairing Code entry + Saved Trusted Hosts) and stream viewport presenting the native Direct3D 11/12 swapchain (`DEC-003`) directly in the SDL3 window with zero extra compositor copies.
  - Support Windowed, Borderless Fullscreen, and Exclusive Fullscreen modes, automatic cursor lock/unlock on focus, configurable hotkey hints (release mouse, toggle HUD, disconnect), and instant black-screen clearing on disconnect or `ViewScreen` revocation.
- **Requirements & Acceptance Criteria:**
  - Zero extra compositor copies when presenting in Borderless/Exclusive Fullscreen; resizing window smoothly updates swapchain without crashing or dropping connection.

#### `UIX-004` — Quality & Performance Configuration Panel (Lossless / 4:4:4 / HDR / Audio Profiles)
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 3` | **Priority:** `P1`
- **Dependencies:** `UIX-001`, `SES-001`, `AUD-002`, `ENC-001`
- **What Needs to Be Done:**
  - Expose clear, power-user-friendly settings for:
    - **Video Quality Policy:** `Bit-Exact Lossless (4:4:4 QP=0)`, `Visually Lossless (4:4:4 10-bit)`, `Constrained High-Fidelity`, plus explicit toggle for *"Never silently degrade quality (warn only)"*.
    - **Display & Pipeline:** Target FPS (`Native / 60 / 120 / 144 / 240`), HDR10 passthrough, 1:1 pixel scaling, VRR/Tearing present, codec preference (`Auto / AV1 / HEVC / H.264`), FEC strength.
    - **Audio:** `Lossless Raw PCM (24-bit/48 kHz)`, `High-Quality Opus (512 kbps)`, per-process game audio selection, exclusive mode.
    - **Diagnostics Panel:** Live display of detected Host/Guest GPU hardware encode/decode capabilities (4:4:4, 10-bit, lossless, AV1/HEVC/H.264).
- **Requirements & Acceptance Criteria:**
  - Invalid/unsupported hardware combinations are clearly explained in real time before connecting.

#### `UIX-005` — Real-Time In-Stream Telemetry HUD & Connection Quality Warnings
- **Status:** `Not Started`
- **Mode:** `Guest` | **Phase:** `Phase 3` | **Priority:** `P1`
- **Dependencies:** `UIX-003`, `TEL-001`, `TEL-002`
- **What Needs to Be Done:**
  - Build a toggleable, low-overhead GPU overlay HUD inside the Guest viewport displaying: resolution, chroma/depth (`4:4:4 10-bit HDR` / `Lossless`), codec, FPS & frame-time graph, stage-by-stage latency (`Capture / Encode / Net / Decode / Render / Total`), bitrate, packet loss/FEC recovery %, and P2P vs. TURN indicator.
  - Display crisp non-intrusive toast banners whenever `QualityGuard` detects bandwidth exhaustion, packet loss exceeding FEC capacity, or software-decode fallback.
- **Requirements & Acceptance Criteria:**
  - HUD rendering adds `< 0.2 ms` GPU time and zero frame-time spikes when enabled.

---

### Domain `TEL` — Performance Telemetry, Latency Profiling & Quality Verification

#### `TEL-001` — Stage-by-Stage Pipeline Timestamping & Glass-to-Glass Latency Profiler
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 3` | **Priority:** `P0`
- **Dependencies:** `CAP-001`, `ENC-001`, `DEC-001`, `NET-003`
- **What Needs to Be Done:**
  - Stamp every frame with monotonic microsecond timings across all 6 stages (`T_capture_start`, `T_capture_done`, `T_csc_done`, `T_encode_done`, `T_net_tx/rx`, `T_decode_done`, `T_present_done`) using synchronized NTP-like offset estimation over `telemetry` DataChannel.
  - Compute rolling `P50 / P95 / P99` latencies, frame drops, jitter, and per-stage CPU/GPU utilization; support one-click export of `.csv` / Chrome Trace (`.json`) profiling dumps.
- **Requirements & Acceptance Criteria:**
  - Profiling instrumentation adds `< 5 microseconds` overhead per frame and accurately isolates latency regressions to the exact pipeline stage.

#### `TEL-002` — Real-Time Telemetry Aggregation & Network / Quality Degradation Alerting
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 3` | **Priority:** `P1`
- **Dependencies:** `TEL-001`, `NET-002`
- **What Needs to Be Done:**
  - Aggregate real-time link health metrics (`RTT`, jitter, raw loss vs. post-FEC residual loss, effective goodput vs. required lossless bitrate, encoder/decoder queue depth) at `1–4 Hz`.
  - Feed structured alerts into `UIX-002` (Host), `UIX-005` (Guest HUD), and `ENC-005` (Quality Guard).
- **Requirements & Acceptance Criteria:**
  - Detects sustained quality-threatening congestion or residual packet loss within `<= 500 ms` with zero false-positive flicker during brief idle desktop periods.

#### `TEL-003` — Automated Visual & Audio Quality Verification Suite (Bit-Exact / PSNR / SSIM / VMAF & Latency)
- **Status:** `Not Started`
- **Mode:** `Shared` | **Phase:** `Phase 3` | **Priority:** `P0`
- **Dependencies:** `FND-005`, `ENC-002`, `DEC-002`, `AUD-002`, `TEL-001`
- **What Needs to Be Done:**
  - Build an automated loopback verification harness injecting synthetic precision test patterns (1-pixel RGB/red-on-black text grid, 10-bit smooth gradient ramps, HDR10 luminance bars, high-motion noise, frame-counter barcode) and 24-bit/48 kHz audio sine/chirp sweeps through the real capture/encode/transport/decode pipeline.
  - Assert quantitative quality gates automatically:
    - **Bit-Exact Lossless Mode:** SHA-256 / pixel-diff == `0` differing pixels (`PSNR = inf`) and `0` differing audio samples.
    - **Visually Lossless Mode:** `VMAF >= 98`, `SSIM >= 0.995`, zero chroma subsampling halo on 4:4:4 text test.
    - **Performance Gate:** `P95` loopback pipeline latency `<= 10 ms` at `1080p60` and `<= 14 ms` at `4K60`.
- **Requirements & Acceptance Criteria:**
  - Runnable via `ctest` / CLI benchmark tool on GPU-equipped test runners; fails build/release verification if any quality or latency threshold regresses.

---

### Domain `XPL` — Production Packaging & Cross-Platform Backends

#### `XPL-001` — Windows Packaging (MSIX / MSI), Code Signing, VHF Driver Bundling & Updater
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 8` | **Priority:** `P1`
- **Dependencies:** `UIX-002`, `UIX-003`, `UIX-004`, `INP-005`, `SEC-001`
- **What Needs to Be Done:**
  - Create reproducible Windows installer (MSI/WiX + optional MSIX) bundling the unified `RemotePlay` app, optional `RemotePlayService` elevation helper, and signed UMDF2 VHF virtual gamepad driver (`INP-005`) with clean uninstall.
  - Configure EV/Authenticode code signing and Microsoft Hardware Dev Center attestation/WHQL signing pipeline for the virtual HID driver.
  - Implement cryptographically verified delta/release auto-updater (signed release manifests, user opt-in).
- **Requirements & Acceptance Criteria:**
  - Installs cleanly on fresh Windows 10/11 machines in `< 60 seconds` with zero manual driver hacks, test-signing flags, or external runtime downloads.

#### `XPL-002` — Linux Platform Backend (PipeWire, VA-API/NVENC, Vulkan, uinput)
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 8` | **Priority:** `P2`
- **Dependencies:** `FND-002`, `SES-001`
- **What Needs to Be Done:**
  - Implement Linux backends behind `FND-002` interfaces: PipeWire DMA-BUF zero-copy screen capture & audio, NVENC / VA-API Vulkan/DMA-BUF hardware encode & decode, Vulkan zero-copy presentation, and `uinput` / `libei` keyboard, mouse, and virtual gamepad injection.
- **Requirements & Acceptance Criteria:**
  - Full Host & Guest interoperability with Windows peers over both LAN and Internet with zero-copy DMA-BUF video pipeline on Wayland.

#### `XPL-003` — macOS Platform Backend (ScreenCaptureKit, VideoToolbox, Metal, CoreAudio)
- **Status:** `Not Started`
- **Mode:** `Dual-Mode` | **Phase:** `Phase 8` | **Priority:** `P2`
- **Dependencies:** `FND-002`, `SES-001`
- **What Needs to Be Done:**
  - Implement macOS backends behind `FND-002` interfaces: `ScreenCaptureKit` (`IOSurface` zero-copy capture), `VideoToolbox` hardware H.264/HEVC/AV1 10-bit encode/decode, `Metal` zero-copy HDR/1:1 renderer, `CoreAudio` low-latency capture/playback, and CoreGraphics/DriverKit HID input support.
- **Requirements & Acceptance Criteria:**
  - Full Host & Guest interoperability with Windows/Linux peers on Apple Silicon Macs with `< 15 ms` LAN latency.
