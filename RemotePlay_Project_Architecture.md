# RemotePlay — Remote Gaming & Cooperative Play Platform

## 1. Project Overview

RemotePlay is a desktop application that allows one device to give another device remote access to its screen, audio, and selected input capabilities.

The application operates in two modes:

- **Host** — owns and controls the device being accessed.
- **Guest** — connects remotely, receives a live stream of the host's device, and can send authorized input to the host.

The primary goals are:

1. Play games running on a home computer while away from home.
2. Allow people in different locations to play local multiplayer / cooperative games together.
3. Give the Host complete control over the session and the ability to terminate the connection at any time.
4. Provide fine-grained permissions so the Guest only receives the capabilities explicitly granted by the Host.

Conceptually, the project combines:

- Game streaming
- Remote desktop functionality
- Real-time input forwarding
- Virtual gamepad support
- Peer-to-peer networking
- Session management and authentication

The project is intended to be developed **Windows-first**, with a platform abstraction that can later support Linux and macOS.

---

# 2. Main Use Cases

## 2.1 Remote Gaming

The Host computer is at home.

The Guest is somewhere else.

```text
Guest Laptop
     |
     | Internet
     |
     v
Host PC at Home
     |
     v
Game
```

The Guest receives the game's video and audio while sending controller, keyboard, or mouse input back to the Host.

The desired experience is similar to game-streaming solutions such as Moonlight/Sunshine.

---

## 2.2 Remote Local Multiplayer

A local multiplayer game is running on the Host.

The Host uses one controller while the Guest uses another.

```text
                 GAME
                  ^
                  |
          +-------+-------+
          |               |
      Player 1         Player 2
          |               |
     Host controller   Guest controller
```

From the game's perspective, the system should eventually look like:

```text
Controller 1 -> Player 1
Controller 2 -> Player 2
```

The Host continues to control the machine locally while the Guest contributes additional input remotely.

---

# 3. High-Level Architecture

The application should be split into two desktop applications:

```text
RemotePlay
|
+-- Host
|
+-- Guest
|
+-- Signaling Server
```

The Host and Guest should communicate directly whenever possible.

A signaling server is used primarily for:

- Device discovery
- Authentication
- Pairing
- Connection negotiation
- Exchanging WebRTC information

Actual media and input traffic should ideally travel directly between Host and Guest.

```text
                         INTERNET

                  +-------------------+
                  | Signaling Server  |
                  +---------+---------+
                            |
                     Connection setup
                            |
             +--------------+--------------+
             |                             |
             v                             v
      +-------------+               +-------------+
      |    HOST     |<--- WebRTC --->|    GUEST    |
      +-------------+               +-------------+
```

If direct peer-to-peer communication is impossible because of NAT/firewalls, traffic can fall back to a TURN server.

```text
HOST <-----> TURN SERVER <-----> GUEST
```

---

# 4. Core Architectural Principle

The system should **separate the video/audio path from the input/control path**.

```text
                    CONNECTION
                         |
          +--------------+--------------+
          |              |              |
        VIDEO          AUDIO          INPUT
          |              |              |
       RTP/RTC        RTP/RTC       DataChannel
          |              |              |
        Screen        Game audio    Keyboard
        Frames                      Mouse
                                    Gamepad
```

This is important because the traffic has different requirements.

### Video

Requires:

- High bandwidth
- Low latency
- Efficient compression
- Hardware encoding/decoding

### Audio

Requires:

- Low latency
- Stable delivery
- Efficient compression

### Input

Requires:

- Extremely small packets
- Very low latency
- Correct ordering
- Reliable state synchronization

---

# 5. Host Architecture

The Host runs on the machine that owns the game or desktop.

