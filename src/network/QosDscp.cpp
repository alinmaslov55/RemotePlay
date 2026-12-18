#include "remoteplay/network/QosDscp.hpp"

#include "remoteplay/core/Logging.hpp"

#ifdef _WIN32
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <qos2.h>
// clang-format on
#else
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace remoteplay::network {

struct SocketQosTagging::Impl {
#ifdef _WIN32
    using FnQOSCreateHandle = BOOL(WINAPI*)(PQOS_VERSION, PHANDLE);
    using FnQOSCloseHandle = BOOL(WINAPI*)(HANDLE);
    using FnQOSAddSocketToFlow = BOOL(WINAPI*)(HANDLE, SOCKET, PSOCKADDR, QOS_TRAFFIC_TYPE, DWORD,
                                               PQOS_FLOWID);
    using FnQOSRemoveSocketFromFlow = BOOL(WINAPI*)(HANDLE, SOCKET, QOS_FLOWID, DWORD);
    using FnQOSSetFlow = BOOL(WINAPI*)(HANDLE, QOS_FLOWID, QOS_SET_FLOW, ULONG, PVOID, DWORD,
                                       LPOVERLAPPED);

    HMODULE qwaveDll{nullptr};
    HANDLE qosHandle{nullptr};
    SOCKET taggedSocket{INVALID_SOCKET};
    QOS_FLOWID flowId{0};

    FnQOSCreateHandle fnCreateHandle{nullptr};
    FnQOSCloseHandle fnCloseHandle{nullptr};
    FnQOSAddSocketToFlow fnAddSocketToFlow{nullptr};
    FnQOSRemoveSocketFromFlow fnRemoveSocketFromFlow{nullptr};
    FnQOSSetFlow fnSetFlow{nullptr};

    void ensureQwaveLoaded() noexcept {
        if (qwaveDll != nullptr) {
            return;
        }
        qwaveDll = LoadLibraryW(L"qwave.dll");
        if (qwaveDll == nullptr) {
            return;
        }
        fnCreateHandle =
            reinterpret_cast<FnQOSCreateHandle>(GetProcAddress(qwaveDll, "QOSCreateHandle"));
        fnCloseHandle =
            reinterpret_cast<FnQOSCloseHandle>(GetProcAddress(qwaveDll, "QOSCloseHandle"));
        fnAddSocketToFlow =
            reinterpret_cast<FnQOSAddSocketToFlow>(GetProcAddress(qwaveDll, "QOSAddSocketToFlow"));
        fnRemoveSocketFromFlow = reinterpret_cast<FnQOSRemoveSocketFromFlow>(
            GetProcAddress(qwaveDll, "QOSRemoveSocketFromFlow"));
        fnSetFlow = reinterpret_cast<FnQOSSetFlow>(GetProcAddress(qwaveDll, "QOSSetFlow"));
    }

    void cleanup() noexcept {
        if (qosHandle != nullptr) {
            if (flowId != 0 && taggedSocket != INVALID_SOCKET &&
                fnRemoveSocketFromFlow != nullptr) {
                fnRemoveSocketFromFlow(qosHandle, taggedSocket, flowId, 0U);
            }
            if (fnCloseHandle != nullptr) {
                fnCloseHandle(qosHandle);
            }
            qosHandle = nullptr;
        }
        flowId = 0;
        taggedSocket = INVALID_SOCKET;
        if (qwaveDll != nullptr) {
            FreeLibrary(qwaveDll);
            qwaveDll = nullptr;
        }
    }
#else
    void cleanup() noexcept {}
#endif

    ~Impl() {
        cleanup();
    }
};

SocketQosTagging::SocketQosTagging() : impl_(std::make_unique<Impl>()) {}
SocketQosTagging::~SocketQosTagging() = default;
SocketQosTagging::SocketQosTagging(SocketQosTagging&&) noexcept = default;
SocketQosTagging& SocketQosTagging::operator=(SocketQosTagging&&) noexcept = default;

core::Result<QosTaggingResult> SocketQosTagging::applyToSocket(std::uintptr_t nativeSocket,
                                                               bool isIpv6Socket,
                                                               TrafficClass trafficClass) {
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
    }
    QosTaggingResult result{};
    const std::uint8_t dscp = trafficClassToDscp(trafficClass);
    const int ipTos = trafficClassToIpTos(trafficClass);
    result.appliedDscp = dscp;

#ifdef _WIN32
    const auto sock = static_cast<SOCKET>(nativeSocket);
    if (sock == INVALID_SOCKET) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "SocketQosTagging received INVALID_SOCKET");
    }

    // 1) Try native Windows QoS2 (qwave.dll) for router/Wi-Fi WMM priority tagging.
    impl_->ensureQwaveLoaded();
    if (impl_->fnCreateHandle != nullptr && impl_->fnAddSocketToFlow != nullptr &&
        impl_->fnSetFlow != nullptr) {
        if (impl_->qosHandle == nullptr) {
            QOS_VERSION ver{1, 0};
            if (!impl_->fnCreateHandle(&ver, &impl_->qosHandle)) {
                impl_->qosHandle = nullptr;
            }
        }
        if (impl_->qosHandle != nullptr) {
            if (impl_->flowId != 0 && impl_->taggedSocket != INVALID_SOCKET &&
                impl_->fnRemoveSocketFromFlow != nullptr) {
                impl_->fnRemoveSocketFromFlow(impl_->qosHandle, impl_->taggedSocket, impl_->flowId,
                                              0U);
                impl_->flowId = 0;
            }

            const QOS_TRAFFIC_TYPE qType =
                (trafficClass == TrafficClass::AudioEf ||
                 trafficClass == TrafficClass::InputControlEf)
                    ? QOSTrafficTypeVoice
                    : (trafficClass == TrafficClass::VideoAf41 ? QOSTrafficTypeAudioVideo
                                                               : QOSTrafficTypeBestEffort);

            QOS_FLOWID newFlowId = 0;
            if (impl_->fnAddSocketToFlow(impl_->qosHandle, sock, nullptr, qType,
                                         QOS_NON_ADAPTIVE_FLOW, &newFlowId)) {
                DWORD dscpVal = dscp;
                impl_->fnSetFlow(impl_->qosHandle, newFlowId, QOSSetOutgoingDSCPValue,
                                 sizeof(dscpVal), &dscpVal, 0U, nullptr);
                impl_->flowId = newFlowId;
                impl_->taggedSocket = sock;
                result.qos2FlowActive = true;
            }
        }
    }

    // 2) Also apply IP_TOS / IPV6_TCLASS directly so LAN switches/NICs see DSCP even if QWAVE is
    // off.
    if (!isIpv6Socket) {
        if (setsockopt(sock, IPPROTO_IP, IP_TOS, reinterpret_cast<const char*>(&ipTos),
                       sizeof(ipTos)) == 0) {
            result.ipTosApplied = true;
        }
    } else {
#ifdef IPV6_TCLASS
        if (setsockopt(sock, IPPROTO_IPV6, IPV6_TCLASS, reinterpret_cast<const char*>(&ipTos),
                       sizeof(ipTos)) == 0) {
            result.ipTosApplied = true;
        }
#endif
    }
#else
    const int sock = static_cast<int>(nativeSocket);
    if (sock < 0) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "SocketQosTagging received invalid socket fd");
    }
    if (!isIpv6Socket) {
        if (setsockopt(sock, IPPROTO_IP, IP_TOS, &ipTos, sizeof(ipTos)) == 0) {
            result.ipTosApplied = true;
        }
    } else {
#ifdef IPV6_TCLASS
        if (setsockopt(sock, IPPROTO_IPV6, IPV6_TCLASS, &ipTos, sizeof(ipTos)) == 0) {
            result.ipTosApplied = true;
        }
#endif
    }
#endif

    RP_LOG_DEBUG(core::LogCategory::Network, "Applied socket QoS (dscp={}, qos2={}, ipTos={})",
                 static_cast<int>(dscp), result.qos2FlowActive, result.ipTosApplied);
    return result;
}

void SocketQosTagging::release() noexcept {
    if (impl_) {
        impl_->cleanup();
    }
}

} // namespace remoteplay::network
