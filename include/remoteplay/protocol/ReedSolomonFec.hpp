#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace remoteplay::protocol {

inline constexpr std::uint8_t kMaxFecDataShards = 64U;
inline constexpr std::uint8_t kMaxFecParityShards = 32U;
inline constexpr std::uint8_t kMaxFecTotalShards = kMaxFecDataShards + kMaxFecParityShards;

/// Adaptive FEC policy parameters selecting optimal (K, M) parity budget from observed packet loss.
struct AdaptiveFecConfig {
    bool enabled{true};
    std::uint8_t maxDataShardsPerBlock{32U}; ///< Bounded block size for sub-ms Cauchy RS recovery
    std::uint8_t baseFecPercent{15U};        ///< Baseline parity ratio on LAN (0..50%)
    std::uint8_t idrBoostPercent{10U};       ///< Extra parity protection on IDR keyframes
    std::uint8_t minParityShards{2U};        ///< Minimum parity shards per FEC block when enabled
    std::uint8_t maxParityShards{16U};       ///< Hard cap on parity shards per block (<= 32)
};

struct FecBlockPlan {
    std::uint8_t dataShards{1U};
    std::uint8_t parityShards{0U};
};

/// Computes parity shards M for a FEC block of K data shards given observed loss rate [0.0..1.0].
[[nodiscard]] FecBlockPlan computeAdaptiveFecPlan(std::uint8_t dataShardsInBlock,
                                                  double observedLossRate, bool isIdr,
                                                  const AdaptiveFecConfig& cfg) noexcept;

/// Systematic Cauchy Reed-Solomon erasure codec over GF(2^8) with AVX2/SSSE3 vpshufb SIMD kernels.
/// Zero dynamic heap allocations on both encodeParity() and decodeMissing() hot paths.
class CauchyReedSolomon final {
public:
    /// Encodes `parityShards.size()` parity shards (M <= 32) from `dataShards` (K <= 64).
    /// Every input and output shard span must have size >= `shardLen`.
    [[nodiscard]] static core::Status
    encodeParity(std::span<const std::span<const std::byte>> dataShards,
                 std::span<std::span<std::byte>> parityShards, std::size_t shardLen) noexcept;

    /// Recovers all missing data shards (indices 0..K-1 where presentMask[i] == false) in-place
    /// using any K present shards from [0..K+M-1]. Zero dynamic heap allocations.
    [[nodiscard]] static core::Status decodeMissing(std::span<std::span<std::byte>> allShards,
                                                    std::span<const bool> presentMask,
                                                    std::uint8_t dataShards,
                                                    std::uint8_t parityShards,
                                                    std::size_t shardLen) noexcept;

    /// Low-level GF(2^8) multiply-accumulate: dst[i] ^= gfMul(coeff, src[i]) for i in [0..len).
    static void gfMulAdd(std::byte* dst, const std::byte* src, std::uint8_t coeff,
                         std::size_t len) noexcept;
};

} // namespace remoteplay::protocol
