#include <utils/flog.h>
#include <fmt/format.h>

#include <cstdint>
#include <iostream>
#include <string>

namespace {
    int failures = 0;

    void expectEqual(const std::string& actual, const std::string& expected, const char* what) {
        if (actual == expected) { return; }
        std::cerr << what << ": expected \"" << expected << "\", got \"" << actual << "\"\n";
        ++failures;
    }

    void testPrecisionFields() {
        // Each field has its own value and precision; a parser that drops the
        // spec repeats the first value or prints default float text.
        expectEqual(flog::formatMessage("Scale: {:.3f} -> {:.3f} (detected={:.2f}, factor={:.2f})",
                                        1.25f, 1.5f, 1.0f, 2.125),
                    "Scale: 1.250 -> 1.500 (detected=1.00, factor=2.12)", "explicit precision");
        expectEqual(flog::formatMessage(FMT_STRING("{:.2f} {:.3f}"), 0.5, 7100000.25),
                    "0.50 7100000.250", "FMT_STRING precision");
    }

    void testArgumentIds() {
        expectEqual(flog::formatMessage("{} {} {}", 1, "two", std::string("three")), "1 two three", "automatic ids");
        expectEqual(flog::formatMessage("{1} {0} {1}", 1, 2), "2 1 2", "manual ids");
        expectEqual(flog::formatMessage("{{literal}} {}", 3), "{literal} 3", "escaped braces");
    }

    void testArgumentTypes() {
        const char* nullText = nullptr;
        char* nullMutable = nullptr;
        char buffer[] = "mutable";
        expectEqual(flog::formatMessage(FMT_STRING("[{}][{}][{}]"), nullText, nullMutable, buffer), "[][][mutable]", "C strings");
        expectEqual(flog::formatMessage(FMT_STRING("{:p}"), fmt::ptr(nullText)), "0x0", "C-string pointer");
        expectEqual(flog::formatMessage("{} {}", true, 'x'), "true x", "bool and char");
        expectEqual(flog::formatMessage("{} {}", uint8_t(200), int8_t(-5)), "200 -5", "8-bit integers");
        expectEqual(flog::formatMessage("{} {}", uint64_t(18446744073709551615ull), int64_t(-1)),
                    "18446744073709551615 -1", "64-bit integers");
        expectEqual(flog::formatMessage("{} {}", 1.5f, 0.1), "1.5 0.1", "shortest float text");
        const void* pointer = reinterpret_cast<const void*>(uintptr_t(0x1234));
        expectEqual(flog::formatMessage("{}", pointer), "0x1234", "pointer");
        expectEqual(flog::__toString__(pointer), "0x1234", "legacy pointer text");
    }

    void testFormatErrors() {
        // A runtime-checked string with a bad field reports the error instead
        // of throwing out of the log call.
        const std::string missing = flog::formatMessage("value {} {}", 1);
        expectEqual(missing.substr(0, 17), "value {} {} [log ", "missing argument");
        const std::string badSpec = flog::formatMessage("{:.2f}", "text");
        expectEqual(badSpec.substr(0, 11), "{:.2f} [log", "bad spec");
    }

    void testWrite() {
        // A line longer than the inline buffer, a missing argument and the
        // legacy entry point all print without throwing.
        flog::info("flog_tests: {:.2f} {}", 0.125, std::string(600, 'x'));
        flog::info("flog_tests: missing {} {}", 1);
        flog::__log__(flog::TYPE_INFO, "flog_tests: legacy {0} {:.2f}", { "a", "b" });
    }
}

int main() {
    testPrecisionFields();
    testArgumentIds();
    testArgumentTypes();
    testFormatErrors();
    testWrite();
    if (failures) {
        std::cerr << failures << " flog check(s) failed\n";
        return 1;
    }
    std::cout << "flog_tests passed\n";
    return 0;
}
