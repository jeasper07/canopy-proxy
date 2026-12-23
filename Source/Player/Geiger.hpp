#pragma once

/* /autogeiger: finds the hidden radioactive crystal with a Geiger Counter.

   What the server sends (recorded from the live server): while the Geiger Counter
   is held, a PACKET_SEND_PARTICLE_EFFECT (type 17) arrives at your position
   with particle 114 (float at 0x24) and the signal level as a float at 0x20:
     0 = nothing nearby (> ~15 tiles), 1 = ~8-15 tiles, 2 = within ~7 tiles.
   The ping comes every 2 s, every 1 s once you are within ~3 tiles. Standing
   on the crystal finds it ("You are aglow with radiation!", the counter is
   removed and starts charging).

   Search: every reading rules out the tiles whose distance does not fit the
   level (and the ping speed). The walker heads for the nearest tile that
   still fits all recent readings, re-planning after each ping. Tiles you
   have stood on without finding the crystal are ruled out too.

   Walking: only where a player can really go - along the ground, jumps of at
   most 2 tiles, falls into gaps; never into blocks or deadly tiles. Tiles it
   passes are ruled out (stepping on the crystal would have found it).
   Network thread only (called under Network.peer_mutex). */

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <unordered_set>
#include <queue>
#include <random>
#include <string>
#include <vector>

#include "../Items/Items.hpp"
#include "../Logger/Logger.hpp"
#include "../Network/WorldScan.hpp"
#include "../Packets/Packets.hpp"
#include "Automation.hpp"
#include "Player.hpp"

class GeigerHunter {
public:
    static constexpr float PARTICLE = 114.0f;

    struct Reading { int x, y, level; bool fast; long long at; };

    /* Signal level expected at distance d (tiles) from the crystal. */
    static int Band(double d) { return d < 0.75 ? 3 : d <= 7.5 ? 2 : d <= 15.0 ? 1 : 0; }

    /* ------------------------------------------------------------ control */
    std::string Start(ENetPeer* CLIENT) {
        if (!WorldScan.reliable || WorldScan.width == 0) return "the world map is not known yet - re-enter the world and try again.";
        if (Player.position.x <= 0) return "your position is not known yet - take one step and try again.";
        Reset();
        Automation.geiger = true;
        Say(CLIENT, "`2Auto-geiger ON``: hold your Geiger Counter. It explores until there is a signal, then follows it. Walk away yourself or type /autogeiger to stop.");
        Replan(CLIENT);
        return "";
    }
    void Stop(ENetPeer* CLIENT, const std::string& why) {
        if (!Automation.geiger && path_.empty()) return;
        Automation.geiger = false;
        path_.clear();
        sub_.clear();
        ownLog_ = false;
        if (CLIENT && !why.empty()) Say(CLIENT, why);
        LOG_INFO("geiger: stopped ({})", why);
    }
    void OnWorldChange() {
        Automation.geiger = false;
        ownLog_ = false;
        Reset();
    }

    /* -------------------------------------------------------- packet hooks */
    void OnServerParticle(const uint8_t* p, size_t n, ENetPeer* CLIENT) {
        if (n < 4 + 0x28) return;
        float level, particle, x, y;
        std::memcpy(&x, p + 4 + 0x18, 4);
        std::memcpy(&y, p + 4 + 0x1C, 4);
        std::memcpy(&level, p + 4 + 0x20, 4);
        std::memcpy(&particle, p + 4 + 0x24, 4);
        if (particle != PARTICLE) return;
        const long long now = Now();
        const bool fast = lastPingMs_ > 0 && now - lastPingMs_ < 1400;
        lastPingMs_ = now;
        if (!Automation.geiger) return;
        const int lv = static_cast<int>(std::lround(level));
        readings_.push_back({ TileX(x), TileY(y), lv, fast, now });
        /* "nothing within ~15 tiles of here" stays true: remember it for good */
        if (lv == 0 && (heard_.empty() || std::hypot(heard_.back().first - TileX(x), heard_.back().second - TileY(y)) >= 3))
            heard_.push_back({ TileX(x), TileY(y) });
        while (readings_.size() > 24) readings_.pop_front();
        if (lv != lastLevel_) {
            static const char* names[] = { "`4no signal``", "`6weak signal``", "`2strong signal``", "`2ON IT``" };
            Overlay(CLIENT, std::string("Geiger: ") + names[std::clamp(lv, 0, 3)]);
            lastLevel_ = lv;
        }
        Replan(CLIENT);
    }

