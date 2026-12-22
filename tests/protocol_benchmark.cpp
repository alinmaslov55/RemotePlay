#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MemoryPool.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/protocol/ReedSolomonFec.hpp"

#include <array>
#include <benchmark/benchmark.h>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

using namespace remoteplay::core;

/// Baseline compact binary mouse-move packet layout (16 bytes, little-endian).
struct BinaryMousePacket {
    std::uint8_t type{2};
    std::uint8_t flags{0};
    std::uint16_t seq{0};
    std::uint32_t timestampUs{0};
    std::int32_t dx{0};
    std::int32_t dy{0};
};
static_assert(sizeof(BinaryMousePacket) == 16);

void bmBinaryInputPackUnpack(benchmark::State& state) {
    std::array<std::byte, sizeof(BinaryMousePacket)> wire{};
    BinaryMousePacket in{};
    in.dx = 7;
    in.dy = -3;
    BinaryMousePacket out{};

    for (auto _ : state) {
        ++in.seq;
        in.timestampUs += 1000;
        std::memcpy(wire.data(), &in, sizeof(BinaryMousePacket));
        benchmark::DoNotOptimize(wire);
        std::memcpy(&out, wire.data(), sizeof(BinaryMousePacket));
        benchmark::DoNotOptimize(out);
    }
}

void bmDeviceIdHexRoundTrip(benchmark::State& state) {
    const std::string hex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    for (auto _ : state) {
        auto id = DeviceId::fromHex(hex);
        benchmark::DoNotOptimize(id);
    }
}

void bmPermissionBitmaskCheck(benchmark::State& state) {
    const auto perms = PermissionFlags::coOpGaming();
    std::uint32_t allowed = 0;
    for (auto _ : state) {
        allowed += perms.has(Permission::Gamepad) ? 1U : 0U;
        allowed += perms.has(Permission::Keyboard) ? 1U : 0U;
    }
    benchmark::DoNotOptimize(allowed);
}

void bmSharedPoolFanOut3Guests(benchmark::State& state) {
    FixedBlockPool pool(4096, 32);
    for (auto _ : state) {
        auto buf = pool.acquire();
        buf.setSize(1400);
        auto g1 = buf.intoShared();
        auto g2 = g1;
        auto g3 = g1;
        benchmark::DoNotOptimize(g1.view().data());
        benchmark::DoNotOptimize(g2.view().data());
        benchmark::DoNotOptimize(g3.view().data());
    }
}

void bmFecXorShardThroughput(benchmark::State& state) {
    constexpr std::size_t kMtuShardBytes = 1400;
    constexpr std::size_t kDataShards = 8;
    alignas(64) std::array<std::array<std::uint8_t, kMtuShardBytes>, kDataShards> dataShards{};
    alignas(64) std::array<std::uint8_t, kMtuShardBytes> parityShard{};

    for (std::size_t s = 0; s < kDataShards; ++s) {
        for (std::size_t i = 0; i < kMtuShardBytes; ++i) {
            dataShards[s][i] = static_cast<std::uint8_t>((s * 31U + i) & 0xFFU);
        }
    }

    for (auto _ : state) {
        parityShard.fill(0);
        for (std::size_t s = 0; s < kDataShards; ++s) {
            for (std::size_t i = 0; i < kMtuShardBytes; ++i) {
                parityShard[i] ^= dataShards[s][i];
            }
        }
        benchmark::DoNotOptimize(parityShard);
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(kDataShards * kMtuShardBytes));
}

void bmCauchyRsFecEncode32x6(benchmark::State& state) {
    constexpr std::size_t kData = 32U;
    constexpr std::size_t kParity = 6U;
    constexpr std::size_t kShardLen = 1352U;

    std::array<std::array<std::byte, kShardLen>, kData> dataStorage{};
    std::array<std::array<std::byte, kShardLen>, kParity> parityStorage{};
    std::array<std::span<const std::byte>, kData> dataViews{};
    std::array<std::span<std::byte>, kParity> parityViews{};

    for (std::size_t s = 0; s < kData; ++s) {
        for (std::size_t i = 0; i < kShardLen; ++i) {
            dataStorage[s][i] = static_cast<std::byte>((s * 37U + i * 13U) & 0xFFU);
        }
        dataViews[s] = dataStorage[s];
    }
    for (std::size_t p = 0; p < kParity; ++p) {
        parityViews[p] = parityStorage[p];
    }

    for (auto _ : state) {
        auto status = remoteplay::protocol::CauchyReedSolomon::encodeParity(dataViews, parityViews,
                                                                            kShardLen);
        benchmark::DoNotOptimize(status);
        benchmark::DoNotOptimize(parityStorage[0].data());
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(kData * kShardLen));
}

