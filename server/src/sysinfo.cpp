#include "sysinfo.hpp"

#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace glass {
namespace {

std::string run(const char *cmd) {
    std::string out;
    if (FILE *p = popen(cmd, "r")) {
        char buf[512];
        while (fgets(buf, sizeof buf, p)) out += buf;
        pclose(p);
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
    return out;
}

std::string field(const std::string &path, const std::string &key) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line))
        if (line.starts_with(key)) {
            auto v = line.substr(line.find_first_of(":=") + 1);
            v.erase(0, v.find_first_not_of(" \t\""));
            while (!v.empty() && (v.back() == '"' || v.back() == ' ')) v.pop_back();
            return v;
        }
    return {};
}

} // namespace

nlohmann::json staticInfo() {
    utsname u{};
    uname(&u);
    char host[256] = {};
    gethostname(host, sizeof host);
    nlohmann::json gpus = nlohmann::json::array();
    std::istringstream lines(run("lspci -mm 2>/dev/null | grep -E 'VGA|3D|Display'"));
    for (std::string l; std::getline(lines, l);) {
        // -mm fields are quoted: slot "class" "vendor" "device" ...
        std::vector<std::string> q;
        for (size_t i = l.find('"'); i != std::string::npos; i = l.find('"', i + 1)) {
            size_t j = l.find('"', i + 1);
            if (j == std::string::npos) break;
            q.push_back(l.substr(i + 1, j - i - 1));
            i = j;
        }
        if (q.size() >= 3) gpus.push_back(q[1] + " " + q[2]);
    }
    std::string nv = run("nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2>/dev/null");
    return {
        {"host", host},
        {"os", field("/etc/os-release", "PRETTY_NAME")},
        {"kernel", u.release},
        {"cpu", field("/proc/cpuinfo", "model name")},
        {"cores", sysconf(_SC_NPROCESSORS_ONLN)},
        {"gpus", gpus},
        {"nvidia", nv},
        {"session", std::getenv("XDG_CURRENT_DESKTOP") ? std::getenv("XDG_CURRENT_DESKTOP") : "Wayland"},
    };
}

nlohmann::json liveInfo() {
    struct sysinfo s{};
    sysinfo(&s);
    double unit = s.mem_unit;
    nlohmann::json j = {
        {"uptime", s.uptime},
        {"load", {s.loads[0] / 65536.0, s.loads[1] / 65536.0, s.loads[2] / 65536.0}},
        {"memTotal", s.totalram * unit},
        {"memUsed", (s.totalram - s.freeram - s.bufferram) * unit},
    };
    // Available memory is the honest "used" figure; sysinfo counts page cache as used.
    std::string avail = field("/proc/meminfo", "MemAvailable");
    if (!avail.empty()) j["memUsed"] = s.totalram * unit - std::stod(avail) * 1024;
    std::string nv = run("nvidia-smi --query-gpu=temperature.gpu,utilization.gpu,utilization.encoder,power.draw --format=csv,noheader,nounits 2>/dev/null");
    if (!nv.empty()) {
        std::istringstream ss(nv);
        std::string t, g, e, p;
        std::getline(ss, t, ',');
        std::getline(ss, g, ',');
        std::getline(ss, e, ',');
        std::getline(ss, p, ',');
        auto num = [](const std::string &x) { try { return std::stod(x); } catch (...) { return -1.0; } };
        j["gpu"] = {{"temp", num(t)}, {"util", num(g)}, {"enc", num(e)}, {"power", num(p)}};
    }
    std::ifstream bat("/sys/class/power_supply/BAT0/capacity"), st("/sys/class/power_supply/BAT0/status");
    int cap;
    std::string status;
    if (bat >> cap) {
        st >> status;
        j["battery"] = {{"percent", cap}, {"status", status}};
    }
    return j;
}

} // namespace glass
