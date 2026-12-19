#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"

#include "remoteplay/protocol/RtpMediaHeader.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <string>

namespace remoteplay::protocol {

namespace {

constexpr std::uint16_t kDnsTypeA = 1U;
constexpr std::uint16_t kDnsTypePtr = 12U;
constexpr std::uint16_t kDnsTypeTxt = 16U;
constexpr std::uint16_t kDnsTypeSrv = 33U;
constexpr std::uint16_t kDnsClassIn = 1U;
constexpr std::uint16_t kDnsClassInFlush = 0x8001U;
constexpr std::size_t kDnsHeaderBytes = 12U;
constexpr std::size_t kMaxDeviceNameBytes = 64U;
constexpr std::size_t kMaxFingerprintBytes = 128U;

[[nodiscard]] bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

/// Encodes a dot-separated DNS name (e.g. "_remoteplay._udp.local") into wire labels + NUL.
[[nodiscard]] bool writeDnsName(std::span<std::byte> out, std::size_t& pos,
                                std::string_view fqdn) noexcept {
    std::size_t start = 0U;
    while (start < fqdn.size()) {
        std::size_t dot = fqdn.find('.', start);
        if (dot == std::string_view::npos) {
            dot = fqdn.size();
        }
        const std::size_t labelLen = dot - start;
        if (labelLen == 0U || labelLen > 63U) {
            return false;
        }
        if (pos + 1U + labelLen >= out.size()) {
            return false;
        }
        out[pos++] = static_cast<std::byte>(labelLen);
        std::memcpy(out.data() + pos, fqdn.data() + start, labelLen);
        pos += labelLen;
        start = dot + 1U;
    }
    if (pos >= out.size()) {
        return false;
    }
    out[pos++] = std::byte{0};
    return true;
}

/// Bounds-checked & compression-loop-safe RFC 1035 DNS name reader.
[[nodiscard]] bool readDnsName(std::span<const std::byte> pkt, std::size_t& pos,
                               std::string& outName) {
    outName.clear();
    if (pos >= pkt.size()) {
        return false;
    }

    std::size_t cursor = pos;
    std::size_t endAfterFirstJump = 0U;
    bool jumped = false;
    std::uint32_t jumps = 0U;
    constexpr std::uint32_t kMaxCompressionJumps = 16U;

    while (cursor < pkt.size()) {
        const auto len = static_cast<std::uint8_t>(pkt[cursor]);
        if (len == 0U) {
            ++cursor;
            if (!jumped) {
                pos = cursor;
            } else {
                pos = endAfterFirstJump;
            }
            return true;
        }

        if ((len & 0xC0U) == 0xC0U) {
            if (cursor + 1U >= pkt.size()) {
                return false;
            }
            const std::size_t ptr = ((static_cast<std::size_t>(len & 0x3FU) << 8U) |
                                     static_cast<std::size_t>(pkt[cursor + 1U]));
            if (ptr >= pkt.size() || ++jumps > kMaxCompressionJumps) {
                return false;
            }
            if (!jumped) {
                endAfterFirstJump = cursor + 2U;
                jumped = true;
            }
            cursor = ptr;
            continue;
        }

        if ((len & 0xC0U) != 0U) {
            return false; // Reserved label bits
        }

        ++cursor;
        if (cursor + len > pkt.size() || outName.size() + len + 1U > 255U) {
            return false;
        }
        if (!outName.empty()) {
            outName.push_back('.');
        }
        outName.append(reinterpret_cast<const char*>(pkt.data() + cursor), len);
        cursor += len;
    }
    return false;
}

[[nodiscard]] bool writeTxtEntry(std::span<std::byte> out, std::size_t& pos, std::string_view key,
                                 std::string_view value) noexcept {
    const std::size_t total = key.size() + 1U + value.size();
    if (total > 255U || pos + 1U + total > out.size()) {
        return false;
    }
    out[pos++] = static_cast<std::byte>(total);
    std::memcpy(out.data() + pos, key.data(), key.size());
    pos += key.size();
    out[pos++] = static_cast<std::byte>('=');
    if (!value.empty()) {
        std::memcpy(out.data() + pos, value.data(), value.size());
        pos += value.size();
    }
    return true;
}

[[nodiscard]] std::string formatHexU32(std::uint32_t v) {
    char buf[16]{};
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v, 16);
    if (ec != std::errc{}) {
        return "0";
    }
    return std::string(buf, ptr);
}

[[nodiscard]] std::string makeSafeInstancePrefix(const core::DeviceId& id) {
    const std::string hex = id.toHex();
    return "rp-" + hex.substr(0U, std::min<std::size_t>(16U, hex.size()));
}

} // namespace