void bmCauchyRsFecDecode32x6(benchmark::State& state) {
    constexpr std::size_t kData = 32U;
    constexpr std::size_t kParity = 6U;
    constexpr std::size_t kTotal = kData + kParity;
    constexpr std::size_t kShardLen = 1352U;

    std::array<std::array<std::byte, kShardLen>, kTotal> shards{};
    std::array<std::span<const std::byte>, kData> dataViews{};
    std::array<std::span<std::byte>, kParity> parityViews{};
    std::array<std::span<std::byte>, kTotal> allViews{};

    for (std::size_t s = 0; s < kData; ++s) {
        for (std::size_t i = 0; i < kShardLen; ++i) {
            shards[s][i] = static_cast<std::byte>((s * 53U + i * 7U) & 0xFFU);
        }
        dataViews[s] = shards[s];
    }
    for (std::size_t p = 0; p < kParity; ++p) {
        parityViews[p] = shards[kData + p];
    }
    (void)remoteplay::protocol::CauchyReedSolomon::encodeParity(dataViews, parityViews, kShardLen);
    for (std::size_t i = 0; i < kTotal; ++i) {
        allViews[i] = shards[i];
    }

    std::array<bool, kTotal> present{};
    present.fill(true);
    present[2] = false;
    present[11] = false;
    present[19] = false;
    present[31] = false;

    for (auto _ : state) {
        auto status = remoteplay::protocol::CauchyReedSolomon::decodeMissing(
            allViews, present, static_cast<std::uint8_t>(kData), static_cast<std::uint8_t>(kParity),
            kShardLen);
        benchmark::DoNotOptimize(status);
        benchmark::DoNotOptimize(shards[2].data());
    }
    state.SetBytesProcessed(static_cast<std::int64_t>(state.iterations()) *
                            static_cast<std::int64_t>(kData * kShardLen));
}

void bmInputProtocolRoundTripKeyEvent(benchmark::State& state) {
    using namespace remoteplay::protocol;
    std::array<std::byte, kKeyEventBytes> buf{};
    KeyEventMessage msg{
        .flags = static_cast<std::uint8_t>(kKeyFlagDown | kKeyFlagExtended),
        .sequence = 1U,
        .timestampUs = 123456U,
        .scancode = 0x1EU,
    };
    KeyEventMessage out{};

    for (auto _ : state) {
        ++msg.sequence;
        std::size_t n = serializeKeyEvent(buf, msg);
        bool ok = parseKeyEvent(std::span<const std::byte>(buf.data(), n), out);
        benchmark::DoNotOptimize(n);
        benchmark::DoNotOptimize(ok);
        benchmark::DoNotOptimize(out);
    }
}

void bmInputProtocolRoundTripGamepadState(benchmark::State& state) {
    using namespace remoteplay::protocol;
    std::array<std::byte, kGamepadStateBytes> buf{};
    GamepadStateMessage msg{
        .controllerSlot = 0U,
        .sequence = 1U,
        .timestampUs = 123456U,
        .buttonsMask = 0xF00DU,
        .leftStickX = -12000,
        .leftStickY = 18000,
        .rightStickX = 9000,
        .rightStickY = -6000,
        .leftTrigger = 32768U,
        .rightTrigger = 16384U,
    };
    GamepadStateMessage out{};

    for (auto _ : state) {
        ++msg.sequence;
        std::size_t n = serializeGamepadState(buf, msg);
        bool ok = parseGamepadState(std::span<const std::byte>(buf.data(), n), out);
        benchmark::DoNotOptimize(n);
        benchmark::DoNotOptimize(ok);
        benchmark::DoNotOptimize(out);
    }
}

void bmInputProtocolRoundTripStateSync(benchmark::State& state) {
    using namespace remoteplay::protocol;
    std::array<std::byte, kInputStateSyncBytes> buf{};
    InputStateSyncMessage msg{
        .flags = 0U,
        .sequence = 1U,
        .timestampUs = 123456U,
        .syncEpoch = 7U,
        .mouseButtonsMask = 0x05U,
        .activeGamepadSlotsMask = 0x01U,
    };
    msg.keys.set(0x1EU, false, true);
    msg.keys.set(0x4BU, true, true);
    InputStateSyncMessage out{};

    for (auto _ : state) {
        ++msg.sequence;
        std::size_t n = serializeInputStateSync(buf, msg);
        bool ok = parseInputStateSync(std::span<const std::byte>(buf.data(), n), out);
        benchmark::DoNotOptimize(n);
        benchmark::DoNotOptimize(ok);
        benchmark::DoNotOptimize(out);
    }
}

BENCHMARK(bmBinaryInputPackUnpack);
BENCHMARK(bmInputProtocolRoundTripKeyEvent);
BENCHMARK(bmInputProtocolRoundTripGamepadState);
BENCHMARK(bmInputProtocolRoundTripStateSync);
BENCHMARK(bmDeviceIdHexRoundTrip);
BENCHMARK(bmPermissionBitmaskCheck);
BENCHMARK(bmSharedPoolFanOut3Guests);
BENCHMARK(bmFecXorShardThroughput);
BENCHMARK(bmCauchyRsFecEncode32x6);
BENCHMARK(bmCauchyRsFecDecode32x6);

} // namespace
