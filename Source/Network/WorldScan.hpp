#pragma once

/* /growscan - what a Growscan 9000 shows: every block and background in the
   current world, and every item lying on the ground.

   Source: PACKET_SEND_MAP_DATA (the whole world, sent once on entry).
   Tile: fg u16, bg u16, parent u16, flags u16, [u16 lock parent if flags&2],
   [extra data if flags&1: type u8 + a type-specific body].
   The extra-data bodies differ per tile type and change between game
   versions, so a parser that knows only some of them would derail on the
   first unknown one. This one skips the bodies it knows, and on anything
   unknown it re-synchronises: it searches forward for the next spot where
   several tiles in a row are valid items from items.dat. Counts are exact
   when the whole world parsed cleanly, otherwise the window says how much of
   the world was read.

   Dropped items sit at the end of the packet (u32 count, u32 last uid, then
   16 bytes each: u16 item, f32 x, f32 y, u8 amount, u8 flags, u32 uid). They
   are located from the end, which does not depend on the tile parse.

   After entry the world is kept up to date from the server's tile changes
   (when the parse was exact) and dropped-item changes. Network thread only. */

#include "../Main/DataDir.hpp"
#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../Items/Items.hpp"
#include "../Logger/Logger.hpp"

class WorldScanner {
public:
    struct Drop { int item; int amount; float x, y; uint32_t uid; bool ours = false; };