```text
Host
|
+-- SessionManager
|
+-- Capture
|   +-- ScreenCapture
|   +-- AudioCapture
|
+-- Encoder
|   +-- H264Encoder
|   +-- HEVCEncoder
|   +-- AV1Encoder
|
+-- Network
|   +-- SignalingClient
|   +-- WebRTC
|   +-- DataChannels
|
+-- Input
|   +-- KeyboardInjector
|   +-- MouseInjector
|   +-- VirtualGamepad
|
+-- PermissionManager
|
+-- Security
|
+-- HostUI
```

The Host is always the authority over the session.

---

# 6. Host UI

A basic Host interface could look like:

```text
+-------------------------------------------+
| My Gaming PC                              |
|                                           |
| Status: Online                            |
|                                           |
| Guest: Connected                          |
| Session Time: 00:21:37                    |
|                                           |
| Permissions                               |
| [x] Screen                                |
| [x] Audio                                 |
| [ ] Keyboard                              |
| [ ] Mouse                                 |
| [x] Gamepad                               |
|                                           |
| [ Terminate Connection ]                  |
+-------------------------------------------+
```

The Host should always be able to:

- View current guests
- Approve/reject connections
- Change permissions
- Disconnect guests
- Disable remote input
- View connection statistics
- See session status

---

# 7. Guest Architecture

The Guest is responsible for:

- Establishing the connection
- Rendering the Host's video
- Playing the Host's audio
- Capturing local input
- Sending authorized input to the Host
- Displaying connection statistics

```text
Guest
|
+-- Session
|
+-- WebRTCClient
|
+-- VideoRenderer
|
+-- AudioRenderer
|
+-- InputCapture
|   +-- Keyboard
|   +-- Mouse
|   +-- Gamepad
|
+-- GuestUI
```

---

# 8. Guest UI

A basic Guest interface could look like:

```text
+------------------------------------------+
| Connected to: Home PC                    |
|                                          |
|      +----------------------------+      |
|      |                            |      |
|      |        HOST SCREEN         |      |
|      |                            |      |
|      |          GAME              |      |
|      |                            |      |
|      +----------------------------+      |
|                                          |
| Resolution: 1920x1080                    |
| FPS: 60                                  |
| Latency: 38 ms                           |
| Network: 42 Mbps                         |
|                                          |
| [ Disconnect ]                           |
+------------------------------------------+
```

---

# 9. Screen Capture

For Windows, the first implementation should use a native graphics capture API.

Two relevant approaches are:

- **Windows Desktop Duplication API**
- **Windows Graphics Capture**

Desktop Duplication is especially suitable for a remote desktop/game streaming architecture because captured frames can be obtained as GPU surfaces and the API provides useful desktop-update metadata.

The target pipeline is:

```text
GPU
 |
 v
Windows Desktop
 |
 v
Desktop Capture API
 |
 v
GPU Frame
 |
 v
Hardware Encoder
```

Avoid copying every frame through CPU memory unless absolutely necessary.

---

# 10. Hardware Video Encoding

Real-time game streaming should not rely on CPU-based video encoding as the main path.

The desired pipeline is:

```text
Screen
 |
 v
GPU Frame
 |
 v
Hardware Encoder
 |
 v
H.264 / HEVC / AV1
 |
 v
Network
```

For NVIDIA GPUs, NVENC can be used for hardware encoding.

For AMD hardware, AMD's hardware encoding stack can be integrated later.

Initial target:

```text
1920x1080
60 FPS
H.264
```

Later targets:

```text
HEVC
AV1
1440p
4K
120 FPS
HDR
```

---

# 11. Video Pipeline

The complete video path should eventually look like:

```text
                    HOST

          +----------------------+
          | Screen Capture       |
          | Desktop Duplication  |
          +----------+-----------+
                     |
                 GPU Frame
                     |
                     v
          +----------------------+
          | Hardware Encoder     |
          | NVENC / AMD AMF      |
          +----------+-----------+
                     |
                  H.264
                     |
                     v
          +----------------------+
          | WebRTC RTP Transport |
          +----------+-----------+
                     |
                  INTERNET
                     |
                     v
          +----------------------+
          | WebRTC Receiver      |
          +----------+-----------+
                     |
                     v
          +----------------------+
          | Hardware Decoder     |
          +----------+-----------+
                     |
                     v
                   Display
```

