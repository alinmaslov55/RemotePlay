#include "remoteplay/network/RtpMediaTransport.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/MemoryPool.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace remoteplay::network {

namespace {

constexpr std::size_t kHistoryCapacity = 4096U;
constexpr std::size_t kHistoryMask = kHistoryCapacity - 1U;
constexpr std::size_t kActiveFrameSlots = 3U;

[[nodiscard]] bool isSeqNewer(std::uint16_t a, std::uint16_t b) noexcept {
    return static_cast<std::int16_t>(a - b) > 0;
}

[[nodiscard]] bool isFrameNewer(std::uint32_t a, std::uint32_t b) noexcept {
    return static_cast<std::int32_t>(a - b) > 0;
}

} // namespace

// ---------------------------------------------------------------------------
// MediaTransportSender
// ---------------------------------------------------------------------------
struct MediaTransportSender::Impl {
    struct HistorySlot {
        std::uint16_t seq{0};
        std::uint32_t frameId{0};
        std::int64_t sentTimeUs{0};
        core::SharedPooledBuffer packet{};
        bool valid{false};
    };

    MediaTransportSenderConfig config{};
    PacketSink sink{};
    std::unique_ptr<core::FixedBlockPool> pool{};
    PacketPacer pacer{};
    DelayGradientBwe bwe{};

    std::size_t maxPayloadPerShard{protocol::kMaxShardPayloadBytes};
    std::uint16_t nextVideoSeq{1U};
    std::uint16_t nextAudioSeq{1U};
    std::uint32_t nextVideoFrameId{1U};
    std::uint32_t nextAudioFrameId{1U};
    std::atomic<std::int64_t> epochBaseUs{std::numeric_limits<std::int64_t>::min()};

    [[nodiscard]] std::uint32_t toRelativeRtpTimestamp(std::int64_t captureTsUs,
                                                       std::int64_t clockHz) noexcept {
        constexpr std::int64_t kUnset = std::numeric_limits<std::int64_t>::min();
        std::int64_t base = epochBaseUs.load(std::memory_order_acquire);
        if (base == kUnset) {
            const std::int64_t candidate = captureTsUs - 1'000'000LL;
            std::int64_t expected = kUnset;
            if (epochBaseUs.compare_exchange_strong(expected, candidate,
                                                    std::memory_order_acq_rel)) {
                base = candidate;
            } else {
                base = expected;
            }
        }
        const std::int64_t relUs = std::max<std::int64_t>(0, captureTsUs - base);
        return static_cast<std::uint32_t>((relUs * clockHz) / 1000LL);
    }

    // Pre-allocated zero-alloc scratch storage for Cauchy RS encoding
    std::array<std::byte, protocol::kMaxShardPayloadBytes> paddedTailScratch{};
    std::array<std::span<const std::byte>, protocol::kMaxFecDataShards> dataViews{};
    std::array<std::span<std::byte>, protocol::kMaxFecParityShards> parityViews{};
    std::array<core::PooledBuffer, protocol::kMaxFecParityShards> parityBufs{};

    std::mutex historyMutex{};
    std::array<HistorySlot, kHistoryCapacity> nackHistory{};

    std::mutex cbMutex{};
    RpiCallback rpiCb{};
    PliCallback pliCb{};

    std::atomic<double> lossOverride{-1.0};
    std::atomic<bool> initialized{false};

    std::atomic<std::uint64_t> videoFramesSent{0};
    std::atomic<std::uint64_t> audioFramesSent{0};
    std::atomic<std::uint64_t> dataPacketsSent{0};
    std::atomic<std::uint64_t> fecParityPacketsSent{0};
    std::atomic<std::uint64_t> nackRetransmitsSent{0};
    std::atomic<std::uint64_t> nackExpiredSuppressed{0};
    std::atomic<std::uint64_t> rpiRequestsReceived{0};
    std::atomic<std::uint64_t> pliRequestsReceived{0};
    std::atomic<std::int64_t> totalPacketizeUs{0};

    void recordHistory(std::uint16_t seq, std::uint32_t frameId, std::int64_t sentUs,
                       const core::SharedPooledBuffer& buf) noexcept {
        std::lock_guard<std::mutex> lock(historyMutex);
        auto& slot = nackHistory[seq & kHistoryMask];
        slot.seq = seq;
        slot.frameId = frameId;
        slot.sentTimeUs = sentUs;
        slot.packet = buf;
        slot.valid = true;
    }

    void retransmitSequenceIfFresh(std::uint16_t origSeq, std::int64_t nowUs) noexcept {
        core::SharedPooledBuffer origBuf{};
        std::int64_t origSentUs = 0;
        {
            std::lock_guard<std::mutex> lock(historyMutex);
            const auto& slot = nackHistory[origSeq & kHistoryMask];
            if (!slot.valid || slot.seq != origSeq || !slot.packet.valid()) {
                return;
            }
            origSentUs = slot.sentTimeUs;
            origBuf = slot.packet;
        }

        if ((nowUs - origSentUs) > config.maxNackDeadlineUs) {
            nackExpiredSuppressed.fetch_add(1U, std::memory_order_relaxed);
            return;
        }

        // Re-stamp a fresh monotonic RTP sequence number so RFC 3711 SRTP (libsrtp)
        // never rejects the retransmission with srtp_err_status_replay_fail.
        core::PooledBuffer rtxBuf = pool->acquire();
        if (!rtxBuf.valid() || origBuf.size() > rtxBuf.capacity()) {
            return;
        }
        std::memcpy(rtxBuf.data(), origBuf.view().data(), origBuf.size());
        rtxBuf.setSize(origBuf.size());

        const std::uint16_t freshSeq = nextVideoSeq++;
        protocol::writeBe16(rtxBuf.data() + 2U, freshSeq);
        // Set kMediaFlagRetransmit on MediaFrameSubheader::flags (byte 12 + 13 = 25)
        rtxBuf.data()[protocol::kRtpHeaderBytes + 13U] = static_cast<std::byte>(
            static_cast<std::uint8_t>(rtxBuf.data()[protocol::kRtpHeaderBytes + 13U]) |
            protocol::kMediaFlagRetransmit);

        if (pacer.enqueueHighPriority(rtxBuf.intoShared(), TrafficClass::InputControlEf)) {
            nackRetransmitsSent.fetch_add(1U, std::memory_order_relaxed);
        }
    }
};

MediaTransportSender::MediaTransportSender() : impl_(std::make_unique<Impl>()) {}

MediaTransportSender::~MediaTransportSender() {
    shutdown();
}

