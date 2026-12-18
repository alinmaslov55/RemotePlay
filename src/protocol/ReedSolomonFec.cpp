#include "remoteplay/protocol/ReedSolomonFec.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#if defined(__AVX2__) || defined(__SSSE3__)
#include <immintrin.h>
#endif

namespace remoteplay::protocol {

namespace {

/// Precomputed GF(2^8) tables (primitive polynomial 0x11D: x^8 + x^4 + x^3 + x^2 + 1).
struct alignas(64) Gf256Tables {
    std::array<std::uint8_t, 512> expTable{};
    std::array<std::uint8_t, 256> logTable{};
    std::array<std::uint8_t, 256> invTable{};
    alignas(64) std::array<std::array<std::uint8_t, 16>, 256> loTable{};
    alignas(64) std::array<std::array<std::uint8_t, 16>, 256> hiTable{};

    Gf256Tables() noexcept {
        std::uint16_t x = 1U;
        for (std::size_t i = 0; i < 255U; ++i) {
            expTable[i] = static_cast<std::uint8_t>(x);
            expTable[i + 255U] = static_cast<std::uint8_t>(x);
            logTable[x] = static_cast<std::uint8_t>(i);
            x <<= 1U;
            if ((x & 0x100U) != 0U) {
                x ^= 0x11DU;
            }
        }
        expTable[510] = expTable[0];
        expTable[511] = expTable[1];
        logTable[0] = 0U;

        invTable[0] = 0U;
        for (std::size_t a = 1; a < 256U; ++a) {
            invTable[a] = expTable[255U - logTable[a]];
        }

        for (std::size_t c = 0; c < 256U; ++c) {
            for (std::size_t nibble = 0; nibble < 16U; ++nibble) {
                loTable[c][nibble] =
                    mulScalar(static_cast<std::uint8_t>(c), static_cast<std::uint8_t>(nibble));
                hiTable[c][nibble] = mulScalar(static_cast<std::uint8_t>(c),
                                               static_cast<std::uint8_t>(nibble << 4U));
            }
        }
    }

    [[nodiscard]] std::uint8_t mulScalar(std::uint8_t a, std::uint8_t b) const noexcept {
        if (a == 0U || b == 0U) {
            return 0U;
        }
        return expTable[static_cast<std::size_t>(logTable[a]) +
                        static_cast<std::size_t>(logTable[b])];
    }
};

[[nodiscard]] const Gf256Tables& gfTables() noexcept {
    static const Gf256Tables kTables;
    return kTables;
}

[[nodiscard]] std::uint8_t cauchyParityCoeff(std::uint8_t parityRow, std::uint8_t dataCol,
                                             std::uint8_t parityCount) noexcept {
    const auto x = parityRow;
    const auto y = static_cast<std::uint8_t>(parityCount + dataCol);
    return gfTables().invTable[static_cast<std::uint8_t>(x ^ y)];
}

void xorBuffers(std::byte* dst, const std::byte* src, std::size_t len) noexcept {
    auto* d = reinterpret_cast<std::uint8_t*>(dst);
    const auto* s = reinterpret_cast<const std::uint8_t*>(src);
    std::size_t i = 0U;
#if defined(__AVX2__)
    for (; i + 32U <= len; i += 32U) {
        const __m256i vd = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + i));
        const __m256i vs = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + i));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i), _mm256_xor_si256(vd, vs));
    }
#elif defined(__SSSE3__)
    for (; i + 16U <= len; i += 16U) {
        const __m128i vd = _mm_loadu_si128(reinterpret_cast<const __m128i*>(d + i));
        const __m128i vs = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i), _mm_xor_si128(vd, vs));
    }
#endif
    for (; i < len; ++i) {
        d[i] ^= s[i];
    }
}

/// Inverts an N x N matrix over GF(2^8) in-place using Gauss-Jordan elimination (stack storage).
[[nodiscard]] bool invertMatrixGf256(std::uint8_t* mat, std::uint8_t* inv,
                                     std::uint8_t n) noexcept {
    const auto& tbl = gfTables();
    const std::size_t dim = n;

    for (std::size_t r = 0; r < dim; ++r) {
        for (std::size_t c = 0; c < dim; ++c) {
            inv[r * dim + c] = (r == c) ? 1U : 0U;
        }
    }

    for (std::size_t col = 0; col < dim; ++col) {
        // Find non-zero pivot in column `col`
        std::size_t pivotRow = col;
        while (pivotRow < dim && mat[pivotRow * dim + col] == 0U) {
            ++pivotRow;
        }
        if (pivotRow == dim) {
            return false; // Singular matrix
        }

        if (pivotRow != col) {
            for (std::size_t c = 0; c < dim; ++c) {
                std::swap(mat[col * dim + c], mat[pivotRow * dim + c]);
                std::swap(inv[col * dim + c], inv[pivotRow * dim + c]);
            }
        }

        const std::uint8_t pivotInv = tbl.invTable[mat[col * dim + col]];
        if (pivotInv != 1U) {
            for (std::size_t c = 0; c < dim; ++c) {
                mat[col * dim + c] = tbl.mulScalar(mat[col * dim + c], pivotInv);
                inv[col * dim + c] = tbl.mulScalar(inv[col * dim + c], pivotInv);
            }
        }

        for (std::size_t r = 0; r < dim; ++r) {
            if (r == col) {
                continue;
            }
            const std::uint8_t factor = mat[r * dim + col];
            if (factor == 0U) {
                continue;
            }
            for (std::size_t c = 0; c < dim; ++c) {
                mat[r * dim + c] ^= tbl.mulScalar(factor, mat[col * dim + c]);
                inv[r * dim + c] ^= tbl.mulScalar(factor, inv[col * dim + c]);
            }
        }
    }
    return true;
}

} // namespace

