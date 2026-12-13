// Time-sliced heat/cool scheduler (#133). See slice_logic.h.

#include "slice_logic.h"

#include <cstdio>
#include <cstdlib>

namespace slice {

const char* mode_str(Mode m) {
    switch (m) {
        case Mode::Heat: return "heat";
        case Mode::Cool: return "cool";
        case Mode::Fan:  return "fan";
        default:         return "none";
    }
}

Mode parse_mode(const std::string& s) {
    if (s == "heat") return Mode::Heat;
    if (s == "cool") return Mode::Cool;
    return Mode::None;
}

Mode other(Mode m) {
    if (m == Mode::Heat) return Mode::Cool;
    if (m == Mode::Cool) return Mode::Heat;
    return Mode::None;
}

Mode desired_of(bool power_on, const std::string& mode) {
    if (!power_on) return Mode::None;
    if (mode == "HEAT") return Mode::Heat;
    if (mode == "COOL" || mode == "DRY") return Mode::Cool;
    if (mode == "FAN") return Mode::Fan;
    return Mode::None;
}

const char* phase_str(Phase p) {
    switch (p) {
        case Phase::Run:        return "run";
        case Phase::Changeover: return "changeover";
        default:                return "idle";
    }
}

Phase parse_phase(const std::string& s) {
    if (s == "run") return Phase::Run;
    if (s == "changeover") return Phase::Changeover;
    return Phase::Idle;
}

const char* directive_str(Directive d) {
    switch (d) {
        case Directive::Run:  return "run";
        case Directive::Hold: return "hold";
        default:              return "free";
    }
}

const char* need_str(Need n) {
    switch (n) {
        case Need::No:       return "no";
        case Need::Checking: return "checking";
        default:             return "yes";
    }
}

Need parse_need(const std::string& s) {
    if (s == "no") return Need::No;
    if (s == "checking") return Need::Checking;
    return Need::Yes;
}

static uint32_t clampu(uint32_t v, uint32_t lo, uint32_t hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

Config sanitize(const Config& c) {
    Config s = c;
    s.min_slice_s = clampu(c.min_slice_s, kMinSliceFloorS, kMinSliceCapS);
    s.max_slice_s = clampu(c.max_slice_s, s.min_slice_s, kMaxSliceCapS);
    s.settle_s    = clampu(c.settle_s, kMinSettleS, kMaxSettleS);
    return s;
}

std::string encode_config(const Config& c) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%d,%u,%u,%u", c.enabled ? 1 : 0,
                  static_cast<unsigned>(c.min_slice_s),
                  static_cast<unsigned>(c.max_slice_s),
                  static_cast<unsigned>(c.settle_s));
    return buf;
}

bool decode_config(const std::string& s, Config& out) {
    if (s.empty() || s.size() > 32) return false;
    unsigned long v[4];
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        size_t start = pos;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        if (pos == start || pos - start > 6) return false;
        v[i] = std::strtoul(s.substr(start, pos - start).c_str(), nullptr, 10);
        if (i < 3) {
            if (pos >= s.size() || s[pos] != ',') return false;
            ++pos;
        }
    }
    if (pos != s.size() || v[0] > 1) return false;
    Config c;
    c.enabled = v[0] == 1;
    c.min_slice_s = static_cast<uint32_t>(v[1]);
    c.max_slice_s = static_cast<uint32_t>(v[2]);
    c.settle_s = static_cast<uint32_t>(v[3]);
    out = sanitize(c);
    return true;
}

bool not_older(const State& a, const State& b) {
    if (a.term != b.term) return a.term > b.term;
    return a.seq >= b.seq;
}

std::string elect(const std::vector<Member>& members) {
    const std::string* best = nullptr;
    for (const auto& m : members) {
        if (!m.fresh || !m.capable || m.uid.empty()) continue;
        if (!best || m.uid < *best) best = &m.uid;
    }
    return best ? *best : std::string();
}

// ── Node ────────────────────────────────────────────────────────────────────

void Node::configure(const Config& c, uint32_t now_s) {
    Config s = sanitize(c);
    if (s.enabled && !cfg_.enabled) enabled_at_ = now_s;
    if (!s.enabled) {
        coord_ = false;
        coord_uid_.clear();
        have_state_ = false;
        state_ = State{};
        events_.clear();
    }
    cfg_ = s;
}

bool Node::warming_up(uint32_t now_s) const {
    return cfg_.enabled && now_s - enabled_at_ < kWarmupS;
}

uint32_t Node::elapsed_now(uint32_t now_s) const {
    if (coord_) return state_.elapsed_s;
    return state_.elapsed_s + (now_s - updated_at_);
}

const char* Node::take_event() {
    if (events_.empty()) return nullptr;
    const char* e = events_.front();
    events_.erase(events_.begin());
    return e;
}

void Node::push(const char* e) {
    if (events_.size() < 8) events_.push_back(e);
}

