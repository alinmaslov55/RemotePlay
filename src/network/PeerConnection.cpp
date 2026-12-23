#include "remoteplay/network/PeerConnection.hpp"

#include "remoteplay/core/Logging.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/SocketTuning.hpp"
#include "remoteplay/security/CertificatePinning.hpp"
#include "remoteplay/security/SecureMemory.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <rtc/rtc.hpp>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::network {

namespace {

[[nodiscard]] PeerConnectionState fromRtcState(rtc::PeerConnection::State s) noexcept {
    switch (s) {
    case rtc::PeerConnection::State::New:
        return PeerConnectionState::New;
    case rtc::PeerConnection::State::Connecting:
        return PeerConnectionState::Connecting;
    case rtc::PeerConnection::State::Connected:
        return PeerConnectionState::Connected;
    case rtc::PeerConnection::State::Disconnected:
        return PeerConnectionState::Disconnected;
    case rtc::PeerConnection::State::Failed:
        return PeerConnectionState::Failed;
    case rtc::PeerConnection::State::Closed:
        return PeerConnectionState::Closed;
    }
    return PeerConnectionState::Failed;
}

[[nodiscard]] IceConnectionState fromRtcIceState(rtc::PeerConnection::IceState s) noexcept {
    switch (s) {
    case rtc::PeerConnection::IceState::New:
        return IceConnectionState::New;
    case rtc::PeerConnection::IceState::Checking:
        return IceConnectionState::Checking;
    case rtc::PeerConnection::IceState::Connected:
        return IceConnectionState::Connected;
    case rtc::PeerConnection::IceState::Completed:
        return IceConnectionState::Completed;
    case rtc::PeerConnection::IceState::Failed:
        return IceConnectionState::Failed;
    case rtc::PeerConnection::IceState::Disconnected:
        return IceConnectionState::Disconnected;
    case rtc::PeerConnection::IceState::Closed:
        return IceConnectionState::Closed;
    }
    return IceConnectionState::Failed;
}

[[nodiscard]] IceGatheringState
fromRtcGatheringState(rtc::PeerConnection::GatheringState s) noexcept {
    switch (s) {
    case rtc::PeerConnection::GatheringState::New:
        return IceGatheringState::New;
    case rtc::PeerConnection::GatheringState::InProgress:
        return IceGatheringState::InProgress;
    case rtc::PeerConnection::GatheringState::Complete:
        return IceGatheringState::Complete;
    }
    return IceGatheringState::New;
}

[[nodiscard]] SdpType fromRtcSdpType(rtc::Description::Type t) noexcept {
    switch (t) {
    case rtc::Description::Type::Offer:
        return SdpType::Offer;
    case rtc::Description::Type::Answer:
        return SdpType::Answer;
    case rtc::Description::Type::Pranswer:
        return SdpType::Pranswer;
    case rtc::Description::Type::Rollback:
        return SdpType::Rollback;
    case rtc::Description::Type::Unspec:
        return SdpType::Offer;
    }
    return SdpType::Offer;
}

[[nodiscard]] rtc::Description::Type toRtcSdpType(SdpType t) noexcept {
    switch (t) {
    case SdpType::Offer:
        return rtc::Description::Type::Offer;
    case SdpType::Answer:
        return rtc::Description::Type::Answer;
    case SdpType::Pranswer:
        return rtc::Description::Type::Pranswer;
    case SdpType::Rollback:
        return rtc::Description::Type::Rollback;
    }
    return rtc::Description::Type::Offer;
}

[[nodiscard]] rtc::Description::Direction toRtcDirection(MediaTrackDirection d) noexcept {
    switch (d) {
    case MediaTrackDirection::SendOnly:
        return rtc::Description::Direction::SendOnly;
    case MediaTrackDirection::RecvOnly:
        return rtc::Description::Direction::RecvOnly;
    case MediaTrackDirection::SendRecv:
        return rtc::Description::Direction::SendRecv;
    case MediaTrackDirection::Inactive:
        return rtc::Description::Direction::Inactive;
    }
    return rtc::Description::Direction::SendRecv;
}

[[nodiscard]] MediaTrackDirection fromRtcDirection(rtc::Description::Direction d) noexcept {
    switch (d) {
    case rtc::Description::Direction::SendOnly:
        return MediaTrackDirection::SendOnly;
    case rtc::Description::Direction::RecvOnly:
        return MediaTrackDirection::RecvOnly;
    case rtc::Description::Direction::SendRecv:
        return MediaTrackDirection::SendRecv;
    case rtc::Description::Direction::Inactive:
    case rtc::Description::Direction::Unknown:
        return MediaTrackDirection::Inactive;
    }
    return MediaTrackDirection::Inactive;
}

[[nodiscard]] std::string fingerprintAlgorithmName(rtc::CertificateFingerprint::Algorithm alg) {
    switch (alg) {
    case rtc::CertificateFingerprint::Algorithm::Sha1:
        return "sha-1";
    case rtc::CertificateFingerprint::Algorithm::Sha224:
        return "sha-224";
    case rtc::CertificateFingerprint::Algorithm::Sha256:
        return "sha-256";
    case rtc::CertificateFingerprint::Algorithm::Sha384:
        return "sha-384";
    case rtc::CertificateFingerprint::Algorithm::Sha512:
        return "sha-512";
    }
    return "sha-256";
}

[[nodiscard]] bool isRtcFingerprintValid(const rtc::CertificateFingerprint& fp) noexcept {
    return !fp.value.empty();
}

[[nodiscard]] CertificateFingerprint fromRtcFingerprint(const rtc::CertificateFingerprint& fp) {
    CertificateFingerprint out{};
    out.algorithm = fingerprintAlgorithmName(fp.algorithm);
    out.value = fp.value;
    return out;
}

[[nodiscard]] SessionDescription fromRtcDescription(const rtc::Description& desc) {
    SessionDescription out{};
    out.type = fromRtcSdpType(desc.type());
    out.sdp = desc.generateSdp();
    if (const auto fp = desc.fingerprint(); fp.has_value() && isRtcFingerprintValid(*fp)) {
        out.fingerprint = fromRtcFingerprint(*fp);
    }
    return out;
}

[[nodiscard]] IceCandidate fromRtcCandidate(const rtc::Candidate& cand) {
    IceCandidate out = classifyIceCandidate(cand.candidate(), cand.mid());
    if (out.address.empty()) {
        if (const auto addr = cand.address(); addr.has_value()) {
            out.address = *addr;
            out.isLanAddress = isPrivateLanIpAddress(out.address);
        }
    }
    if (out.port == 0U) {
        if (const auto port = cand.port(); port.has_value()) {
            out.port = *port;
        }
    }
    if (out.priority == 0U) {
        out.priority = cand.priority();
    }
    if (out.type == IceCandidateType::Unknown) {
        switch (cand.type()) {
        case rtc::Candidate::Type::Host:
            out.type = IceCandidateType::Host;
            break;
        case rtc::Candidate::Type::ServerReflexive:
            out.type = IceCandidateType::ServerReflexive;
            break;
        case rtc::Candidate::Type::PeerReflexive:
            out.type = IceCandidateType::PeerReflexive;
            break;
        case rtc::Candidate::Type::Relayed:
            out.type = IceCandidateType::Relayed;
            break;
        case rtc::Candidate::Type::Unknown:
            break;
        }
    }
    if (out.family == IpFamily::Unresolved) {
        switch (cand.family()) {
        case rtc::Candidate::Family::Ipv4:
            out.family = IpFamily::Ipv4;
            break;
        case rtc::Candidate::Family::Ipv6:
            out.family = IpFamily::Ipv6;
            break;
        case rtc::Candidate::Family::Unresolved:
            break;
        }
    }
    return out;
}

[[nodiscard]] std::string toUpperAscii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// DataChannel
// ---------------------------------------------------------------------------
struct DataChannel::Impl {
    std::shared_ptr<rtc::DataChannel> dc;
    mutable std::mutex cbMutex;
    VoidCallback onOpenCb;
    VoidCallback onClosedCb;
    ErrorCallback onErrorCb;
    BinaryMessageCallback onBinaryCb;
    TextMessageCallback onTextCb;
    VoidCallback onBufferedLowCb;