    static long long NowSec() {
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static long long NowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    std::string world;
    uint32_t width = 0, height = 0;
    size_t tilesRead = 0;      /* tiles counted */
    size_t uncertain = 0;      /* tiles whose extra data was not understood */
    bool exact = false;        /* every tile parsed, grid matches the world */
    /* Grid with positions you can act on (autoplant/autoharvest). Kept when
       the parse was exact, or when every tile slot was filled and the tile
       data ended right where the dropped-item block starts - i.e. the
       re-synchronisation provably landed on the right tiles. */
    bool reliable = false;
    std::vector<uint16_t> fg, bg;
    /* The best guess of the foreground when the map is NOT reliable (an
       unknown block type was skipped by guessing): movement tools can use it
       instead of refusing; counts, farm and the rest still wait for a reliable map. */
    std::vector<uint16_t> roughFg;
    static constexpr long long NO_TREE = INT64_MIN;
    std::vector<long long> planted;        /* NowSec() a tree was planted (may be negative), NO_TREE = unknown */
    std::map<int, int> blockCount;         /* item -> count (fg + bg) */
    std::vector<Drop> drops;
    bool dropsKnown = false;
    long long oursUntilMs = 0;             /* new drops before this time are our own drops */

    void Clear() { *this = WorldScanner(); }

    void OnMapData(const uint8_t* data, size_t len, const std::string& worldName) {
        Clear();
        world = worldName;
        if (!data || len < 70 || items.empty()) return;
        uint16_t nameLen = 0;
        std::memcpy(&nameLen, data + 66, 2);
        size_t cur = 68u + nameLen;
        if (cur + 12 > len) return;
        std::memcpy(&width, data + cur, 4);
        std::memcpy(&height, data + cur + 4, 4);
        uint32_t count = 0;
        std::memcpy(&count, data + cur + 8, 4);
        if (width == 0 || height == 0 || width > 1000 || height > 1000 || count != width * height) {
            LOG_WARN("growscan: unexpected world size {}x{} ({} tiles)", width, height, count);
            return;
        }
        cur += 12;

        LocateDrops(data, len);

        /* Tiles start a few bytes after the size (5 in current versions).
           Zero padding also looks like empty tiles, so every candidate start
           is parsed in full and the cleanest result wins. */
        Pass best;
        bool found = false;
        /* Simple worlds also parse cleanly when shifted by whole u16s, so the
           known offset is tried first, then its neighbours. */
        static constexpr size_t order[] = { 5, 4, 6, 3, 7, 2, 8, 1, 9, 0, 10, 11, 12, 13, 14, 15, 16 };
        for (size_t skip : order) {
            if (!RunValid(data, len, cur + skip, 6)) continue;
            Pass p = ParseAll(data, len, cur + skip, count);
            if (!found || p.Better(best)) { best = std::move(p); found = true; }
            if (best.resyncs == 0 && best.read == count) break;
        }
        if (!found) { LOG_WARN("growscan: could not find the first tile"); return; }

        exact = best.resyncs == 0 && best.read == count;
        /* No dropped items: the block is just "0, last uid" right after the tiles. */
        if (dropsOffset == 0) {
            /* 12 bytes of world settings come first in current versions. */
            std::vector<size_t> spots{ best.end + 12 };
            for (size_t o = best.end; o <= best.end + 64; ++o) if (o != best.end + 12) spots.push_back(o);
            for (size_t o : spots) {
                if (o + 8 > len) continue;
                uint32_t n = 1;
                std::memcpy(&n, data + o, 4);
                if (n == 0 && len - (o + 8) <= 64) { dropsOffset = o; std::memcpy(&lastUid, data + o + 4, 4); break; }
            }
        }
        const bool filled = best.slots == count;
        const bool aligned = dropsOffset > 0 && dropsOffset >= best.end && dropsOffset - best.end <= 64;
        reliable = exact || (filled && aligned);
        for (const auto& [type, item] : best.unknown)
            LOG_WARN("growscan: unknown tile data type {} (e.g. on '{}')", type,
                     static_cast<size_t>(item) < items.size() ? items[item].raw_name : std::string("?"));
        tilesRead = best.read;
        uncertain = best.resyncs;
        blockCount = std::move(best.counts);
        if (!reliable && best.fg.size() == count) roughFg = best.fg;
        if (reliable) {
            fg = std::move(best.fg); bg = std::move(best.bg);
            const long long now = NowSec();
            planted.assign(count, NO_TREE);
            for (size_t i = 0; i < count; ++i) if (best.treeAge[i] >= 0) planted[i] = now - best.treeAge[i];
        }
        LOG_INFO("growscan: {} {}x{}, {} tiles read{}, map {}, {} dropped item stacks", world, width, height,
                 tilesRead, exact ? " (exact)" : " (partial)", reliable ? "reliable" : "NOT reliable", drops.size());
    }

    /* Server tile change: item 18 (fist) removes the top layer. */
    void OnTileChange(int item, int x, int y) {
        if (!reliable || x < 0 || y < 0 || static_cast<uint32_t>(x) >= width || static_cast<uint32_t>(y) >= height) return;
        if (item <= 0 || static_cast<size_t>(item) >= items.size()) return;
        const size_t i = static_cast<size_t>(y) * width + static_cast<size_t>(x);
        if (item == 18) {
            planted[i] = NO_TREE;
            if (fg[i]) Dec(fg[i]), fg[i] = 0;
            else if (bg[i]) Dec(bg[i]), bg[i] = 0;
            return;
        }
        const uint8_t t = items[item].type;
        if (item == 32 || t == 0x08 /* consumable */) return;
        if (IsBackground(item)) { if (bg[i]) Dec(bg[i]); bg[i] = static_cast<uint16_t>(item); }
        else {
            if (fg[i]) Dec(fg[i]);
            fg[i] = static_cast<uint16_t>(item);
            planted[i] = items[item].type == 0x13 ? NowSec() : NO_TREE;  /* seed: a tree starts growing */
        }
        ++blockCount[item];
    }

    /* PACKET_ITEM_CHANGE_OBJECT: netID -1 = new drop (item at 0x14, amount
       as float at 0x10, position at 0x18/0x1C); a player netID with uid in
       0x14 = picked up; -3 = amount changed. Offsets relative to the tank
       header (packet + 4). */
    /* Returns the stack a player picked up (picker = that player's netID),
       so the caller can credit our own pickups to the inventory. */
    struct Pickup { int picker = -1; int item = 0; int amount = 0; };
    Pickup OnItemChange(const uint8_t* data, size_t len) {
        Pickup picked;
        if (!dropsKnown || !data || len < 4 + 56) return picked;
        const uint8_t* t = data + 4;
        int32_t net = 0, intData = 0;
        float amount = 0, x = 0, y = 0;
        std::memcpy(&net, t + 0x04, 4);
        std::memcpy(&amount, t + 0x10, 4);
        std::memcpy(&intData, t + 0x14, 4);
        std::memcpy(&x, t + 0x18, 4);
        std::memcpy(&y, t + 0x1C, 4);
        if (net == -1) {
            if (intData <= 0 || static_cast<size_t>(intData) >= items.size() || amount < 1 || amount > 250) return picked;
            drops.push_back({ intData, static_cast<int>(amount), x, y, ++lastUid, NowMs() < oursUntilMs });
        } else if (net == -3) {
            for (auto& d : drops) if (d.uid == static_cast<uint32_t>(intData)) d.amount = std::max(1, static_cast<int>(amount));
        } else if (net >= 0) {
            for (const auto& d : drops)
                if (d.uid == static_cast<uint32_t>(intData)) { picked = { net, d.item, d.amount }; break; }
            drops.erase(std::remove_if(drops.begin(), drops.end(), [&](const Drop& d) { return d.uid == static_cast<uint32_t>(intData); }), drops.end());
        }
        return picked;
    }

    std::map<int, int> DropCount() const {
        std::map<int, int> m;
        for (const auto& d : drops) m[d.item] += d.amount;
        return m;
    }

    static bool IsBackground(int item) {
        if (item <= 0 || static_cast<size_t>(item) >= items.size()) return false;
        const uint8_t t = items[item].type;
        return t == 0x12 || t == 0x16 || t == 0x17 || t == 0x1C;  /* backgrounds, sfx backgrounds, art walls, sheet music */
    }

private:
    uint32_t lastUid = 0;
    size_t dropsOffset = 0;


    void Dec(int item) {
        auto it = blockCount.find(item);
        if (it != blockCount.end() && --it->second <= 0) blockCount.erase(it);
    }

    struct Pass {
        size_t read = 0, resyncs = 0, slots = 0, end = 0;
        std::vector<long long> treeAge;
        std::map<int, int> unknown;  /* extra type -> an item that had it */
        std::vector<uint16_t> fg, bg;
        std::map<int, int> counts;
        bool Better(const Pass& o) const {
            if ((resyncs == 0) != (o.resyncs == 0)) return resyncs == 0;
            return read > o.read || (read == o.read && resyncs < o.resyncs);
        }
    };

    static Pass ParseAll(const uint8_t* data, size_t len, size_t cur, uint32_t count) {
        Pass p;
        p.fg.assign(count, 0);
        p.bg.assign(count, 0);
        p.treeAge.assign(count, -1);
        size_t index = 0;
        while (index < count && cur + 8 <= len) {
            uint16_t f, b, flags; size_t next = 0;
            int extraType = -1;
            if (ParseTile(data, len, cur, f, b, flags, next, extraType)) {
                p.fg[index] = f; p.bg[index] = b;
                if (flags & 0x1) {
                    const size_t ex = cur + 8 + ((flags & 0x2) ? 2 : 0);
                    if (ex + 5 <= len && data[ex] == 4) {
                        uint32_t age = 0;
                        std::memcpy(&age, data + ex + 1, 4);
                        if (age < 400u * 86400u) p.treeAge[index] = age;
                    }
                }
                if (f) ++p.counts[f];
                if (b) ++p.counts[b];
                ++index; ++p.read; cur = next;
                continue;
            }
            /* Unknown or broken: skip to where valid tiles continue. The
               unreadable tile still takes a slot, so positions after it are
               approximate - that is why the grid is only kept when exact. */
            ++p.resyncs;
            if (extraType >= 0) {
                /* The tile is real, only its extra data is unknown: count it. */
                p.fg[index] = f; p.bg[index] = b;
                if (f) ++p.counts[f];
                if (b) ++p.counts[b];
                ++p.read;
                p.unknown[extraType] = f;
            }
            size_t probe = cur + 1;
            const size_t limit = std::min(len, cur + 4096);
            while (probe < limit && !RunValid(data, len, probe, 6)) ++probe;
            if (probe >= limit) break;
            cur = BestAlignment(data, len, probe);
            ++index;
        }
        p.slots = index;
        p.end = cur;
        return p;
    }

    /* In plain areas a 2-byte shift also gives valid ids, so look at the
       next few positions and keep the one where backgrounds land on the
       background layer and blocks on the block layer. */
    static size_t BestAlignment(const uint8_t* data, size_t len, size_t first) {
        size_t best = first;
        int bestScore = -1;
        for (size_t at = first; at < first + 16 && at < len; ++at) {
            size_t cur = at;
            int score = 0, k = 0;
            for (; k < 32; ++k) {
                uint16_t f, b, flags; size_t next = 0;
                if (!ParseTile(data, len, cur, f, b, flags, next)) break;
                score += (b == 0 || IsBackground(b)) && !IsBackground(f) ? 2 : 0;
                score += (f != 0 || b != 0) ? 1 : 0;
                cur = next;
            }
            if (k < 6) continue;
            if (score > bestScore) { bestScore = score; best = at; }
        }
        return best;
    }

    /* Things that can never be a block in the world (clothes such as
       Buddy's Block Head, consumables, gems, fist, wrench). Random bytes
       inside an unknown tile's data used to pass as these. */
    static bool Placeable(uint16_t f) {
        const uint8_t t = items[f].type;
        /* ...and plain backgrounds (type 0x12) only ever sit on the back layer. */
        return t != 0x00 && t != 0x01 && t != 0x04 && t != 0x08 && t != 0x12 && t != 0x14 && t != 0x6B;
    }

    static bool ValidIds(uint16_t f, uint16_t b) {
        if (f >= items.size() || b >= items.size()) return false;
        if (f && (items[f].id != f || !Placeable(f))) return false;
        /* Background types vary (walls, glass, sheet music...), so only the
           ids are checked; 12 valid ids in a row is already very unlikely
           for random bytes. */
        if (b && items[b].id != b) return false;
        return true;
    }

    static bool RunValid(const uint8_t* data, size_t len, size_t at, int tiles) {
        size_t cur = at;
        for (int k = 0; k < tiles; ++k) {
            uint16_t f, b, flags; size_t next = 0;
            if (!ParseTile(data, len, cur, f, b, flags, next)) return false;
            cur = next;
        }
        return true;
    }

    static bool Str(const uint8_t* data, size_t len, size_t& cur) {
        if (cur + 2 > len) return false;
        uint16_t n = 0;
        std::memcpy(&n, data + cur, 2);
        cur += 2;
        if (n > 4096 || cur + n > len) return false;
        cur += n;
        return true;
    }

    static bool Skip(size_t len, size_t& cur, size_t n) {
        if (cur + n > len) return false;
        cur += n;
        return true;
    }

    /* Extra data bodies that are stable across versions. Anything else
       returns false and the caller re-synchronises. */
    static bool SkipExtra(const uint8_t* data, size_t len, size_t& cur) {
        if (cur + 1 > len) return false;
        const uint8_t type = data[cur++];
        switch (type) {
            case 1:  return Str(data, len, cur) && Skip(len, cur, 1);                 /* door */
            case 2:  return Str(data, len, cur) && Skip(len, cur, 4);                 /* sign */
            case 3: {                                                                 /* lock */
                if (cur + 9 > len) return false;
                uint32_t n = 0;
                std::memcpy(&n, data + cur + 5, 4);
                if (n > 1000) return false;
                return Skip(len, cur, 9 + 4ull * n + 8);
            }
            case 4:  return Skip(len, cur, 5);                                        /* tree */
            case 6:  return Str(data, len, cur) && Str(data, len, cur) && Str(data, len, cur) && Skip(len, cur, 1); /* mailbox */
            case 7:  return Str(data, len, cur) && Str(data, len, cur) && Str(data, len, cur) && Skip(len, cur, 1); /* bulletin */
            case 8:  return Skip(len, cur, 1);                                        /* dice */
            case 9:  return Skip(len, cur, 4);                                        /* provider */
            case 10: return Skip(len, cur, 5);                                        /* achievement */
            case 11: return Skip(len, cur, 4) && Str(data, len, cur);                 /* heart monitor */
            case 12: return Str(data, len, cur) && Str(data, len, cur) && Str(data, len, cur) && Skip(len, cur, 1); /* donation box */
            case 15: return Skip(len, cur, 4);                                        /* bunny egg */
            case 16: return Skip(len, cur, 1);                                        /* team */
            case 18: return Skip(len, cur, 5);                                        /* xenonite */
            case 19: return Skip(len, cur, 18);                                       /* phone booth */
            case 20: return Str(data, len, cur);                                      /* crystal */
            case 21: return Str(data, len, cur) && Skip(len, cur, 5);                 /* crime in progress */
            case 23: return Skip(len, cur, 4);                                        /* display block */
            case 24: return Skip(len, cur, 8);                                        /* vending machine */
            case 49: return Skip(len, cur, 9);                                        /* weather machine - stuff: item, gravity, flags */
            /* Worked out from real worlds (body sizes after the type byte). */
            case 14: return Str(data, len, cur) && Skip(len, cur, 23);                /* mannequin: label, u8, u32, 9 clothes */
            case 28: return Skip(len, cur, 6);                                        /* giving tree */
            /* @important (a real world, 19.12): no body at all - the next tile
               follows the type byte. Stumps stand side by side, so probing
               (one level deep) could not find it and the map was unreliable
               in every such world. */
            case 29: return true;                                                     /* giving tree stump */
            case 33: return Str(data, len, cur);                                      /* country flag */
            case 37: {                                                                /* pet trainer: name, n, u32, n pets */
                if (!Str(data, len, cur) || cur + 8 > len) return false;
                uint32_t n = 0;
                std::memcpy(&n, data + cur, 4);
                if (n > 64) return false;
                return Skip(len, cur, 8 + 4ull * n);
            }
            case 39: return Skip(len, cur, 4);                                        /* lock-bot */
            case 42: return Skip(len, cur, 21);                                       /* data bedrock */
            case 43: return Skip(len, cur, 16);                                       /* display shelf: 4 items */
            case 44: {                                                                /* VIP entrance: u8, owner, n, n ids */
                if (cur + 9 > len) return false;
                uint32_t n = 0;
                std::memcpy(&n, data + cur + 5, 4);
                if (n > 1000) return false;
                return Skip(len, cur, 9 + 4ull * n);
            }
            case 48: return Str(data, len, cur) && Skip(len, cur, 26);               /* portrait: label, 4 u32, 5 u16 */
            case 22: return true;                                                     /* spotlight */
            case 57: return Skip(len, cur, 4);                                        /* geiger charger */
            case 58: return true;                                                     /* the adventure begins */
            case 65: return Skip(len, cur, 9);                                        /* guild flag / entrance */
            default: return false;
        }
    }

    /* Extra data of a type whose layout is not known (or varies, like the
       portrait): try the plausible lengths - a fixed body, or a text plus a
       fixed body - and take the shortest one after which the following tiles
       read as valid tiles. Depth-limited, the check itself parses tiles. */
    static bool ProbeExtra(const uint8_t* data, size_t len, size_t& cur) {
        static thread_local int depth = 0;
        /* a guess may check itself against a few more guesses: unknown
           blocks often stand next to each other (2 levels, still cheap) */
        if (depth >= 2 || cur + 1 > len) return false;
        ++depth;
        const size_t body = cur + 1;
        bool ok = false;
        auto fits = [&](size_t at) {
            if (at > len) return false;
            /* the end of the tile data needs no following tiles */
            if (len - at < 8) return true;
            return RunValid(data, len, at, 10);
        };
        /* text + fixed */
        if (body + 2 <= len) {
            uint16_t n = 0;
            std::memcpy(&n, data + body, 2);
            if (n <= 256 && body + 2 + n <= len) {
                bool text = true;
                for (size_t i = body + 2; i < body + 2 + n; ++i) if (data[i] < 9) { text = false; break; }
                for (size_t extra = 0; text && extra <= 64 && !ok; ++extra)
                    if (fits(body + 2 + n + extra)) { cur = body + 2 + n + extra; ok = true; }
            }
        }
        for (size_t extra = 0; !ok && extra <= 64; ++extra)
            if (fits(body + extra)) { cur = body + extra; ok = true; }
        --depth;
        return ok;
    }

    static inline thread_local size_t probed = 0;  /* tiles whose extra data length was found by probing */

    static bool ParseTile(const uint8_t* data, size_t len, size_t cur, uint16_t& f, uint16_t& b, uint16_t& flags, size_t& next) {
        int extraType = -1;
        return ParseTile(data, len, cur, f, b, flags, next, extraType);
    }

    /* extraType: set when the tile itself was fine but its extra-data type
       is unknown (the tile still counts; only what follows is uncertain). */
    static bool ParseTile(const uint8_t* data, size_t len, size_t cur, uint16_t& f, uint16_t& b, uint16_t& flags, size_t& next, int& extraType) {
        extraType = -1;
        f = b = flags = 0;
        if (cur + 8 > len) return false;
        uint16_t parent = 0;
        std::memcpy(&f, data + cur, 2);
        std::memcpy(&b, data + cur + 2, 2);
        std::memcpy(&parent, data + cur + 4, 2);
        std::memcpy(&flags, data + cur + 6, 2);
        if (!ValidIds(f, b)) return false;
        cur += 8;
        if (flags & 0x2) { if (cur + 2 > len) return false; cur += 2; }
        if (flags & 0x1) {
            if (cur >= len) return false;
            const uint8_t type = data[cur];
            size_t at = cur;
            if (!SkipExtra(data, len, at)) {
                at = cur;
                if (!ProbeExtra(data, len, at)) { extraType = type; return false; }
                ++probed;
            }
            cur = at;
        }
        next = cur;
        return true;
    }

    /* Find the dropped-item block counting back from the end. */
    void LocateDrops(const uint8_t* data, size_t len) {
        const float maxX = static_cast<float>(width) * 32.0f, maxY = static_cast<float>(height) * 32.0f;
        for (size_t trailer = 0; trailer <= 64; ++trailer) {
            if (len < trailer + 8) break;
            const size_t room = len - trailer - 8;
            /* Largest count first: "0 drops" matches almost anywhere. */
            for (size_t c = std::min<size_t>(room / 16, 20000); ; --c) {
                const size_t o = room - 16 * c;
                uint32_t n = 0, last = 0;
                std::memcpy(&n, data + o, 4);
                std::memcpy(&last, data + o + 4, 4);
                if (c > 0 && n == c) {
                    std::vector<Drop> found;
                    bool ok = true;
                    for (size_t k = 0; k < c && ok; ++k) {
                        const uint8_t* e = data + o + 8 + 16 * k;
                        uint16_t item; float x, y; uint32_t uid;
                        std::memcpy(&item, e, 2); std::memcpy(&x, e + 2, 4); std::memcpy(&y, e + 6, 4);
                        std::memcpy(&uid, e + 12, 4);
                        const int amount = e[10];
                        ok = item > 0 && item < items.size() && items[item].id == item && amount > 0 &&
                             x >= 0 && y >= 0 && x <= maxX && y <= maxY && uid <= last;
                        if (ok) found.push_back({ item, amount, x, y, uid });
                    }
                    if (ok) { drops = std::move(found); lastUid = last; dropsKnown = true; dropsOffset = o; return; }
                }
                if (c == 0) break;
            }
        }
        dropsKnown = true;  /* nothing valid found: treat as no drops */
    }
};

inline WorldScanner WorldScan;
