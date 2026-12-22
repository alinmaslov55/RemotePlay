#pragma once

#include "remoteplay/host/HostEngine.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"

#include <memory>
#include <mutex>
#include <string>

namespace remoteplay::host {

struct LiveHostEngineConfig {
    std::shared_ptr<security::DeviceIdentity> hostIdentity{};
    std::shared_ptr<security::PairingCodeManager> pairingCodeManager{};
    std::shared_ptr<security::TrustedDeviceStore> trustedDeviceStore{};
    bool requireTrustedOrPairing{true};
    bool autoGeneratePairingCodeOnStart{true};
    std::uint16_t signalingListenPort{0U}; ///< 0 = OS ephemeral TCP port
    bool enableLanDiscovery{true};
    std::uint16_t udpBeaconPortOverride{0U}; ///< 0 = use AppConfig::host::lanDiscoveryPort
};

/// Production Host engine wrapping host::HostSession:
/// - Real DXGI Desktop Duplication -> GPU CSC -> Hardware Encoder -> SRTP/FEC pipeline
/// - Offline LAN mDNS + UDP multicast advertising & TLS 1.3 signaling server
/// - DPAPI persistent DeviceIdentity + SEC-002 pairing codes & trusted revocation
class LiveHostEngine final : public IHostEngine {
public:
    explicit LiveHostEngine(LiveHostEngineConfig config = {});
    ~LiveHostEngine() override;

    [[nodiscard]] core::Status start(const HostStartOptions& options) override;
    void stop() noexcept override;

    [[nodiscard]] bool isRunning() const noexcept override;
    [[nodiscard]] std::size_t activeResourceCount() const noexcept override;
    [[nodiscard]] std::string_view activePairingCode() const noexcept override;
    [[nodiscard]] std::uint16_t listeningPort() const noexcept override;
    [[nodiscard]] protocol::SessionState sessionState() const noexcept override;
    [[nodiscard]] HostRuntimeSnapshot runtimeSnapshot() const override;

    void setActivePermissions(core::PermissionFlags flags) override;
    void setGuestPermissions(const core::DeviceId& guestId, core::PermissionFlags flags) override;
    [[nodiscard]] std::shared_ptr<security::PermissionManager> permissionManager() const noexcept;

    [[nodiscard]] std::string tlsFingerprintSha256() const;

private:
    LiveHostEngineConfig config_{};
    mutable std::mutex mutex_{};
    std::unique_ptr<HostSession> session_{};
    std::string cachedPairingCode_{};
    bool running_{false};
};

} // namespace remoteplay::host
