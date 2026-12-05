#pragma once
#include <ctime>
#include <string>

std::string getTempFile(std::string file);

inline bool formatSondeUtc(char* output, size_t size, const char* format, time_t time) {
    std::tm utc{};
#ifdef _WIN32
    if (gmtime_s(&utc, &time) != 0) { return false; }
#else
    if (!gmtime_r(&time, &utc)) { return false; }
#endif
    return std::strftime(output, size, format, &utc) != 0;
}
