#pragma once

#include <cstdint>

namespace wifi {

enum class LinkAction { Wait, Reconnect, RestartDhcp };

inline LinkAction link_action(uint32_t down_since, uint32_t now, bool associated) {
    if (!down_since || now - down_since < 60) return LinkAction::Wait;
    return associated ? LinkAction::RestartDhcp : LinkAction::Reconnect;
}

enum class Setup { None, FirstRun, Recovery };

inline Setup setup_for(bool configured, uint32_t now, uint32_t physical_until) {
    if (!configured) return Setup::FirstRun;
    return now < physical_until ? Setup::Recovery : Setup::None;
}

}  // namespace wifi
