#pragma once

#include <cassert>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace iroh {

/// Generic error wrapper with a human-readable message.
struct Error {
    std::string message;

    Error() = default;
    explicit Error(std::string msg) : message(std::move(msg)) {}
    explicit Error(const char* msg) : message(msg ? msg : "") {}

    bool operator==(const Error& other) const = default;
};

/// Tag wrapper for constructing error Results unambiguously even when T == E.
template <typename E>
struct Err {
    E value;

    explicit Err(E e) : value(std::move(e)) {}
};

template <typename E>
Err<std::decay_t<E>> make_err(E&& e) {
    return Err<std::decay_t<E>>(std::forward<E>(e));
}

/// Exception-free C++20 Result<T, E> portable across MSVC and Emscripten/Clang.
template <typename T, typename E = Error>
class Result {
public:
    using value_type = T;
    using error_type = E;

    static Result ok(T val) { return Result(std::in_place_index<0>, std::move(val)); }
    static Result err(E e) { return Result(std::in_place_index<1>, std::move(e)); }

    Result(T val) : storage_(std::in_place_index<0>, std::move(val)) {}
    Result(Err<E> e) : storage_(std::in_place_index<1>, std::move(e.value)) {}

    [[nodiscard]] bool is_ok() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] bool is_err() const noexcept { return storage_.index() == 1; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_ok(); }

    [[nodiscard]] T& value() & noexcept {
        assert(is_ok());
        return std::get<0>(storage_);
    }
    [[nodiscard]] const T& value() const& noexcept {
        assert(is_ok());
        return std::get<0>(storage_);
    }
    [[nodiscard]] T&& value() && noexcept {
        assert(is_ok());
        return std::get<0>(std::move(storage_));
    }

    [[nodiscard]] E& error() & noexcept {
        assert(is_err());
        return std::get<1>(storage_);
    }
    [[nodiscard]] const E& error() const& noexcept {
        assert(is_err());
        return std::get<1>(storage_);
    }
    [[nodiscard]] E&& error() && noexcept {
        assert(is_err());
        return std::get<1>(std::move(storage_));
    }

    [[nodiscard]] T value_or(T fallback) const& {
        return is_ok() ? std::get<0>(storage_) : std::move(fallback);
    }
    [[nodiscard]] T value_or(T fallback) && {
        return is_ok() ? std::get<0>(std::move(storage_)) : std::move(fallback);
    }

    template <typename Fn>
    auto map(Fn&& fn) const& -> Result<std::invoke_result_t<Fn, const T&>, E> {
        using U = std::invoke_result_t<Fn, const T&>;
        if (is_ok()) {
            if constexpr (std::is_void_v<U>) {
                std::forward<Fn>(fn)(value());
                return Result<void, E>::ok();
            } else {
                return Result<U, E>::ok(std::forward<Fn>(fn)(value()));
            }
        }
        return Result<U, E>::err(error());
    }

    template <typename Fn>
    auto map_err(Fn&& fn) const& -> Result<T, std::invoke_result_t<Fn, const E&>> {
        using E2 = std::invoke_result_t<Fn, const E&>;
        if (is_ok()) {
            return Result<T, E2>::ok(value());
        }
        return Result<T, E2>::err(std::forward<Fn>(fn)(error()));
    }

    template <typename Fn>
    auto and_then(Fn&& fn) const& -> std::invoke_result_t<Fn, const T&> {
        using Res = std::invoke_result_t<Fn, const T&>;
        if (is_ok()) {
            return std::forward<Fn>(fn)(value());
        }
        return Res::err(error());
    }

    bool operator==(const Result& other) const = default;

private:
    template <std::size_t I, typename... Args>
    explicit Result(std::in_place_index_t<I> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    std::variant<T, E> storage_;
};

/// Specialization for void success value.
template <typename E>
class Result<void, E> {
public:
    using value_type = void;
    using error_type = E;

    static Result ok() { return Result(); }
    static Result err(E e) { return Result(std::in_place_index<1>, std::move(e)); }

    Result() : storage_(std::in_place_index<0>, std::monostate{}) {}
    Result(Err<E> e) : storage_(std::in_place_index<1>, std::move(e.value)) {}

    [[nodiscard]] bool is_ok() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] bool is_err() const noexcept { return storage_.index() == 1; }
    [[nodiscard]] explicit operator bool() const noexcept { return is_ok(); }

    [[nodiscard]] E& error() & noexcept {
        assert(is_err());
        return std::get<1>(storage_);
    }
    [[nodiscard]] const E& error() const& noexcept {
        assert(is_err());
        return std::get<1>(storage_);
    }
    [[nodiscard]] E&& error() && noexcept {
        assert(is_err());
        return std::get<1>(std::move(storage_));
    }

    template <typename Fn>
    auto map_err(Fn&& fn) const& -> Result<void, std::invoke_result_t<Fn, const E&>> {
        using E2 = std::invoke_result_t<Fn, const E&>;
        if (is_ok()) {
            return Result<void, E2>::ok();
        }
        return Result<void, E2>::err(std::forward<Fn>(fn)(error()));
    }

    bool operator==(const Result& other) const = default;

private:
    template <std::size_t I, typename... Args>
    explicit Result(std::in_place_index_t<I> tag, Args&&... args)
        : storage_(tag, std::forward<Args>(args)...) {}

    std::variant<std::monostate, E> storage_;
};

}  // namespace iroh
