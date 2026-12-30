#pragma once
// Study-only prototype header for comparing:
//   (A) Strict literal rejection (active ORM policy in connector/param_check.hpp)
//   (B) Opt-in compile-time constant literal binding (`orm::study::lit`)
//
// This header is NOT included by ORM.hpp and does NOT relax the library's
// security guarantee. It exists solely for the comparative evaluation in
// security/probes/literal_binding_study.cpp.
#include <array>
#include <concepts>
#include <string>
#include <string_view>
#include <type_traits>

namespace orm::study
{
    template <std::size_t N>
    struct FixedText
    {
        std::array<char, N> data{};
        constexpr FixedText(const char (&s)[N]) noexcept
        {
            for (std::size_t i = 0; i < N; ++i) data[i] = s[i];
        }
        [[nodiscard]] constexpr std::string_view view() const noexcept
        {
            return {data.data(), N > 0 ? N - 1 : 0};
        }
    };

    // Compile-time constant wrapper: accepts ONLY NTTPs (integers, enums, FixedText).
    // Passing a runtime std::string or non-constexpr variable is rejected by the compiler.
    template <auto V>
    struct const_lit
    {
        static constexpr auto value = V;
        [[nodiscard]] static constexpr auto get() noexcept
        {
            if constexpr (requires { V.view(); })
                return V.view();
            else
                return V;
        }
    };

    // Explicit helper to bind a compile-time constant safely into a prepared parameter slot.
    template <auto V>
    [[nodiscard]] consteval auto lit() noexcept
    {
        return const_lit<V>{};
    }
} // namespace orm::study