    explicit Impl(std::shared_ptr<rtc::DataChannel> channel) : dc(std::move(channel)) {}

    void wireCallbacks(const std::weak_ptr<Impl>& selfWeak) {
        dc->onOpen([selfWeak]() {
            if (auto self = selfWeak.lock()) {
                VoidCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onOpenCb;
                }
                if (cb) {
                    cb();
                }
            }
        });

        dc->onClosed([selfWeak]() {
            if (auto self = selfWeak.lock()) {
                VoidCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onClosedCb;
                }
                if (cb) {
                    cb();
                }
            }
        });

        dc->onError([selfWeak](rtc::string err) {
            if (auto self = selfWeak.lock()) {
                ErrorCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onErrorCb;
                }
                if (cb) {
                    cb(err);
                }
            }
        });

        dc->onBufferedAmountLow([selfWeak]() {
            if (auto self = selfWeak.lock()) {
                VoidCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onBufferedLowCb;
                }
                if (cb) {
                    cb();
                }
            }
        });

        dc->onMessage(
            [selfWeak](rtc::binary data) {
                if (auto self = selfWeak.lock()) {
                    BinaryMessageCallback cb;
                    {
                        std::lock_guard<std::mutex> lock(self->cbMutex);
                        cb = self->onBinaryCb;
                    }
                    if (cb) {
                        cb(std::span<const std::byte>(data.data(), data.size()));
                    }
                }
            },
            [selfWeak](rtc::string text) {
                if (auto self = selfWeak.lock()) {
                    TextMessageCallback cb;
                    {
                        std::lock_guard<std::mutex> lock(self->cbMutex);
                        cb = self->onTextCb;
                    }
                    if (cb) {
                        cb(text);
                    }
                }
            });
    }

    void detach() noexcept {
        {
            std::lock_guard<std::mutex> lock(cbMutex);
            onOpenCb = nullptr;
            onClosedCb = nullptr;
            onErrorCb = nullptr;
            onBinaryCb = nullptr;
            onTextCb = nullptr;
            onBufferedLowCb = nullptr;
        }
        if (dc) {
            try {
                dc->resetCallbacks();
            } catch (...) {
            }
        }
    }
};

