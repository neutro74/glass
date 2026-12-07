#pragma once
#include <nlohmann/json.hpp>

namespace glass {

// Facts about this PC that do not change while the server runs.
nlohmann::json staticInfo();
// Load, memory, uptime and GPU readings, cheap enough to send every couple of seconds.
nlohmann::json liveInfo();

} // namespace glass