std::size_t buildMdnsPtrQuery(std::span<std::byte> out) noexcept {
    if (out.size() < kDnsHeaderBytes + kMdnsServiceType.size() + 8U) {
        return 0U;
    }
    std::memset(out.data(), 0, kDnsHeaderBytes);
    writeBe16(out.data() + 4U, 1U); // QDCOUNT = 1

    std::size_t pos = kDnsHeaderBytes;
    if (!writeDnsName(out, pos, kMdnsServiceType)) {
        return 0U;
    }
    if (pos + 4U > out.size()) {
        return 0U;
    }
    writeBe16(out.data() + pos, kDnsTypePtr);
    writeBe16(out.data() + pos + 2U, kDnsClassIn);
    pos += 4U;
    return pos;
}

bool isMdnsQueryForRemotePlay(std::span<const std::byte> packet) noexcept {
    if (packet.size() < kDnsHeaderBytes) {
        return false;
    }
    const std::uint16_t flags = readBe16(packet.data() + 2U);
    if ((flags & 0x8000U) != 0U) {
        return false; // Response, not a query
    }
    const std::uint16_t qdCount = readBe16(packet.data() + 4U);
    std::size_t pos = kDnsHeaderBytes;
    std::string qname;
    for (std::uint16_t q = 0U; q < qdCount; ++q) {
        if (!readDnsName(packet, pos, qname) || pos + 4U > packet.size()) {
            return false;
        }
        const std::uint16_t qtype = readBe16(packet.data() + pos);
        pos += 4U;
        if ((qtype == kDnsTypePtr || qtype == 255U /* ANY */) &&
            equalsIgnoreCaseAscii(qname, kMdnsServiceType)) {
            return true;
        }
    }
    return false;
}