DataChannel::DataChannel(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

DataChannel::~DataChannel() {
    if (impl_) {
        impl_->detach();
    }
}

core::Status DataChannel::sendBinary(std::span<const std::byte> payload) {
    if (!impl_ || !impl_->dc || !impl_->dc->isOpen()) {
        return core::makeError(core::ErrorCode::InvalidState, "DataChannel is not open");
    }
    try {
        (void)impl_->dc->send(payload.data(), payload.size());
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("DataChannel::sendBinary failed: ") + ex.what());
    }
}

core::Status DataChannel::sendText(std::string_view text) {
    if (!impl_ || !impl_->dc || !impl_->dc->isOpen()) {
        return core::makeError(core::ErrorCode::InvalidState, "DataChannel is not open");
    }
    try {
        (void)impl_->dc->send(std::string(text));
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("DataChannel::sendText failed: ") + ex.what());
    }
}

void DataChannel::onOpen(VoidCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onOpenCb = std::move(callback);
}

void DataChannel::onClosed(VoidCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onClosedCb = std::move(callback);
}

void DataChannel::onError(ErrorCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onErrorCb = std::move(callback);
}

void DataChannel::onBinaryMessage(BinaryMessageCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onBinaryCb = std::move(callback);
}

void DataChannel::onTextMessage(TextMessageCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onTextCb = std::move(callback);
}

void DataChannel::onBufferedAmountLow(VoidCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onBufferedLowCb = std::move(callback);
}

void DataChannel::setBufferedAmountLowThreshold(std::size_t bytes) {
    if (impl_ && impl_->dc) {
        impl_->dc->setBufferedAmountLowThreshold(bytes);
    }
}

bool DataChannel::isOpen() const noexcept {
    return impl_ && impl_->dc && impl_->dc->isOpen();
}

bool DataChannel::isClosed() const noexcept {
    return !impl_ || !impl_->dc || impl_->dc->isClosed();
}

std::size_t DataChannel::bufferedAmount() const noexcept {
    return (impl_ && impl_->dc) ? impl_->dc->bufferedAmount() : 0U;
}

std::size_t DataChannel::maxMessageSize() const noexcept {
    return (impl_ && impl_->dc) ? impl_->dc->maxMessageSize() : 0U;
}

std::string DataChannel::label() const {
    return (impl_ && impl_->dc) ? impl_->dc->label() : std::string{};
}

std::optional<std::uint16_t> DataChannel::id() const noexcept {
    if (!impl_ || !impl_->dc) {
        return std::nullopt;
    }
    const auto v = impl_->dc->id();
    return v.has_value() ? std::optional<std::uint16_t>(*v) : std::nullopt;
}

bool DataChannel::isOrdered() const noexcept {
    if (!impl_ || !impl_->dc) {
        return true;
    }
    return !impl_->dc->reliability().unordered;
}

std::optional<std::uint32_t> DataChannel::maxRetransmits() const noexcept {
    if (!impl_ || !impl_->dc) {
        return std::nullopt;
    }
    const auto r = impl_->dc->reliability().maxRetransmits;
    return r.has_value() ? std::optional<std::uint32_t>(*r) : std::nullopt;
}

void DataChannel::close() noexcept {
    if (impl_ && impl_->dc) {
        try {
            impl_->dc->close();
        } catch (...) {
        }
    }
}

// ---------------------------------------------------------------------------
// MediaTrack
// ---------------------------------------------------------------------------
struct MediaTrack::Impl {
    std::shared_ptr<rtc::Track> track;
    mutable std::mutex cbMutex;
    VoidCallback onOpenCb;
    VoidCallback onClosedCb;
    ErrorCallback onErrorCb;
    RtpPacketCallback onRtpCb;

    explicit Impl(std::shared_ptr<rtc::Track> t) : track(std::move(t)) {}

    void wireCallbacks(const std::weak_ptr<Impl>& selfWeak) {
        track->onOpen([selfWeak]() {
            if (auto self = selfWeak.lock()) {
                VoidCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onOpenCb;
                }
                if (cb) {
                    cb();
                }
            }
        });

        track->onClosed([selfWeak]() {
            if (auto self = selfWeak.lock()) {
                VoidCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onClosedCb;
                }
                if (cb) {
                    cb();
                }
            }
        });

        track->onError([selfWeak](rtc::string err) {
            if (auto self = selfWeak.lock()) {
                ErrorCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->cbMutex);
                    cb = self->onErrorCb;
                }
                if (cb) {
                    cb(err);
                }
            }
        });

        track->onMessage(
            [selfWeak](rtc::binary data) {
                if (auto self = selfWeak.lock()) {
                    RtpPacketCallback cb;
                    {
                        std::lock_guard<std::mutex> lock(self->cbMutex);
                        cb = self->onRtpCb;
                    }
                    if (cb) {
                        cb(std::span<const std::byte>(data.data(), data.size()));
                    }
                }
            },
            nullptr);
    }

    void detach() noexcept {
        {
            std::lock_guard<std::mutex> lock(cbMutex);
            onOpenCb = nullptr;
            onClosedCb = nullptr;
            onErrorCb = nullptr;
            onRtpCb = nullptr;
        }
        if (track) {
            try {
                track->resetCallbacks();
            } catch (...) {
            }
        }
    }
};

