#pragma once
#include <vector>
#include <string>
#include <string_view>
#include <utility>
#include <stdint.h>
#if __has_include(<fmt/base.h>)
#include <fmt/base.h>
#else
// {fmt} before 11 (distro packages) declares the same API in core.h.
#include <fmt/core.h>
#endif

// Log lines use {fmt} replacement fields: {}, {0}, {:.2f}, {1:>8}, ...
// C++17 checks the fields when the string is wrapped in FMT_STRING (from
// <fmt/format.h>); otherwise a malformed format string is reported in the
// log line itself instead of throwing.
namespace flog {
    enum Type {
        TYPE_DEBUG,
        TYPE_INFO,
        TYPE_WARNING,
        TYPE_ERROR,
        _TYPE_COUNT
    };

    // Formats a message. A format error yields the raw format string followed
    // by the error, so a bad log call never throws.
    std::string vformatMessage(fmt::string_view format, fmt::format_args args);

    // Formats and writes one log line.
    void vlog(Type type, fmt::string_view format, fmt::format_args args);

    // Writes one already formatted log line.
    void write(Type type, std::string_view message);

    namespace detail {
        // {fmt} rejects a null C string; the log prints it as empty.
        inline fmt::string_view arg(const char* value) { return value ? fmt::string_view(value) : fmt::string_view(); }
        inline fmt::string_view arg(char* value) { return arg(static_cast<const char*>(value)); }
        template <typename T>
        inline const T& arg(const T& value) { return value; }

        template <typename... Args>
        using MappedFormatString =
            fmt::format_string<decltype(::flog::detail::arg(std::declval<const Args&>()))...>;

        // The checked format string's text. {fmt} 9 and later expose it as
        // get() and deprecate the implicit conversion (12.2); {fmt} 8 only
        // has the conversion.
        template <typename S>
        constexpr auto view(const S& format, int) -> decltype(fmt::string_view(format.get())) { return format.get(); }
        template <typename S>
        constexpr fmt::string_view view(const S& format, long) { return format; }
        template <typename S>
        constexpr fmt::string_view view(const S& format) { return view(format, 0); }

        template <typename... Args>
        inline std::string formatMapped(fmt::string_view format, const Args&... args) {
            return vformatMessage(format, fmt::make_format_args(args...));
        }

        template <typename... Args>
        inline void logMapped(Type type, fmt::string_view format, const Args&... args) {
            vlog(type, format, fmt::make_format_args(args...));
        }
    }

    template <typename... Args>
    inline std::string formatMessage(detail::MappedFormatString<Args...> format, const Args&... args) {
        return detail::formatMapped(detail::view(format), detail::arg(args)...);
    }

    // Logging functions
    template <typename... Args>
    inline void log(Type type, detail::MappedFormatString<Args...> format, const Args&... args) {
        detail::logMapped(type, detail::view(format), detail::arg(args)...);
    }

    template <typename... Args>
    inline void debug(detail::MappedFormatString<Args...> format, const Args&... args) {
        detail::logMapped(TYPE_DEBUG, detail::view(format), detail::arg(args)...);
    }

    template <typename... Args>
    inline void info(detail::MappedFormatString<Args...> format, const Args&... args) {
        detail::logMapped(TYPE_INFO, detail::view(format), detail::arg(args)...);
    }

    template <typename... Args>
    inline void warn(detail::MappedFormatString<Args...> format, const Args&... args) {
        detail::logMapped(TYPE_WARNING, detail::view(format), detail::arg(args)...);
    }

    template <typename... Args>
    inline void error(detail::MappedFormatString<Args...> format, const Args&... args) {
        detail::logMapped(TYPE_ERROR, detail::view(format), detail::arg(args)...);
    }

    // Entry points called by plugins built against the logger's earlier
    // string-list interface. The arguments arrive already converted to text.
    void __log__(Type type, const char* fmt, const std::vector<std::string>& args);
    std::string __toString__(const void* value);
}
