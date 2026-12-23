#pragma once

/* Local vending machine index for /vendfind.

   Every world you enter arrives as PACKET_SEND_MAP_DATA, which already holds
   every tile - including each vending machine's item and price. The proxy
   reads those out and keeps the newest snapshot per world in vends.txt next to
   the exe. Nothing is fetched from anywhere: the index covers exactly the
   worlds you have visited, and grows as you play.

   Tile layout (map data): fg u16, bg u16, parent u16, flags u16,
   [u16 lock parent], extra type u8, extra data. A vending machine (fg 2978
   Vending Machine / 9268 DigiVend) has extra type 0x18 followed by
   item u32 and price i32 (price < 0: that many items per World Lock;
   price > 0: World Locks per item). Instead of walking every tile type (one
   unknown extra type would derail a full parser), the proxy looks for exactly
   that pattern and validates every field. Network thread only. */

#include "../Main/DataDir.hpp"
#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "../Items/Items.hpp"
#include "../Logger/Logger.hpp"

class VendDatabase {
public:
    struct Vend { int item; int price; };
    struct Hit { std::string world; int item; int price; double cost; std::time_t when; };

    /* Returns the world name ("" if the packet is not map data). */
    std::string OnMapData(const uint8_t* data, size_t len) {
        Load();
        if (!data || len < 70) return {};

        uint16_t nameLen = 0;
        std::memcpy(&nameLen, data + 66, 2);
        if (nameLen == 0 || nameLen > 32 || 68u + nameLen > len) return {};
        std::string world(reinterpret_cast<const char*>(data + 68), nameLen);
        for (char& c : world) {
            if (!std::isalnum(static_cast<unsigned char>(c))) return {};
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }

        std::vector<Vend> vends;
        const size_t start = 68u + nameLen;
        for (size_t i = start; i + 8 + 9 <= len; ++i) {
            uint16_t fg = 0;
            std::memcpy(&fg, data + i, 2);
            if (fg != 2978 && fg != 9268) continue;
            uint16_t flags = 0;
            std::memcpy(&flags, data + i + 6, 2);
            if (!(flags & 0x1)) continue;  /* no extra data */

            for (size_t extra : { i + 8, i + 10 }) {
                if (extra + 9 > len || data[extra] != 0x18) continue;
                uint32_t item = 0;
                int32_t price = 0;
                std::memcpy(&item, data + extra + 1, 4);
                std::memcpy(&price, data + extra + 5, 4);
                if (!Plausible(item, price)) continue;
                vends.push_back({ static_cast<int>(item), price });
                i = extra + 8;
                break;
            }
        }

        auto& entry = worlds_[world];
        entry.when = std::time(nullptr);
        entry.vends = std::move(vends);
        LOG_INFO("vendfind: {} vending machine(s) indexed in {}", entry.vends.size(), world);
        Save();
        return world;
    }

    std::vector<Hit> Find(const std::vector<int>& itemIds, size_t limit) {
        Load();
        std::vector<Hit> hits;
        for (const auto& [world, entry] : worlds_) {
            for (const Vend& v : entry.vends) {
                if (std::find(itemIds.begin(), itemIds.end(), v.item) == itemIds.end()) continue;
                const double cost = v.price < 0 ? 1.0 / -v.price : static_cast<double>(v.price);
                hits.push_back({ world, v.item, v.price, cost, entry.when });
            }
        }
        std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
            return a.cost != b.cost ? a.cost < b.cost : a.world < b.world;
        });
        if (hits.size() > limit) hits.resize(limit);
        return hits;
    }

    size_t WorldCount() { Load(); return worlds_.size(); }
    size_t VendCount() { Load(); size_t n = 0; for (auto& [w, e] : worlds_) n += e.vends.size(); return n; }

private:
    struct Entry { std::time_t when = 0; std::vector<Vend> vends; };
    std::map<std::string, Entry> worlds_;
    bool loaded_ = false;

    static bool Plausible(uint32_t item, int32_t price) {
        if (item == 0 || item >= 65536 || price == 0) return false;
        if (!items.empty() && (item >= items.size() || items[item].id != item)) return false;
        if (price < 0) return price >= -200;   /* at most 200 items per World Lock */
        return price <= 200000;                 /* World Locks per item */
    }

    static std::filesystem::path File() {
        return DataFile(L"vends.txt");
    }

    /* One line per world: WORLD unixtime item:price item:price ... */
    void Load() {
        if (loaded_) return;
        loaded_ = true;
        std::ifstream in(File());
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ss(line);
            std::string world, pair;
            long long when = 0;
            if (!(ss >> world >> when)) continue;
            Entry e;
            e.when = static_cast<std::time_t>(when);
            while (ss >> pair) {
                int item = 0, price = 0;
                if (std::sscanf(pair.c_str(), "%d:%d", &item, &price) == 2 && item > 0 && price != 0) e.vends.push_back({ item, price });
            }
            worlds_[world] = std::move(e);
        }
    }

    void Save() {
        const auto path = File();
        const auto tmp = std::filesystem::path(path).concat(L".tmp");
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out) return;
            out << "# WORLD unixtime item:price ...  (price < 0: items per World Lock, > 0: World Locks per item)\n";
            for (const auto& [world, e] : worlds_) {
                out << world << ' ' << static_cast<long long>(e.when);
                for (const Vend& v : e.vends) out << ' ' << v.item << ':' << v.price;
                out << '\n';
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
    }
};

inline VendDatabase VendDb;