core::Status MediaTransportSender::initialize(const MediaTransportSenderConfig& config,
                                              PacketSink sink) {
    shutdown();

    if (!sink) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "MediaTransportSender requires a valid PacketSink");
    }
    if (config.mtuBytes <= protocol::kMediaPacketHeaderBytes + 16U || config.mtuBytes > 1456U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "MediaTransportSender MTU must be within [45..1456] bytes");
    }

    impl_->config = config;
    impl_->sink = std::move(sink);
    impl_->maxPayloadPerShard = std::min<std::size_t>(
        config.mtuBytes - protocol::kMediaPacketHeaderBytes, protocol::kMaxShardPayloadBytes);
    impl_->pool =
        std::make_unique<core::FixedBlockPool>(config.mtuBytes + 32U, config.poolPacketBlocks);
    impl_->bwe = DelayGradientBwe(config.bwe);
    impl_->nextVideoSeq = 1U;
    impl_->nextAudioSeq = 1U;
    impl_->nextVideoFrameId = 1U;
    impl_->nextAudioFrameId = 1U;
    impl_->epochBaseUs.store(std::numeric_limits<std::int64_t>::min(), std::memory_order_release);
    impl_->lossOverride.store(-1.0, std::memory_order_relaxed);

    auto pacerStatus = impl_->pacer.start(config.pacer, impl_->sink);
    if (!pacerStatus.has_value()) {
        shutdown();
        return pacerStatus;
    }

    impl_->initialized.store(true, std::memory_order_release);
    return {};
}

void MediaTransportSender::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    impl_->initialized.store(false, std::memory_order_release);
    impl_->pacer.stop();
    {
        std::lock_guard<std::mutex> lock(impl_->historyMutex);
        for (auto& slot : impl_->nackHistory) {
            slot = {};
        }
    }
    for (auto& b : impl_->parityBufs) {
        b.reset();
    }
    impl_->pool.reset();
    impl_->sink = nullptr;
}

void MediaTransportSender::onRpiRequested(RpiCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->rpiCb = std::move(callback);
}

void MediaTransportSender::onPliRequested(PliCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->pliCb = std::move(callback);
}