The system should eventually minimize CPU/GPU synchronization and unnecessary memory copies.

---

# 12. Audio Pipeline

Audio can use the native Windows audio stack.

A possible pipeline:

```text
Game
 |
 v
WASAPI
 |
 v
Audio Frames
 |
 v
Opus Encoder
 |
 v
WebRTC
 |
 v
Guest
 |
 v
Audio Renderer
```

The initial implementation should focus on game/system audio with low latency.

Microphone support can be added later.

---

# 13. Networking

The recommended initial networking foundation is **WebRTC** rather than a completely custom real-time transport.

WebRTC provides infrastructure for:

- Peer connections
- ICE
- STUN
- TURN
- RTP
- RTCP
- Data channels
- Encryption
- Congestion control
- Real-time media transport

A native C++ application can integrate WebRTC.

An alternative worth evaluating is **libdatachannel** if using the full WebRTC stack becomes too large or difficult to integrate.

---

# 14. WebRTC Connection Layout

The PeerConnection can logically contain:

```text
WebRTC PeerConnection
|
+-- Video Track
|
+-- Audio Track
|
+-- DataChannel: Input
|
+-- DataChannel: Control
|
+-- DataChannel: Telemetry
```

Possible responsibilities:

### Video Track

Carries Host screen video.

### Audio Track

Carries Host audio.

### Input DataChannel

Carries:

- Keyboard events
- Mouse events
- Gamepad state

### Control DataChannel

Carries:

- Session commands
- Permission updates
- Disconnect requests
- Heartbeats
- State synchronization

### Telemetry DataChannel

Carries:

- FPS
- Latency
- Bitrate
- Packet loss
- Connection state

---

# 15. NAT Traversal

Do not require the user to manually configure router port forwarding.

The connection system should use:

```text
Host
 |
 +----> Signaling Server
 |
Guest
 |
 +----> Signaling Server
```

The signaling server helps them exchange the required connection information.

Then WebRTC attempts to create a direct connection:

```text
HOST <---------------> GUEST
       Direct P2P
```

If that does not work:

```text
HOST <-----> TURN <-----> GUEST
```

This should allow the system to function across different networks without requiring the user to understand networking configuration.

---

# 16. Pairing

Users should not need to enter IP addresses.

A simple first version can use temporary pairing codes.

Example:

```text
HOST

Device: HOME-PC

Pairing Code:
8F4K-92LM

Expires in 5 minutes
```

Guest:

```text
Connect to Host

Pairing code:

[ 8F4K-92LM ]

[ Connect ]
```

The flow becomes:

```text
Guest
 |
 v
Signaling Server
 |
 v
Host
 |
 v
Accept / Reject
 |
 v
Guest
```

Later, persistent device identities and public/private key authentication can replace or complement temporary codes.

---

# 17. Input System

Input is one of the most important parts of the project.

The Guest should be able to send:

- Keyboard events
- Mouse movement
- Mouse buttons
- Mouse wheel
- Gamepad state

Example flow:

```text
Guest Keyboard
 |
 v
Input Capture
 |
 v
WebRTC DataChannel
 |
 v
Host Input Manager
 |
 v
Windows Input API
 |
 v
Game
```

---

# 18. Input Protocol

Use a compact binary protocol instead of verbose JSON for high-frequency input messages.

Example:

```cpp
enum class InputType : uint8_t {
    KeyDown,
    KeyUp,
    MouseMove,
    MouseButton,
    MouseWheel,
    Gamepad
};
```

Possible packets:

```text
KEY_DOWN
KEY_UP

MOUSE_MOVE
MOUSE_BUTTON_DOWN
MOUSE_BUTTON_UP
MOUSE_WHEEL

GAMEPAD_BUTTON
GAMEPAD_AXIS
GAMEPAD_STATE
```

