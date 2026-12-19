#include "remoteplay/security/PairingCode.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"

#include <array>
#include <cctype>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <openssl/rand.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::security {

namespace {

constexpr std::size_t kCodeChars = 8U;

[[nodiscard]] bool isInPairingAlphabet(char ch) noexcept {
    return kPairingAlphabet.find(ch) != std::string_view::npos;
}

/// Unbiased random index in [0, alphabetSize) using rejection sampling over OpenSSL RAND_bytes.
[[nodiscard]] bool sampleAlphabetChar(char& outChar) noexcept {
    constexpr std::uint32_t kAlphaLen = static_cast<std::uint32_t>(kPairingAlphabet.size());
    constexpr std::uint32_t kRejectThreshold = (256U / kAlphaLen) * kAlphaLen;

    for (int guard = 0; guard < 64; ++guard) {
        unsigned char b = 0U;
        if (RAND_bytes(&b, 1) != 1) {
            return false;
        }
        if (static_cast<std::uint32_t>(b) < kRejectThreshold) {
            outChar = kPairingAlphabet[static_cast<std::size_t>(b % kAlphaLen)];
            return true;
        }
    }
    return false;
}

} // namespace

PairingCodeManager::~PairingCodeManager() noexcept {
    invalidateActiveCode();
}

std::string PairingCodeManager::normalizeCode(std::string_view input) {
    std::string raw;
    raw.reserve(kCodeChars);
    for (const char ch : input) {
        if (ch == '-' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        const char upper = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        if (!isInPairingAlphabet(upper)) {
            return {};
        }
        raw.push_back(upper);
        if (raw.size() > kCodeChars) {
            return {};
        }
    }
    if (raw.size() != kCodeChars) {
        return {};
    }
    return raw.substr(0U, 4U) + "-" + raw.substr(4U, 4U);
}

core::Result<PairingCodeInfo>
PairingCodeManager::generateCode(std::uint32_t ttlSeconds, std::uint32_t maxFailedAttempts,
                                 std::optional<std::int64_t> nowUsOverride) {
    if (ttlSeconds == 0U || maxFailedAttempts == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Pairing code TTL and maxFailedAttempts must be > 0");
    }

    std::string generated;
    generated.reserve(kCodeChars + 1U);
    for (std::size_t i = 0U; i < kCodeChars; ++i) {
        if (i == 4U) {
            generated.push_back('-');
        }
        char ch = '\0';
        if (!sampleAlphabetChar(ch)) {
            secureZeroMemory(generated.data(), generated.size());
            return core::makeError(core::ErrorCode::InternalError,
                                   "OpenSSL RAND_bytes failed while generating pairing code");
        }
        generated.push_back(ch);
    }

    const std::int64_t nowUs = nowUsOverride.value_or(core::nowUs());
    const std::int64_t expiresUs = nowUs + (static_cast<std::int64_t>(ttlSeconds) * 1'000'000LL);

    PairingCodeInfo info{};
    info.code = generated;
    info.createdAtUs = nowUs;
    info.expiresAtUs = expiresUs;
    info.remainingAttempts = maxFailedAttempts;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        wipeLocked();
        activeCode_.assign(generated);
        createdAtUs_ = nowUs;
        expiresAtUs_ = expiresUs;
        remainingAttempts_ = maxFailedAttempts;
        consumed_ = false;
    }

    secureZeroMemory(generated.data(), generated.size());
    RP_LOG_INFO(core::LogCategory::Security,
                "Generated new single-use pairing code (ttl={}s, max_attempts={})", ttlSeconds,
                maxFailedAttempts);
    return info;
}

std::optional<PairingCodeInfo>
PairingCodeManager::activeCodeInfo(std::optional<std::int64_t> nowUsOverride) const {
    const std::int64_t nowUs = nowUsOverride.value_or(core::nowUs());
    std::lock_guard<std::mutex> lock(mutex_);
    if (consumed_ || activeCode_.empty() || nowUs >= expiresAtUs_ || remainingAttempts_ == 0U) {
        return std::nullopt;
    }
    return PairingCodeInfo{
        .code = std::string(activeCode_.view()),
        .createdAtUs = createdAtUs_,
        .expiresAtUs = expiresAtUs_,
        .remainingAttempts = remainingAttempts_,
    };
}

void PairingCodeManager::invalidateActiveCode() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    wipeLocked();
}

core::Status PairingCodeManager::verifyAndConsume(const CodeVerifier& verifier,
                                                  std::optional<std::int64_t> nowUsOverride) {
    if (!verifier) {
        return core::makeError(core::ErrorCode::InvalidArgument, "CodeVerifier must not be null");
    }

    const std::int64_t nowUs = nowUsOverride.value_or(core::nowUs());
    std::lock_guard<std::mutex> lock(mutex_);

    if (consumed_ || activeCode_.empty()) {
        return core::makeError(core::ErrorCode::PairingExpired,
                               "Pairing code is missing or has already been used");
    }
    if (nowUs >= expiresAtUs_) {
        wipeLocked();
        RP_LOG_WARN(core::LogCategory::Security, "Rejected expired pairing code attempt");
        return core::makeError(core::ErrorCode::PairingExpired, "Pairing code has expired");
    }
    if (remainingAttempts_ == 0U) {
        wipeLocked();
        return core::makeError(core::ErrorCode::PairingExpired,
                               "Pairing code invalidated due to excessive failed attempts");
    }

    const bool matched = verifier(activeCode_.view());
    if (matched) {
        // Strict single-use: atomically consume and wipe immediately!
        wipeLocked();
        RP_LOG_INFO(core::LogCategory::Security,
                    "Single-use pairing code verified and consumed cleanly");
        return {};
    }

    --remainingAttempts_;
    if (remainingAttempts_ == 0U) {
        wipeLocked();
        RP_LOG_WARN(core::LogCategory::Security,
                    "Pairing code locked out and wiped after reaching max failed attempts");
        return core::makeError(core::ErrorCode::AuthFailed,
                               "Invalid pairing code (max attempts reached; code invalidated)");
    }

    return core::makeError(core::ErrorCode::AuthFailed, "Invalid pairing code commitment");
}

void PairingCodeManager::wipeLocked() noexcept {
    activeCode_.clear();
    createdAtUs_ = 0;
    expiresAtUs_ = 0;
    remainingAttempts_ = 0U;
    consumed_ = true;
}

} // namespace remoteplay::security