MediaTrack::MediaTrack(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

MediaTrack::~MediaTrack() {
    if (impl_) {
        impl_->detach();
    }
}

core::Status MediaTrack::sendRtpPacket(std::span<const std::byte> rtpPacket) {
    if (!impl_ || !impl_->track || !impl_->track->isOpen()) {
        return core::makeError(core::ErrorCode::InvalidState, "MediaTrack is not open");
    }
    if (rtpPacket.size() < 12U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "RTP/RTCP packet must be at least 12 bytes (RFC 3550)");
    }
    try {
        (void)impl_->track->send(rtpPacket.data(), rtpPacket.size());
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("MediaTrack::sendRtpPacket failed: ") + ex.what());
    }
}

void MediaTrack::onOpen(VoidCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onOpenCb = std::move(callback);
}

void MediaTrack::onClosed(VoidCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onClosedCb = std::move(callback);
}

void MediaTrack::onError(ErrorCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onErrorCb = std::move(callback);
}

void MediaTrack::onRtpPacket(RtpPacketCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onRtpCb = std::move(callback);
}

bool MediaTrack::isOpen() const noexcept {
    return impl_ && impl_->track && impl_->track->isOpen();
}

bool MediaTrack::isClosed() const noexcept {
    return !impl_ || !impl_->track || impl_->track->isClosed();
}

std::size_t MediaTrack::maxMessageSize() const noexcept {
    return (impl_ && impl_->track) ? impl_->track->maxMessageSize() : 0U;
}

std::string MediaTrack::mid() const {
    return (impl_ && impl_->track) ? impl_->track->mid() : std::string{};
}

MediaTrackDirection MediaTrack::direction() const noexcept {
    return (impl_ && impl_->track) ? fromRtcDirection(impl_->track->direction())
                                   : MediaTrackDirection::Inactive;
}

void MediaTrack::close() noexcept {
    if (impl_ && impl_->track) {
        try {
            impl_->track->close();
        } catch (...) {
        }
    }
}

// ---------------------------------------------------------------------------
// PeerConnection
// ---------------------------------------------------------------------------
struct PeerConnection::Impl {
    PeerConnectionConfig config;
    std::unique_ptr<rtc::PeerConnection> pc;

    mutable std::mutex mutex;
    std::optional<CertificateFingerprint> expectedSdpFingerprint;
    std::optional<CertificateFingerprint> verifiedRemoteFingerprint;
    std::atomic<bool> dtlsEncrypted{false};
    std::atomic<bool> srtpActive{false};
    std::atomic<bool> fingerprintVerified{false};
    std::atomic<bool> failedClosed{false};

    LocalDescriptionCallback onLocalDescCb;
    LocalCandidateCallback onLocalCandCb;
    StateChangeCallback onStateCb;
    IceStateChangeCallback onIceStateCb;
    GatheringStateChangeCallback onGatheringCb;
    DataChannelCallback onDataChannelCb;
    MediaTrackCallback onMediaTrackCb;

    void wireCallbacks(const std::weak_ptr<Impl>& selfWeak) {
        pc->onLocalDescription([selfWeak](rtc::Description desc) {
            if (auto self = selfWeak.lock()) {
                SessionDescription wrapped = fromRtcDescription(desc);
                LocalDescriptionCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onLocalDescCb;
                }
                if (cb) {
                    cb(wrapped);
                }
            }
        });

