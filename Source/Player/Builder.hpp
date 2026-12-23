#pragma once

/* /autoclear.

   /autoclear: breaks every block and background in the world (not bedrock,
   the main door or locks). Works from the top down like a person digging:
   walks to a spot next to the next tile, punches it until it is gone, and
   picks up what drops (auto-collect is switched on while it runs).


   Moving: the same physics as /autogeiger - walking, falls, jumps of at most
   2 tiles, never into blocks or deadly tiles. Platforms (one-way) are used
   to climb. Each tile walked
   in two half steps, punches 3.5-4.5 a second, short pauses now and then.


   Network thread only (called under Network.peer_mutex). */

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <queue>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../Items/Items.hpp"
#include "../Logger/Logger.hpp"
#include "../Network/WorldScan.hpp"
#include "../Packets/Packets.hpp"
#include "Automation.hpp"
#include "Player.hpp"

class WorldBuilder {
public:
    enum Mode { NONE, CLEAR,
    };
    static constexpr int DIRT = 2, DIRT_SEED = 3;
    static constexpr int REACH = 1;   /* tiles around you that are punched/placed (incl. diagonals) */

    Mode mode = NONE;

    /* ------------------------------------------------------------ control */
    std::string Start(Mode m, ENetPeer* CLIENT) {
        if (!WorldScan.reliable || WorldScan.width == 0) return "the world map is not known yet - re-enter the world and try again.";
        if (Player.position.x <= 0) return "your position is not known yet - take one step and try again.";
        if (Automation.geiger || Player.autofarm.running) return "stop /autogeiger and /farm first.";
        if (template_.size() < 60) return "take one step first (the bot copies your movement packet).";
        Reset();
        mode = m;
        Automation.builder = true;
        if (!Automation.collect.on) { Automation.collect.on = true; ownCollect_ = true; }
        const size_t left = Remaining();
        std::string msg = "`2Auto-clear ON``: " + std::to_string(left) + " tile(s) to break. Walk away or type /autoclear to stop.";
        Say(CLIENT, msg);
        LOG_INFO("builder: mode {} started, {} tiles", static_cast<int>(m), left);
        return "";
    }

    void Stop(ENetPeer* CLIENT, const std::string& why) {
        if (mode == NONE && !Automation.builder) return;
        mode = NONE;
        Automation.builder = false;
        path_.clear(); sub_.clear(); job_ = {};
        if (ownCollect_) Automation.collect.on = false;
        ownCollect_ = false;
        if (CLIENT && !why.empty()) Say(CLIENT, why);
        LOG_INFO("builder: stopped ({})", why);
    }

    void OnWorldChange() {
        if (mode != NONE) Stop(nullptr, "world changed");
        Reset();
    }

    /* -------------------------------------------------------- packet hooks */
    /* Client -> server movement. Returns false to hold it back. */
    bool OnClientMove(const uint8_t* p, size_t n, ENetPeer* CLIENT) {
        if (n >= 60) template_.assign(p, p + n);
        if (mode == NONE) return true;
        if (!Automation.builder) { Stop(nullptr, ""); return true; }
        float x;
        std::memcpy(&x, p + 4 + 0x18, 4);
        if (curX_ >= 0 && std::abs(TileX(x) - curX_) > 2) {
            Stop(CLIENT, std::string("`4") + Name() + " stopped``: you moved.");
            return true;
        }
        return false;   /* the bot is moving you */
    }

    /* Server tile damage / change: our own actions coming back. */
    void OnServerTile(int type, int /*item*/, int x, int y) {
        if (mode == NONE || job_.x != x || job_.y != y) return;
        if (type == 8 || type == 3) echoSeen_ = true;
    }

