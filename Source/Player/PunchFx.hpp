#pragma once

/* Punch effects for self-visible clothing.

   Most items' punch effect (Legendbot-009's laser, ...) is not in items.dat:
   the server picks an effect number from what you really wear and sends it in
   PACKET_SET_CHARACTER_STATE (byte 1 of the tank header). Visual items only
   exist on your screen, so the server never sends their effect. The proxy puts
   it into that packet itself - which needs the item -> effect table:

   1. learned from the server: for every player in the world the server sends
      the clothes (OnSetClothing) and the effect number. An effect seen together
      with a set of items narrows that effect's candidates to their
      intersection; a player with effect 0 proves none of their items has one.
      One candidate left = learned.
   2. set by hand in the Visual Clothes window (Previous / Next / Save).

   Learned and saved entries live in punch_effects.txt next to the exe, so the
   table grows over time. Network thread only. */

#include "../Main/DataDir.hpp"
#include <winsock2.h>  /* before windows.h, or ENet's winsock2 include clashes */
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "../Logger/Logger.hpp"
#include "PunchFxData.hpp"

class PunchFxTable {
public:
    static constexpr size_t EFFECT_OFFSET = 4 + 1;  /* message type + tank byte 1 */

    /* -1 = unknown, 0 = no effect */
    int EffectFor(int item) {
        for (const auto& [id, fx] : PUNCH_EFFECTS_BUILTIN) if (id == item) return fx;
        Load();
        auto it = known_.find(item);
        return it == known_.end() ? -1 : it->second;
    }

    void Set(int item, int effect, const char* how) {
        Load();
        if (item <= 0 || effect < 0 || effect > 255) return;
        auto it = known_.find(item);
        if (it != known_.end() && it->second == effect) return;
        known_[item] = effect;
        LOG_INFO("punch effect: item {} -> {} ({})", item, effect, how);
        dirty_ = true;
        SaveSoon();
    }

    /* --- learning ------------------------------------------------------- */
    void OnClothing(int netID, const std::vector<int>& worn) { clothes_[netID] = worn; }
    void OnRemove(int netID) { clothes_.erase(netID); }
    void OnWorldChange() { clothes_.clear(); if (dirty_) Save(); }

    void OnCharacterState(int netID, int effect) {
        auto c = clothes_.find(netID);
        if (c == clothes_.end() || c->second.empty()) return;
        Load();
        const std::vector<int>& worn = c->second;

        if (effect == 0) {
            for (int item : worn) {
                if (noEffect_.insert(item).second) {
                    for (auto& [e, cand] : candidates_) cand.erase(item);
                    if (!known_.count(item)) { known_[item] = 0; dirty_ = true; }
                }
            }
            SaveSoon();
            return;
        }

        /* Items that cannot be the source: proven effect-less, or known to
           give another effect. */
        std::set<int> possible;
        for (int item : worn) {
            if (noEffect_.count(item)) continue;
            auto k = known_.find(item);
            if (k != known_.end() && k->second != effect) continue;
            if (k != known_.end() && k->second == effect) return;  /* already explained */
            possible.insert(item);
        }
        if (possible.empty()) return;

        auto& cand = candidates_[effect];
        if (cand.empty()) cand = possible;
        else {
            std::set<int> both;
            std::set_intersection(cand.begin(), cand.end(), possible.begin(), possible.end(), std::inserter(both, both.begin()));
            if (!both.empty()) cand.swap(both);
        }
        if (cand.size() == 1) {
            Set(*cand.begin(), effect, "learned from the server");
            candidates_.erase(effect);
        }
    }

    size_t KnownCount() {
        Load();
        std::set<int> ids;
        for (auto& [i, e] : known_) if (e > 0) ids.insert(i);
        for (const auto& [id, fx] : PUNCH_EFFECTS_BUILTIN) if (fx > 0) ids.insert(id);
        return ids.size();
    }

private:
    std::map<int, int> known_;
    std::map<int, std::set<int>> candidates_;
    std::set<int> noEffect_;
    std::unordered_map<int, std::vector<int>> clothes_;
    bool loaded_ = false;
    bool dirty_ = false;
    std::chrono::steady_clock::time_point lastSave_{};

    /* Crowded worlds bring hundreds of new items at once: write the file at
       most every 15 s instead of once per item (disk writes on the network
       thread stall the connection). */
    void SaveSoon() {
        if (!dirty_) return;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastSave_ < std::chrono::seconds(15)) return;
        lastSave_ = now;
        Save();
    }

    static std::filesystem::path File() {
        return DataFile(L"punch_effects.txt");
    }

    void Load() {
        if (loaded_) return;
        loaded_ = true;
        std::ifstream in(File());
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ss(line);
            int item = 0, effect = -1;
            if (ss >> item >> effect && item > 0 && effect >= 0 && effect <= 255) {
                known_[item] = effect;
                if (effect == 0) noEffect_.insert(item);
            }
        }
    }

    void Save() {
        dirty_ = false;
        const auto path = File();
        const auto tmp = std::filesystem::path(path).concat(L".tmp");
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out) return;
            out << "# item_id effect   (0 = no effect). Learned by the proxy or saved from the Visual Clothes window.\n";
            for (const auto& [item, effect] : known_) out << item << ' ' << effect << '\n';
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
    }
};

inline PunchFxTable PunchFx;