        pc->onLocalCandidate([selfWeak](rtc::Candidate cand) {
            if (auto self = selfWeak.lock()) {
                IceCandidate wrapped = fromRtcCandidate(cand);
                if (self->config.connectionPolicy == ConnectionPolicy::LanDirectOnly &&
                    wrapped.type != IceCandidateType::Host) {
                    return;
                }
                LocalCandidateCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onLocalCandCb;
                }
                if (cb) {
                    cb(wrapped);
                }
            }
        });

        pc->onStateChange([selfWeak](rtc::PeerConnection::State s) {
            if (auto self = selfWeak.lock()) {
                PeerConnectionState mapped = fromRtcState(s);

                if (mapped == PeerConnectionState::Connected) {
                    bool verified = false;
                    try {
                        const auto rtcFp = self->pc->remoteFingerprint();
                        if (isRtcFingerprintValid(rtcFp)) {
                            const CertificateFingerprint liveFp = fromRtcFingerprint(rtcFp);
                            std::lock_guard<std::mutex> lock(self->mutex);
                            const bool matchesSdp =
                                !self->expectedSdpFingerprint.has_value() ||
                                security::constantTimeFingerprintEquals(
                                    self->expectedSdpFingerprint->value, liveFp.value);
                            const bool matchesPin =
                                !self->config.expectedRemoteFingerprint.has_value() ||
                                security::constantTimeFingerprintEquals(
                                    self->config.expectedRemoteFingerprint->value, liveFp.value);
                            if (matchesSdp && matchesPin) {
                                self->verifiedRemoteFingerprint = liveFp;
                                verified = true;
                            }
                        }
                    } catch (...) {
                        verified = false;
                    }

                    if (!verified) {
                        RP_LOG_ERROR(core::LogCategory::Security,
                                     "PeerConnection DTLS fingerprint verification failed on "
                                     "Connected — failing closed!");
                        self->fingerprintVerified.store(false, std::memory_order_release);
                        self->dtlsEncrypted.store(false, std::memory_order_release);
                        self->srtpActive.store(false, std::memory_order_release);
                        self->failedClosed.store(true, std::memory_order_release);
                        mapped = PeerConnectionState::Failed;
                        try {
                            self->pc->close();
                        } catch (...) {
                        }
                    } else {
                        self->fingerprintVerified.store(true, std::memory_order_release);
                        self->dtlsEncrypted.store(true, std::memory_order_release);
                        self->srtpActive.store(self->pc->hasMedia() || isSrtpMediaSupported(),
                                               std::memory_order_release);
                    }
                } else if (mapped == PeerConnectionState::Failed ||
                           mapped == PeerConnectionState::Closed) {
                    self->dtlsEncrypted.store(false, std::memory_order_release);
                    self->srtpActive.store(false, std::memory_order_release);
                }

                StateChangeCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onStateCb;
                }
                if (cb) {
                    cb(mapped);
                }
            }
        });

        pc->onIceStateChange([selfWeak](rtc::PeerConnection::IceState s) {
            if (auto self = selfWeak.lock()) {
                const IceConnectionState mapped = fromRtcIceState(s);
                IceStateChangeCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onIceStateCb;
                }
                if (cb) {
                    cb(mapped);
                }
            }
        });

        pc->onGatheringStateChange([selfWeak](rtc::PeerConnection::GatheringState s) {
            if (auto self = selfWeak.lock()) {
                const IceGatheringState mapped = fromRtcGatheringState(s);
                GatheringStateChangeCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onGatheringCb;
                }
                if (cb) {
                    cb(mapped);
                }
            }
        });

        pc->onDataChannel([selfWeak](std::shared_ptr<rtc::DataChannel> rtcDc) {
            if (auto self = selfWeak.lock()) {
                if (self->failedClosed.load(std::memory_order_acquire)) {
                    try {
                        rtcDc->close();
                    } catch (...) {
                    }
                    return;
                }
                auto dcImpl = std::make_shared<DataChannel::Impl>(std::move(rtcDc));
                dcImpl->wireCallbacks(dcImpl);
                auto wrapped = std::make_shared<DataChannel>(std::move(dcImpl));
                DataChannelCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onDataChannelCb;
                }
                if (cb) {
                    cb(std::move(wrapped));
                }
            }
        });

        pc->onTrack([selfWeak](std::shared_ptr<rtc::Track> rtcTrack) {
            if (auto self = selfWeak.lock()) {
                if (self->failedClosed.load(std::memory_order_acquire)) {
                    try {
                        rtcTrack->close();
                    } catch (...) {
                    }
                    return;
                }
                auto trackImpl = std::make_shared<MediaTrack::Impl>(std::move(rtcTrack));
                trackImpl->wireCallbacks(trackImpl);
                auto wrapped = std::make_shared<MediaTrack>(std::move(trackImpl));
                MediaTrackCallback cb;
                {
                    std::lock_guard<std::mutex> lock(self->mutex);
                    cb = self->onMediaTrackCb;
                }
                if (cb) {
                    cb(std::move(wrapped));
                }
            }
        });
    }

    void closeAndDetach() noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex);
            onLocalDescCb = nullptr;
            onLocalCandCb = nullptr;
            onStateCb = nullptr;
            onIceStateCb = nullptr;
            onGatheringCb = nullptr;
            onDataChannelCb = nullptr;
            onMediaTrackCb = nullptr;
        }
        if (pc) {
            try {
                pc->resetCallbacks();
                pc->close();
            } catch (...) {
            }
        }
        if (config.keyPemFile.has_value() && !config.keyPemFile->empty()) {
            security::secureZeroMemory(config.keyPemFile->data(), config.keyPemFile->size());
            config.keyPemFile->clear();
        }
        if (config.keyPemPass.has_value() && !config.keyPemPass->empty()) {
            security::secureZeroMemory(config.keyPemPass->data(), config.keyPemPass->size());
            config.keyPemPass->clear();
        }
    }
};