    /* ---------------------------------------------------------------- tick */
    void Tick(ENetPeer* CLIENT, ENetPeer* SERVER) {
        if (mode == NONE) return;
        if (!Automation.builder) { Stop(nullptr, ""); return; }
        const long long now = Now();
        if (now < Automation.pausedUntilMs || now < nextMs_) return;
        if (!SERVER || SERVER->state != ENET_PEER_STATE_CONNECTED || template_.size() < 60) return;

        /* 1. walking */
        if (!path_.empty() || !sub_.empty()) { Step(CLIENT, SERVER, now); return; }

        /* 2. working on a tile */
        if (job_.active) { Work(CLIENT, SERVER, now); return; }

        /* 3. what next */
        Plan(CLIENT);
    }

private:
    /* ------------------------------------------------------------ state */
    struct Job {
        bool active = false, punch = true;
        int x = -1, y = -1, item = 0, sent = 0, need = 1;
        int fgBefore = 0, bgBefore = 0;
        long long waitUntil = 0;
    } job_;
    std::deque<std::pair<int, int>> path_;
    std::deque<std::pair<float, float>> sub_;
    std::vector<uint8_t> template_;
    std::unordered_set<int> skip_;               /* tiles that never changed: lock, too strong */
    std::unordered_map<int, long long> retry_;   /* tile -> not before */
    std::unordered_set<uint32_t> collectTried_;  /* drops already walked to */
    float lastSentX_ = -1, lastSentY_ = -1;
    int curX_ = -1, curY_ = -1, bedrock_ = -1, doorY_ = -1, lavaRow_ = -1;
    bool digging_ = false;
    int untilBreak_ = 40;
    long long nextMs_ = 0, waitNoteMs_ = 0;
    bool echoSeen_ = false, ownCollect_ = false, lastLeft_ = false;
    std::mt19937 rng_{ std::random_device{}() };


