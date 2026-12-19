#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace remoteplay::security {

/// Cryptographically wipes memory in a way the optimizer cannot elide (OPENSSL_cleanse /
/// SecureZeroMemory).
void secureZeroMemory(void* ptr, std::size_t bytes) noexcept;

/// Non-copyable RAII byte buffer that unconditionally wipes all allocated capacity on destruction.
class SecureByteBuffer final {
public:
    SecureByteBuffer() noexcept = default;
    explicit SecureByteBuffer(std::size_t size) : data_(size) {}
    explicit SecureByteBuffer(std::span<const std::byte> src) : data_(src.begin(), src.end()) {}

    ~SecureByteBuffer() noexcept {
        clear();
    }

    SecureByteBuffer(const SecureByteBuffer&) = delete;
    SecureByteBuffer& operator=(const SecureByteBuffer&) = delete;

    SecureByteBuffer(SecureByteBuffer&& other) noexcept : data_(std::move(other.data_)) {
        other.data_.clear();
    }

    SecureByteBuffer& operator=(SecureByteBuffer&& other) noexcept {
        if (this != &other) {
            clear();
            data_ = std::move(other.data_);
            other.data_.clear();
        }
        return *this;
    }

    void resize(std::size_t newSize) {
        if (newSize < data_.size()) {
            secureZeroMemory(data_.data() + newSize, data_.size() - newSize);
        }
        data_.resize(newSize);
    }

    void assign(std::span<const std::byte> src) {
        clear();
        data_.assign(src.begin(), src.end());
    }

    void clear() noexcept {
        if (!data_.empty()) {
            secureZeroMemory(data_.data(), data_.size());
            data_.clear();
        }
    }

    [[nodiscard]] std::byte* data() noexcept {
        return data_.data();
    }
    [[nodiscard]] const std::byte* data() const noexcept {
        return data_.data();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return data_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return data_.empty();
    }
    [[nodiscard]] std::span<const std::byte> span() const noexcept {
        return data_;
    }
    [[nodiscard]] std::span<std::byte> mutableSpan() noexcept {
        return data_;
    }

private:
    std::vector<std::byte> data_{};
};

/// Non-copyable RAII secret string (e.g. in-memory private key PEM) wiped on destruction.
/// Intentionally provides no stream or fmt formatter to prevent accidental key logging.
class SecureString final {
public:
    SecureString() noexcept = default;
    explicit SecureString(std::string&& secret) noexcept : value_(std::move(secret)) {
        secret.clear();
    }

    ~SecureString() noexcept {
        clear();
    }

    SecureString(const SecureString&) = delete;
    SecureString& operator=(const SecureString&) = delete;

    SecureString(SecureString&& other) noexcept : value_(std::move(other.value_)) {
        other.value_.clear();
    }

    SecureString& operator=(SecureString&& other) noexcept {
        if (this != &other) {
            clear();
            value_ = std::move(other.value_);
            other.value_.clear();
        }
        return *this;
    }

    void assign(std::string_view src) {
        clear();
        value_.assign(src.data(), src.size());
    }

    void clear() noexcept {
        if (!value_.empty()) {
            secureZeroMemory(value_.data(), value_.size());
            value_.clear();
        }
    }

    [[nodiscard]] std::string_view view() const noexcept {
        return value_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return value_.empty();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return value_.size();
    }

private:
    std::string value_{};
};

} // namespace remoteplay::security