    void OnServerText(const std::string& text, ENetPeer* CLIENT) {
        if (!Automation.geiger) return;
        if (text.find("aglow with radiation") != std::string::npos || text.find("Geiger Counter removed") != std::string::npos ||
            text.find("Charging Geiger Counter") != std::string::npos)
            Stop(CLIENT, "`2Auto-geiger: crystal found!`` The counter is charging now; type /autogeiger again when it is ready.");
    }

    /* Client -> server movement. Returns false to hold it back. */
    bool OnClientMove(const uint8_t* p, size_t n, ENetPeer* CLIENT) {
        if (n >= 60) template_.assign(p, p + n);
        if (!Automation.geiger) return true;
        float x;
        std::memcpy(&x, p + 4 + 0x18, 4);
        /* Falling/landing is vertical; only walking sideways means "you". */
        if (curX_ >= 0 && std::abs(TileX(x) - curX_) > 2) {
            Stop(CLIENT, "`4Auto-geiger stopped``: you moved.");
            return true;
        }
        return path_.empty() && sub_.empty();
    }

    /* ---------------------------------------------------------------- tick */
    void Tick(ENetPeer* CLIENT, ENetPeer* SERVER) {
        if (!Automation.geiger) return;
        const long long now = Now();
        if (now < Automation.pausedUntilMs) return;
        if (!warnedNoPing_ && now - std::max(lastPingMs_, startedMs_) > 6000) {
            warnedNoPing_ = true;
            Say(CLIENT, "`6Auto-geiger``: the Geiger Counter sends no signal - it is not in your hand, or still charging after the last find. Exploring by guess until it works.");
        }
        /* Nothing to walk: plan again (no ping needed, e.g. while exploring). */
        if (path_.empty() && sub_.empty()) {
            if (now - lastPlanMs_ >= 1200) Replan(CLIENT);
            return;
        }
        if (now - startedMs_ > MAX_RUN_MS) {
            Stop(CLIENT, "`6Auto-geiger stopped``: 10 minutes without a find - take a break (long bot sessions get noticed).");
            return;
        }
        if (now < nextStepMs_ || template_.size() < 60) return;

        /* Each tile is walked in two half steps, like the game reports a walk. */
        if (sub_.empty()) {
            const auto [tx, ty] = path_.front();
            path_.pop_front();
            const float fx = tx * 32.0f + 6.0f, fy = ty * 32.0f + 1.0f;
            const float px = curX_ >= 0 ? curX_ * 32.0f + 6.0f : fx, py = curY_ >= 0 ? curY_ * 32.0f + 1.0f : fy;
            sub_.push_back({ (px + fx) / 2, (py + fy) / 2 });
            sub_.push_back({ fx, fy });
            EnterTile(tx, ty);
        }
        const auto [x, y] = sub_.front();
        sub_.pop_front();
        const int gap = std::uniform_int_distribution<int>(110, 160)(rng_);   /* 220-320 ms per tile */
        Send(CLIENT, SERVER, x, y, gap);
        nextStepMs_ = now + gap;
        /* a short pause now and then, like a person looking around */
        if (sub_.empty() && --untilBreak_ <= 0) {
            untilBreak_ = std::uniform_int_distribution<int>(12, 30)(rng_);
            nextStepMs_ += std::uniform_int_distribution<int>(600, 2000)(rng_);
        }
    }