    const char* Name() const {
        return "Auto-clear";
    }
    static long long Now() { return WorldScanner::NowMs(); }
    static int TileX(float x) { return static_cast<int>((x + 10.0f) / 32.0f); }
    static int TileY(float y) { return static_cast<int>((y + 15.0f) / 32.0f); }
    static int W() { return static_cast<int>(WorldScan.width); }
    static int H() { return static_cast<int>(WorldScan.height); }
    int Rand(int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng_); }

    void Reset() {
        job_ = {}; path_.clear(); sub_.clear(); skip_.clear(); retry_.clear(); collectTried_.clear();
        lastSentX_ = lastSentY_ = -1; curX_ = curY_ = -1; echoSeen_ = false; nextMs_ = 0;
    }

    static std::string Upper(std::string s) {
        for (auto& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }

    /* ------------------------------------------------------- the terrain */
    static const Items* Item(int id) { return id > 0 && static_cast<size_t>(id) < items.size() ? &items[id] : nullptr; }
    static int FgId(int x, int y) { return Inside(x, y) ? WorldScan.fg[static_cast<size_t>(y) * W() + x] : 0; }
    static int BgId(int x, int y) { return Inside(x, y) ? WorldScan.bg[static_cast<size_t>(y) * W() + x] : 0; }
    static bool Inside(int x, int y) { return x >= 0 && y >= 0 && x < W() && y < H(); }
    static bool Deadly(const Items* it) {
        return it && (it->type == type::DEADLY || it->type == type::FIRE_PAIN || it->type == type::STING_PAIN || it->type == type::TOGGLEABLE_DEADLY);
    }
    static bool Open(int x, int y) {
        if (!Inside(x, y)) return false;
        const Items* it = Item(FgId(x, y));
        if (!it) return true;
        if (Deadly(it)) return false;
        return it->collision == NO_COLLISION || it->collision == ON_TOP;
    }
    static bool Ground(int x, int y) {
        if (y + 1 >= H()) return true;
        const Items* it = Item(FgId(x, y + 1));
        if (!it || Deadly(it)) return false;
        return it->collision != NO_COLLISION;
    }
    static bool Stand(int x, int y) { return Open(x, y) && Ground(x, y); }

    static bool Unbreakable(int id) {
        const Items* it = Item(id);
        if (!it) return true;
        return it->type == type::STRONG || it->type == type::MAIN_DOOR || it->type == type::LOCK;
    }
    static int Hits(int id) {
        const Items* it = Item(id);
        const int health = it ? it->hits : 0;
        return health > 0 ? std::clamp((health + 5) / 6, 1, 60) : 3;
    }

    /* The top row that is bedrock all the way across. */
    static int BedrockRow() {
        for (int y = 0; y < H(); ++y) {
            bool all = true;
            for (int x = 0; x < W() && all; ++x) { const Items* it = Item(FgId(x, y)); all = it && it->type == type::STRONG; }
            if (all) return y;
        }
        return -1;
    }
    /* Does this tile still need work? */
    bool Wanted(int x, int y) const {
        const int i = y * W() + x;
        if (skip_.count(i)) return false;
        if (mode == CLEAR) {
            const int f = FgId(x, y), b = BgId(x, y);
            if (f) return !Unbreakable(f);
            return b && !Unbreakable(b);
        }
        return false;
    }
    size_t Remaining() const {
        size_t n = 0;
        for (int y = 0; y < H(); ++y) for (int x = 0; x < W(); ++x) n += Wanted(x, y);
        return n;
    }

    static int Count(int id) {
        for (const auto& [i, n] : Player.InventorySnapshot()) if (i == id) return n;
        return 0;
    }

    /* -------------------------------------------------------- moves */
    struct Move { int to; std::vector<std::pair<int, int>> steps; int cost; };

    void Moves(int x, int y, std::vector<Move>& out) const {
        out.clear();
        /* straight up through platforms: jump 1-2 */
        {
            std::vector<std::pair<int, int>> st;
            for (int h = 1; h <= 2; ++h) {
                if (!Open(x, y - h)) break;
                st.push_back({ x, y - h });
                if (Stand(x, y - h)) out.push_back({ (y - h) * W() + x, st, 2 + 2 * h });
            }
        }
        for (int dx : { -1, 1 }) {
            const int nx = x + dx;
            /* step over a 1-tile wide gap at the same height (the player is
               narrower than a tile and walks across) */
            if (Open(nx, y) && !Ground(nx, y) && Stand(x + 2 * dx, y))
                out.push_back({ y * W() + x + 2 * dx, { { nx, y }, { x + 2 * dx, y } }, 4 });
            if (Open(nx, y)) {
                std::vector<std::pair<int, int>> st{ { nx, y } };
                int ny = y;
                while (!Stand(nx, ny) && Open(nx, ny + 1) && ny - y < 30) {
                    ++ny; st.push_back({ nx, ny });
                    /* @important: steer out of the fall onto a ledge or platform
                       beside the shaft. Without it, a step into an open side
                       column meant falling to the very bottom and climbing all
                       the way back up the platforms. */
                    for (int sx : { nx - 1, nx + 1 }) {
                        if (sx == x && ny == y) continue;
                        if (!Open(sx, ny) || !Stand(sx, ny)) continue;
                        auto s2 = st;
                        s2.push_back({ sx, ny });
                        out.push_back({ ny * W() + sx, s2, 3 + (ny - y) });
                    }
                }
                if (Stand(nx, ny)) out.push_back({ ny * W() + nx, st, 2 + (ny - y) });
            }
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

    /* ------------------------------------------------------- planning */
    void Plan(ENetPeer* CLIENT) {
        const int w = W(), h = H();
        if (!w || !h) return;
        if (curX_ < 0) { curX_ = TileX(Player.position.x); curY_ = TileY(Player.position.y); }
        int sx = curX_, sy = curY_;

        /* falling first, if the ground went away */
        std::deque<std::pair<int, int>> prefix;
        if (!Open(sx, sy) && Open(sx, sy - 1)) --sy;
        while (Open(sx, sy) && !Stand(sx, sy) && sy + 1 < h) { ++sy; prefix.push_back({ sx, sy }); }
        if (!Stand(sx, sy)) { Stop(CLIENT, std::string("`4") + Name() + " stopped``: no safe ground under you."); return; }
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

        /* What to do. */
        enum Act { BREAK, PLACE, HARVEST, PLANT, GROWING };
        const long long sec = WorldScanner::NowSec();
        auto ripe = [&](int i) {
            return WorldScan.fg[i] == DIRT_SEED && WorldScan.planted[i] != WorldScanner::NO_TREE &&
                   sec - WorldScan.planted[i] >= items[DIRT_SEED].growTime;
        };
        auto needs = [&](Act act, int x, int y) -> bool {
            const int i = y * w + x;
            auto r = retry_.find(i);
            if (r != retry_.end() && Now() < r->second) return false;
            switch (act) {
            case BREAK: case PLACE: return Wanted(x, y);
            case HARVEST: return ripe(i);
            case GROWING: return WorldScan.fg[i] == DIRT_SEED && !ripe(i);
            }
            return false;
        };
        /* Best (standing tile, target) for an action: clear works top-down,
           the rest nearest first. */
        struct Pick { int stand = -1, x = -1, y = -1; };
        auto best = [&](Act act) {
            Pick pk;
            long long bestScore = LLONG_MAX;
            for (int i = 0; i < w * h; ++i) {
                if (cost[i] == INT32_MAX) continue;
                const int x = i % w, y = i / w;
                for (int dy = -REACH; dy <= REACH; ++dy)
                    for (int dx = -REACH; dx <= REACH; ++dx) {
                        const int tx = x + dx, ty = y + dy;
                        if (!Inside(tx, ty) || !needs(act, tx, ty)) continue;
                        /* never place into, or plant into, the tile you stand in */
                        if ((act == PLACE || act == PLANT) && dx == 0 && dy == 0) continue;
                        /* your own floor only if there is safe ground right under it
                           (a 1-tile drop); otherwise dig from the side */
                        if (act == BREAK && dx == 0 && dy == 1) {
                            const Items* under = Item(FgId(tx, ty + 1));
                            if (!under || Deadly(under) || under->collision == NO_COLLISION || !FgId(tx, ty)) continue;
                        }
                        long long order = act == BREAK ? ty : act == PLACE ? h - ty : 0;
                        const long long score = order * 100000LL + cost[i] * 10LL + std::abs(dx) + std::abs(dy);
                        if (score < bestScore) { bestScore = score; pk = { i, tx, ty }; }
                    }
            }
            return pk;
        };
        auto routeTo = [&](int stand) {
            std::deque<std::pair<int, int>> route;
            for (int i = stand; i != start && i >= 0; i = from[i])
                for (auto it = how[i].rbegin(); it != how[i].rend(); ++it) route.push_front(*it);
            for (auto it = prefix.rbegin(); it != prefix.rend(); ++it) route.push_front(*it);
            path_ = route;
        };

        Act act = BREAK;
        Pick pk;
        pk = best(BREAK);

        if (pk.stand < 0) {
            const size_t left = Remaining();
            if (left == 0) { Stop(CLIENT, std::string("`2") + Name() + " finished!``"); return; }
            if (!retry_.empty()) { nextMs_ = Now() + 1500; retry_.clear(); return; }
            std::string hint = ".";
            Stop(CLIENT, std::string("`6") + Name() + " stopped``: " + std::to_string(left) +
                 " tile(s) left that it cannot reach" + hint);
            return;
        }
        const int bestStand = pk.stand, bx = pk.x, by = pk.y;

        routeTo(bestStand);

        job_ = {};
        job_.active = true;
        job_.x = bx; job_.y = by;
        job_.punch = act == BREAK || act == HARVEST;
        job_.item = act == PLACE ? DIRT : act == PLANT ? DIRT_SEED : 18;
        job_.fgBefore = FgId(bx, by);
        job_.bgBefore = BgId(bx, by);
        job_.need = act == BREAK ? Hits(job_.fgBefore ? job_.fgBefore : job_.bgBefore) : 1;
    }

    /* ------------------------------------------------------- working */
    void Work(ENetPeer* CLIENT, ENetPeer* SERVER, long long now) {
        const int x = job_.x, y = job_.y, i = y * W() + x;
        const bool changed = FgId(x, y) != job_.fgBefore || BgId(x, y) != job_.bgBefore;

        if (job_.sent > 0 && changed) {
            /* done (the server sent the change) */
            if (!job_.punch) Player.RemoveItem(job_.item, 1);
            job_ = {};
            nextMs_ = now + Rand(60, 140);
            return;
        }
        if (job_.sent > 0 && now < job_.waitUntil) return;

        const int limit = job_.punch ? job_.need + 4 : 2;
        if (job_.sent >= limit) {
            if (!echoSeen_) {
                /* the server never echoes our own actions: assume it worked */
                if (job_.punch) WorldScan.OnTileChange(18, x, y);
                else { WorldScan.OnTileChange(job_.item, x, y); Player.RemoveItem(job_.item, 1); }
                DrawTile(CLIENT, 3, job_.punch ? 18 : job_.item, x, y);
            } else {
                /* no change although the server answers us: locked or too
                   strong - try once more later, then leave it */
                LOG_INFO("builder: tile {},{} did not change after {} tries", x, y, job_.sent);
                if (retry_.count(i)) skip_.insert(i);
                else retry_[i] = now + 8000;
            }
            job_ = {};
            return;
        }

        const bool left = x < curX_ || (x == curX_ && lastLeft_);
        Player.HumanAction(job_.punch, job_.punch ? 18 : job_.item, x, y, left, SERVER);
        DrawMove(CLIENT, job_.punch ? 2592 : 3104, job_.punch ? 0 : job_.item, x, y, left);
        ++job_.sent;
        const int gap = job_.punch ? Rand(215, 290) : Rand(240, 340);
        job_.waitUntil = now + gap;
        nextMs_ = now + gap;
        if (--untilBreak_ <= 0) {
            untilBreak_ = Rand(40, 90);
            nextMs_ += Rand(800, 2500);
        }
    }

    /* ------------------------------------------------------- walking */
    void Step(ENetPeer* CLIENT, ENetPeer* SERVER, long long now) {
        if (sub_.empty()) {
            const auto [tx, ty] = path_.front();
            path_.pop_front();
            if (!Open(tx, ty)) { path_.clear(); job_ = {}; return; }   /* the map changed: plan again */
            const float fx = tx * 32.0f + 6.0f, fy = ty * 32.0f + 1.0f;
            const float px = curX_ >= 0 ? curX_ * 32.0f + 6.0f : fx, py = curY_ >= 0 ? curY_ * 32.0f + 1.0f : fy;
            sub_.push_back({ (px + fx) / 2, (py + fy) / 2 });
            sub_.push_back({ fx, fy });
            curX_ = tx; curY_ = ty;
        }
        const auto [x, y] = sub_.front();
        sub_.pop_front();
        const int gap = Rand(110, 160);
        Send(CLIENT, SERVER, x, y, gap);
        nextMs_ = now + gap;
    }

    void Send(ENetPeer* CLIENT, ENetPeer* SERVER, float x, float y, int gapMs) {
        const float dx = lastSentX_ < 0 ? 0 : x - lastSentX_, dy = lastSentY_ < 0 ? 0 : y - lastSentY_;
        const float vx = dx * 1000.0f / static_cast<float>(gapMs), vy = dy * 1000.0f / static_cast<float>(gapMs);
        const bool left = dx < 0 || (dx == 0 && lastLeft_);
        lastLeft_ = left;
        lastSentX_ = x; lastSentY_ = y;
        Player.position.x = x;
        Player.position.y = y;

        std::vector<uint8_t> pkt(template_.begin(), template_.begin() + 60);
        pkt[4] = 0;
        std::memset(pkt.data() + 4 + 0x34, 0, 4);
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

    /* Our own punch/place animation on our screen. */
    void DrawMove(ENetPeer* CLIENT, int state, int item, int px, int py, bool left) {
        if (!CLIENT || CLIENT->state != ENET_PEER_STATE_CONNECTED) return;
        PlayerMovingPacket p;
        p.PacketType(0).NetID(Player.netID).CharacterState(state | (left ? 0x10 : 0))
         .PlantingTree(item).Position(Player.position.x, Player.position.y).Punch(px, py).Send(CLIENT);
    }
    void DrawTile(ENetPeer* CLIENT, int type, int item, int px, int py) {
        if (!CLIENT || CLIENT->state != ENET_PEER_STATE_CONNECTED) return;
        PlayerMovingPacket p;
        p.PacketType(type).NetID(Player.netID).PlantingTree(item).Position(Player.position.x, Player.position.y).Punch(px, py).Send(CLIENT);
    }

    static void Say(ENetPeer* CLIENT, const std::string& text) {
        if (!CLIENT) return;
        GamePacket<OnConsoleMessage> m; m.text = text; SendGamePacket(CLIENT, m);
    }
};

inline WorldBuilder Builder;
