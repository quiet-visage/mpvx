#pragma once
// C++26 library facilities that some standard libraries mpvx builds with do not ship yet
// (docs/android-port-spec.md §4.1, spike S1: the clang-p2996 fork's libc++ lacks
// std::inplace_vector and std::function_ref). Where the standard library has them, these are
// plain aliases of std::; otherwise minimal stand-ins with the subset of the API mpvx uses.

#include <version>

#if defined(__cpp_lib_inplace_vector)
#include <inplace_vector>
#else
#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <new>
#include <utility>
#endif

#if defined(__cpp_lib_function_ref)
#include <functional>
#else
#include <memory>
#include <type_traits>
#endif

namespace mpvx::compat {

#if defined(__cpp_lib_inplace_vector)
template <class T, std::size_t N>
using inplace_vector = std::inplace_vector<T, N>;
#else
template <class T, std::size_t N>
class inplace_vector {
public:
    using value_type = T;
    using size_type = std::size_t;
    using iterator = T*;
    using const_iterator = const T*;

    constexpr inplace_vector() = default;
    constexpr inplace_vector(std::initializer_list<T> init) {
        for (const T& v : init) push_back(v);
    }

    [[nodiscard]] constexpr size_type size() const noexcept { return size_; }
    [[nodiscard]] static constexpr size_type capacity() noexcept { return N; }
    [[nodiscard]] constexpr bool empty() const noexcept { return size_ == 0; }
    constexpr T* data() noexcept { return items_; }
    constexpr const T* data() const noexcept { return items_; }
    constexpr iterator begin() noexcept { return items_; }
    constexpr iterator end() noexcept { return items_ + size_; }
    constexpr const_iterator begin() const noexcept { return items_; }
    constexpr const_iterator end() const noexcept { return items_ + size_; }
    constexpr T& operator[](size_type i) noexcept { return items_[i]; }
    constexpr const T& operator[](size_type i) const noexcept { return items_[i]; }
    constexpr T& front() noexcept { return items_[0]; }
    constexpr const T& front() const noexcept { return items_[0]; }
    constexpr T& back() noexcept { return items_[size_ - 1]; }
    constexpr const T& back() const noexcept { return items_[size_ - 1]; }

    template <class... Args>
    constexpr T& emplace_back(Args&&... args) {
        if (size_ == N) throw std::bad_alloc();
        items_[size_] = T(std::forward<Args>(args)...);
        return items_[size_++];
    }
    constexpr T& push_back(const T& v) { return emplace_back(v); }
    constexpr T& push_back(T&& v) { return emplace_back(std::move(v)); }
    constexpr void pop_back() noexcept { items_[--size_] = T{}; }
    constexpr void clear() noexcept {
        while (size_ > 0) pop_back();
    }
    constexpr iterator erase(const_iterator pos) {
        auto* p = items_ + (pos - items_);
        std::move(p + 1, end(), p);
        pop_back();
        return p;
    }

    friend constexpr bool operator==(const inplace_vector& a, const inplace_vector& b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end());
    }
    template <class U>
    friend constexpr size_type erase(inplace_vector& c, const U& value) {
        auto it = std::remove(c.begin(), c.end(), value);
        const auto n = static_cast<size_type>(c.end() - it);
        while (c.end() != it) c.pop_back();
        return n;
    }

private:
    T items_[N]{};
    size_type size_{0};
};
#endif

#if defined(__cpp_lib_function_ref)
template <class Sig>
using function_ref = std::function_ref<Sig>;
#else
template <class Sig>
class function_ref;

// Non-owning reference to a callable; the callable must outlive the function_ref.
template <class R, class... Args>
class function_ref<R(Args...)> {
public:
    template <class F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, function_ref> && std::is_invocable_r_v<R, F&, Args...>)
    function_ref(F&& f) noexcept // NOLINT(google-explicit-constructor): mirrors std::function_ref
        : obj_(const_cast<void*>(static_cast<const void*>(std::addressof(f)))),
          call_([](void* obj, Args... args) -> R {
              return (*static_cast<std::remove_reference_t<F>*>(obj))(std::forward<Args>(args)...);
          }) {}

    R operator()(Args... args) const { return call_(obj_, std::forward<Args>(args)...); }

private:
    void* obj_;
    R (*call_)(void*, Args...);
};
#endif

} // namespace mpvx::compat