core::Result<std::unique_ptr<PeerConnection>>
PeerConnection::create(const PeerConnectionConfig& config) {
    if (auto initStatus = initializeNetworkRuntime(); !initStatus.has_value()) {
        return std::unexpected(std::move(initStatus.error()));
    }

    rtc::Configuration rtcCfg{};
    // Mandatory unconditional encryption & DTLS certificate verification
    rtcCfg.disableFingerprintVerification = false;
    rtcCfg.certificateType = rtc::CertificateType::Ecdsa;
    rtcCfg.forceMediaTransport = isSrtpMediaSupported();
    rtcCfg.disableAutoNegotiation = true;
    rtcCfg.enableIceUdpMux = config.enableIceUdpMux;
    rtcCfg.enableIceTcp = config.enableIceTcp;
    rtcCfg.portRangeBegin = config.portRangeBegin;
    rtcCfg.portRangeEnd = config.portRangeEnd;

    if (config.mtu > 0U) {
        rtcCfg.mtu = config.mtu;
    }
    if (config.maxDataChannelMessageSize > 0U) {
        rtcCfg.maxMessageSize = config.maxDataChannelMessageSize;
    }
    if (config.bindAddress.has_value() && !config.bindAddress->empty()) {
        rtcCfg.bindAddress = *config.bindAddress;
    }
    if (config.certificatePemFile.has_value() && !config.certificatePemFile->empty()) {
        rtcCfg.certificatePemFile = *config.certificatePemFile;
    }
    if (config.keyPemFile.has_value() && !config.keyPemFile->empty()) {
        rtcCfg.keyPemFile = *config.keyPemFile;
    }
    if (config.keyPemPass.has_value() && !config.keyPemPass->empty()) {
        rtcCfg.keyPemPass = *config.keyPemPass;
    }

    switch (config.connectionPolicy) {
    case ConnectionPolicy::LanDirectOnly:
        // Zero external STUN/TURN servers for instant offline LAN connectivity.
        rtcCfg.iceTransportPolicy = rtc::TransportPolicy::All;
        break;
    case ConnectionPolicy::LanPreferred:
        rtcCfg.iceTransportPolicy = rtc::TransportPolicy::All;
        for (const auto& srv : config.iceServers) {
            if (srv.url.empty()) {
                continue;
            }
            try {
                rtc::IceServer rtcSrv(srv.url);
                if (!srv.username.empty()) {
                    rtcSrv.username = srv.username;
                }
                if (!srv.password.empty()) {
                    rtcSrv.password = srv.password;
                }
                rtcCfg.iceServers.push_back(std::move(rtcSrv));
            } catch (const std::exception& ex) {
                return core::makeError(core::ErrorCode::InvalidArgument,
                                       std::string("Invalid ICE server URL '") + srv.url +
                                           "': " + ex.what());
            }
        }
        break;
    case ConnectionPolicy::RelayOnly:
        rtcCfg.iceTransportPolicy = rtc::TransportPolicy::Relay;
        for (const auto& srv : config.iceServers) {
            if (srv.url.empty()) {
                continue;
            }
            try {
                rtc::IceServer rtcSrv(srv.url);
                if (!srv.username.empty()) {
                    rtcSrv.username = srv.username;
                }
                if (!srv.password.empty()) {
                    rtcSrv.password = srv.password;
                }
                rtcCfg.iceServers.push_back(std::move(rtcSrv));
            } catch (const std::exception& ex) {
                return core::makeError(core::ErrorCode::InvalidArgument,
                                       std::string("Invalid TURN server URL '") + srv.url +
                                           "': " + ex.what());
            }
        }
        break;
    }

    try {
        auto impl = std::make_shared<Impl>();
        impl->config = config;
        impl->pc = std::make_unique<rtc::PeerConnection>(std::move(rtcCfg));
        impl->wireCallbacks(impl);
        return std::unique_ptr<PeerConnection>(new PeerConnection(std::move(impl)));
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("Failed to create PeerConnection: ") + ex.what());
    }
}

PeerConnection::PeerConnection(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}

PeerConnection::~PeerConnection() {
    close();
}

core::Status PeerConnection::startLocalOffer() {
    if (!impl_ || !impl_->pc) {
        return core::makeError(core::ErrorCode::InvalidState, "PeerConnection is closed");
    }
    try {
        impl_->pc->setLocalDescription(rtc::Description::Type::Offer);
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("startLocalOffer failed: ") + ex.what());
    }
}

core::Status PeerConnection::setRemoteDescription(const SessionDescription& description) {
    if (!impl_ || !impl_->pc) {
        return core::makeError(core::ErrorCode::InvalidState, "PeerConnection is closed");
    }
    if (description.sdp.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument, "Remote SDP must not be empty");
    }

    try {
        rtc::Description rtcDesc(description.sdp, toRtcSdpType(description.type));
        const auto sdpFpOpt = rtcDesc.fingerprint();
        if (!sdpFpOpt.has_value() || !isRtcFingerprintValid(*sdpFpOpt)) {
            return core::makeError(
                core::ErrorCode::AuthFailed,
                "Remote SDP lacks a valid DTLS certificate fingerprint (encryption is mandatory)");
        }

        const CertificateFingerprint sdpFp = fromRtcFingerprint(*sdpFpOpt);
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->config.expectedRemoteFingerprint.has_value() &&
                !security::constantTimeFingerprintEquals(
                    impl_->config.expectedRemoteFingerprint->value, sdpFp.value)) {
                RP_LOG_ERROR(core::LogCategory::Security,
                             "Rejected remote SDP: DTLS fingerprint mismatch against pinned peer");
                impl_->failedClosed.store(true, std::memory_order_release);
                return core::makeError(
                    core::ErrorCode::AuthFailed,
                    "Remote SDP DTLS fingerprint does not match expected pinned peer fingerprint");
            }
            impl_->expectedSdpFingerprint = sdpFp;
        }

        impl_->pc->setRemoteDescription(rtcDesc);
        if (description.type == SdpType::Offer) {
            impl_->pc->setLocalDescription(rtc::Description::Type::Answer);
        }
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("setRemoteDescription failed: ") + ex.what());
    }
}

