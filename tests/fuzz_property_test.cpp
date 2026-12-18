#include "remoteplay/core/CliOptions.hpp"
#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MemoryPool.hpp"
#include "remoteplay/core/MpscQueue.hpp"
#include "remoteplay/core/SpscQueue.hpp"
#include "remoteplay/core/TripleBufferMailbox.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

using namespace remoteplay::core;

/// Fast deterministic PRNG for reproducible fuzz/property tests.
class XorShift64Star {
public:
    explicit constexpr XorShift64Star(std::uint64_t seed) noexcept : state_(seed) {}

    [[nodiscard]] constexpr std::uint64_t next() noexcept {
        std::uint64_t x = state_;
        x ^= x >> 12U;
        x ^= x << 25U;
        x ^= x >> 27U;
        state_ = x;
        return x * 0x2545F4914F6CDD1DULL;
    }

    [[nodiscard]] constexpr std::uint64_t range(std::uint64_t maxExclusive) noexcept {
        return maxExclusive == 0 ? 0 : (next() % maxExclusive);
    }

private:
    std::uint64_t state_;
};

TEST(FuzzPropertyTest, FuzzDeviceIdAndSessionIdHexParsersNeverCrash) {
    XorShift64Star rng(0xCAFEBABE12345678ULL);

    for (int iter = 0; iter < 10000; ++iter) {
        const auto len = static_cast<std::size_t>(rng.range(96));
        std::string fuzzStr;
        fuzzStr.resize(len);
        for (std::size_t i = 0; i < len; ++i) {
            fuzzStr[i] = static_cast<char>(rng.range(256));
        }

        const auto devRes = DeviceId::fromHex(fuzzStr);
        if (devRes.has_value()) {
            EXPECT_EQ(devRes->toHex().size(), DeviceId::kSize * 2U);
            EXPECT_EQ(DeviceId::fromHex(devRes->toHex()), devRes);
        }

        const auto sessRes = SessionId::fromHex(fuzzStr);
        if (sessRes.has_value()) {
            EXPECT_EQ(sessRes->toHex().size(), SessionId::kSize * 2U);
            EXPECT_EQ(SessionId::fromHex(sessRes->toHex()), sessRes);
        }
    }
}

TEST(FuzzPropertyTest, FuzzCliOptionsParserWithArbitraryTokens) {
    XorShift64Star rng(0x13579BDF2468ACE0ULL);
    static constexpr std::array<const char*, 12> kSeedTokens = {
        "--mode=host",   "--mode=guest",   "--mode=bad",     "--headless-host",
        "--profile=ok1", "--profile=../x", "--connect=ABCD", "--allow-loopback",
        "--help",        "--version",      "--config=",      "--unknown",
    };

    for (int iter = 0; iter < 5000; ++iter) {
        const auto argCount = static_cast<std::size_t>(rng.range(6));
        std::vector<std::string> storage;
        storage.reserve(argCount + 1);
        storage.emplace_back("remoteplay");

        for (std::size_t i = 0; i < argCount; ++i) {
            if (rng.range(2) == 0) {
                storage.emplace_back(
                    kSeedTokens[static_cast<std::size_t>(rng.range(kSeedTokens.size()))]);
            } else {
                const auto len = static_cast<std::size_t>(rng.range(24));
                std::string token;
                token.resize(len);
                for (std::size_t j = 0; j < len; ++j) {
                    token[j] = static_cast<char>(32 + rng.range(95));
                }
                storage.push_back(std::move(token));
            }
        }

        std::vector<const char*> argv;
        argv.reserve(storage.size());
        for (const auto& s : storage) {
            argv.push_back(s.c_str());
        }

        const auto parsed = parseCliOptions(static_cast<int>(argv.size()), argv.data());
        if (parsed.has_value()) {
            EXPECT_TRUE(isValidProfileName(parsed->profile));
            if (parsed->headlessHost) {
                EXPECT_EQ(parsed->mode, StartupMode::Host);
                EXPECT_TRUE(parsed->connectCode.empty());
            }
        }
    }
}