std::size_t buildMdnsServiceAnnouncement(std::span<std::byte> out, const LanHostAnnouncement& info,
                                         std::uint32_t ttlSeconds) noexcept {
    if (out.size() < 512U || info.deviceId.isZero() || info.signalingPort == 0U) {
        return 0U;
    }

    const std::uint32_t effectiveTtl = info.goodbye ? 0U : ttlSeconds;
    const std::string prefix = makeSafeInstancePrefix(info.deviceId);
    const std::string instanceFqdn = prefix + "." + std::string(kMdnsServiceType);
    const std::string hostTargetFqdn = prefix + ".local";
    const bool includeA = (info.advertisedIpv4[0] | info.advertisedIpv4[1] |
                           info.advertisedIpv4[2] | info.advertisedIpv4[3]) != 0U;

    std::memset(out.data(), 0, kDnsHeaderBytes);
    writeBe16(out.data() + 2U, 0x8400U);                                        // QR=1 | AA=1
    writeBe16(out.data() + 6U, static_cast<std::uint16_t>(includeA ? 4U : 3U)); // ANCOUNT

    std::size_t pos = kDnsHeaderBytes;

    // 1) PTR record: _remoteplay._udp.local -> <instanceFqdn>
    if (!writeDnsName(out, pos, kMdnsServiceType) || pos + 10U > out.size()) {
        return 0U;
    }
    writeBe16(out.data() + pos + 0U, kDnsTypePtr);
    writeBe16(out.data() + pos + 2U, kDnsClassIn);
    writeBe32(out.data() + pos + 4U, effectiveTtl);
    const std::size_t ptrRdLenPos = pos + 8U;
    pos += 10U;
    const std::size_t ptrStart = pos;
    if (!writeDnsName(out, pos, instanceFqdn)) {
        return 0U;
    }
    writeBe16(out.data() + ptrRdLenPos, static_cast<std::uint16_t>(pos - ptrStart));

    // 2) SRV record: <instanceFqdn> -> priority=0, weight=0, port, target=<hostTargetFqdn>
    if (!writeDnsName(out, pos, instanceFqdn) || pos + 16U > out.size()) {
        return 0U;
    }
    writeBe16(out.data() + pos + 0U, kDnsTypeSrv);
    writeBe16(out.data() + pos + 2U, kDnsClassInFlush);
    writeBe32(out.data() + pos + 4U, effectiveTtl);
    const std::size_t srvRdLenPos = pos + 8U;
    pos += 10U;
    const std::size_t srvStart = pos;
    writeBe16(out.data() + pos + 0U, 0U); // priority
    writeBe16(out.data() + pos + 2U, 0U); // weight
    writeBe16(out.data() + pos + 4U, info.signalingPort);
    pos += 6U;
    if (!writeDnsName(out, pos, hostTargetFqdn)) {
        return 0U;
    }
    writeBe16(out.data() + srvRdLenPos, static_cast<std::uint16_t>(pos - srvStart));

    // 3) TXT record: ver, id, name, caps, fp
    if (!writeDnsName(out, pos, instanceFqdn) || pos + 10U > out.size()) {
        return 0U;
    }
    writeBe16(out.data() + pos + 0U, kDnsTypeTxt);
    writeBe16(out.data() + pos + 2U, kDnsClassInFlush);
    writeBe32(out.data() + pos + 4U, effectiveTtl);
    const std::size_t txtRdLenPos = pos + 8U;
    pos += 10U;
    const std::size_t txtStart = pos;

    const std::string idHex = info.deviceId.toHex();
    const std::string_view trimmedName =
        std::string_view(info.deviceName).substr(0U, kMaxDeviceNameBytes);
    const std::string capsHex = formatHexU32(info.capabilityFlags);
    const std::string_view trimmedFp =
        std::string_view(info.tlsFingerprintSha256).substr(0U, kMaxFingerprintBytes);

    if (!writeTxtEntry(out, pos, "ver", "1") || !writeTxtEntry(out, pos, "id", idHex) ||
        !writeTxtEntry(out, pos, "name", trimmedName) ||
        !writeTxtEntry(out, pos, "caps", capsHex) ||
        (!trimmedFp.empty() && !writeTxtEntry(out, pos, "fp", trimmedFp))) {
        return 0U;
    }
    writeBe16(out.data() + txtRdLenPos, static_cast<std::uint16_t>(pos - txtStart));

    // 4) Optional A record: <hostTargetFqdn> -> IPv4
    if (includeA) {
        if (!writeDnsName(out, pos, hostTargetFqdn) || pos + 14U > out.size()) {
            return 0U;
        }
        writeBe16(out.data() + pos + 0U, kDnsTypeA);
        writeBe16(out.data() + pos + 2U, kDnsClassInFlush);
        writeBe32(out.data() + pos + 4U, effectiveTtl);
        writeBe16(out.data() + pos + 8U, 4U);
        pos += 10U;
        std::memcpy(out.data() + pos, info.advertisedIpv4.data(), 4U);
        pos += 4U;
    }

    return pos;
}