Example binary structure:

```text
[TYPE][TIMESTAMP][DX][DY]
```

This is preferable to repeatedly transmitting JSON objects such as:

```json
{
    "type": "mouse_move",
    "x": 712,
    "y": 382
}
```

because input events may occur hundreds or thousands of times per second.

---

# 19. Mouse Handling

Relative mouse movement is generally more useful for gaming than absolute screen coordinates.

Instead of:

```text
x = 712
y = 382
```

send:

```text
dx = +7
dy = -2
```

This is especially important for games that use mouse-look.

The input layer should support:

```text
MouseMove
MouseButtonDown
MouseButtonUp
MouseWheel
```

---

# 20. Keyboard Handling

The Host should receive explicit key state transitions:

```text
KEY_DOWN W
KEY_UP W

KEY_DOWN SHIFT
KEY_UP SHIFT
```

A robust implementation should include state synchronization.

This prevents a problem such as:

```text
Guest presses W
        |
        v
Connection disappears
        |
        v
Host never receives KEY_UP
        |
        v
W remains logically pressed
```

A solution is to combine event packets with periodic input-state synchronization and reset all remote input when the session terminates.

---

# 21. Windows Input Injection

For keyboard and mouse, Windows provides input injection APIs such as `SendInput`.

The Host should encapsulate OS-specific functionality behind a platform-independent interface.

For example:

```cpp
class InputInjector {
public:
    virtual void keyDown(...) = 0;
    virtual void keyUp(...) = 0;

    virtual void mouseMove(...) = 0;
    virtual void mouseButtonDown(...) = 0;
    virtual void mouseButtonUp(...) = 0;
};
```

Then implement:

```text
WindowsInputInjector
LinuxInputInjector
MacOSInputInjector
```

later.

---

# 22. Gamepad Support

Gamepad support is essential for cooperative local multiplayer.

The conceptual pipeline is:

```text
Guest Controller
 |
 v
Guest Input Capture
 |
 v
WebRTC DataChannel
 |
 v
Host Virtual Controller
 |
 v
Windows HID / Virtual Device
 |
 v
Game
```

For example:

```text
Host:
    Controller 1 -> Player 1

Guest:
    Controller 2 -> Player 2
```

The game should ultimately see independent controllers.

---

# 23. Virtual Gamepad Abstraction

Do not tightly couple the core application to one specific Windows virtual-gamepad implementation.

Create an abstraction:

```cpp
class VirtualGamepad {
public:
    virtual void connect() = 0;
    virtual void disconnect() = 0;

    virtual void setButton(...) = 0;
    virtual void setAxis(...) = 0;
};
```

Then create a platform-specific backend.

For Windows, evaluate modern HID/VHF-based approaches.

Avoid designing the architecture around old abandoned virtual-gamepad projects.

---

# 24. Simultaneous Local and Remote Input

This is one of the defining features of RemotePlay.

The Host must not lose local control when a Guest connects.

Instead:

```text
                     INPUT MANAGER
                          ^
             +------------+------------+
             |                         |
       Local Input                 Remote Input
             |                         |
        Host Controller           Guest Controller
             |                         |
             +------------+------------+
                          |
                          v
                         GAME
```

This permits multiple players to control the same Host simultaneously.

---

# 25. Permission System

The Host must explicitly control what the Guest can do.

Possible permissions:

```cpp
enum class Permission {
    ViewScreen,
    Audio,
    Keyboard,
    Mouse,
    Gamepad
};
```

Example session configuration:

```text
Screen       = allowed
Audio        = allowed
Keyboard     = denied
Mouse        = denied
Gamepad      = allowed
```

This allows different use cases.

### Remote Gaming

```text
Screen       YES
Audio        YES
Keyboard     OPTIONAL
Mouse        OPTIONAL
Gamepad      YES
```