core::Status MediaTransportSender::sendVideoFrame(const core::EncodedVideoPacket& frame) {
    if (!impl_ || !impl_->initialized.load(std::memory_order_acquire)) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "MediaTransportSender is not initialized");
    }
    if (frame.payload.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "EncodedVideoPacket payload must not be empty");
    }

    const std::int64_t tStartUs = core::nowUs();
    const std::size_t payloadSize = frame.payload.size();
    const std::size_t shardCap = impl_->maxPayloadPerShard;
    const std::uint32_t totalDataShards =
        static_cast<std::uint32_t>((payloadSize + shardCap - 1U) / shardCap);
    const std::uint8_t maxK = std::clamp<std::uint8_t>(impl_->config.fec.maxDataShardsPerBlock, 1U,
                                                       protocol::kMaxFecDataShards);
    const std::uint32_t totalBlocks = (totalDataShards + maxK - 1U) / maxK;
    if (totalBlocks > 65535U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Video frame exceeds maximum FEC block count");
    }

    const std::uint32_t frameId = (frame.frameIndex > 0U)
                                      ? static_cast<std::uint32_t>(frame.frameIndex)
                                      : impl_->nextVideoFrameId++;
    const std::int64_t srcTsUs =
        (frame.captureTimestampUs > 0 ? frame.captureTimestampUs : tStartUs);
    const std::uint32_t rtpTs = impl_->toRelativeRtpTimestamp(srcTsUs, 90LL);

    const double overrideLoss = impl_->lossOverride.load(std::memory_order_acquire);
    const double observedLoss =
        (overrideLoss >= 0.0) ? overrideLoss : impl_->bwe.estimate().smoothedLossRate;

    // Precompute total packets across all FEC blocks for even pacer spread
    std::uint32_t totalPacketsInFrame = 0U;
    for (std::uint32_t b = 0U; b < totalBlocks; ++b) {
        const std::uint32_t remaining = totalDataShards - b * maxK;
        const auto k = static_cast<std::uint8_t>(std::min<std::uint32_t>(remaining, maxK));
        const auto plan =
            protocol::computeAdaptiveFecPlan(k, observedLoss, frame.isIdr, impl_->config.fec);
        totalPacketsInFrame += static_cast<std::uint32_t>(plan.dataShards) + plan.parityShards;
    }

    // Pre-flight pool headroom check: never enqueue a truncated partial frame into the pacer
    // when an earlier multi-MiB lossless burst is still draining.
    if (impl_->pool->availableBlocks() < totalPacketsInFrame) {
        return core::makeError(core::ErrorCode::OutOfMemory,
                               "MediaTransportSender packet pool busy (backpressure drop)");
    }

    std::uint32_t packetIndexInFrame = 0U;
    const std::byte* srcBase = frame.payload.data();
    std::size_t bytesOffset = 0U;

    for (std::uint32_t b = 0U; b < totalBlocks; ++b) {
        const std::uint32_t remaining = totalDataShards - b * maxK;
        const auto k = static_cast<std::uint8_t>(std::min<std::uint32_t>(remaining, maxK));
        const auto plan =
            protocol::computeAdaptiveFecPlan(k, observedLoss, frame.isIdr, impl_->config.fec);
        const std::uint8_t m = plan.parityShards;

        // Determine uniform shardLen for Cauchy RS within this block:
        // If k > 1, shards 0..k-2 are full shardCap; if k == 1, shardLen is exact shard 0 size.
        const std::size_t firstShardLen = std::min(shardCap, payloadSize - bytesOffset);
        const std::size_t blockShardLen = (k == 1U) ? firstShardLen : shardCap;
        std::uint16_t lastDataShardLen = static_cast<std::uint16_t>(firstShardLen);

        // 1) Build & enqueue K data shards (zero heap allocations via FixedBlockPool)
        for (std::uint8_t s = 0U; s < k; ++s) {
            const std::size_t thisLen = std::min(shardCap, payloadSize - bytesOffset);
            const std::byte* shardSrc = srcBase + bytesOffset;
            bytesOffset += thisLen;
            if (s + 1U == k) {
                lastDataShardLen = static_cast<std::uint16_t>(thisLen);
            }

            // Prepare RS input view (zero-padding final short shard in scratch buffer if needed)
            if (m > 0U) {
                if (thisLen == blockShardLen) {
                    impl_->dataViews[s] = std::span<const std::byte>(shardSrc, blockShardLen);
                } else {
                    std::memcpy(impl_->paddedTailScratch.data(), shardSrc, thisLen);
                    std::memset(impl_->paddedTailScratch.data() + thisLen, 0,
                                blockShardLen - thisLen);
                    impl_->dataViews[s] =
                        std::span<const std::byte>(impl_->paddedTailScratch.data(), blockShardLen);
                }
            }

            core::PooledBuffer pktBuf = impl_->pool->acquire();
            if (!pktBuf.valid()) {
                return core::makeError(core::ErrorCode::OutOfMemory,
                                       "MediaTransportSender packet pool exhausted");
            }

            const std::uint16_t seq = impl_->nextVideoSeq++;
            const bool isLastPacketOfFrame = (b + 1U == totalBlocks) && (s + 1U == k) && (m == 0U);
            std::uint8_t flags = frame.isIdr ? protocol::kMediaFlagIdr : 0U;
            if (isLastPacketOfFrame) {
                flags |= protocol::kMediaFlagEndOfFrame;
            }

            const protocol::RtpHeader rtp{
                .payloadType = protocol::kPtVideoData,
                .marker = isLastPacketOfFrame,
                .sequenceNumber = seq,
                .timestamp = rtpTs,
                .ssrc = impl_->config.videoSsrc,
            };
            const protocol::MediaFrameSubheader sub{
                .frameId = frameId,
                .shardIndex = s,
                .fecBlockId = static_cast<std::uint16_t>(b),
                .totalBlocksInFrame = static_cast<std::uint16_t>(totalBlocks),
                .dataShardsInBlock = k,
                .parityShardsInBlock = m,
                .codecId = static_cast<std::uint8_t>(frame.codec),
                .flags = flags,
                .payloadLength = static_cast<std::uint16_t>(thisLen),
            };

            (void)protocol::serializeMediaPacketHeader(pktBuf.writableSpan(), rtp, sub);
            std::memcpy(pktBuf.data() + protocol::kMediaPacketHeaderBytes, shardSrc, thisLen);
            pktBuf.setSize(protocol::kMediaPacketHeaderBytes + thisLen);

            auto sharedPkt = pktBuf.intoShared();
            const std::int64_t releaseUs = impl_->pacer.computeReleaseTimeUs(
                tStartUs, packetIndexInFrame++, totalPacketsInFrame, impl_->config.frameIntervalUs);
            impl_->recordHistory(seq, frameId, releaseUs, sharedPkt);
            if (!impl_->pacer.enqueueVideoPacket(std::move(sharedPkt), releaseUs)) {
                return core::makeError(core::ErrorCode::NetworkError,
                                       "PacketPacer video queue full");
            }
            impl_->dataPacketsSent.fetch_add(1U, std::memory_order_relaxed);
        }

        // 2) Encode & enqueue M systematic Cauchy RS parity shards in-place
        if (m > 0U) {
            for (std::uint8_t p = 0U; p < m; ++p) {
                impl_->parityBufs[p] = impl_->pool->acquire();
                if (!impl_->parityBufs[p].valid()) {
                    for (std::uint8_t j = 0U; j < p; ++j) {
                        impl_->parityBufs[j].reset();
                    }
                    return core::makeError(core::ErrorCode::OutOfMemory,
                                           "MediaTransportSender pool exhausted for FEC parity");
                }
                impl_->parityViews[p] = std::span<std::byte>(
                    impl_->parityBufs[p].data() + protocol::kMediaPacketHeaderBytes, blockShardLen);
            }

            auto fecRes = protocol::CauchyReedSolomon::encodeParity(
                std::span<const std::span<const std::byte>>(impl_->dataViews.data(), k),
                std::span<std::span<std::byte>>(impl_->parityViews.data(), m), blockShardLen);
            if (!fecRes.has_value()) {
                for (std::uint8_t p = 0U; p < m; ++p) {
                    impl_->parityBufs[p].reset();
                }
                return fecRes;
            }

            for (std::uint8_t p = 0U; p < m; ++p) {
                const std::uint16_t seq = impl_->nextVideoSeq++;
                const bool isLastPacketOfFrame = (b + 1U == totalBlocks) && (p + 1U == m);
                std::uint8_t flags =
                    protocol::kMediaFlagFecParity | (frame.isIdr ? protocol::kMediaFlagIdr : 0U);
                if (isLastPacketOfFrame) {
                    flags |= protocol::kMediaFlagEndOfFrame;
                }

                const protocol::RtpHeader rtp{
                    .payloadType = protocol::kPtVideoFec,
                    .marker = isLastPacketOfFrame,
                    .sequenceNumber = seq,
                    .timestamp = rtpTs,
                    .ssrc = impl_->config.videoSsrc,
                };
                // Parity shards carry `lastDataShardLen` in payloadLength so even if the final
                // short data shard K-1 is dropped, RS recovery strips padding bit-accurately!
                const protocol::MediaFrameSubheader sub{
                    .frameId = frameId,
                    .shardIndex = static_cast<std::uint16_t>(k + p),
                    .fecBlockId = static_cast<std::uint16_t>(b),
                    .totalBlocksInFrame = static_cast<std::uint16_t>(totalBlocks),
                    .dataShardsInBlock = k,
                    .parityShardsInBlock = m,
                    .codecId = static_cast<std::uint8_t>(frame.codec),
                    .flags = flags,
                    .payloadLength = lastDataShardLen,
                };

                auto& pBuf = impl_->parityBufs[p];
                (void)protocol::serializeMediaPacketHeader(pBuf.writableSpan(), rtp, sub);
                pBuf.setSize(protocol::kMediaPacketHeaderBytes + blockShardLen);

                auto sharedPkt = pBuf.intoShared();
                const std::int64_t releaseUs = impl_->pacer.computeReleaseTimeUs(
                    tStartUs, packetIndexInFrame++, totalPacketsInFrame,
                    impl_->config.frameIntervalUs);
                impl_->recordHistory(seq, frameId, releaseUs, sharedPkt);
                if (!impl_->pacer.enqueueVideoPacket(std::move(sharedPkt), releaseUs)) {
                    return core::makeError(core::ErrorCode::NetworkError,
                                           "PacketPacer video queue full (FEC parity)");
                }
                impl_->fecParityPacketsSent.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    const std::int64_t elapsedUs = std::max<std::int64_t>(0, core::nowUs() - tStartUs);
    impl_->totalPacketizeUs.fetch_add(elapsedUs, std::memory_order_relaxed);
    impl_->videoFramesSent.fetch_add(1U, std::memory_order_relaxed);
    return {};
}

core::Status MediaTransportSender::sendAudioFrame(const core::AudioFrameView& audio) {
    if (audio.samples.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "AudioFrameView samples must not be empty");
    }
    core::EncodedAudioPacket pkt{};
    pkt.payload = audio.samples;
    pkt.format = audio.format;
    pkt.sampleFrames = audio.sampleFrames;
    pkt.captureTimestampUs = audio.captureTimestampUs;
    return sendAudioPacket(pkt);
}

core::Status MediaTransportSender::sendAudioPacket(const core::EncodedAudioPacket& audio) {
    if (!impl_ || !impl_->initialized.load(std::memory_order_acquire)) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "MediaTransportSender is not initialized");
    }
    if (audio.payload.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "EncodedAudioPacket payload must not be empty");
    }

    const std::size_t payloadSize = audio.payload.size();
    const std::size_t shardCap = impl_->maxPayloadPerShard;
    const std::uint32_t k = static_cast<std::uint32_t>((payloadSize + shardCap - 1U) / shardCap);
    if (k > protocol::kMaxFecDataShards) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Audio frame exceeds single-block shard capacity");
    }

    const std::uint32_t frameId = impl_->nextAudioFrameId++;
    const std::int64_t tsUs =
        (audio.captureTimestampUs > 0 ? audio.captureTimestampUs : core::nowUs());
    const std::uint32_t rtpTs = impl_->toRelativeRtpTimestamp(tsUs, 48LL);
    const std::uint8_t fmtBits =
        static_cast<std::uint8_t>((static_cast<std::uint8_t>(audio.format.sampleFormat) & 0x03U)
                                  << protocol::kMediaAudioFormatShift);
    std::size_t offset = 0U;

    for (std::uint32_t s = 0U; s < k; ++s) {
        const std::size_t thisLen = std::min(shardCap, payloadSize - offset);
        core::PooledBuffer pktBuf = impl_->pool->acquire();
        if (!pktBuf.valid()) {
            return core::makeError(core::ErrorCode::OutOfMemory,
                                   "MediaTransportSender pool exhausted (audio)");
        }

        const std::uint16_t seq = impl_->nextAudioSeq++;
        std::uint8_t flags = protocol::kMediaFlagAudio | protocol::kMediaAudioMetaPresent | fmtBits;
        if (s + 1U == k) {
            flags |= protocol::kMediaFlagEndOfFrame;
        }

        const protocol::RtpHeader rtp{
            .payloadType = protocol::kPtAudioData,
            .marker = (s + 1U == k),
            .sequenceNumber = seq,
            .timestamp = rtpTs,
            .ssrc = impl_->config.audioSsrc,
        };
        const protocol::MediaFrameSubheader sub{
            .frameId = frameId,
            .shardIndex = static_cast<std::uint16_t>(s),
            .fecBlockId = 0U,
            .totalBlocksInFrame = 1U,
            .dataShardsInBlock = static_cast<std::uint8_t>(k),
            .parityShardsInBlock = 0U,
            .codecId = static_cast<std::uint8_t>(audio.format.codec),
            .flags = flags,
            .payloadLength = static_cast<std::uint16_t>(thisLen),
        };

        (void)protocol::serializeMediaPacketHeader(pktBuf.writableSpan(), rtp, sub);
        std::memcpy(pktBuf.data() + protocol::kMediaPacketHeaderBytes,
                    audio.payload.data() + offset, thisLen);
        pktBuf.setSize(protocol::kMediaPacketHeaderBytes + thisLen);
        offset += thisLen;

        if (!impl_->pacer.enqueueHighPriority(pktBuf.intoShared(), TrafficClass::AudioEf)) {
            return core::makeError(core::ErrorCode::NetworkError,
                                   "PacketPacer high-priority queue full (audio)");
        }
        impl_->dataPacketsSent.fetch_add(1U, std::memory_order_relaxed);
    }

    impl_->audioFramesSent.fetch_add(1U, std::memory_order_relaxed);
    return {};
}