bool parseMdnsServiceAnnouncement(std::span<const std::byte> packet, LanHostAnnouncement& out) {
    if (packet.size() < kDnsHeaderBytes) {
        return false;
    }
    const std::uint16_t flags = readBe16(packet.data() + 2U);
    if ((flags & 0x8000U) == 0U) {
        return false; // Query, not a response
    }

    const std::uint16_t qdCount = readBe16(packet.data() + 4U);
    const std::uint16_t anCount = readBe16(packet.data() + 6U);
    const std::uint16_t nsCount = readBe16(packet.data() + 8U);
    const std::uint16_t arCount = readBe16(packet.data() + 10U);
    const std::uint32_t totalRr = static_cast<std::uint32_t>(anCount) + nsCount + arCount;
    if (totalRr == 0U || totalRr > 64U) {
        return false;
    }

    std::size_t pos = kDnsHeaderBytes;
    std::string skipName;
    for (std::uint16_t q = 0U; q < qdCount; ++q) {
        if (!readDnsName(packet, pos, skipName) || pos + 4U > packet.size()) {
            return false;
        }
        pos += 4U;
    }

    out = {};
    bool matchedService = false;
    bool gotSrv = false;
    bool gotDeviceId = false;
    bool sawZeroTtl = false;
    std::string matchedInstance;
    std::string matchedTarget;

    std::string rrName;
    for (std::uint32_t r = 0U; r < totalRr; ++r) {
        if (!readDnsName(packet, pos, rrName) || pos + 10U > packet.size()) {
            return false;
        }
        const std::uint16_t rrType = readBe16(packet.data() + pos + 0U);
        const std::uint32_t rrTtl = readBe32(packet.data() + pos + 4U);
        const std::uint16_t rdLen = readBe16(packet.data() + pos + 8U);
        pos += 10U;
        if (pos + rdLen > packet.size()) {
            return false;
        }
        const std::size_t rdEnd = pos + rdLen;

        if (rrType == kDnsTypePtr && equalsIgnoreCaseAscii(rrName, kMdnsServiceType)) {
            std::size_t ptrPos = pos;
            if (readDnsName(packet, ptrPos, matchedInstance)) {
                matchedService = true;
                if (rrTtl == 0U) {
                    sawZeroTtl = true;
                }
            }
        } else if (rrType == kDnsTypeSrv &&
                   (matchedInstance.empty() || equalsIgnoreCaseAscii(rrName, matchedInstance)) &&
                   rdLen >= 7U) {
            out.signalingPort = readBe16(packet.data() + pos + 4U);
            std::size_t tgtPos = pos + 6U;
            if (readDnsName(packet, tgtPos, matchedTarget)) {
                gotSrv = true;
                if (rrTtl == 0U) {
                    sawZeroTtl = true;
                }
            }
        } else if (rrType == kDnsTypeTxt &&
                   (matchedInstance.empty() || equalsIgnoreCaseAscii(rrName, matchedInstance))) {
            std::size_t tPos = pos;
            while (tPos < rdEnd) {
                const auto entryLen = static_cast<std::uint8_t>(packet[tPos++]);
                if (tPos + entryLen > rdEnd) {
                    return false;
                }
                const std::string_view kv(reinterpret_cast<const char*>(packet.data() + tPos),
                                          entryLen);
                tPos += entryLen;
                const auto eq = kv.find('=');
                if (eq == std::string_view::npos) {
                    continue;
                }
                const std::string_view key = kv.substr(0U, eq);
                const std::string_view val = kv.substr(eq + 1U);
                if (key == "id") {
                    if (auto idRes = core::DeviceId::fromHex(val); idRes.has_value()) {
                        out.deviceId = *idRes;
                        gotDeviceId = true;
                    }
                } else if (key == "name") {
                    out.deviceName = std::string(val.substr(0U, kMaxDeviceNameBytes));
                } else if (key == "caps") {
                    std::uint32_t caps = 0U;
                    const auto [pEnd, ec] =
                        std::from_chars(val.data(), val.data() + val.size(), caps, 16);
                    if (ec == std::errc{}) {
                        out.capabilityFlags = caps;
                    }
                } else if (key == "fp") {
                    out.tlsFingerprintSha256 = std::string(val.substr(0U, kMaxFingerprintBytes));
                }
            }
            if (rrTtl == 0U) {
                sawZeroTtl = true;
            }
        } else if (rrType == kDnsTypeA && rdLen == 4U &&
                   (matchedTarget.empty() || equalsIgnoreCaseAscii(rrName, matchedTarget))) {
            std::memcpy(out.advertisedIpv4.data(), packet.data() + pos, 4U);
        }

        pos = rdEnd;
    }

    out.goodbye = sawZeroTtl;
    return matchedService && gotSrv && gotDeviceId && out.signalingPort != 0U;
}

std::size_t serializeLanProbe(std::span<std::byte> out,
                              const core::DeviceId& requesterId) noexcept {
    constexpr std::size_t kProbeBytes = 10U + core::DeviceId::kSize;
    if (out.size() < kProbeBytes) {
        return 0U;
    }
    writeLe32(out.data() + 0U, kLanBeaconMagic);
    out[4] = static_cast<std::byte>(kLanBeaconVersion);
    out[5] = static_cast<std::byte>(LanBeaconType::Probe);
    writeLe16(out.data() + 6U, 0U);
    writeLe16(out.data() + 8U, static_cast<std::uint16_t>(core::DeviceId::kSize));
    std::memcpy(out.data() + 10U, requesterId.bytes().data(), core::DeviceId::kSize);
    return kProbeBytes;
}

