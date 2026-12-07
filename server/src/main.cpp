#include "session.hpp"
#include "util.hpp"

#include <sys/random.h>
#include <sys/stat.h>

#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace {

std::string makeKey() {
    static const char alphabet[] = "abcdefghijkmnopqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    unsigned char raw[28];
    if (getrandom(raw, sizeof raw, 0) != sizeof raw) std::abort();
    std::string key;
    for (unsigned char c : raw) key += alphabet[c % (sizeof alphabet - 1)];
    return key;
}

std::string loadKey(const fs::path &dir) {
    if (const char *env = std::getenv("GLASS_KEY"); env && *env) return env;
    fs::create_directories(dir);
    fs::path file = dir / "key";
    std::string key;
    if (std::ifstream in(file); in) std::getline(in, key);
    if (key.size() < 16) {
        key = makeKey();
        std::ofstream(file) << key << "\n";
        fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
        glass::log("main", "made a new key in {}", file.string());
    }
    return key;
}

} // namespace

int main(int argc, char **argv) {
    std::signal(SIGPIPE, SIG_IGN);
    const char *home = std::getenv("HOME");
    fs::path config = std::getenv("XDG_CONFIG_HOME") ? fs::path(std::getenv("XDG_CONFIG_HOME")) / "glass"
                                                     : fs::path(home ? home : ".") / ".config" / "glass";
    uint16_t port = std::getenv("GLASS_PORT") ? uint16_t(std::atoi(std::getenv("GLASS_PORT"))) : 8723;
    std::string bind = std::getenv("GLASS_BIND") ? std::getenv("GLASS_BIND") : "127.0.0.1";

    if (argc > 1 && std::string_view(argv[1]) == "--key") {
        std::printf("%s\n", loadKey(config).c_str());
        return 0;
    }
    if (!std::getenv("WAYLAND_DISPLAY")) {
        glass::log("main", "WAYLAND_DISPLAY is not set; run inside the desktop session");
        return 1;
    }

    std::string key = loadKey(config);
    try {
        glass::Host host(key, port, bind);
        host.run();
    } catch (const std::exception &e) {
        glass::log("main", "{} (is another glassd running on port {}?)", e.what(), port);
        return 1;
    }
}
