#pragma once

#include "remoteplay/media/IVideoCapture.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-native zero-copy screen capture backend (DXGI Desktop Duplication by
/// default on Windows).
[[nodiscard]] std::unique_ptr<IVideoCapture> createPlatformVideoCapture();

/// Creates a platform capture backend matching `backend` (`DxgiDesktopDuplication` or
/// `WindowsGraphicsCapture`; `Auto` defaults to DXGI).
[[nodiscard]] std::unique_ptr<IVideoCapture>
createPlatformVideoCapture(VideoCaptureBackend backend);

/// Creates the Windows Graphics Capture (`Windows.Graphics.Capture` Direct3D11CaptureFramePool)
/// zero-copy backend for Optimus/hybrid-GPU laptops and single-window capture.
[[nodiscard]] std::unique_ptr<IVideoCapture> createWgcVideoCapture();

} // namespace remoteplay::media