core::Status MediaTransportSender::sendHighPriorityPacket(std::span<const std::byte> packet,
                                                          TrafficClass trafficClass) {
    if (!impl_ || !impl_->initialized.load(std::memory_order_acquire)) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "MediaTransportSender is not initialized");
    }
    if (packet.empty() || packet.size() > impl_->pool->blockSize()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "High-priority packet size out of range");
    }
    core::PooledBuffer buf = impl_->pool->acquire();
    if (!buf.valid()) {
        return core::makeError(core::ErrorCode::OutOfMemory,
                               "MediaTransportSender packet pool exhausted");
    }
    std::memcpy(buf.data(), packet.data(), packet.size());
    buf.setSize(packet.size());
    if (!impl_->pacer.enqueueHighPriority(buf.intoShared(), trafficClass)) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "PacketPacer high-priority queue full");
    }
    return {};
}

void MediaTransportSender::onFeedbackPacket(std::span<const std::byte> feedbackPacket) {
    if (!impl_ || !impl_->initialized.load(std::memory_order_acquire)) {
        return;
    }

    protocol::MediaFeedbackKind kind{};
    if (!protocol::peekFeedbackKind(feedbackPacket, kind)) {
        return;
    }

    const std::int64_t nowUs = core::nowUs();

    switch (kind) {
    case protocol::MediaFeedbackKind::FastNack: {
        protocol::FastNackMessage nack{};
        if (!protocol::parseFastNack(feedbackPacket, nack)) {
            return;
        }
        impl_->retransmitSequenceIfFresh(nack.baseSequence, nowUs);
        std::uint64_t mask = nack.lostBitmask;
        for (std::uint16_t bit = 0U; mask != 0ULL && bit < 64U; ++bit, mask >>= 1U) {
            if ((mask & 1ULL) != 0ULL) {
                impl_->retransmitSequenceIfFresh(
                    static_cast<std::uint16_t>(nack.baseSequence + 1U + bit), nowUs);
            }
        }
        break;
    }
    case protocol::MediaFeedbackKind::RpiReferenceInvalidation: {
        protocol::RpiPliMessage msg{};
        if (!protocol::parseRpiPli(feedbackPacket, msg)) {
            return;
        }
        impl_->rpiRequestsReceived.fetch_add(1U, std::memory_order_relaxed);
        RpiCallback cb;
        {
            std::lock_guard<std::mutex> lock(impl_->cbMutex);
            cb = impl_->rpiCb;
        }
        if (cb) {
            cb(msg.corruptedFrameId, msg.lastGoodFrameId);
        }
        break;
    }
    case protocol::MediaFeedbackKind::PliKeyframeRequest: {
        protocol::RpiPliMessage msg{};
        if (!protocol::parseRpiPli(feedbackPacket, msg)) {
            return;
        }
        impl_->pliRequestsReceived.fetch_add(1U, std::memory_order_relaxed);
        PliCallback cb;
        {
            std::lock_guard<std::mutex> lock(impl_->cbMutex);
            cb = impl_->pliCb;
        }
        if (cb) {
            cb(msg.corruptedFrameId);
        }
        break;
    }
    case protocol::MediaFeedbackKind::ArrivalFeedback: {
        protocol::ArrivalFeedbackMessage fb{};
        if (!protocol::parseArrivalFeedback(feedbackPacket, fb)) {
            return;
        }
        const double lossRate = static_cast<double>(fb.observedLossPermille) / 1000.0;
        impl_->bwe.onArrivalSample(fb.senderSendTimeUs, fb.receiverArrivalTimeUs,
                                   fb.receivedBytesWindow, fb.windowDurationUs, lossRate, nowUs);
        break;
    }
    }
}

void MediaTransportSender::setObservedLossRateOverride(double lossRate) noexcept {
    if (impl_) {
        impl_->lossOverride.store(lossRate, std::memory_order_release);
    }
}

void MediaTransportSender::flushPacer(std::uint32_t timeoutMs) noexcept {
    if (impl_) {
        impl_->pacer.flush(timeoutMs);
    }
}

MediaSenderStats MediaTransportSender::stats() const noexcept {
    MediaSenderStats out{};
    if (!impl_) {
        return out;
    }
    out.videoFramesSent = impl_->videoFramesSent.load(std::memory_order_relaxed);
    out.audioFramesSent = impl_->audioFramesSent.load(std::memory_order_relaxed);
    out.dataPacketsSent = impl_->dataPacketsSent.load(std::memory_order_relaxed);
    out.fecParityPacketsSent = impl_->fecParityPacketsSent.load(std::memory_order_relaxed);
    out.nackRetransmitsSent = impl_->nackRetransmitsSent.load(std::memory_order_relaxed);
    out.nackExpiredSuppressed = impl_->nackExpiredSuppressed.load(std::memory_order_relaxed);
    out.rpiRequestsReceived = impl_->rpiRequestsReceived.load(std::memory_order_relaxed);
    out.pliRequestsReceived = impl_->pliRequestsReceived.load(std::memory_order_relaxed);
    if (out.videoFramesSent > 0U) {
        out.avgPacketizeAndFecUs =
            static_cast<double>(impl_->totalPacketizeUs.load(std::memory_order_relaxed)) /
            static_cast<double>(out.videoFramesSent);
    }
    out.pacer = impl_->pacer.stats();
    out.bwe = impl_->bwe.estimate();
    return out;
}