### Remote Administration

```text
Screen       YES
Audio        YES
Keyboard     YES
Mouse        YES
Gamepad      NO
```

The Host should be able to modify permissions while the session is active.

---

# 26. Security Model

The application effectively allows:

> another computer on the Internet to control a local computer

Therefore security is a fundamental requirement.

The minimum security model should include:

```text
Host
 |
 +-- Authentication
 +-- Device Identity
 +-- Pairing
 +-- Explicit Approval
 +-- Permissions
 +-- Encrypted Transport
 +-- Session Expiration
 +-- Connection Termination
 +-- Remote Input Kill Switch
```

The signaling server should not become a permanent authority capable of arbitrary command execution on the Host.

The Host should remain the ultimate authority over what a Guest can do.

---

# 27. Emergency Disconnect

The Host should have an immediate emergency mechanism.

For example:

```text
Emergency Remote Input Disable
```

When activated:

```text
Remote keyboard = disabled
Remote mouse    = disabled
Remote gamepad  = disabled
```

The system should also reset all currently pressed remote keys/buttons when a session is terminated.

---

# 28. Recommended Technology Stack

The project is especially suited to C++.

| Component | Technology |
|---|---|
| Language | C++20/23 |
| UI | Qt 6 |
| Build System | CMake |
| RTC / P2P | WebRTC |
| Alternative RTC/Data | libdatachannel |
| Video | H.264 initially |
| Hardware Encoding | NVIDIA NVENC / AMD AMF |
| Screen Capture | Windows Desktop Duplication |
| Audio Capture | WASAPI |
| Audio Codec | Opus |
| Networking | WebRTC |
| Signaling | WebSocket |
| NAT Traversal | STUN / TURN |
| TURN Server | coturn |
| Serialization | Protobuf or custom binary protocol |
| Testing | GoogleTest |
| CI | GitHub Actions |
| Packaging | MSI / MSIX |
| Source Hosting | GitHub |

---

# 29. Repository Structure

Recommended repository:

```text
RemotePlay/
|
+-- CMakeLists.txt
|
+-- apps/
|   |
|   +-- host/
|   |   +-- main.cpp
|   |
|   +-- guest/
|       +-- main.cpp
|
+-- include/
|   +-- remoteplay/
|       |
|       +-- core/
|       |   +-- Session.hpp
|       |   +-- Permissions.hpp
|       |   +-- Device.hpp
|       |
|       +-- network/
|       |   +-- PeerConnection.hpp
|       |   +-- SignalingClient.hpp
|       |   +-- DataChannel.hpp
|       |   +-- IceManager.hpp
|       |
|       +-- media/
|       |   +-- VideoCapture.hpp
|       |   +-- VideoEncoder.hpp
|       |   +-- VideoDecoder.hpp
|       |   +-- AudioCapture.hpp
|       |   +-- AudioRenderer.hpp
|       |
|       +-- input/
|       |   +-- InputEvent.hpp
|       |   +-- InputManager.hpp
|       |   +-- Keyboard.hpp
|       |   +-- Mouse.hpp
|       |   +-- Gamepad.hpp
|       |
|       +-- security/
|           +-- Authentication.hpp
|           +-- Pairing.hpp
|           +-- Permissions.hpp
|
+-- src/
|   |
|   +-- core/
|   +-- network/
|   +-- media/
|   +-- input/
|   |
|   +-- platform/
|       |
|       +-- windows/
|           +-- DesktopDuplication.cpp
|           +-- WasapiCapture.cpp
|           +-- SendInput.cpp
|           +-- VirtualHid.cpp
|
+-- server/
|   +-- signaling/
|
+-- tests/
|   |
|   +-- network/
|   +-- input/
|   +-- session/
|   +-- protocol/
|
+-- docs/
    +-- architecture.md
    +-- protocol.md
    +-- security.md
```

---

# 30. Development Strategy