FecBlockPlan computeAdaptiveFecPlan(std::uint8_t dataShardsInBlock, double observedLossRate,
                                    bool isIdr, const AdaptiveFecConfig& cfg) noexcept {
    const std::uint8_t k = std::clamp<std::uint8_t>(dataShardsInBlock, 1U, kMaxFecDataShards);
    if (!cfg.enabled || cfg.maxParityShards == 0U) {
        return FecBlockPlan{.dataShards = k, .parityShards = 0U};
    }

    const double clampedLoss = std::clamp(observedLossRate, 0.0, 0.25);
    const double baseRatio = static_cast<double>(cfg.baseFecPercent) / 100.0;
    // Scale aggressively above loss rate (3.5x + burst margin) so 1-3% random loss heals in 0 RTT.
    const double adaptiveRatio = clampedLoss * 3.5 + (clampedLoss > 0.002 ? 0.08 : 0.0);
    const double idrBoost = isIdr ? (static_cast<double>(cfg.idrBoostPercent) / 100.0) : 0.0;
    const double effectiveRatio = std::max(baseRatio, adaptiveRatio) + idrBoost;

    const auto desired =
        static_cast<std::uint32_t>(std::ceil(static_cast<double>(k) * effectiveRatio));
    const std::uint8_t cap = std::min<std::uint8_t>(cfg.maxParityShards, kMaxFecParityShards);
    const std::uint8_t floorM = std::min<std::uint8_t>(cfg.minParityShards, cap);
    const std::uint8_t m =
        static_cast<std::uint8_t>(std::clamp<std::uint32_t>(desired, floorM, cap));

    return FecBlockPlan{.dataShards = k, .parityShards = m};
}

void CauchyReedSolomon::gfMulAdd(std::byte* dst, const std::byte* src, std::uint8_t coeff,
                                 std::size_t len) noexcept {
    if (coeff == 0U || len == 0U) {
        return;
    }
    if (coeff == 1U) {
        xorBuffers(dst, src, len);
        return;
    }

    const auto& tbl = gfTables();
    const std::uint8_t* loRow = tbl.loTable[coeff].data();
    const std::uint8_t* hiRow = tbl.hiTable[coeff].data();

    auto* d = reinterpret_cast<std::uint8_t*>(dst);
    const auto* s = reinterpret_cast<const std::uint8_t*>(src);
    std::size_t i = 0U;

#if defined(__AVX2__)
    const __m256i loVec =
        _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(loRow)));
    const __m256i hiVec =
        _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(hiRow)));
    const __m256i mask = _mm256_set1_epi8(0x0F);

    for (; i + 32U <= len; i += 32U) {
        const __m256i vs = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + i));
        const __m256i vd = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d + i));
        const __m256i lo = _mm256_and_si256(vs, mask);
        const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(vs, 4), mask);
        const __m256i prod =
            _mm256_xor_si256(_mm256_shuffle_epi8(loVec, lo), _mm256_shuffle_epi8(hiVec, hi));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + i), _mm256_xor_si256(vd, prod));
    }
#elif defined(__SSSE3__)
    const __m128i loVec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(loRow));
    const __m128i hiVec = _mm_loadu_si128(reinterpret_cast<const __m128i*>(hiRow));
    const __m128i mask = _mm_set1_epi8(0x0F);

    for (; i + 16U <= len; i += 16U) {
        const __m128i vs = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + i));
        const __m128i vd = _mm_loadu_si128(reinterpret_cast<const __m128i*>(d + i));
        const __m128i lo = _mm_and_si128(vs, mask);
        const __m128i hi = _mm_and_si128(_mm_srli_epi16(vs, 4), mask);
        const __m128i prod =
            _mm_xor_si128(_mm_shuffle_epi8(loVec, lo), _mm_shuffle_epi8(hiVec, hi));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i), _mm_xor_si128(vd, prod));
    }