// ---------------------------------------------------------------------------
// MediaTransportReceiver
// ---------------------------------------------------------------------------
struct MediaTransportReceiver::Impl {
    struct BlockState {
        std::uint8_t k{0};
        std::uint8_t m{0};
        std::uint8_t receivedCount{0};
        std::uint8_t receivedDataCount{0};
        std::uint16_t shardLen{0};
        std::uint16_t lastDataShardLen{0};
        bool recoveredByFec{false};
        bool recoveredByNack{false};
        bool complete{false};
        std::array<bool, protocol::kMaxFecTotalShards> present{};
    };

    struct FrameSlot {
        bool active{false};
        bool isAudio{false};
        bool isIdr{false};
        bool delivered{false};
        std::uint32_t frameId{0};
        std::uint8_t codecId{0};
        std::uint8_t subFlags{0};
        std::uint16_t totalBlocks{0};
        std::uint16_t completedBlocks{0};
        std::uint32_t rtpTimestamp{0};
        std::int64_t firstPacketArrivalUs{0};
        std::int64_t lastPacketArrivalUs{0};
        std::size_t maxShardStride{protocol::kMaxShardPayloadBytes};

        std::vector<BlockState> blocks{};
        // Pre-allocated contiguous storage: data shards stored at block/shard offsets,
        // parity shards stored in a dedicated slab -> zero steady-state heap allocations!
        std::vector<std::byte> dataSlab{};
        std::vector<std::byte> paritySlab{};
        std::vector<std::byte> linearOut{};
        std::uint32_t maxKPerBlock{protocol::kMaxFecDataShards};
        std::uint32_t maxMPerBlock{protocol::kMaxFecParityShards};

        void resetFor(std::uint32_t id, std::uint16_t numBlocks, bool audio, bool idr,
                      std::uint8_t codec, std::uint32_t ts, std::int64_t nowUs) noexcept {
            active = true;
            isAudio = audio;
            isIdr = idr;
            delivered = false;
            frameId = id;
            codecId = codec;
            subFlags = 0U;
            totalBlocks = numBlocks;
            completedBlocks = 0U;
            rtpTimestamp = ts;
            firstPacketArrivalUs = nowUs;
            lastPacketArrivalUs = nowUs;
            for (std::uint16_t b = 0U; b < numBlocks && b < blocks.size(); ++b) {
                blocks[b] = {};
            }
        }

        [[nodiscard]] std::byte* dataShardPtr(std::uint16_t blockId,
                                              std::uint16_t shardIdx) noexcept {
            const std::size_t idx = static_cast<std::size_t>(blockId) * maxKPerBlock + shardIdx;
            return dataSlab.data() + idx * maxShardStride;
        }

        [[nodiscard]] std::byte* parityShardPtr(std::uint16_t blockId,
                                                std::uint16_t parityIdx) noexcept {
            const std::size_t idx = static_cast<std::size_t>(blockId) * maxMPerBlock + parityIdx;
            return paritySlab.data() + idx * maxShardStride;
        }
    };

    std::mutex rxMutex{};
    MediaTransportReceiverConfig config{};
    VideoFrameCallback onVideoFrame{};
    AudioFrameCallback onAudioFrame{};
    FeedbackSink feedbackSink{};

    std::size_t maxShardPayload{protocol::kMaxShardPayloadBytes};
    std::array<FrameSlot, kActiveFrameSlots> slots{};
    std::array<std::span<std::byte>, protocol::kMaxFecTotalShards> rsShardViews{};
    std::array<std::byte, 64> feedbackScratch{};

    struct RtpTimestampUnwrapper {
        bool initialized{false};
        std::uint32_t lastRtpTs{0U};
        std::int64_t unwrappedTicks{0};

        [[nodiscard]] std::int64_t unwrapToUs(std::uint32_t rtpTs, std::int64_t clockHz) noexcept {
            if (!initialized) {
                initialized = true;
                lastRtpTs = rtpTs;
                unwrappedTicks = static_cast<std::int64_t>(rtpTs);
            } else {
                const auto delta = static_cast<std::int32_t>(rtpTs - lastRtpTs);
                lastRtpTs = rtpTs;
                unwrappedTicks += static_cast<std::int64_t>(delta);
            }
            return (unwrappedTicks * 1'000'000LL) / clockHz;
        }

        void reset() noexcept {
            initialized = false;
            lastRtpTs = 0U;
            unwrappedTicks = 0;
        }
    };

    bool hasLastDeliveredVideo{false};
    std::uint32_t lastDeliveredVideoFrameId{0};
    RtpTimestampUnwrapper videoTsUnwrapper{};
    RtpTimestampUnwrapper audioTsUnwrapper{};
    bool hasLastSeq{false};
    std::uint16_t highestVideoSeq{0};
    std::uint16_t feedbackSeq{1U};
    std::uint32_t packetsSinceFeedback{0U};
    std::uint32_t bytesSinceFeedback{0U};
    std::uint32_t lostPacketsWindow{0U};
    std::int64_t windowStartUs{0};
    std::atomic<bool> initialized{false};

    std::atomic<std::uint64_t> packetsReceived{0};
    std::atomic<std::uint64_t> videoFramesDelivered{0};
    std::atomic<std::uint64_t> audioFramesDelivered{0};
    std::atomic<std::uint64_t> framesRecoveredByFec{0};
    std::atomic<std::uint64_t> framesRecoveredByNack{0};
    std::atomic<std::uint64_t> framesUnrecoverable{0};
    std::atomic<std::uint64_t> nacksSent{0};
    std::atomic<std::uint64_t> rpiSent{0};
    std::atomic<std::uint64_t> pliSent{0};
    std::atomic<std::int64_t> totalReassemblyUs{0};

    void emitFastNack(std::uint32_t frameId, std::uint16_t baseSeq, std::uint64_t bitmask,
                      std::int64_t nowUs) noexcept {
        if (!config.enableFastNack || !feedbackSink) {
            return;
        }
        const protocol::FastNackMessage msg{
            .frameId = frameId,
            .baseSequence = baseSeq,
            .lostBitmask = bitmask,
            .senderTimestampUs = nowUs,
        };
        if (protocol::serializeFastNack(feedbackScratch, feedbackSeq++, config.feedbackSsrc, msg)) {
            feedbackSink(
                std::span<const std::byte>(feedbackScratch.data(), protocol::kFastNackPacketBytes));
            nacksSent.fetch_add(1U, std::memory_order_relaxed);
        }
    }