    size_t Candidates() const { return candidates_; }

private:
    std::deque<Reading> readings_;
    std::unordered_set<int> passed_;               /* tiles stepped on: no crystal there */
    std::vector<std::pair<int, int>> heard_;       /* places that said "no signal" (whole session) */
    int exploreTarget_ = -1;                       /* random exploration goal, kept until reached */
    std::vector<std::pair<int, int>> walked_;      /* explored on foot while there was no signal */
    bool ownLog_ = false;                          /* we switched the packet recorder on */
    std::deque<std::pair<int, int>> path_;
    std::deque<std::pair<float, float>> sub_;      /* half steps of the tile being entered */
    float lastSentX_ = -1, lastSentY_ = -1;
    int untilBreak_ = 20;
    static constexpr long long MAX_RUN_MS = 10 * 60 * 1000;
    std::vector<uint8_t> template_;
    long long lastPingMs_ = 0, startedMs_ = 0, nextStepMs_ = 0, lastPlanMs_ = 0;
    int lastLevel_ = -1, curX_ = -1, curY_ = -1;
    bool warnedNoPing_ = false;
    size_t candidates_ = 0;
    std::mt19937 rng_{ std::random_device{}() };

    static long long Now() { return WorldScanner::NowMs(); }
    static int TileX(float x) { return static_cast<int>((x + 10.0f) / 32.0f); }
    static int TileY(float y) { return static_cast<int>((y + 15.0f) / 32.0f); }
    static int W() { return static_cast<int>(WorldScan.width); }
    static int H() { return static_cast<int>(WorldScan.height); }

    void Reset() {
        readings_.clear(); passed_.clear(); path_.clear(); sub_.clear(); heard_.clear(); walked_.clear(); exploreTarget_ = -1;
        lastSentX_ = lastSentY_ = -1;
        lastLevel_ = -1; candidates_ = 0; startedMs_ = Now(); lastPingMs_ = 0; warnedNoPing_ = false;
        curX_ = curY_ = -1;
    }

    /* ------------------------------------------------------- the terrain */
    static const Items* Fg(int x, int y) {
        if (x < 0 || y < 0 || x >= W() || y >= H()) return nullptr;
        const size_t i = static_cast<size_t>(y) * W() + x;
        if (i >= WorldScan.fg.size()) return nullptr;
        const int fg = WorldScan.fg[i];
        if (fg == 0 || static_cast<size_t>(fg) >= items.size()) return nullptr;
        return &items[fg];
    }
    static bool Inside(int x, int y) { return x >= 0 && y >= 0 && x < W() && y < H(); }
    static bool Deadly(const Items* it) {
        return it && (it->type == type::DEADLY || it->type == type::FIRE_PAIN || it->type == type::STING_PAIN || it->type == type::TOGGLEABLE_DEADLY);
    }
    /* A player can be inside this tile. */
    static bool Open(int x, int y) {
        if (!Inside(x, y)) return false;
        const Items* it = Fg(x, y);
        if (!it) return true;
        if (Deadly(it)) return false;
        return it->collision == NO_COLLISION || it->collision == ON_TOP;
    }
    /* Something safe to stand on below (x, y). */
    static bool Ground(int x, int y) {
        if (y + 1 >= H()) return true;
        if (!Inside(x, y + 1)) return false;
        const Items* it = Fg(x, y + 1);
        if (!it || Deadly(it)) return false;
        return it->collision != NO_COLLISION;
    }
    static bool Stand(int x, int y) { return Open(x, y) && Ground(x, y); }

    /* How badly a crystal at (cx,cy) disagrees with the readings. */
    double Misfit(int cx, int cy) const {
        double bad = 0;
        for (const Reading& r : readings_) {
            const double d = std::hypot(r.x - cx, r.y - cy);
            const int want = Band(d);
            if (want != r.level && r.level < 3) {
                const bool edge = std::abs(d - 7.5) < 1.2 || std::abs(d - 15.0) < 1.5;
                bad += edge ? 0.5 : 1.0 * std::abs(want - r.level);
            }
            if (r.level == 2 && r.fast != (d <= 3.5) && std::abs(d - 3.5) > 1.0) bad += 0.5;
        }
        if (passed_.count(cy * W() + cx)) bad += 3.0;
        return bad;
    }