void Node::enter(Phase p, Mode m) {
    if (p == state_.phase && m == state_.mode) return;
    state_.phase = p;
    state_.mode = m;
    state_.elapsed_s = 0;
    state_.decide_s = 0;
    state_.check = false;
    opp_seen_ = false;
    ++state_.seq;
    if (p == Phase::Run) {
        push(m == Mode::Heat ? "Tandem: switched to heating"
                                 : "Tandem: switched to cooling");
    } else if (p == Phase::Changeover) {
        push(m == Mode::Heat ? "Tandem: changing over to heating"
                                 : "Tandem: changing over to cooling");
    } else {
        push("Tandem: idle \xE2\x80\x94 waiting for a room to need heat or cool");
    }
}

// Become coordinator: continue the newest schedule any peer knows about
// under a fresh term.
void Node::take_over(const std::vector<Member>& members) {
    const State* best = nullptr;
    for (size_t i = 1; i < members.size(); ++i) {
        const Member& m = members[i];
        if (!m.fresh || !m.has_state) continue;
        if (!best || !not_older(*best, m.state)) best = &m.state;
    }
    if (best) {
        state_.mode = best->mode;
        state_.phase = best->phase;
        state_.elapsed_s = best->elapsed_s;
        state_.decide_s = best->decide_s;
        state_.check = best->check;
    } else if (!have_state_) {
        state_ = State{};
    }
    state_.term = max_term_ + 1;
    state_.seq = 0;
    state_.coordinator = self_;
    max_term_ = state_.term;
    coord_ = true;
    push("Tandem: this head is now the coordinator");
}

void Node::tick(const std::vector<Member>& members, uint32_t now_s) {
    uint32_t dt = have_tick_ ? now_s - last_tick_ : 0;
    if (dt > 60) dt = 60;
    have_tick_ = true;
    last_tick_ = now_s;
    if (!cfg_.enabled || members.empty()) return;

    for (const auto& m : members) {
        if (m.fresh && m.has_state && m.state.term > max_term_) max_term_ = m.state.term;
    }

    const std::string elected = elect(members);
    const bool warm = warming_up(now_s);

    if (elected == self_ && !warm) {
        if (!coord_) {
            take_over(members);
        } else {
            // Another head published a newer term (e.g. we were partitioned
            // and someone else coordinated): adopt its schedule, outrank it.
            for (size_t i = 1; i < members.size(); ++i) {
                const Member& m = members[i];
                if (!m.fresh || !m.has_state || m.state.term <= state_.term) continue;
                state_.mode = m.state.mode;
                state_.phase = m.state.phase;
                state_.elapsed_s = m.state.elapsed_s;
                state_.decide_s = m.state.decide_s;
                state_.check = m.state.check;
                state_.term = max_term_ + 1;
                state_.seq = 0;
                max_term_ = state_.term;
            }
        }
        coord_uid_ = self_;
        schedule(members, dt);
        have_state_ = true;
        updated_at_ = now_s;
        return;
    }

    if (coord_) {
        // Stepping down: keep serving our own schedule until the new
        // coordinator publishes one (or kStaleS passes).
        coord_ = false;
        last_seen_ = now_s;
        updated_at_ = now_s;
    }
    // Follow the elected coordinator; while warming up as the would-be
    // coordinator, follow the newest schedule a peer knows about instead.
    const State* cand = nullptr;
    for (size_t i = 1; i < members.size(); ++i) {
        const Member& m = members[i];
        if (!m.fresh || !m.has_state) continue;
        if (elected != self_) {
            if (m.uid == elected && m.state.coordinator == elected) cand = &m.state;
        } else if (!cand || !not_older(*cand, m.state)) {
            cand = &m.state;
        }
    }
    coord_uid_ = cand ? cand->coordinator : elected;
    if (cand) {
        // A coordinator change can legitimately go "backwards" if the new
        // one never saw our term: accept it once ours has gone stale.
        const bool stale = !have_state_ || now_s - last_seen_ > kStaleS;
        if (stale || not_older(*cand, state_)) {
            if (stale || cand->term != state_.term || cand->seq != state_.seq ||
                cand->elapsed_s != state_.elapsed_s || cand->decide_s != state_.decide_s ||
                cand->check != state_.check) {
                state_ = *cand;
                updated_at_ = now_s;
            }
            have_state_ = true;
            last_seen_ = now_s;
        }
    }
    if (have_state_ && now_s - last_seen_ > kStaleS) have_state_ = false;
}