core::Status PeerConnection::addRemoteCandidate(const IceCandidate& candidate) {
    if (!impl_ || !impl_->pc) {
        return core::makeError(core::ErrorCode::InvalidState, "PeerConnection is closed");
    }
    if (candidate.candidate.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Remote ICE candidate string must not be empty");
    }

    const IceCandidate classified = (candidate.type == IceCandidateType::Unknown)
                                        ? classifyIceCandidate(candidate.candidate, candidate.mid)
                                        : candidate;

    if (impl_->config.connectionPolicy == ConnectionPolicy::LanDirectOnly &&
        classified.type != IceCandidateType::Host && classified.type != IceCandidateType::Unknown) {
        return {};
    }

    try {
        if (!classified.mid.empty()) {
            impl_->pc->addRemoteCandidate(rtc::Candidate(classified.candidate, classified.mid));
        } else {
            impl_->pc->addRemoteCandidate(rtc::Candidate(classified.candidate));
        }
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("addRemoteCandidate failed: ") + ex.what());
    }
}

core::Status PeerConnection::gatherLocalCandidates() {
    if (!impl_ || !impl_->pc) {
        return core::makeError(core::ErrorCode::InvalidState, "PeerConnection is closed");
    }
    try {
        impl_->pc->gatherLocalCandidates();
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("gatherLocalCandidates failed: ") + ex.what());
    }
}

core::Result<std::shared_ptr<DataChannel>>
PeerConnection::createDataChannel(const DataChannelConfig& config) {
    if (!impl_ || !impl_->pc) {
        return core::makeError(core::ErrorCode::InvalidState, "PeerConnection is closed");
    }
    if (config.label.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "DataChannel label must not be empty");
    }
    if (config.maxRetransmits.has_value() && config.maxPacketLifeTimeMs.has_value()) {
        return core::makeError(
            core::ErrorCode::InvalidArgument,
            "DataChannel cannot specify both maxRetransmits and maxPacketLifeTimeMs");
    }

    rtc::DataChannelInit init{};
    init.reliability.unordered = !config.ordered;
    if (config.maxRetransmits.has_value()) {
        init.reliability.maxRetransmits = *config.maxRetransmits;
    }
    if (config.maxPacketLifeTimeMs.has_value()) {
        init.reliability.maxPacketLifeTime = std::chrono::milliseconds(*config.maxPacketLifeTimeMs);
    }
    init.protocol = config.protocol;
    init.negotiated = config.negotiated;
    if (config.streamId.has_value()) {
        init.id = *config.streamId;
    }

    try {
        auto rtcDc = impl_->pc->createDataChannel(config.label, std::move(init));
        auto dcImpl = std::make_shared<DataChannel::Impl>(std::move(rtcDc));
        dcImpl->wireCallbacks(dcImpl);
        return std::make_shared<DataChannel>(std::move(dcImpl));
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("createDataChannel failed: ") + ex.what());
    }
}

core::Result<std::shared_ptr<MediaTrack>>
PeerConnection::addMediaTrack(const MediaTrackConfig& config) {
    if (!impl_ || !impl_->pc) {
        return core::makeError(core::ErrorCode::InvalidState, "PeerConnection is closed");
    }
    if (!isSrtpMediaSupported()) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "SRTP media transport is not enabled in libdatachannel");
    }
    if (config.mid.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "MediaTrack mid must not be empty");
    }

    try {
        const std::string codecUpper = toUpperAscii(config.codecName);
        if (config.isVideo) {
            rtc::Description::Video video(config.mid, toRtcDirection(config.direction));
            if (codecUpper == "H264") {
                video.addH264Codec(config.payloadType);
            } else if (codecUpper == "H265" || codecUpper == "HEVC") {
                video.addH265Codec(config.payloadType);
            } else if (codecUpper == "AV1") {
                video.addAV1Codec(config.payloadType);
            } else {
                video.addVideoCodec(config.payloadType, config.codecName);
            }
            if (config.ssrc != 0U) {
                video.addSSRC(config.ssrc, config.cname);
            }
            auto rtcTrack = impl_->pc->addTrack(std::move(video));
            auto trackImpl = std::make_shared<MediaTrack::Impl>(std::move(rtcTrack));
            trackImpl->wireCallbacks(trackImpl);
            return std::make_shared<MediaTrack>(std::move(trackImpl));
        }

        rtc::Description::Audio audio(config.mid, toRtcDirection(config.direction));
        if (codecUpper == "OPUS") {
            audio.addOpusCodec(config.payloadType);
        } else {
            audio.addAudioCodec(config.payloadType, config.codecName);
        }
        if (config.ssrc != 0U) {
            audio.addSSRC(config.ssrc, config.cname);
        }
        auto rtcTrack = impl_->pc->addTrack(std::move(audio));
        auto trackImpl = std::make_shared<MediaTrack::Impl>(std::move(rtcTrack));
        trackImpl->wireCallbacks(trackImpl);
        return std::make_shared<MediaTrack>(std::move(trackImpl));
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("addMediaTrack failed: ") + ex.what());
    }
}

void PeerConnection::onLocalDescription(LocalDescriptionCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onLocalDescCb = std::move(callback);
}

void PeerConnection::onLocalCandidate(LocalCandidateCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onLocalCandCb = std::move(callback);
}

void PeerConnection::onStateChange(StateChangeCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onStateCb = std::move(callback);
}

void PeerConnection::onIceStateChange(IceStateChangeCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onIceStateCb = std::move(callback);
}

void PeerConnection::onGatheringStateChange(GatheringStateChangeCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onGatheringCb = std::move(callback);
}

