#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>

namespace glass {

inline int64_t nowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
}

inline int64_t monoUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

template <typename... A>
void log(std::string_view tag, std::format_string<A...> fmt, A &&...args) {
    std::string line = std::format(fmt, std::forward<A>(args)...);
    std::fprintf(stderr, "[%.*s] %s\n", int(tag.size()), tag.data(), line.c_str());
}

// Moving average for timings shown on the page.
struct Avg {
    double value = 0;
    bool primed = false;
    void add(double v) {
        value = primed ? value * 0.9 + v * 0.1 : v;
        primed = true;
    }
};

} // namespace glass