    /* -------------------------------------------------------- planning */
    /* Moves between standing tiles; each comes with the tiles walked through. */
    struct Move { int to; std::vector<std::pair<int, int>> steps; int cost; };

    void Moves(int x, int y, std::vector<Move>& out) const {
        out.clear();
        for (int dx : { -1, 1 }) {
            const int nx = x + dx;
            /* walk, or walk off the edge and fall */
            if (Open(nx, y)) {
                std::vector<std::pair<int, int>> st{ { nx, y } };
                int ny = y;
                while (!Stand(nx, ny) && Open(nx, ny + 1) && ny - y < 30) { ++ny; st.push_back({ nx, ny }); }
                if (Stand(nx, ny)) out.push_back({ ny * W() + nx, st, 2 + (ny - y) });
            }
            /* jump across a 1-tile gap or hazard (lava, spikes): up, over 2, down */
            for (int hj = 1; hj <= 2; ++hj) {
                bool clear = true;
                std::vector<std::pair<int, int>> st;
                for (int k = 1; k <= hj && clear; ++k) { clear = Open(x, y - k); st.push_back({ x, y - k }); }
                if (!clear || !Open(nx, y - hj) || !Open(x + 2 * dx, y - hj)) continue;
                st.push_back({ nx, y - hj });
                const int fx = x + 2 * dx;
                st.push_back({ fx, y - hj });
                int fy = y - hj;
                while (!Stand(fx, fy) && Open(fx, fy + 1) && fy - y < 30) { ++fy; st.push_back({ fx, fy }); }
                if (Stand(fx, fy)) { out.push_back({ fy * W() + fx, st, 6 + 2 * hj + std::max(0, fy - y) }); break; }
            }
            /* jump up 1-2 tiles onto a ledge */
            std::vector<std::pair<int, int>> up;
            for (int h = 1; h <= 2; ++h) {
                if (!Open(x, y - h)) break;
                up.push_back({ x, y - h });
                if (Stand(nx, y - h)) {
                    auto st = up;
                    st.push_back({ nx, y - h });
                    out.push_back({ (y - h) * W() + nx, st, 3 + 2 * h });
                }
            }
        }
    }