TEST(FuzzPropertyTest, FuzzConfigLoaderWithCorruptedPayloads) {
    XorShift64Star rng(0xFEEDFACE01020304ULL);
    const auto tempFile =
        std::filesystem::temp_directory_path() / "remoteplay_fnd005_fuzz_config.json";

    for (int iter = 0; iter < 250; ++iter) {
        const auto len = static_cast<std::size_t>(rng.range(256));
        std::string payload;
        payload.resize(len);
        for (std::size_t i = 0; i < len; ++i) {
            payload[i] = static_cast<char>(rng.range(256));
        }

        {
            std::ofstream ofs(tempFile, std::ios::binary | std::ios::trunc);
            ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        }

        const auto res = loadConfig(tempFile);
        if (!res.has_value()) {
            EXPECT_TRUE(res.error().code == ErrorCode::ConfigParseError ||
                        res.error().code == ErrorCode::ConfigVersionUnsupported);
        }
    }

    std::error_code ec;
    std::filesystem::remove(tempFile, ec);
}

TEST(FuzzPropertyTest, RandomizedSpscAndMpscQueuesMatchModelOracle) {
    XorShift64Star rng(0x9E3779B97F4A7C15ULL);

    SpscQueue<std::uint64_t, 64> spsc;
    MpscQueue<std::uint64_t, 64> mpsc;
    std::deque<std::uint64_t> oracle;

    std::uint64_t nextSeq = 1;
    for (int step = 0; step < 50000; ++step) {
        const bool doPush = (rng.range(2) == 0);
        if (doPush) {
            const bool expectOk = oracle.size() < 64U;
            const bool spscOk = spsc.tryPush(nextSeq);
            const bool mpscOk = mpsc.tryPush(nextSeq);
            ASSERT_EQ(spscOk, expectOk);
            ASSERT_EQ(mpscOk, expectOk);
            if (expectOk) {
                oracle.push_back(nextSeq);
                ++nextSeq;
            }
        } else {
            std::uint64_t spscVal = 0;
            std::uint64_t mpscVal = 0;
            const bool expectOk = !oracle.empty();
            const bool spscOk = spsc.tryPop(spscVal);
            const bool mpscOk = mpsc.tryPop(mpscVal);
            ASSERT_EQ(spscOk, expectOk);
            ASSERT_EQ(mpscOk, expectOk);
            if (expectOk) {
                ASSERT_EQ(spscVal, oracle.front());
                ASSERT_EQ(mpscVal, oracle.front());
                oracle.pop_front();
            }
        }
    }

    // Drain completely
    while (!oracle.empty()) {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        ASSERT_TRUE(spsc.tryPop(a));
        ASSERT_TRUE(mpsc.tryPop(b));
        ASSERT_EQ(a, oracle.front());
        ASSERT_EQ(b, oracle.front());
        oracle.pop_front();
    }
    EXPECT_TRUE(spsc.empty());
}

TEST(FuzzPropertyTest, RandomizedFixedBlockPoolAndTripleBufferInvariants) {
    XorShift64Star rng(0x55AA55AA11223344ULL);

    FixedBlockPool pool(512, 32);
    std::vector<SharedPooledBuffer> held;
    held.reserve(64);

    for (int step = 0; step < 30000; ++step) {
        const auto action = rng.range(3);
        if (action == 0) {
            auto buf = pool.acquire();
            if (buf.valid()) {
                const auto fillLen = static_cast<std::size_t>(1 + rng.range(512));
                buf.writableSpan()[0] = static_cast<std::byte>(step & 0xFF);
                buf.writableSpan()[fillLen - 1] = static_cast<std::byte>((step >> 4) & 0xFF);
                buf.setSize(fillLen);
                held.push_back(buf.intoShared());
            }
        } else if (action == 1 && !held.empty() && held.size() < 64U) {
            const auto idx = static_cast<std::size_t>(rng.range(held.size()));
            held.push_back(held[idx]); // zero-copy refcount clone
        } else if (!held.empty()) {
            const auto idx = static_cast<std::size_t>(rng.range(held.size()));
            held[idx] = std::move(held.back());
            held.pop_back();
        }
    }

    held.clear();
    EXPECT_EQ(pool.availableBlocks(), pool.capacityBlocks());

    // Randomized TripleBufferMailbox monotonicity check
    TripleBufferMailbox<std::uint64_t> box;
    std::uint64_t published = 0;
    std::uint64_t lastAcquired = 0;
    for (int step = 0; step < 20000; ++step) {
        if (rng.range(3) != 0) {
            ++published;
            (void)box.publish(published);
        } else if (box.tryAcquireLatest()) {
            const std::uint64_t got = box.readSlot();
            ASSERT_GT(got, lastAcquired);
            ASSERT_LE(got, published);
            lastAcquired = got;
        }
    }
}

} // namespace
