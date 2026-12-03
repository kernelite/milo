// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Marco Buschini <marco.buschini@gmail.com>

#pragma once

#include <cstdint>
#include <new>

namespace Kernel::DDK {

enum class Status : int32_t {
    Ok = 0,
    InvalidArg = -1,
    OutOfMemory = -2,
    NotFound = -3,
    Busy = -4,
    Timeout = -5,
    IoError = -6,
    Unsupported = -7,
    AlreadyInitialized = -8,
    PermissionDenied = -9,
};

constexpr const char* status_str(Status st) noexcept {
    switch (st) {
    case Status::Ok:
        return "Ok";
    case Status::InvalidArg:
        return "InvalidArg";
    case Status::OutOfMemory:
        return "OutOfMemory";
    case Status::NotFound:
        return "NotFound";
    case Status::Busy:
        return "Busy";
    case Status::Timeout:
        return "Timeout";
    case Status::IoError:
        return "IoError";
    case Status::Unsupported:
        return "Unsupported";
    case Status::AlreadyInitialized:
        return "AlreadyInitialized";
    case Status::PermissionDenied:
        return "PermissionDenied";
    default:
        return "Unknown";
    }
}

template <typename T> class Result final {
  public:
    constexpr Result(const T& val) noexcept : m_value(val), m_status(Status::Ok), m_has_val(true) {}
    constexpr Result(T&& val) noexcept
        : m_value(static_cast<T&&>(val)), m_status(Status::Ok), m_has_val(true) {}
    constexpr Result(Status err) noexcept : m_status(err), m_has_val(false) {}

    ~Result() noexcept {
        if (m_has_val) {
            m_value.~T();
        }
    }

    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;

    constexpr Result(Result&& other) noexcept
        : m_status(other.m_status), m_has_val(other.m_has_val) {
        if (m_has_val) {
            new (&m_value) T(static_cast<T&&>(other.m_value));
            other.m_value.~T();
            other.m_has_val = false;
            other.m_status = Status::InvalidArg;
        }
    }

    Result& operator=(Result&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        if (m_has_val) {
            m_value.~T();
            m_has_val = false;
        }
        m_status = other.m_status;
        if (other.m_has_val) {
            new (&m_value) T(static_cast<T&&>(other.m_value));
            m_has_val = true;
            other.m_value.~T();
            other.m_has_val = false;
            other.m_status = Status::InvalidArg;
        }
        return *this;
    }

    [[nodiscard]] constexpr bool is_ok() const noexcept { return m_has_val; }
    [[nodiscard]] constexpr bool is_err() const noexcept { return !m_has_val; }
    [[nodiscard]] constexpr explicit operator bool() const noexcept { return m_has_val; }

    [[nodiscard]] constexpr Status error() const noexcept { return m_status; }

    [[nodiscard]] constexpr T& value() noexcept { return m_value; }
    [[nodiscard]] constexpr const T& value() const noexcept { return m_value; }
    [[nodiscard]] constexpr T* operator->() noexcept { return &m_value; }
    [[nodiscard]] constexpr const T* operator->() const noexcept { return &m_value; }
    [[nodiscard]] constexpr T& operator*() noexcept { return m_value; }
    [[nodiscard]] constexpr const T& operator*() const noexcept { return m_value; }

  private:
    union {
        T m_value;
    };
    Status m_status{Status::InvalidArg};
    bool m_has_val{false};
};

} // namespace Kernel::DDK
