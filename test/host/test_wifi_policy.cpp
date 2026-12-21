#include "wifi_policy.h"

#include <cassert>

using namespace wifi;

int main() {
    // No router at power-on, then an AP without DHCP. Successful watchdog
    // kicks must allow a full negotiation window before the next kick.
    uint32_t down = 1;
    for (uint32_t now = 31; now <= 6 * 3600 + 1; now += 30) {
        assert(setup_for(true, now, 0) == Setup::None);
        const bool associated = now > 120;
        auto action = link_action(down, now, associated);
        if (now % 60 == 31) {
            assert(action == LinkAction::Wait);
        } else {
            assert(action == (associated ? LinkAction::RestartDhcp : LinkAction::Reconnect));
            down = now;
        }
    }
    assert(link_action(0, 22000, true) == LinkAction::Wait);

    // First-run setup has no deadline. Only explicit physical recovery
    // temporarily exposes setup on a configured head, even while offline.
    assert(setup_for(false, 22000, 0) == Setup::FirstRun);
    assert(setup_for(true, 22000, 22900) == Setup::Recovery);
    assert(setup_for(true, 22899, 22900) == Setup::Recovery);
    assert(setup_for(true, 22900, 22900) == Setup::None);
}