    /* Head for the nearest place that still fits the readings. */
    void Replan(ENetPeer* CLIENT) {
        lastPlanMs_ = Now();
        const int w = W(), h = H();
        if (!w || !h) return;
        if (curX_ < 0) { curX_ = TileX(Player.position.x); curY_ = TileY(Player.position.y); }
        int sx = curX_, sy = curY_;
        path_.clear();

        /* Start from where we will stand (fall down first if in the air). */
        std::deque<std::pair<int, int>> prefix;
        if (!Open(sx, sy) && Open(sx, sy - 1)) --sy;
        while (Open(sx, sy) && !Stand(sx, sy) && sy + 1 < h) { ++sy; prefix.push_back({ sx, sy }); }
        if (!Stand(sx, sy)) { LOG_INFO("geiger: no ground under {},{}", sx, sy); return; }
        const int start = sy * w + sx;

        std::vector<int> cost(static_cast<size_t>(w) * h, INT32_MAX), from(cost.size(), -1);
        std::vector<std::vector<std::pair<int, int>>> how(cost.size());
        using Q = std::pair<int, int>;
        std::priority_queue<Q, std::vector<Q>, std::greater<Q>> q;
        cost[start] = 0; q.push({ 0, start });
        std::vector<Move> mv;
        while (!q.empty()) {
            const auto [c, i] = q.top(); q.pop();
            if (c != cost[i]) continue;
            Moves(i % w, i / w, mv);
            for (auto& m : mv) {
                if (c + m.cost >= cost[m.to]) continue;
                cost[m.to] = c + m.cost; from[m.to] = i; how[m.to] = std::move(m.steps);
                q.push({ cost[m.to], m.to });
            }
        }

        bool positive = false;
        for (const Reading& r : readings_) positive |= r.level > 0;
        struct Pick { double misfit = 1e9; long cost = LONG_MAX; int stand = -1, hop = 0, tx = -1, ty = -1; } best;
        size_t fits = 0;

        if (!positive) {
            /* Exploring: a random place nobody has listened at yet (no
               "no signal" within 14 tiles), nearer ones more likely. Kept
               until reached, so it does not zig-zag. */
            auto covered = [&](int x, int y) {
                for (const auto& [hx, hy] : heard_) if (std::hypot(hx - x, hy - y) < 14.0) return true;
                for (const auto& [wx, wy] : walked_) if (std::hypot(wx - x, wy - y) < 8.0) return true;
                return false;
            };
            if (exploreTarget_ >= 0 && (cost[exploreTarget_] == INT32_MAX || exploreTarget_ == start ||
                                        covered(exploreTarget_ % w, exploreTarget_ / w)))
                exploreTarget_ = -1;
            if (exploreTarget_ < 0) {
                std::vector<int> pool; std::vector<double> weight;
                for (int i = 0; i < w * h; ++i) {
                    if (cost[i] == INT32_MAX || i == start) continue;
                    const int x = i % w, y = i / w;
                    if (std::hypot(x - sx, y - sy) < 10 || covered(x, y)) continue;
                    pool.push_back(i);
                    weight.push_back(1.0 / (20.0 + cost[i]));
                }
                if (pool.empty() && (!heard_.empty() || !walked_.empty())) {
                    LOG_INFO("geiger: every reachable area said no signal - listening again everywhere");
                    Say(CLIENT, "`6Auto-geiger``: no signal anywhere reachable - searching the world again.");
                    heard_.clear();
                    walked_.clear();
                    return;
                }
                if (!pool.empty()) {
                    std::discrete_distribution<size_t> pick(weight.begin(), weight.end());
                    exploreTarget_ = pool[pick(rng_)];
                }
            }
            if (exploreTarget_ >= 0) best = { 0, cost[exploreTarget_], exploreTarget_, 0, exploreTarget_ % w, exploreTarget_ / w };
        } else {
            exploreTarget_ = -1;
            /* Following the signal: every standing tile plus the 1-2 tiles
               above it (reached with a jump in place). */
            for (int i = 0; i < w * h; ++i) {
                if (cost[i] == INT32_MAX) continue;
                const int x = i % w, y = i / w;
                for (int hop = 0; hop <= 2; ++hop) {
                    if (hop && !Open(x, y - hop)) break;
                    const int tx = x, ty = y - hop;
                    if (tx == sx && ty == sy) continue;
                    const double m = Misfit(tx, ty);
                    const long c = cost[i] + 3L * hop;
                    if (m < best.misfit - 1e-9) { best = { m, c, i, hop, tx, ty }; fits = 1; }
                    else if (std::abs(m - best.misfit) < 1e-9) { ++fits; if (c < best.cost) best = { m, c, i, hop, tx, ty }; }
                }
            }
        }
        candidates_ = fits;
        if (best.stand < 0) {
            LOG_INFO("geiger: nothing reachable left to try - starting over");
            readings_.clear(); passed_.clear();
            Say(CLIENT, "`6Auto-geiger``: searched everything reachable here - starting over.");
            return;
        }

        std::deque<std::pair<int, int>> route;
        for (int i = best.stand; i != start && i >= 0; i = from[i])
            for (auto it = how[i].rbegin(); it != how[i].rend(); ++it) route.push_front(*it);
        for (int k = 1; k <= best.hop; ++k) route.push_back({ best.stand % w, best.stand / w - k });
        for (int k = best.hop - 1; k >= 0; --k) route.push_back({ best.stand % w, best.stand / w - k });
        for (auto it = prefix.rbegin(); it != prefix.rend(); ++it) route.push_front(*it);
        /* Re-planned at every ping anyway: walk at most 16 tiles of it. */
        while (route.size() > 16) route.pop_back();
        path_ = route;
        LOG_INFO("geiger: at {},{} readings {} (last level {}) | {} tile(s) fit, misfit {:.1f} | heading to {},{} ({} steps)",
                 sx, sy, readings_.size(), readings_.empty() ? -1 : readings_.back().level, fits, best.misfit, best.tx, best.ty, path_.size());
    }