#endif

    for (; i < len; ++i) {
        const std::uint8_t b = s[i];
        d[i] ^= static_cast<std::uint8_t>(loRow[b & 0x0FU] ^ hiRow[b >> 4U]);
    }
}

core::Status CauchyReedSolomon::encodeParity(std::span<const std::span<const std::byte>> dataShards,
                                             std::span<std::span<std::byte>> parityShards,
                                             std::size_t shardLen) noexcept {
    if (dataShards.empty() || dataShards.size() > kMaxFecDataShards) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "CauchyReedSolomon dataShards count must be in [1..64]");
    }
    if (parityShards.size() > kMaxFecParityShards) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "CauchyReedSolomon parityShards count must be <= 32");
    }
    if (parityShards.empty() || shardLen == 0U) {
        return {};
    }

    const auto k = static_cast<std::uint8_t>(dataShards.size());
    const auto m = static_cast<std::uint8_t>(parityShards.size());

    for (const auto& s : dataShards) {
        if (s.size() < shardLen) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Data shard span smaller than shardLen");
        }
    }
    for (const auto& p : parityShards) {
        if (p.size() < shardLen) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Parity shard span smaller than shardLen");
        }
    }

    for (std::uint8_t r = 0; r < m; ++r) {
        std::byte* dst = parityShards[r].data();
        std::memset(dst, 0, shardLen);
        for (std::uint8_t c = 0; c < k; ++c) {
            const std::uint8_t coeff = cauchyParityCoeff(r, c, m);
            gfMulAdd(dst, dataShards[c].data(), coeff, shardLen);
        }
    }
    return {};
}

core::Status CauchyReedSolomon::decodeMissing(std::span<std::span<std::byte>> allShards,
                                              std::span<const bool> presentMask,
                                              std::uint8_t dataShards, std::uint8_t parityShards,
                                              std::size_t shardLen) noexcept {
    if (dataShards == 0U || dataShards > kMaxFecDataShards || parityShards > kMaxFecParityShards) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Invalid CauchyReedSolomon (K, M) parameters");
    }
    const std::size_t total = static_cast<std::size_t>(dataShards) + parityShards;
    if (allShards.size() < total || presentMask.size() < total) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "allShards/presentMask size smaller than K+M");
    }
    if (shardLen == 0U) {
        return {};
    }

    // Fast path: check if all K data shards are already present
    bool anyMissingData = false;
    for (std::uint8_t d = 0; d < dataShards; ++d) {
        if (!presentMask[d]) {
            anyMissingData = true;
            break;
        }
    }
    if (!anyMissingData) {
        return {};
    }

    // Collect first K available shard indices from [0..K+M-1]
    std::array<std::uint8_t, kMaxFecDataShards> avail{};
    std::uint8_t availCount = 0U;
    for (std::uint8_t i = 0; i < total && availCount < dataShards; ++i) {
        if (presentMask[i]) {
            if (allShards[i].size() < shardLen) {
                return core::makeError(core::ErrorCode::InvalidArgument,
                                       "Present shard span smaller than shardLen");
            }
            avail[availCount++] = i;
        }
    }
    if (availCount < dataShards) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "Insufficient shards present for Cauchy RS recovery");
    }

    // Build K x K encoding submatrix corresponding to `avail[0..K-1]` on the stack (zero heap
    // alloc)
    std::array<std::uint8_t, kMaxFecDataShards * kMaxFecDataShards> subMat{};
    std::array<std::uint8_t, kMaxFecDataShards * kMaxFecDataShards> invMat{};
    const std::size_t k = dataShards;

    for (std::size_t row = 0; row < k; ++row) {
        const std::uint8_t shardIdx = avail[row];
        if (shardIdx < dataShards) {
            std::memset(&subMat[row * k], 0, k);
            subMat[row * k + shardIdx] = 1U;
        } else {
            const auto parityRow = static_cast<std::uint8_t>(shardIdx - dataShards);
            for (std::uint8_t col = 0; col < dataShards; ++col) {
                subMat[row * k + col] = cauchyParityCoeff(parityRow, col, parityShards);
            }
        }
    }

    if (!invertMatrixGf256(subMat.data(), invMat.data(), dataShards)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Cauchy RS submatrix inversion failed");
    }

    // Reconstruct every missing data shard directly into allShards[d]
    for (std::uint8_t d = 0; d < dataShards; ++d) {
        if (presentMask[d]) {
            continue;
        }
        if (allShards[d].size() < shardLen) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Missing output shard span smaller than shardLen");
        }
        std::byte* dst = allShards[d].data();
        std::memset(dst, 0, shardLen);
        for (std::size_t j = 0; j < k; ++j) {
            const std::uint8_t coeff = invMat[static_cast<std::size_t>(d) * k + j];
            if (coeff != 0U) {
                gfMulAdd(dst, allShards[avail[j]].data(), coeff, shardLen);
            }
        }
    }

    return {};
}

} // namespace remoteplay::protocol