void Node::schedule(const std::vector<Member>& members, uint32_t dt) {
    bool want_heat = false, want_cool = false, defrost = false;
    for (const auto& m : members) {
        if (!m.fresh) continue;
        if (m.wants == Mode::Heat) want_heat = true;
        if (m.wants == Mode::Cool) want_cool = true;
        if (m.defrost) defrost = true;
    }
    auto demand = [&](Mode m) {
        return m == Mode::Heat ? want_heat : (m == Mode::Cool ? want_cool : false);
    };
    auto all_satisfied = [&](Mode md) {
        for (const auto& m : members) {
            if (m.fresh && m.wants == md && !m.satisfied) return false;
        }
        return true;
    };

    const Mode cur = state_.mode;
    switch (state_.phase) {
        case Phase::Idle: {
            // Nobody's turn: every room is held and checks its room (sensor or
            // air check); the first that needs its turn gets it, whichever
            // mode the unit last ran.
            state_.elapsed_s += dt;
            state_.check = want_heat || want_cool;
            const Member* first = nullptr;
            for (const auto& m : members) {
                // A room still reported parked at setpoint (a stale view from
                // before it was held) doesn't need a turn.
                if (!m.fresh || (m.wants != Mode::Heat && m.wants != Mode::Cool) ||
                    m.need != Need::Yes || m.satisfied)
                    continue;
                if (!first || m.uid < first->uid) first = &m;
            }
            if (!first) return;
            const Mode next = first->wants;
            // The unit only just stopped running the other way: let it settle.
            if (cur != Mode::None && next != cur && state_.elapsed_s < cfg_.settle_s) {
                enter(Phase::Changeover, next);
            } else {
                enter(Phase::Run, next);
            }
            return;
        }
        case Phase::Run: {
            if (!defrost) state_.elapsed_s += dt;
            const Mode opp = other(cur);
            if (!defrost && !demand(cur) && !demand(opp)) {
                enter(Phase::Idle, cur);
                return;
            }
            bool opp_yes = false;
            for (const auto& m : members) {
                if (m.fresh && m.wants == opp && m.need == Need::Yes) opp_yes = true;
            }
            // The turn's rooms are done (after the minimum turn) or switched
            // off, and no waiting room needs its turn: the unit rests until
            // some room does.
            if (!defrost && !opp_yes &&
                (!demand(cur) || (state_.elapsed_s >= cfg_.min_slice_s && all_satisfied(cur)))) {
                enter(Phase::Idle, cur);
                state_.check = true;
                return;
            }
            if (!demand(opp)) {
                state_.check = false;
                state_.decide_s = 0;
                opp_seen_ = false;
                return;
            }
            const uint32_t el = state_.elapsed_s;
            // A room that starts waiting late in a turn still gets time for its check.
            if (!opp_seen_) {
                opp_seen_ = true;
                if (!state_.decide_s && el + check_lead_ > cfg_.max_slice_s)
                    state_.decide_s = el + check_lead_;
            }
            const uint32_t decide = state_.decide_s ? state_.decide_s : cfg_.max_slice_s;
            const bool due = el >= decide;
            const bool early = el >= cfg_.min_slice_s && all_satisfied(cur);
            state_.check = demand(cur) && (early || el + check_lead_ >= decide);
            if (defrost) return;  // never switch mid-defrost
            if (!demand(cur)) {
                enter(Phase::Changeover, opp);
                return;
            }
            if (!due && !early) return;
            // Hand over only if a waiting room needs its turn.
            bool yes = false, checking = false;
            for (const auto& m : members) {
                if (!m.fresh || m.wants != opp) continue;
                if (m.need == Need::Yes) yes = true;
                if (m.need == Need::Checking) checking = true;
            }
            if (yes || (checking && due && el >= decide + kCheckWaitS)) {
                enter(Phase::Changeover, opp);
            } else if (due && !checking) {
                state_.decide_s = el + cfg_.max_slice_s;
                push(cur == Mode::Heat
                         ? "Tandem: kept heating \xE2\x80\x94 rooms waiting to cool don't need it yet"
                         : "Tandem: kept cooling \xE2\x80\x94 rooms waiting to heat don't need it yet");
            }
            return;
        }
        case Phase::Changeover: {
            state_.elapsed_s += dt;
            if (state_.elapsed_s < cfg_.settle_s) return;
            if (demand(cur)) {
                enter(Phase::Run, cur);
            } else if (demand(other(cur))) {
                enter(Phase::Run, other(cur));
            } else {
                enter(Phase::Idle, cur);
            }
            return;
        }
    }
}

Directive Node::directive(Mode wants, uint32_t now_s) const {
    if (!cfg_.enabled || wants == Mode::None) return Directive::Free;
    if (wants == Mode::Fan) {
        // Off while the unit heats (and while it changes over to heating, so
        // the heating rooms never start against a running fan); free otherwise.
        if (!have_state_ || state_.mode != Mode::Heat) return Directive::Free;
        return state_.phase == Phase::Idle ? Directive::Free : Directive::Hold;
    }
    if (!have_state_) return warming_up(now_s) ? Directive::Hold : Directive::Free;
    switch (state_.phase) {
        case Phase::Run:
            return wants == state_.mode ? Directive::Run : Directive::Hold;
        default:
            // Changeover, or Idle until the coordinator schedules our demand.
            return Directive::Hold;
    }
}

}  // namespace slice