    void emitRpiOrPli(const FrameSlot& slot, std::int64_t nowUs) noexcept {
        if (!feedbackSink) {
            return;
        }
        const bool needPli = slot.isIdr || !hasLastDeliveredVideo;
        const protocol::RpiPliMessage msg{
            .kind = needPli ? protocol::MediaFeedbackKind::PliKeyframeRequest
                            : protocol::MediaFeedbackKind::RpiReferenceInvalidation,
            .corruptedFrameId = slot.frameId,
            .lastGoodFrameId = lastDeliveredVideoFrameId,
            .senderTimestampUs = nowUs,
        };
        if (protocol::serializeRpiPli(feedbackScratch, feedbackSeq++, config.feedbackSsrc, msg)) {
            feedbackSink(
                std::span<const std::byte>(feedbackScratch.data(), protocol::kRpiPliPacketBytes));
            if (needPli) {
                pliSent.fetch_add(1U, std::memory_order_relaxed);
            } else {
                rpiSent.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    void emitArrivalFeedback(std::uint16_t seq, std::int64_t nowUs) noexcept {
        if (!config.enableArrivalFeedback || !feedbackSink) {
            return;
        }
        const std::int64_t winDur = std::max<std::int64_t>(1, nowUs - windowStartUs);
        const std::uint32_t totalExpected = packetsSinceFeedback + lostPacketsWindow;
        const std::uint16_t lossPermille =
            (totalExpected > 0U) ? static_cast<std::uint16_t>(std::min<std::uint32_t>(
                                       1000U, (lostPacketsWindow * 1000U) / totalExpected))
                                 : 0U;

        const protocol::ArrivalFeedbackMessage msg{
            .lastSequence = seq,
            .observedLossPermille = lossPermille,
            .senderSendTimeUs = nowUs,
            .receiverArrivalTimeUs = nowUs,
            .receivedBytesWindow = bytesSinceFeedback,
            .windowDurationUs =
                static_cast<std::uint32_t>(std::min<std::int64_t>(winDur, 0xFFFFFFFFLL)),
        };
        if (protocol::serializeArrivalFeedback(feedbackScratch, feedbackSeq++, config.feedbackSsrc,
                                               msg)) {
            feedbackSink(std::span<const std::byte>(feedbackScratch.data(),
                                                    protocol::kArrivalFeedbackPacketBytes));
        }
        packetsSinceFeedback = 0U;
        bytesSinceFeedback = 0U;
        lostPacketsWindow = 0U;
        windowStartUs = nowUs;
    }

    FrameSlot* findOrAllocateSlot(std::uint32_t frameId, std::uint16_t totalBlocks, bool isAudio,
                                  bool isIdr, std::uint8_t codecId, std::uint32_t rtpTs,
                                  std::int64_t nowUs) noexcept {
        if (totalBlocks == 0U || totalBlocks > config.maxBlocksPerFrame) {
            return nullptr;
        }

        // 1) Look for existing active slot with matching (frameId, isAudio)
        for (auto& s : slots) {
            if (s.active && s.frameId == frameId && s.isAudio == isAudio) {
                return &s;
            }
        }

        // Ignore packets for already-delivered older frames (e.g. trailing FEC parity)
        if (!isAudio && hasLastDeliveredVideo &&
            !isFrameNewer(frameId, lastDeliveredVideoFrameId)) {
            return nullptr;
        }

        // 2) Allocate an inactive slot or evict the oldest slot (emitting RPI/PLI if incomplete)
        FrameSlot* target = nullptr;
        for (auto& s : slots) {
            if (!s.active) {
                target = &s;
                break;
            }
        }
        if (target == nullptr) {
            target = &slots[0];
            for (std::size_t i = 1U; i < slots.size(); ++i) {
                if (slots[i].firstPacketArrivalUs < target->firstPacketArrivalUs) {
                    target = &slots[i];
                }
            }
            if (target->active && !target->delivered && !target->isAudio) {
                framesUnrecoverable.fetch_add(1U, std::memory_order_relaxed);
                emitRpiOrPli(*target, nowUs);
            }
        }

        target->resetFor(frameId, totalBlocks, isAudio, isIdr, codecId, rtpTs, nowUs);
        return target;
    }

    void completeAndDeliverFrame(FrameSlot& slot, std::int64_t tPacketStartUs) noexcept {
        // Stitch all K data shards across all blocks into contiguous slot.linearOut (zero alloc!)
        std::size_t outOffset = 0U;
        bool anyFec = false;
        bool anyNack = false;

        for (std::uint16_t b = 0U; b < slot.totalBlocks; ++b) {
            const auto& blk = slot.blocks[b];
            anyFec = anyFec || blk.recoveredByFec;
            anyNack = anyNack || blk.recoveredByNack;

            for (std::uint8_t s = 0U; s < blk.k; ++s) {
                const std::size_t len = (s + 1U == blk.k && blk.lastDataShardLen > 0U)
                                            ? blk.lastDataShardLen
                                            : blk.shardLen;
                if (outOffset + len > slot.linearOut.size()) {
                    slot.active = false;
                    return;
                }
                std::memcpy(slot.linearOut.data() + outOffset, slot.dataShardPtr(b, s), len);
                outOffset += len;
            }
        }

        slot.delivered = true;
        slot.active = false;

        const std::int64_t reassemblyUs = std::max<std::int64_t>(0, core::nowUs() - tPacketStartUs);
        totalReassemblyUs.fetch_add(reassemblyUs, std::memory_order_relaxed);

        if (anyFec) {
            framesRecoveredByFec.fetch_add(1U, std::memory_order_relaxed);
        }
        if (anyNack) {
            framesRecoveredByNack.fetch_add(1U, std::memory_order_relaxed);
        }

        if (slot.isAudio) {
            audioFramesDelivered.fetch_add(1U, std::memory_order_relaxed);
            if (onAudioFrame) {
                core::AudioFrameView view{};
                view.samples = std::span<const std::byte>(slot.linearOut.data(), outOffset);
                view.format.codec = static_cast<core::AudioCodec>(slot.codecId);
                if ((slot.subFlags & protocol::kMediaAudioMetaPresent) != 0U) {
                    const auto fmtRaw = static_cast<std::uint8_t>(
                        (slot.subFlags & protocol::kMediaAudioFormatMask) >>
                        protocol::kMediaAudioFormatShift);
                    if (fmtRaw <= static_cast<std::uint8_t>(core::AudioSampleFormat::Float32)) {
                        view.format.sampleFormat = static_cast<core::AudioSampleFormat>(fmtRaw);
                    }
                }
                view.captureTimestampUs = audioTsUnwrapper.unwrapToUs(slot.rtpTimestamp, 48'000LL);
                onAudioFrame(view);
            }
        } else {
            if (!hasLastDeliveredVideo || isFrameNewer(slot.frameId, lastDeliveredVideoFrameId)) {
                lastDeliveredVideoFrameId = slot.frameId;
                hasLastDeliveredVideo = true;
            }
            videoFramesDelivered.fetch_add(1U, std::memory_order_relaxed);
            if (onVideoFrame) {
                core::EncodedVideoPacket pkt{};
                pkt.payload = std::span<const std::byte>(slot.linearOut.data(), outOffset);
                pkt.codec = static_cast<core::VideoCodec>(slot.codecId);
                pkt.frameIndex = slot.frameId;
                pkt.captureTimestampUs = videoTsUnwrapper.unwrapToUs(slot.rtpTimestamp, 90'000LL);
                pkt.isIdr = slot.isIdr;
                onVideoFrame(pkt);
            }
        }
    }
};

MediaTransportReceiver::MediaTransportReceiver() : impl_(std::make_unique<Impl>()) {}

MediaTransportReceiver::~MediaTransportReceiver() {
    shutdown();
}

core::Status MediaTransportReceiver::initialize(const MediaTransportReceiverConfig& config,
                                                VideoFrameCallback onVideoFrame,
                                                AudioFrameCallback onAudioFrame,
                                                FeedbackSink feedbackSink) {
    shutdown();

    if (config.mtuBytes <= protocol::kMediaPacketHeaderBytes + 16U || config.mtuBytes > 1456U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "MediaTransportReceiver MTU must be within [45..1456] bytes");
    }

    impl_->config = config;
    impl_->onVideoFrame = std::move(onVideoFrame);
    impl_->onAudioFrame = std::move(onAudioFrame);
    impl_->feedbackSink = std::move(feedbackSink);
    impl_->maxShardPayload = std::min<std::size_t>(
        config.mtuBytes - protocol::kMediaPacketHeaderBytes, protocol::kMaxShardPayloadBytes);
    impl_->windowStartUs = core::nowUs();

    // Pre-allocate all frame reassembly slabs once at initialization -> 0 steady-state heap allocs!
    // Sender defaults to K=32 data shards/block (AdaptiveFecConfig::maxDataShardsPerBlock), so
    // size block capacity against 32-shard blocks to guarantee any frame <= maxFrameBytes fits.
    const std::size_t maxK = protocol::kMaxFecDataShards;
    const std::size_t maxM = protocol::kMaxFecParityShards;
    constexpr std::size_t kDefaultSenderBlockK = 32U;
    const std::size_t bytesPerDefaultBlock =
        std::max<std::size_t>(1U, kDefaultSenderBlockK * impl_->maxShardPayload);
    const std::size_t minBlocksForMaxFrame =
        ((config.maxFrameBytes + bytesPerDefaultBlock - 1U) / bytesPerDefaultBlock) + 2U;
    const std::size_t blocksPerSlot = std::max<std::size_t>(
        minBlocksForMaxFrame, std::max<std::size_t>(1U, config.maxBlocksPerFrame));
    impl_->config.maxBlocksPerFrame = static_cast<std::uint32_t>(blocksPerSlot);
    const std::size_t dataSlabBytes = blocksPerSlot * maxK * impl_->maxShardPayload;
    const std::size_t paritySlabBytes = blocksPerSlot * maxM * impl_->maxShardPayload;
    const std::size_t linearBytes = std::max(config.maxFrameBytes, dataSlabBytes);

    {
        std::lock_guard<std::mutex> lock(impl_->rxMutex);
        for (auto& slot : impl_->slots) {
            slot.active = false;
            slot.maxShardStride = impl_->maxShardPayload;
            slot.maxKPerBlock = static_cast<std::uint32_t>(maxK);
            slot.maxMPerBlock = static_cast<std::uint32_t>(maxM);
            slot.blocks.assign(blocksPerSlot, {});
            slot.dataSlab.resize(dataSlabBytes);
            slot.paritySlab.resize(paritySlabBytes);
            slot.linearOut.resize(linearBytes);
        }

        impl_->videoTsUnwrapper.reset();
        impl_->audioTsUnwrapper.reset();
        impl_->initialized.store(true, std::memory_order_release);
    }
    return {};
}

void MediaTransportReceiver::shutdown() noexcept {
    if (!impl_) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->rxMutex);
    impl_->initialized.store(false, std::memory_order_release);
    for (auto& slot : impl_->slots) {
        slot.active = false;
        slot.blocks.clear();
        slot.dataSlab.clear();
        slot.paritySlab.clear();
        slot.linearOut.clear();
    }
    impl_->onVideoFrame = nullptr;
    impl_->onAudioFrame = nullptr;
    impl_->feedbackSink = nullptr;
}

void MediaTransportReceiver::onIncomingPacket(std::span<const std::byte> rtpPacket) {
    if (!impl_ || !impl_->initialized.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->rxMutex);
    if (!impl_->initialized.load(std::memory_order_acquire)) {
        return;
    }

    const std::int64_t tStartUs = core::nowUs();

    protocol::RtpHeader rtp{};
    protocol::MediaFrameSubheader sub{};
    if (!protocol::parseMediaPacketHeader(rtpPacket, rtp, sub)) {
        return;
    }

    const bool isVideo =
        (rtp.payloadType == protocol::kPtVideoData || rtp.payloadType == protocol::kPtVideoFec);
    const bool isAudio =
        (rtp.payloadType == protocol::kPtAudioData || rtp.payloadType == protocol::kPtAudioFec);
    if (!isVideo && !isAudio) {
        return;
    }

    const std::size_t wirePayloadLen = rtpPacket.size() - protocol::kMediaPacketHeaderBytes;
    if (wirePayloadLen == 0U || wirePayloadLen > impl_->maxShardPayload) {
        return;
    }
    if (sub.dataShardsInBlock == 0U || sub.dataShardsInBlock > protocol::kMaxFecDataShards ||
        sub.parityShardsInBlock > protocol::kMaxFecParityShards) {
        return;
    }
    const std::uint16_t totalShardsInBlock =
        static_cast<std::uint16_t>(sub.dataShardsInBlock) + sub.parityShardsInBlock;
    if (sub.shardIndex >= totalShardsInBlock || sub.fecBlockId >= sub.totalBlocksInFrame) {
        return;
    }

    impl_->packetsReceived.fetch_add(1U, std::memory_order_relaxed);
    impl_->packetsSinceFeedback += 1U;
    impl_->bytesSinceFeedback += static_cast<std::uint32_t>(rtpPacket.size());

    // Track RTP sequence gaps for Fast NACK and arrival loss telemetry (video stream)
    if (isVideo) {
        if (!impl_->hasLastSeq) {
            impl_->hasLastSeq = true;
            impl_->highestVideoSeq = rtp.sequenceNumber;
        } else if (isSeqNewer(rtp.sequenceNumber, impl_->highestVideoSeq)) {
            const auto gap =
                static_cast<std::uint16_t>(rtp.sequenceNumber - impl_->highestVideoSeq - 1U);
            if (gap > 0U && gap <= 64U) {
                impl_->lostPacketsWindow += gap;
                // Only trigger immediate Fast NACK if gap exceeds FEC parity budget of this block
                if (gap > sub.parityShardsInBlock) {
                    const std::uint16_t baseMissing =
                        static_cast<std::uint16_t>(impl_->highestVideoSeq + 1U);
                    std::uint64_t mask = 0ULL;
                    for (std::uint16_t g = 1U; g < gap && g <= 64U; ++g) {
                        mask |= (1ULL << (g - 1U));
                    }
                    impl_->emitFastNack(sub.frameId, baseMissing, mask, tStartUs);
                }
            }
            impl_->highestVideoSeq = rtp.sequenceNumber;
        }

        if (impl_->packetsSinceFeedback >= impl_->config.arrivalFeedbackPacketInterval) {
            impl_->emitArrivalFeedback(rtp.sequenceNumber, tStartUs);
        }
    }

    const bool isIdr = (sub.flags & protocol::kMediaFlagIdr) != 0U;
    const bool isParity = (sub.flags & protocol::kMediaFlagFecParity) != 0U ||
                          rtp.payloadType == protocol::kPtVideoFec ||
                          rtp.payloadType == protocol::kPtAudioFec;
    const bool isRetransmit = (sub.flags & protocol::kMediaFlagRetransmit) != 0U;

    Impl::FrameSlot* slot = impl_->findOrAllocateSlot(sub.frameId, sub.totalBlocksInFrame, isAudio,
                                                      isIdr, sub.codecId, rtp.timestamp, tStartUs);
    if (slot == nullptr || slot->delivered) {
        return;
    }
    if (isAudio) {
        slot->subFlags = sub.flags;
    }
    slot->lastPacketArrivalUs = tStartUs;

    auto& blk = slot->blocks[sub.fecBlockId];
    if (blk.complete) {
        return; // Trailing FEC parity after block already completed
    }

    if (blk.k == 0U) {
        blk.k = sub.dataShardsInBlock;
        blk.m = sub.parityShardsInBlock;
    }
    if (blk.present[sub.shardIndex]) {
        return; // Duplicate packet
    }

    const std::byte* payloadPtr = rtpPacket.data() + protocol::kMediaPacketHeaderBytes;
    if (!isParity) {
        // Data shard
        std::byte* dst = slot->dataShardPtr(sub.fecBlockId, sub.shardIndex);
        std::memcpy(dst, payloadPtr, wirePayloadLen);
        if (wirePayloadLen < impl_->maxShardPayload) {
            std::memset(dst + wirePayloadLen, 0, impl_->maxShardPayload - wirePayloadLen);
        }
        if (sub.shardIndex + 1U < blk.k || blk.k == 1U) {
            blk.shardLen = static_cast<std::uint16_t>(wirePayloadLen);
        }
        if (sub.shardIndex + 1U == blk.k) {
            blk.lastDataShardLen = sub.payloadLength;
        }
        ++blk.receivedDataCount;
        if (isRetransmit) {
            blk.recoveredByNack = true;
        }
    } else {
        // Parity shard
        const auto parityIdx = static_cast<std::uint16_t>(sub.shardIndex - blk.k);
        std::byte* dst = slot->parityShardPtr(sub.fecBlockId, parityIdx);
        std::memcpy(dst, payloadPtr, wirePayloadLen);
        blk.shardLen = static_cast<std::uint16_t>(wirePayloadLen);
        if (blk.lastDataShardLen == 0U) {
            blk.lastDataShardLen = sub.payloadLength;
        }
    }

    blk.present[sub.shardIndex] = true;
    ++blk.receivedCount;

    // Check if this FEC block now has enough shards (>= K) for immediate completion / 0-RTT
    // recovery
    if (blk.receivedDataCount == blk.k) {
        blk.complete = true;
        ++slot->completedBlocks;
    } else if (blk.receivedCount >= blk.k && blk.m > 0U && blk.shardLen > 0U) {
        // 0-RTT Systematic Cauchy Reed-Solomon recovery directly into slot->dataSlab!
        const std::uint16_t total = static_cast<std::uint16_t>(blk.k) + blk.m;
        for (std::uint8_t s = 0U; s < blk.k; ++s) {
            impl_->rsShardViews[s] =
                std::span<std::byte>(slot->dataShardPtr(sub.fecBlockId, s), blk.shardLen);
        }
        for (std::uint8_t p = 0U; p < blk.m; ++p) {
            impl_->rsShardViews[blk.k + p] =
                std::span<std::byte>(slot->parityShardPtr(sub.fecBlockId, p), blk.shardLen);
        }

        const auto decRes = protocol::CauchyReedSolomon::decodeMissing(
            std::span<std::span<std::byte>>(impl_->rsShardViews.data(), total),
            std::span<const bool>(blk.present.data(), total), blk.k, blk.m, blk.shardLen);
        if (decRes.has_value()) {
            blk.recoveredByFec = true;
            blk.complete = true;
            ++slot->completedBlocks;
        }
    }

    if (slot->completedBlocks == slot->totalBlocks) {
        impl_->completeAndDeliverFrame(*slot, tStartUs);
    }
}

void MediaTransportReceiver::pollTimeouts(std::int64_t nowUs) {
    if (!impl_ || !impl_->initialized.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->rxMutex);
    if (!impl_->initialized.load(std::memory_order_acquire)) {
        return;
    }
    const std::int64_t maxActiveSpanUs =
        std::max<std::int64_t>(impl_->config.frameTimeoutUs * 6LL, 150'000LL);
    for (auto& slot : impl_->slots) {
        if (!slot.active || slot.delivered) {
            continue;
        }
        const bool stalled = (nowUs - slot.lastPacketArrivalUs) >= impl_->config.frameTimeoutUs;
        const bool exceededMaxSpan = (nowUs - slot.firstPacketArrivalUs) >= maxActiveSpanUs;
        if (stalled || exceededMaxSpan) {
            if (!slot.isAudio) {
                impl_->framesUnrecoverable.fetch_add(1U, std::memory_order_relaxed);
                impl_->emitRpiOrPli(slot, nowUs);
            }
            slot.active = false;
        }
    }
}

MediaReceiverStats MediaTransportReceiver::stats() const noexcept {
    MediaReceiverStats out{};
    if (!impl_) {
        return out;
    }
    out.packetsReceived = impl_->packetsReceived.load(std::memory_order_relaxed);
    out.videoFramesDelivered = impl_->videoFramesDelivered.load(std::memory_order_relaxed);
    out.audioFramesDelivered = impl_->audioFramesDelivered.load(std::memory_order_relaxed);
    out.framesRecoveredByFec = impl_->framesRecoveredByFec.load(std::memory_order_relaxed);
    out.framesRecoveredByNack = impl_->framesRecoveredByNack.load(std::memory_order_relaxed);
    out.framesUnrecoverable = impl_->framesUnrecoverable.load(std::memory_order_relaxed);
    out.nacksSent = impl_->nacksSent.load(std::memory_order_relaxed);
    out.rpiSent = impl_->rpiSent.load(std::memory_order_relaxed);
    out.pliSent = impl_->pliSent.load(std::memory_order_relaxed);
    const std::uint64_t totalFrames = out.videoFramesDelivered + out.audioFramesDelivered;
    if (totalFrames > 0U) {
        out.avgReassemblyUs =
            static_cast<double>(impl_->totalReassemblyUs.load(std::memory_order_relaxed)) /
            static_cast<double>(totalFrames);
    }
    return out;
}

} // namespace remoteplay::network