Do not attempt to implement Internet game streaming, NAT traversal, virtual gamepads, authentication, and a polished UI at the same time.

Build the system incrementally.

---

# 31. Phase 1 — LAN Screen Streaming

First milestone:

```text
Host
 |
 v
Screen Capture
 |
 v
Encode
 |
 v
Network
 |
 v
Guest
 |
 v
Display
```

Restrictions:

- Windows only
- Same local network
- No remote input
- No Internet traversal

Target:

```text
1920x1080
30 FPS
```

The objective is simply to prove that the video pipeline works.

---

# 32. Phase 2 — Remote Keyboard and Mouse

Add:

```text
Guest
 |
 +-- Keyboard
 +-- Mouse
 |
 v
WebRTC DataChannel
 |
 v
Host Input Manager
 |
 v
Windows Input API
```

The result is a basic remote desktop system.

---

# 33. Phase 3 — Low-Latency Optimization

Measure the entire pipeline.

Example telemetry:

```text
Capture:     3 ms
Encode:      4 ms
Network:    25 ms
Decode:      3 ms
Render:      4 ms
------------------
Total:      39 ms
```

Add statistics for:

- Capture latency
- Encode latency
- Decode latency
- Render latency
- Round-trip time
- Packet loss
- Jitter
- Bitrate
- FPS

Optimization should be based on measurements rather than guesses.

---

# 34. Phase 4 — Gamepad Support

Implement remote controller support.

Target:

```text
Guest Controller
       |
       v
Input Protocol
       |
       v
Host Virtual Controller
       |
       v
Windows
       |
       v
Game
```

This is a major milestone because it enables actual remote cooperative play.

---

# 35. Phase 5 — Internet Connectivity

Add:

```text
Signaling Server
STUN
TURN
ICE
```

Test across:

```text
Same LAN
Different LAN
Home Internet
Mobile Hotspot
CGNAT
Restrictive Networks
```

Do not assume that a connection that works on a LAN will automatically work over the Internet.

---

# 36. Phase 6 — Security and Permissions

Implement:

- Authentication
- Pairing
- Device identity
- Explicit Host approval
- Per-input permissions
- Session expiration
- Disconnect handling
- Emergency input disable

This should happen before the application is used outside a trusted test environment.

---

# 37. Phase 7 — Cooperative Gaming

Now support:

```text
HOST

Game
 |
 +-- Controller 1 -> Host
 |
 +-- Controller 2 -> Guest
```

Then test actual local multiplayer games.

The goal is to make the remote controller behave like an additional local controller.

---

# 38. Phase 8 — Multiple Guests

Once one Guest works, extend the model:

```text
                         HOST
                           |
             +-------------+-------------+
             |             |             |
          Guest 1       Guest 2       Guest 3
           P2             P3             P4
```

Potential future limit:

```text
Up to 4 players
```

Each Guest receives an independent virtual controller.

---

# 39. Future Cross-Platform Architecture

The application should keep platform-specific code behind interfaces.

```text
                 RemotePlay Core
                       |
          +------------+------------+
          |            |            |
       Windows       Linux       macOS
          |            |            |
    DesktopDup      PipeWire    Native Capture
    VHF/HID         uinput      HID APIs
    WASAPI          PipeWire    CoreAudio
```

The networking, protocol, session, permissions, and much of the application logic can remain platform-independent.

---

# 40. Performance Goals

Long-term targets:

```text
Resolution:
1080p -> 1440p -> 4K

Frame Rate:
60 FPS -> 120 FPS

Codec:
H.264 -> HEVC -> AV1

Latency:
As low as practical

Connection:
LAN -> Internet P2P -> TURN fallback
```

The application should prioritize:

1. Low end-to-end latency
2. Stable frame delivery
3. Responsive input
4. Efficient bandwidth usage
5. Reliable session recovery

---

# 41. Existing Projects to Study

Two particularly relevant open-source projects are:

## Sunshine