void PeerConnection::onDataChannel(DataChannelCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onDataChannelCb = std::move(callback);
}

void PeerConnection::onMediaTrack(MediaTrackCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onMediaTrackCb = std::move(callback);
}

PeerConnectionState PeerConnection::state() const noexcept {
    if (!impl_ || !impl_->pc) {
        return PeerConnectionState::Closed;
    }
    if (impl_->failedClosed.load(std::memory_order_acquire)) {
        return PeerConnectionState::Failed;
    }
    return fromRtcState(impl_->pc->state());
}

IceConnectionState PeerConnection::iceState() const noexcept {
    if (!impl_ || !impl_->pc) {
        return IceConnectionState::Closed;
    }
    return fromRtcIceState(impl_->pc->iceState());
}

IceGatheringState PeerConnection::gatheringState() const noexcept {
    if (!impl_ || !impl_->pc) {
        return IceGatheringState::New;
    }
    return fromRtcGatheringState(impl_->pc->gatheringState());
}

std::optional<SessionDescription> PeerConnection::localDescription() const {
    if (!impl_ || !impl_->pc) {
        return std::nullopt;
    }
    const auto d = impl_->pc->localDescription();
    if (!d.has_value()) {
        return std::nullopt;
    }
    return fromRtcDescription(*d);
}

std::optional<SessionDescription> PeerConnection::remoteDescription() const {
    if (!impl_ || !impl_->pc) {
        return std::nullopt;
    }
    const auto d = impl_->pc->remoteDescription();
    if (!d.has_value()) {
        return std::nullopt;
    }
    return fromRtcDescription(*d);
}

std::optional<CertificateFingerprint> PeerConnection::localFingerprint() const {
    const auto desc = localDescription();
    if (!desc.has_value()) {
        return std::nullopt;
    }
    return desc->fingerprint;
}

std::optional<CertificateFingerprint> PeerConnection::remoteFingerprint() const {
    if (!impl_ || !impl_->pc) {
        return std::nullopt;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->verifiedRemoteFingerprint.has_value()) {
            return impl_->verifiedRemoteFingerprint;
        }
    }
    try {
        const auto fp = impl_->pc->remoteFingerprint();
        if (isRtcFingerprintValid(fp)) {
            return fromRtcFingerprint(fp);
        }
    } catch (...) {
    }
    return std::nullopt;
}

std::optional<SelectedCandidatePair> PeerConnection::selectedCandidatePair() const {
    if (!impl_ || !impl_->pc) {
        return std::nullopt;
    }
    rtc::Candidate localCand;
    rtc::Candidate remoteCand;
    try {
        if (!impl_->pc->getSelectedCandidatePair(&localCand, &remoteCand)) {
            return std::nullopt;
        }
    } catch (...) {
        return std::nullopt;
    }
    SelectedCandidatePair pair{};
    pair.local = fromRtcCandidate(localCand);
    pair.remote = fromRtcCandidate(remoteCand);
    pair.isRelayed = (pair.local.type == IceCandidateType::Relayed ||
                      pair.remote.type == IceCandidateType::Relayed);
    const bool localDirect = (pair.local.type == IceCandidateType::Host ||
                              pair.local.type == IceCandidateType::PeerReflexive);
    const bool remoteDirect = (pair.remote.type == IceCandidateType::Host ||
                               pair.remote.type == IceCandidateType::PeerReflexive);
    pair.isDirectLan = !pair.isRelayed && localDirect && remoteDirect &&
                       (pair.local.isLanAddress || pair.remote.isLanAddress ||
                        (!pair.local.address.empty() && pair.local.address == pair.remote.address));
    return pair;
}

PeerConnectionStats PeerConnection::stats() const noexcept {
    PeerConnectionStats out{};
    if (!impl_ || !impl_->pc) {
        return out;
    }
    try {
        out.bytesSent = impl_->pc->bytesSent();
        out.bytesReceived = impl_->pc->bytesReceived();
        if (const auto rtt = impl_->pc->rtt(); rtt.has_value()) {
            out.rttMs = static_cast<std::uint32_t>(std::max<std::int64_t>(0, rtt->count()));
        }
    } catch (...) {
    }
    out.dtlsEncrypted = impl_->dtlsEncrypted.load(std::memory_order_acquire);
    out.srtpActive = impl_->srtpActive.load(std::memory_order_acquire);
    out.fingerprintVerified = impl_->fingerprintVerified.load(std::memory_order_acquire);
    return out;
}

void PeerConnection::close() noexcept {
    if (impl_) {
        impl_->closeAndDetach();
    }
}

void applyDeviceIdentity(PeerConnectionConfig& config, const security::DeviceIdentity& identity) {
    config.certificatePemFile = identity.dtlsCertificatePem();
    config.keyPemFile = std::string(identity.dtlsPrivateKeyPemForInMemoryUse());
}

bool pinRemoteDtlsFingerprint(PeerConnectionConfig& config, std::string_view expectedSha256) {
    const std::string normalized = security::normalizeSha256Fingerprint(expectedSha256);
    if (normalized.empty()) {
        return false;
    }
    config.expectedRemoteFingerprint = CertificateFingerprint{
        .algorithm = "sha-256",
        .value = normalized,
    };
    return true;
}

} // namespace remoteplay::network