    /* Bookkeeping when a tile is entered. */
    void EnterTile(int tx, int ty) {
        curX_ = tx; curY_ = ty;
        passed_.insert(ty * W() + tx);
        /* while there is no signal, everything ~8 tiles around the way counts as searched */
        bool positive = false;
        for (const Reading& r : readings_) positive |= r.level > 0;
        if (!positive && (walked_.empty() || std::hypot(walked_.back().first - tx, walked_.back().second - ty) >= 3))
            walked_.push_back({ tx, ty });
    }

    /* One movement packet: position plus the speed it took to get there. */
    void Send(ENetPeer* CLIENT, ENetPeer* SERVER, float x, float y, int gapMs) {
        const float dx = lastSentX_ < 0 ? 0 : x - lastSentX_, dy = lastSentY_ < 0 ? 0 : y - lastSentY_;
        const float vx = dx * 1000.0f / static_cast<float>(gapMs), vy = dy * 1000.0f / static_cast<float>(gapMs);
        const bool left = dx < 0 || (dx == 0 && lastLeft_);
        lastLeft_ = left;
        lastSentX_ = x; lastSentY_ = y;
        Player.position.x = x;
        Player.position.y = y;

        std::vector<uint8_t> pkt(template_.begin(), template_.begin() + 60);
        pkt[4] = 0;                               /* PACKET_STATE */
        std::memset(pkt.data() + 4 + 0x34, 0, 4); /* no extra data */
        int state; std::memcpy(&state, pkt.data() + 4 + 0x0C, 4);
        state = (state & ~0x10) | (left ? 0x10 : 0);
        std::memcpy(pkt.data() + 4 + 0x0C, &state, 4);
        std::memcpy(pkt.data() + 4 + 0x18, &x, 4);
        std::memcpy(pkt.data() + 4 + 0x1C, &y, 4);
        std::memcpy(pkt.data() + 4 + 0x20, &vx, 4);
        std::memcpy(pkt.data() + 4 + 0x24, &vy, 4);
        int tile = -1;
        std::memcpy(pkt.data() + 4 + 0x2C, &tile, 4);
        std::memcpy(pkt.data() + 4 + 0x30, &tile, 4);
        if (SERVER && SERVER->state == ENET_PEER_STATE_CONNECTED)
            if (ENetPacket* e = enet_packet_create(pkt.data(), pkt.size(), ENET_PACKET_FLAG_RELIABLE)) enet_peer_send(SERVER, 0, e);

        if (CLIENT && CLIENT->state == ENET_PEER_STATE_CONNECTED) {
            GamePacketBuilder b(0, Player.netID);
            b.Insert("OnSetPos").Insert(x, y);
            b.CreatePacket(CLIENT);
        }
    }
    bool lastLeft_ = false;

    static void Say(ENetPeer* CLIENT, const std::string& text) {
        if (!CLIENT) return;
        GamePacket<OnConsoleMessage> m; m.text = text; SendGamePacket(CLIENT, m);
    }
    static void Overlay(ENetPeer* CLIENT, const std::string& text) {
        if (!CLIENT) return;
        GamePacket<OnTextOverlay> m; m.text = text; SendGamePacket(CLIENT, m);
    }
};

inline GeigerHunter Geiger;