std::size_t serializeLanAnnouncement(std::span<std::byte> out,
                                     const LanHostAnnouncement& info) noexcept {
    const std::size_t nameLen = std::min(info.deviceName.size(), kMaxDeviceNameBytes);
    const std::size_t fpLen = std::min(info.tlsFingerprintSha256.size(), kMaxFingerprintBytes);
    const std::size_t payloadLen = core::DeviceId::kSize + 2U + 4U + 4U + 1U + nameLen + 1U + fpLen;
    const std::size_t totalBytes = 10U + payloadLen;
    if (out.size() < totalBytes || info.deviceId.isZero()) {
        return 0U;
    }

    writeLe32(out.data() + 0U, kLanBeaconMagic);
    out[4] = static_cast<std::byte>(kLanBeaconVersion);
    out[5] =
        static_cast<std::byte>(info.goodbye ? LanBeaconType::Goodbye : LanBeaconType::Announce);
    writeLe16(out.data() + 6U, 0U);
    writeLe16(out.data() + 8U, static_cast<std::uint16_t>(payloadLen));

    std::size_t pos = 10U;
    std::memcpy(out.data() + pos, info.deviceId.bytes().data(), core::DeviceId::kSize);
    pos += core::DeviceId::kSize;
    writeLe16(out.data() + pos, info.signalingPort);
    pos += 2U;
    writeLe32(out.data() + pos, info.capabilityFlags);
    pos += 4U;
    std::memcpy(out.data() + pos, info.advertisedIpv4.data(), 4U);
    pos += 4U;
    out[pos++] = static_cast<std::byte>(nameLen);
    if (nameLen > 0U) {
        std::memcpy(out.data() + pos, info.deviceName.data(), nameLen);
        pos += nameLen;
    }
    out[pos++] = static_cast<std::byte>(fpLen);
    if (fpLen > 0U) {
        std::memcpy(out.data() + pos, info.tlsFingerprintSha256.data(), fpLen);
        pos += fpLen;
    }
    return totalBytes;
}

bool parseLanBeacon(std::span<const std::byte> packet, LanBeaconType& outType,
                    LanHostAnnouncement& outInfo) {
    if (packet.size() < 10U) {
        return false;
    }
    if (readLe32(packet.data() + 0U) != kLanBeaconMagic ||
        static_cast<std::uint8_t>(packet[4]) != kLanBeaconVersion) {
        return false;
    }
    const auto rawType = static_cast<std::uint8_t>(packet[5]);
    if (rawType < static_cast<std::uint8_t>(LanBeaconType::Probe) ||
        rawType > static_cast<std::uint8_t>(LanBeaconType::Goodbye)) {
        return false;
    }
    const std::uint16_t payloadLen = readLe16(packet.data() + 8U);
    if (packet.size() < 10U + payloadLen) {
        return false;
    }

    outType = static_cast<LanBeaconType>(rawType);
    outInfo = {};

    if (outType == LanBeaconType::Probe) {
        if (payloadLen < core::DeviceId::kSize) {
            return false;
        }
        std::array<std::uint8_t, core::DeviceId::kSize> bytes{};
        std::memcpy(bytes.data(), packet.data() + 10U, core::DeviceId::kSize);
        outInfo.deviceId = core::DeviceId(bytes);
        return true;
    }

    constexpr std::size_t kMinAnnouncePayload = core::DeviceId::kSize + 2U + 4U + 4U + 2U;
    if (payloadLen < kMinAnnouncePayload) {
        return false;
    }

    std::size_t pos = 10U;
    const std::size_t end = 10U + payloadLen;
    std::array<std::uint8_t, core::DeviceId::kSize> idBytes{};
    std::memcpy(idBytes.data(), packet.data() + pos, core::DeviceId::kSize);
    outInfo.deviceId = core::DeviceId(idBytes);
    pos += core::DeviceId::kSize;

    outInfo.signalingPort = readLe16(packet.data() + pos);
    pos += 2U;
    outInfo.capabilityFlags = readLe32(packet.data() + pos);
    pos += 4U;
    std::memcpy(outInfo.advertisedIpv4.data(), packet.data() + pos, 4U);
    pos += 4U;

    const auto nameLen = static_cast<std::uint8_t>(packet[pos++]);
    if (nameLen > kMaxDeviceNameBytes || pos + nameLen + 1U > end) {
        return false;
    }
    outInfo.deviceName.assign(reinterpret_cast<const char*>(packet.data() + pos), nameLen);
    pos += nameLen;

    const auto fpLen = static_cast<std::uint8_t>(packet[pos++]);
    if (fpLen > kMaxFingerprintBytes || pos + fpLen > end) {
        return false;
    }
    outInfo.tlsFingerprintSha256.assign(reinterpret_cast<const char*>(packet.data() + pos), fpLen);
    outInfo.goodbye = (outType == LanBeaconType::Goodbye);
    return !outInfo.deviceId.isZero();
}

} // namespace remoteplay::protocol