Sunshine is an open-source self-hosted game-streaming host supporting hardware encoding and gamepad-related functionality.

Study it for:

- Capture
- Encoding
- Streaming
- Input handling
- Host architecture
- Performance

## Moonlight

Moonlight is an open-source game-streaming client ecosystem.

Study it for:

- Client architecture
- Video/audio reception
- Rendering
- Input
- Network behavior
- Qt desktop integration

The goal is not to copy either project.

The goal is to understand how a production-quality remote gaming system is structured.

---

# 42. Final Target Architecture

```text
                     +----------------------+
                     |   SIGNALING SERVER   |
                     |                      |
                     | WebSocket            |
                     | Authentication       |
                     | Device Discovery     |
                     | Pairing              |
                     +----------+-----------+
                                |
                         ICE Negotiation
                                |
              +-----------------+-----------------+
              |                                   |
              v                                   v

       +---------------+                   +---------------+
       |     HOST      |<----- WebRTC ---->|     GUEST     |
       |               |                   |               |
       | Qt UI         |                   | Qt UI         |
       |               |                   |               |
       | Capture       |                   | Video Decoder |
       |      |        |                   |      |        |
       |      v        |                   |      v        |
       | Encoder       |                   | Renderer      |
       |               |                   |               |
       | Audio         |                   | Audio         |
       |               |                   |               |
       | Input Manager |<--DataChannel-----| Input Capture |
       |      |        |                   |               |
       |      v        |                   | Gamepad       |
       | Virtual HID   |                   | Keyboard      |
       |      |        |                   | Mouse         |
       |      v        |                   |               |
       |     GAME      |                   |               |
       +---------------+                   +---------------+

                                |
                         TURN fallback
                                |
                                v
                      +-------------------+
                      |    TURN SERVER    |
                      +-------------------+
```

---

# 43. MVP Definition

The first genuinely useful MVP should be:

```text
Windows only

Host:
- Starts application
- Generates pairing code
- Approves Guest
- Streams screen
- Streams audio
- Controls permissions
- Terminates connection

Guest:
- Enters pairing code
- Connects to Host
- Displays live screen
- Plays audio
- Sends keyboard/mouse input
- Disconnects

Networking:
- WebRTC
- Signaling server
- LAN first
- Internet later

Video:
- 1080p
- 60 FPS target
- H.264 hardware encoding
```

After that MVP works, gamepad support becomes the major milestone for the cooperative-gaming use case.

---

# 44. Why This Is a Strong Systems Project

RemotePlay combines several areas of computer science and software engineering:

```text
C++
 |
 +-- Networking
 +-- Real-Time Systems
 +-- Concurrency
 +-- Multimedia
 +-- GPU Programming
 +-- Operating Systems
 +-- Input Systems
 +-- HID
 +-- Distributed Systems
 +-- Security
 +-- Serialization
 +-- Performance Optimization
 +-- GUI Development
 +-- Testing
 +-- DevOps
```

It is substantially more complex than a typical CRUD application because performance, latency, synchronization, network conditions, and OS integration all directly affect whether the product actually works.

---

# 45. Recommended Starting Point

The first implementation should intentionally be small:

```text
C++20
CMake
Qt 6
Windows

        +
Desktop Duplication
        +
H.264 hardware encoder
        +
WebRTC
        +
Simple Guest renderer
```

The first demo should accomplish:

```text
1. Start Host
2. Start Guest
3. Pair the two devices
4. Connect
5. Stream Host desktop
6. Display it on Guest
7. Show FPS and latency
8. Terminate from Host
9. Confirm the Guest immediately loses access
```

Then proceed to:

```text
Remote Keyboard/Mouse
        ->
Gamepad
        ->
Internet P2P
        ->
TURN fallback
        ->
Permissions
        ->
Multiple Guests
        ->
Production hardening
```

That progression keeps the project technically challenging while preventing the initial implementation from becoming unmanageable.
