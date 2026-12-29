#include "flog.h"
#include <mutex>
#include <chrono>
#include <ctime>
#include <string.h>
#include <inttypes.h>
#include <fmt/format.h>

#ifdef _WIN32
#include <Windows.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#ifndef FLOG_ANDROID_TAG
#define FLOG_ANDROID_TAG    "flog"
#endif
#endif


#define FORMAT_BUF_SIZE 16
#define ESCAPE_CHAR     '\\'

namespace flog {
    std::mutex outMtx;

    const char* TYPE_STR[_TYPE_COUNT] = {
        "DEBUG",
        "INFO",
        "WARN",
        "ERROR"
    };

#ifdef _WIN32
#define COLOR_WHITE (FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE)
    const WORD TYPE_COLORS[_TYPE_COUNT] = {
        FOREGROUND_GREEN | FOREGROUND_BLUE,
        FOREGROUND_GREEN,
        FOREGROUND_RED | FOREGROUND_GREEN,
        FOREGROUND_RED
    };
#else
#define COLOR_WHITE "\x1B[0m"
    const char* TYPE_COLORS[_TYPE_COUNT] = {
        "\x1B[36m",
        "\x1B[32m",
        "\x1B[33m",
        "\x1B[31m",
    };
#endif

#ifdef __ANDROID__
    const android_LogPriority TYPE_PRIORITIES[_TYPE_COUNT] = {
        ANDROID_LOG_DEBUG,
        ANDROID_LOG_INFO,
        ANDROID_LOG_WARN,
        ANDROID_LOG_ERROR
    };
#endif

    namespace {
        // Formats into out. A format error leaves the raw format string
        // followed by the error instead.
        void formatOrReport(fmt::memory_buffer& out, fmt::string_view format, fmt::format_args args) {
            try {
                fmt::vformat_to(fmt::appender(out), format, args);
            }
            catch (const fmt::format_error& e) {
                const std::string_view what = e.what();
                out.clear();
                out.append(format);
                out.append(std::string_view(" [log format error: "));
                out.append(what);
                out.push_back(']');
            }
        }
    }

    std::string vformatMessage(fmt::string_view format, fmt::format_args args) {
        fmt::memory_buffer buffer;
        formatOrReport(buffer, format, args);
        return fmt::to_string(buffer);
    }

    void vlog(Type type, fmt::string_view format, fmt::format_args args) {
        // Lines up to the buffer's inline size are formatted without touching the heap.
        fmt::memory_buffer buffer;
        formatOrReport(buffer, format, args);
        write(type, std::string_view(buffer.data(), buffer.size()));
    }

    void write(Type type, std::string_view message) {
        const int outLen = (int)message.size();
        const char* out = message.data();

        // Get output stream depending on type
        FILE* outStream = (type == TYPE_ERROR) ? stderr : stdout;

        // Get time
        auto now = std::chrono::system_clock::now();
        auto nowt = std::chrono::system_clock::to_time_t(now);
        // Not std::localtime(): all threads would share its result.
        std::tm nowc{};
#ifdef _WIN32
        localtime_s(&nowc, &nowt);
#else
        localtime_r(&nowt, &nowc);
#endif

        // Write to output
        {
            std::lock_guard<std::mutex> lck(outMtx);
#if defined(_WIN32)
            // Get output handle and return if invalid
            int wOutStream = (type == TYPE_ERROR) ? STD_ERROR_HANDLE  : STD_OUTPUT_HANDLE;
            HANDLE conHndl = GetStdHandle(wOutStream);
            if (!conHndl || conHndl == INVALID_HANDLE_VALUE) { return; }

            // Print beginning of log line
            SetConsoleTextAttribute(conHndl, COLOR_WHITE);
            fprintf(outStream, "[%02d/%02d/%02d %02d:%02d:%02d.%03d] [", nowc.tm_mday, nowc.tm_mon + 1, nowc.tm_year + 1900, nowc.tm_hour, nowc.tm_min, nowc.tm_sec, 0);

            // Switch color to the log color, print log type and
            SetConsoleTextAttribute(conHndl, TYPE_COLORS[type]);
            fputs(TYPE_STR[type], outStream);


            // Switch back to default color and print rest of log string
            SetConsoleTextAttribute(conHndl, COLOR_WHITE);
            fprintf(outStream, "] %.*s\n", outLen, out);

            // Windows fully buffers stdout when it isn't a console (redirected to
            // a file or a pipe), so a crash discards the last lines written —
            // exactly the ones naming the crash.
            fflush(outStream);
#elif defined(__ANDROID__)
            // Print format string
            __android_log_print(TYPE_PRIORITIES[type], FLOG_ANDROID_TAG, COLOR_WHITE "[%02d/%02d/%02d %02d:%02d:%02d.%03d] [%s%s" COLOR_WHITE "] %.*s\n",
                    nowc.tm_mday, nowc.tm_mon + 1, nowc.tm_year + 1900, nowc.tm_hour, nowc.tm_min, nowc.tm_sec, 0, TYPE_COLORS[type], TYPE_STR[type], outLen, out);
#else
            // Print format string
            fprintf(outStream, COLOR_WHITE "[%02d/%02d/%02d %02d:%02d:%02d.%03d] [%s%s" COLOR_WHITE "] %.*s\n",
                    nowc.tm_mday, nowc.tm_mon + 1, nowc.tm_year + 1900, nowc.tm_hour, nowc.tm_min, nowc.tm_sec, 0, TYPE_COLORS[type], TYPE_STR[type], outLen, out);
#endif
        }
    }

    // The string-list interface substitutes {} and {N} with the preformatted
    // arguments. A format spec after ':' is ignored: the arguments are text.
    void __log__(Type type, const char* fmt, const std::vector<std::string>& args) {
        // Reserve a buffer for the final output
        int argCount = args.size();
        int fmtLen = strlen(fmt) + 1;
        int totSize = fmtLen;
        for (const auto& a : args) { totSize += a.size(); }
        std::string out;
        out.reserve(totSize);

        // Parse format string
        bool escaped = false;
        int formatCounter = 0;
        bool inFormat = false;
        bool inSpec = false;
        int formatLen = 0;
        char formatBuf[FORMAT_BUF_SIZE+1];
        for (int i = 0; i < fmtLen - 1; i++) {
            // Get char
            const char c = fmt[i];

            // If this character is escaped, don't try to parse it
            if (escaped) {
                escaped = false;
                out += c;
                continue;
            }

            // State machine
            if (!inFormat && c != '{') {
                // Write to formatted output if not escape character
                if (c == ESCAPE_CHAR) {
                    escaped = true;
                }
                else {
                    out += c;
                }
            }
            else if (!inFormat) {
                // Start format mode
                inFormat = true;
                inSpec = false;
            }
            else if (c == '}') {
                // Stop format mode
                inFormat = false;

                // Insert string value or error
                if (!formatLen) {
                    // Use format counter as ID if available or print wrong format string
                    if (formatCounter < argCount) {
                        out += args[formatCounter++];
                    }
                    else {
                        out += "{}";
                    }
                }
                else {
                    // Parse number
                    formatBuf[formatLen] = 0;
                    formatCounter = std::atoi(formatBuf);

                    // Use ID if available or print wrong format string
                    if (formatCounter < argCount) {
                        out += args[formatCounter];
                    }
                    else {
                        out += '{';
                        out += formatBuf;
                        out += '}';
                    }

                    // Increment format counter
                    formatCounter++;
                }

                // Reset format counter
                formatLen = 0;
            }
            else if (c == ':') {
                inSpec = true;
            }
            else if (!inSpec) {
                // Add to format buffer
                if (formatLen < FORMAT_BUF_SIZE) { formatBuf[formatLen++] = c; }
            }
        }

        write(type, out);
    }

    std::string __toString__(const void* value) {
        return fmt::format("{}", value);
    }
}
