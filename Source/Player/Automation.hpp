#pragma once

/* Fast drop/trash, auto-collect, auto-plant, auto-harvest and the surgery bot.

   Everything here runs on the network thread: packet hooks are called from
   Handler / PACKET_CALL_FUNCTION, and Tick() from the network loop (under
   Network.peer_mutex). No worker threads, so no races with WorldScan.

   Ban-risk notes, kept on purpose:
   - Collect/plant/harvest only act within a small range of where you stand
     (default 2 tiles, max 4) - no teleporting, no long-range pickup.
   - One action at a time with a configurable gap, plus pending/retry
     tracking so a rejected action is not hammered.
   - Plant/harvest need a map whose positions are verified
     (WorldScan.reliable); otherwise they refuse instead of guessing. */

#include "../Main/DataDir.hpp"
#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "../Items/Items.hpp"
#include "../Logger/Logger.hpp"
#include "../Network/Handler.hpp"
#include "../Network/Network.hpp"
#include "../Network/WorldScan.hpp"
#include "../Packets/Packets.hpp"
#include "Player.hpp"

class AutomationState {
public:
    /* ------------------------------------------------------------ config */
    bool fastDrop = false;
    bool fastTrash = false;

    struct Collect {
        bool on = false;
        int range = 2;          /* tiles, 1..10 (above ~4 the server may refuse or notice far pickups) */
        int intervalMs = 250;   /* between pickups, 100..2000 */
        int mode = 0;           /* 0 everything, 1 gems only, 2 one item */
        int item = 0;           /* mode 2 */
        bool skipOwn = true;    /* leave what you just dropped */
    } collect;

    struct Farm {
        bool plant = false;
        bool harvest = false;
        int seed = 0;
        int range = 2;
        int intervalMs = 250;
    } farm;

    struct Surg {
        bool on = false;
        int delayMs = 150;      /* 0..5000, + up to half of it (at least 40 ms) random */
        std::string lastAdvice;
    } surg;

    static long long NowMs() { return WorldScanner::NowMs(); }

    /* ============================================================ safety */
    /* Everything automated (here, auto-farm, fast vend) stops at once.
       Used by STOP ALL AUTOMATION, when a moderator shows up, and on server warnings. */
    bool guardMods = true;       /* stop when a moderator/guardian enters the world */
    bool guardWarnings = true;   /* pause when the server says you are too fast */
    long long pausedUntilMs = 0;
    std::string lastGuard;

    bool geiger = false;         /* /autogeiger running (Player/Geiger.hpp) */
    bool builder = false;        /* /autoclear running (Player/Builder.hpp) */

    void StopAll(ENetPeer* CLIENT, const std::string& why) {
        const bool any = collect.on || farm.plant || farm.harvest || surg.on || geiger || builder || Player.autofarm.running || Player.vend.armed;
        collect.on = farm.plant = farm.harvest = surg.on = geiger = builder = false;
        pendingSurgReply.clear();
        if (Player.autofarm.running) Player.StopFarm();
        Player.StopVend("");
        lastGuard = why;
        if (any && CLIENT) {
            Say(CLIENT, "`4[SAFETY]`` " + why + " `o- all automation stopped.");
            GamePacket<OnTextOverlay> o;
            o.text = "`4Automation stopped:`` " + why;
            SendGamePacket(CLIENT, o);
        }
        LOG_WARN("safety: {} - all automation stopped", why);
    }

    /* Another player's OnSpawn. Moderators and guardians carry mstate/smstate. */
    /* Players in the current world, for /players. netID -> (name, mod). */
    struct Other { std::string name; bool mod = false; long long since = 0; };
    std::map<int, Other> others;

    void OnOtherSpawn(const std::string& spawn, ENetPeer* CLIENT) {
        const bool mod = spawn.find("mstate|1") != std::string::npos || spawn.find("smstate|1") != std::string::npos;
        std::string name;
        const size_t at = spawn.find("name|");
        if (at != std::string::npos) name = spawn.substr(at + 5, spawn.find('\n', at) - at - 5);
        const size_t idAt = spawn.find("netID|");
        if (idAt != std::string::npos) others[std::atoi(spawn.c_str() + idAt + 6)] = { name, mod, NowMs() };
        if (mod && guardMods) StopAll(CLIENT, "A moderator/guardian (" + name + "`4) entered the world");
    }
    void OnOtherRemove(int netID) { others.erase(netID); }

    /* Server console text: anti-spam/anti-cheat style warnings pause everything. */
    void OnServerText(const std::string& text, ENetPeer* CLIENT) {
        if (!guardWarnings) return;
        std::string t;
        for (size_t i = 0; i < text.size(); ++i) { if (text[i] == '`') { ++i; continue; } t += static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))); }
        /* Player chat ("`6<Name> ...", CP:/CT: lines) is not a server warning. */
        if (text.find("`6<") != std::string::npos || text.rfind("CP:", 0) == 0 || text.rfind("CT:", 0) == 0) return;
        static const char* words[] = { "too fast", "slow down", "you are being rate", "spamming", "flood", "suspicious activity" };
        for (const char* w : words) {
            if (t.find(w) == std::string::npos) continue;
            StopAll(CLIENT, "The server warned: \"" + text.substr(0, 60) + "\"");
            pausedUntilMs = NowMs() + 60000;
            return;
        }
    }

    /* ======================================================= drop / trash */
    /* Client sent "action|drop" / "action|trash": the server answers with a
       dialog; only that answer is auto-confirmed (within 3 s). */
    void OnClientAction(const std::string& action, const std::string& text) {
        if (action != "drop" && action != "trash") return;
        const long long now = NowMs();
        if (action == "drop") {
            dropAskedMs = now;
            WorldScan.oursUntilMs = now + 4000;  /* the stack you drop is not auto-collected */
        } else {
            trashAskedMs = now;
        }
        const size_t at = text.find("itemID|");
        askedItem = at == std::string::npos ? 0 : std::atoi(text.c_str() + at + 7);
    }

    /* Server OnDialogRequest. Returns true if the proxy answered it (hide it). */
    bool OnServerDialog(const std::string& dialog, ENetPeer* CLIENT, ENetPeer* SERVER) {
        const std::string name = DialogName(dialog);
        const long long now = NowMs();

        if (fastDrop && now - dropAskedMs < 3000 && name.rfind("drop", 0) == 0) {
            dropAskedMs = 0;
            return AnswerAll(dialog, name, SERVER, CLIENT, "Dropped");
        }
        if (fastTrash && now - trashAskedMs < 3000 && name.rfind("trash", 0) == 0) {
            trashAskedMs = 0;
            return AnswerAll(dialog, name, SERVER, CLIENT, "Trashed");
        }
        /* true: the bot answers it, the screen never reaches the game */
        if (name.find("surg") != std::string::npos) return OnSurgeryDialog(dialog, name, CLIENT);
        return false;
    }

    /* Client answered a surgery dialog by hand: keep track of what was done. */
    void OnClientDialogReturn(const std::string& text) {
        if (text.find("dialog_name|surg") == std::string::npos) return;
        const std::string button = Field(text, "buttonClicked");
        if (button.empty() || lastSurgSignature.empty()) return;
        const std::string tool = ToolOfButton(button);
        if (tool.empty()) return;
        if (tool == "fix it") fixDone = true;
        if (tool == "ultrasound") ultrasoundUsed = true;
        if (tool == "lab kit") labKitUsed = true;
    }

    /* ===================================================== network tick */
    void Tick(ENetPeer* CLIENT, ENetPeer* SERVER) {
        if (!SERVER || SERVER->state != ENET_PEER_STATE_CONNECTED) return;
        const long long now = NowMs();

        if (!pendingSurgReply.empty() && now >= pendingSurgDue) {
            if (surg.on) SendText(SERVER, pendingSurgReply);
            pendingSurgReply.clear();
        }

        if (now < pausedUntilMs) return;
        if (now - lastActionMs < nextGapMs) return;  /* randomised gap between automated packets */
        /* Never more than 4 automated actions in any second. */
        while (!recent.empty() && now - recent.front() > 1000) recent.erase(recent.begin());
        if (recent.size() >= 4) return;
        if (Player.netID < 0 || Player.position.x <= 0) return;

        auto acted = [&](long long& last, int interval) {
            last = lastActionMs = now;
            recent.push_back(now);
            /* +0..50% random on top of the setting: no fixed rhythm. */
            nextGapMs = std::max(150, interval) + std::uniform_int_distribution<int>(0, std::max(150, interval) / 2)(rng);
        };
        if (collect.on && now - lastCollectMs >= collect.intervalMs && TryCollect(SERVER, now)) { acted(lastCollectMs, collect.intervalMs); return; }
        if (farm.harvest && now - lastHarvestMs >= farm.intervalMs && TryHarvest(SERVER, now)) { acted(lastHarvestMs, farm.intervalMs); return; }
        if (farm.plant && now - lastPlantMs >= farm.intervalMs && TryPlant(CLIENT, SERVER, now)) { acted(lastPlantMs, farm.intervalMs); return; }
    }

    /* The game's own pickup packet (type 11): reused as the template, so the
       proxy's pickups look exactly like the game's. */
    void OnClientCollectPacket(const uint8_t* data, size_t len) {
        if (data && len >= 60) collectTemplate.assign(data, data + len);
    }

    void OnWorldChange() {
        others.clear();
        pendingTiles.clear();
        pendingDrops.clear();
        pendingSurgReply.clear();
        fixDone = ultrasoundUsed = labKitUsed = false;
        lastSurgTool.clear();
    }

    /* ------------------------------------------------------- surgery info */

    static int SeedCount(int seed) {
        for (const auto& [id, n] : Player.InventorySnapshot()) if (id == seed) return n;
        return 0;
    }

private:
    long long dropAskedMs = 0, trashAskedMs = 0;
    int askedItem = 0;
    long long lastActionMs = 0, lastCollectMs = 0, lastHarvestMs = 0, lastPlantMs = 0;
    long long nextGapMs = 150;
    std::vector<long long> recent;  /* times of the automated actions in the last second */
    std::unordered_map<uint32_t, long long> pendingDrops;   /* uid -> retry after */
    std::unordered_map<size_t, long long> pendingTiles;     /* tile index -> retry after */
    std::vector<uint8_t> collectTemplate;
    std::string pendingSurgReply;
    long long pendingSurgDue = 0;
    std::string lastSurgSignature;
    std::string lastSurgTool;   /* what the bot clicked last */
    bool loaded = false;
    std::mt19937 rng{ std::random_device{}() };

    /* ------------------------------------------------------- dialog utils */
    static std::vector<std::string> Lines(const std::string& s) {
        std::vector<std::string> out;
        std::stringstream ss(s);
        std::string line;
        while (std::getline(ss, line)) { if (!line.empty() && line.back() == '\r') line.pop_back(); out.push_back(line); }
        return out;
    }
    static std::vector<std::string> Split(const std::string& s) {
        std::vector<std::string> out;
        size_t start = 0;
        for (;;) {
            const size_t bar = s.find('|', start);
            out.push_back(s.substr(start, bar == std::string::npos ? std::string::npos : bar - start));
            if (bar == std::string::npos) break;
            start = bar + 1;
        }
        return out;
    }
    static std::string DialogName(const std::string& dialog) {
        for (const auto& l : Lines(dialog)) if (l.rfind("end_dialog|", 0) == 0) { auto p = Split(l); return p.size() > 1 ? p[1] : ""; }
        return "";
    }
    static std::string Field(const std::string& text, const std::string& key) {
        for (const auto& l : Lines(text)) if (l.rfind(key + "|", 0) == 0) { auto p = Split(l); return p.size() > 1 ? p[1] : ""; }
        return "";
    }
    static std::string Plain(std::string s) {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) { if (s[i] == '`') { ++i; continue; } out += static_cast<char>(std::tolower(static_cast<unsigned char>(s[i]))); }
        return out;
    }

    /* The reply the game would send for this dialog with its defaults:
       every embed_data, every text input and checkbox with its value. */
    static std::string Reply(const std::string& dialog, const std::string& name, const std::string& button,
                             const std::map<std::string, std::string>& overrides) {
        std::string r = "action|dialog_return\ndialog_name|" + name + "\n";
        for (const auto& l : Lines(dialog)) {
            const auto p = Split(l);
            if (p.size() < 3) continue;
            std::string key, value;
            if (p[0] == "embed_data") { r += p[1] + "|" + p[2] + "|\n"; continue; }
            if (p[0] == "add_text_input" && p.size() >= 4) { key = p[1]; value = p[3]; }
            else if (p[0] == "add_checkbox" && p.size() >= 4) { key = p[1]; value = p[3]; }
            else continue;
            auto o = overrides.find(key);
            r += key + "|" + (o != overrides.end() ? o->second : value) + "\n";
        }
        if (!button.empty()) r += "buttonClicked|" + button + "\n";
        return r;
    }

    static void SendText(ENetPeer* SERVER, const std::string& text) {
        SendPacket(SERVER, Network.NET_MESSAGE_GENERIC_TEXT, text.c_str(), text.size());
    }

    static void Say(ENetPeer* CLIENT, const std::string& text) {
        GamePacket<OnConsoleMessage> p;
        p.text = text;
        SendGamePacket(CLIENT, p);
    }

    bool AnswerAll(const std::string& dialog, const std::string& name, ENetPeer* SERVER, ENetPeer* CLIENT, const char* verb) {
        /* Whole stack: the amount you hold, else what the dialog offers. */
        int item = askedItem;
        for (const auto& l : Lines(dialog)) {
            auto p = Split(l);
            if (p.size() >= 3 && p[0] == "embed_data" && (p[1] == "itemID" || p[1] == "itemid")) item = std::atoi(p[2].c_str());
        }
        std::map<std::string, std::string> over;
        int have = 0;
        for (const auto& [id, n] : Player.InventorySnapshot()) if (id == item) have = n;
        if (have > 0) over["count"] = std::to_string(have);
        SendText(SERVER, Reply(dialog, name, "", over));
        const std::string itemName = item > 0 && static_cast<size_t>(item) < items.size() ? items[item].raw_name : "item";
        Say(CLIENT, std::string("`o") + verb + " `w" + (have > 0 ? std::to_string(have) + " " : "") + itemName + "``.");
        return true;
    }

    /* ------------------------------------------------------------ collect */
    bool Wanted(int item) const {
        if (collect.mode == 1) return item == 112;
        if (collect.mode == 2) return item == collect.item;
        return true;
    }

    bool TryCollect(ENetPeer* SERVER, long long now) {
        const float cx = Player.position.x + 10.0f, cy = Player.position.y + 15.0f;
        const float reach = static_cast<float>(std::clamp(collect.range, 1, 10)) * 32.0f + 8.0f;
        const WorldScanner::Drop* best = nullptr;
        float bestDist = 1e9f;
        for (const auto& d : WorldScan.drops) {
            if (collect.skipOwn && d.ours) continue;
            if (!Wanted(d.item)) continue;
            auto pend = pendingDrops.find(d.uid);
            if (pend != pendingDrops.end() && now < pend->second) continue;
            const float dist = std::hypot(d.x + 8.0f - cx, d.y + 8.0f - cy);
            if (dist <= reach && dist < bestDist) { bestDist = dist; best = &d; }
        }
        if (!best) return false;
        pendingDrops[best->uid] = now + 1500;

        std::vector<uint8_t> pkt;
        if (!collectTemplate.empty()) pkt = collectTemplate;
        else {
            pkt.assign(4 + 56, 0);
            pkt[0] = 4;
            pkt[4] = 11;  /* PACKET_ITEM_ACTIVATE_OBJECT_REQUEST */
        }
        uint8_t* t = pkt.data() + 4;
        const int32_t uid = static_cast<int32_t>(best->uid);
        std::memcpy(t + 0x14, &uid, 4);
        std::memcpy(t + 0x18, &best->x, 4);
        std::memcpy(t + 0x1C, &best->y, 4);
        ENetPacket* p = enet_packet_create(pkt.data(), pkt.size(), ENET_PACKET_FLAG_RELIABLE);
        if (p) enet_peer_send(SERVER, 0, p);
        return true;
    }

    /* ---------------------------------------------------- plant / harvest */
    template<class F>
    bool ForTilesInReach(int range, F&& f) {
        if (!WorldScan.reliable || WorldScan.fg.empty()) return false;
        const int tx = static_cast<int>((Player.position.x + 10.0f) / 32.0f);
        const int ty = static_cast<int>((Player.position.y + 15.0f) / 32.0f);
        const int r = std::clamp(range, 1, 4);
        /* Nearest first. */
        for (int d = 0; d <= r; ++d)
            for (int y = ty - d; y <= ty + d; ++y)
                for (int x = tx - d; x <= tx + d; ++x) {
                    if (std::max(std::abs(x - tx), std::abs(y - ty)) != d) continue;
                    if (x < 0 || y < 0 || x >= static_cast<int>(WorldScan.width) || y >= static_cast<int>(WorldScan.height)) continue;
                    if (f(x, y, x < tx)) return true;
                }
        return false;
    }

    bool TryHarvest(ENetPeer* SERVER, long long now) {
        const long long sec = WorldScanner::NowSec();
        return ForTilesInReach(farm.range, [&](int x, int y, bool left) {
            const size_t i = static_cast<size_t>(y) * WorldScan.width + x;
            const uint16_t f = WorldScan.fg[i];
            if (!f || items[f].type != 0x13 || WorldScan.planted[i] == WorldScanner::NO_TREE) return false;
            const int grow = items[f].growTime;
            if (grow <= 0 || sec - WorldScan.planted[i] < grow) return false;
            auto pend = pendingTiles.find(i);
            if (pend != pendingTiles.end() && now < pend->second) return false;
            pendingTiles[i] = now + 2500;
            Player.HumanAction(true, 18, x, y, left, SERVER);
            return true;
        });
    }

    bool TryPlant(ENetPeer* CLIENT, ENetPeer* SERVER, long long now) {
        if (farm.seed <= 0) return false;
        if (SeedCount(farm.seed) <= 0) {
            farm.plant = false;
            Say(CLIENT, "Auto-plant `4stopped``: no more `w" + items[farm.seed].raw_name + "``.");
            return false;
        }
        return ForTilesInReach(farm.range, [&](int x, int y, bool left) {
            if (y + 1 >= static_cast<int>(WorldScan.height)) return false;
            const size_t i = static_cast<size_t>(y) * WorldScan.width + x;
            const size_t below = i + WorldScan.width;
            if (WorldScan.fg[i] != 0) return false;
            const uint16_t under = WorldScan.fg[below];
            if (!under || items[under].type == 0x13) return false;  /* trees need a block under them */
            auto pend = pendingTiles.find(i);
            if (pend != pendingTiles.end() && now < pend->second) return false;
            pendingTiles[i] = now + 4000;  /* rejected (lock, no access): try again later */
            Player.HumanAction(false, farm.seed, x, y, left, SERVER);
            return true;
        });
    }

    /* ------------------------------------------------------------ surgery */
    struct Button { std::string id, label; int icon = 0; };

    static std::vector<Button> Buttons(const std::string& dialog) {
        std::vector<Button> out;
        for (const auto& l : Lines(dialog)) {
            const auto p = Split(l);
            if (p.size() >= 3 && p[0] == "add_button_with_icon" && !p[1].empty()) {
                Button b{ p[1], p[2], p.size() > 4 ? std::atoi(p[4].c_str()) : 0 };
                out.push_back(b);
            } else if (p.size() >= 3 && p[0] == "add_button" && !p[1].empty()) {
                out.push_back({ p[1], p[2], 0 });
            }
        }
        return out;
    }

    /* Tool names, matched against the button's icon item and its label. */
    static std::string ToolOf(const Button& b) {
        std::string text = Plain(b.label);
        if (b.icon > 0 && static_cast<size_t>(b.icon) < items.size()) text += " " + Plain(items[b.icon].raw_name);
        static const char* tools[] = { "defibrillator", "anesthetic", "antiseptic", "sponge", "stitches", "transfusion",
                                       "antibiotics", "splint", "pins", "clamp", "ultrasound", "lab kit", "scalpel", "fix it" };
        for (const char* t : tools) if (text.find(t) != std::string::npos) return t;
        return "";
    }

    std::string ToolOfButton(const std::string& id) {
        for (const auto& b : lastSurgButtons) if (b.id == id) return ToolOf(b);
        return "";
    }
    std::vector<Button> lastSurgButtons;

    /* The patient's state: the dialog's text lines, without colours and numbers
       that only drift (so the same situation maps to the same key). */
    static std::string Signature(const std::string& dialog) {
        std::string sig;
        for (const auto& l : Lines(dialog)) {
            const auto p = Split(l);
            if (p.size() < 2) continue;
            if (p[0] != "add_textbox" && p[0] != "add_smalltext" && p[0] != "add_label_with_icon") continue;
            std::string t = Plain(p[0] == "add_label_with_icon" && p.size() > 2 ? p[2] : p[1]);
            std::string norm;
            for (char c : t) norm += std::isdigit(static_cast<unsigned char>(c)) ? '#' : c;
            sig += norm + ";";
        }
        return sig;
    }

    static double Temperature(const std::string& plain) {
        const size_t at = plain.find("temp");
        if (at == std::string::npos) return 0;
        for (size_t i = at; i < plain.size() && i < at + 40; ++i)
            if (std::isdigit(static_cast<unsigned char>(plain[i]))) return std::atof(plain.c_str() + i);
        return 0;
    }

    /* Per-surgery memory: tools that may only be used once, and whether the
       actual repair ("Fix it") already happened. Reset between surgeries. */
    bool fixDone = false, ultrasoundUsed = false, labKitUsed = false;

    static int Incisions(const std::string& plain) {
        const size_t at = plain.find("incision");
        if (at == std::string::npos) return -1;
        for (size_t i = at; i < plain.size() && i < at + 30; ++i)
            if (std::isdigit(static_cast<unsigned char>(plain[i]))) return std::atoi(plain.c_str() + i);
        return -1;
    }

    /* "Bones: 2 broken, 1 shattered" - from that line only (the message of
       the last step also says "shattered"/"broken" and must not count). */
    static void Bones(const std::string& plain, int& broken, int& shattered) {
        broken = shattered = 0;
        const size_t at = plain.find("bones:");
        if (at == std::string::npos) return;
        const size_t end = plain.find('\n', at);
        const std::string line = plain.substr(at, end == std::string::npos ? std::string::npos : end - at);
        auto count = [&](const char* word) {
            const size_t w = line.find(word);
            if (w == std::string::npos) return 0;
            size_t i = w;
            while (i > 0 && line[i - 1] == ' ') --i;
            size_t j = i;
            while (j > 0 && std::isdigit(static_cast<unsigned char>(line[j - 1]))) --j;
            return j < i ? std::atoi(line.c_str() + j) : 0;
        };
        broken = count("broken");
        shattered = count("shattered");
    }

    /* Rules from the Growtopia wiki (growtopiawiki.com/w/Surgery, "Tool usage
       limits", "Surgery Success and Failure") and real recorded surgeries.
       A surgery ends when the diagnosis is fixed, no broken or
       shattered bones, no incisions, no bleeding, temp <= 100.4 - so only
       tools that bring it there are used; every extra tool is a risk.
       Antiseptic is never used (not needed to finish). */
    /* @important: a skill fail does nothing - "You scanned the nurse with
       your ultrasound!", "You contaminated the sample.", "You screwed it up!".
       The tool was marked as used anyway, so after a failed scan the patient
       stayed undiagnosed and the bot had no move left (found by running the
       rules 190x against the growtopiabestguides surgery simulator). */
    /* The bot's last move that was not a sponge: with fast bleeding every
       other screen offers only the sponge, so lastSurgTool alone cannot tell
       "transfused just now". */
    std::string lastRealTool;

    void AfterMove(const std::string& plain) {
        if (plain.find("prepped for surgery") != std::string::npos) { fixDone = ultrasoundUsed = labKitUsed = false; lastRealTool.clear(); return; }
        if (!lastSurgTool.empty() && lastSurgTool != "sponge") lastRealTool = lastSurgTool;
        if (plain.find("skill fail") == std::string::npos) return;
        if (lastSurgTool == "ultrasound") ultrasoundUsed = false;
        if (lastSurgTool == "lab kit") labKitUsed = false;
        if (lastSurgTool == "fix it") fixDone = false;
    }

    std::string RuleTool(const std::string& plain, const std::vector<std::string>& have) const {
        auto has = [&](const char* t) { return std::find(have.begin(), have.end(), t) != have.end(); };
        auto says = [&](std::initializer_list<const char*> words) {
            for (const char* w : words) if (plain.find(w) != std::string::npos) return true;
            return false;
        };
        const double temp = Temperature(plain);
        const int cuts = std::max(0, Incisions(plain));
        int broken = 0, shattered = 0;
        Bones(plain, broken, shattered);
        const bool awake = says({ "status: awake" });
        const bool heartStopped = says({ "status: heart stopped", "heart has stopped" });
        const bool bleedFast = says({ "losing blood quickly", "losing blood very quickly" });
        const bool bleedMid = says({ "losing blood!" });
        const bool bleedSlow = says({ "losing blood slowly" });
        const bool undiagnosed = says({ "has not been diagnosed" });
        const bool flu = says({ " flu" });
        /* "The patient exhibits very tough skin": every incision takes two cuts */
        const bool toughSkin = says({ "very tough skin" });
        /* bones only: no "Fix It", cut just once for the pins.
           @important: NOT massive trauma - it is "with internal bleeding": after
           the bones it is cut until "You found the internal bleed", then Fix It
           ("You cauterized it"). Treated as bones-only the bot stopped after the
           bones and looped cut/stitch/cut/stitch (real surgery 16.12). */
        /* Not "run over by a truck"/"broken everything" either: after the
           bones Fix It removes the gravel (real surgery 16.12). */
        const bool bonesOnly = says({ "broke his leg", "broke her leg", "broke his arm", "broke her arm",
                                      "broken leg", "broken arm" });
        const bool needsFix = !undiagnosed && !flu && !bonesOnly && !fixDone;

        /* 1. About to die. */
        if (heartStopped && has("defibrillator")) return "defibrillator";
        /* @important (real surgeries: all 5 deaths): the patient woke up with open
           incisions, screamed, bled "very quickly" and died while the bot
           stitched. Screaming is what makes the bleeding fast, so sleep comes
           before the bleeding. "Coming to" wakes up within 1-2 moves: with more
           than one move of cutting/closing left, it is put back under first
           (re-dosing stopped the heart ~8% of the time, and the defibrillator
           fixed every one of those; waking up cut open killed every time). */
        {
            const bool comingTo = says({ "status: coming to" });
            const bool stillCutting = (shattered > 0 && (cuts == 0 || (toughSkin && cuts < 2 && !has("pins")))) || (needsFix && !has("fix it"));
            /* @important (real surgery 21.12, hyperactive herniated disc,
               malpractice): awake with ONE incision left and nothing more to
               cut (Fix It already there). The anesthetic failed twice; each
               time the screaming made it "can't see", the game offered only
               the sponge, and it bled out. One stitch takes the same move and
               leaves nothing open - awake with no incision is safe. Fix It
               still comes last. */
            if (awake && cuts == 1 && !stillCutting && shattered == 0 && has("stitches")) return "stitches";
            if (awake && cuts > 0 && has("anesthetic")) return "anesthetic";
            /* @important (real surgery 19.12, hyperactive patient: wakes 2-4 moves
               after the anesthetic): re-dosing at "coming to" with 2 incisions
               open took every other real move, the forced sponge the rest -
               the incisions were never closed. With nothing left to cut and at
               most 2 open, they are stitched instead: closed before it is
               fully awake (awake and cut open still gets the anesthetic
               above). Simulator: hyperactive 88.0 -> 88.6 %, normal 95.3 ->
               96.1 %, the real situation 0 -> 9.5 %. */
            const bool redose = stillCutting || cuts >= 3;
            if (comingTo && has("anesthetic") && redose)
                return "anesthetic";
        }
        /* @important (real surgery 17.12, both malpractices): sleep comes before the
           sponge and the transfusion. With "can't see" first, a patient coming
           to was sponged instead of put back under, woke up cut open, and the
           bot then alternated sponge/transfusion while it screamed and bled
           out - it never got to the anesthetic. */
        /* @important (real surgery 19.12, hyperactive "run over by a truck",
           malpractice without a skill fail): 2 incisions, "losing blood very
           quickly", pulse "Extremely Weak". Transfusion came first, so the bot
           transfused, was forced to sponge (the blood hides everything every
           other move), transfused again... for 12 moves. The bleeding never
           stopped, the pulse never left "Extremely Weak", and the fever went
           from 99.9 to 110 untouched - death at 111. Now: no two transfusions
           in a row while it bleeds fast - the move after one stops the
           bleeding; and a fever of 107+ gets antibiotics before transfusing. */
        const bool extremelyWeak = says({ "pulse: extremely weak" });
        if ((temp >= 107 || says({ "climbing rapidly" })) && !undiagnosed) {
            if (has("antibiotics")) return "antibiotics";
            if (has("lab kit") && !labKitUsed) return "lab kit";
        }
        if (extremelyWeak && has("transfusion") && !(bleedFast && lastRealTool == "transfusion")) return "transfusion";
        if (bleedFast) {
            /* still cutting towards the fix: a clamp stops the bleeding without
               closing an incision that would only be cut open again (one stitch
               plus one scalpel saved) */
            if (cuts > 0 && needsFix && !has("fix it") && has("clamp")) return "clamp";
            if (has("stitches")) return "stitches";
            if (has("clamp") && cuts > 0) return "clamp";
        }
        if (extremelyWeak && has("transfusion")) return "transfusion";
        if (says({ "can't see what you are doing", "cannot see what you are doing" }) && has("sponge")) return "sponge";

        /* 2. Diagnose while still awake: a fever usually means flu (the lab kit
           finds it and unlocks antibiotics), otherwise the ultrasound. */
        if (undiagnosed) {
            /* Bleeding before the scan: every move costs pulse ("losing blood!"
               about twice as much as "slowly"). Massive trauma, head injury and
               the like start bleeding; the scan can wait one or two moves. */
            if ((bleedMid || bleedFast) && has("stitches")) return "stitches";
            if ((temp > 100.4 || says({ "fever" })) && has("lab kit") && !labKitUsed) return "lab kit";
            if (has("ultrasound") && !ultrasoundUsed) return "ultrasound";
            if (has("lab kit") && !labKitUsed) return "lab kit";
        }

        /* 3. Fever: flu is cured with antibiotics; otherwise only what the
           finish needs (<= 100.4). Wasted at 98.6. */
        /* @important (real surgery 17.12, brain tumor): with the tumor found and six
           incisions open on an unsanitary site the fever came back after every
           dose; the bot gave antibiotics for 25 moves, never closed up, and the
           anesthetic ran out. A moderate fever waits until the incisions are
           closed (the rapid kind and >= 107 are handled above). */
        const bool closingUp = cuts > 0 && shattered == 0 && (!needsFix || has("fix it")) && has("stitches");
        if ((flu ? temp > 98.7 : temp > 100.4) && temp > 0 && !(closingUp && !flu && temp < 104)) {
            if (has("antibiotics")) return "antibiotics";
            if (has("lab kit") && !labKitUsed) return "lab kit";
        }

        /* 4. Bleeding (not the fast kind): while still cutting towards the fix
           a clamp keeps the incisions, otherwise stitches. */
        /* @important (real surgery 22.12, hyperactive brain tumor, 83 moves, no
           stitch made): the clamp only while still cutting - with Fix It
           already there it saves no incision, and the stitch was skipped.
           (Stitching before a fever of 104-107 was tried too: simulator,
           normal patients 96.0 -> 95.6 %, so not done.) */
        if (bleedMid) {
            if (needsFix && !has("fix it") && cuts > 0 && has("clamp")) return "clamp";
            if (has("stitches")) return "stitches";
        }

        /* 5. Broken bones: splint works at any time, awake too. */
        /* Splints work with no incision too (and awake): while an incision is
           open it is closed first, the splints come after - fewer moves with
           the patient cut open. */
        if (broken > 0 && has("splint") && (cuts == 0 || !has("stitches"))) return "splint";

        /* 6. Bones. */
        if (shattered > 0 && cuts > 0 && has("pins")) return "pins";

        /* 7. Cutting: only what is needed - for the pins (1 incision), or until
           "Fix It" shows up. Never on an awake patient: anesthetic first. */
        /* @important (real surgery 23.12, "very tough skin"): the first cut only
           says "With such tough skin, it'll take another cut to get through" -
           1 incision but no Pins yet (in all 129 such screens). Cutting stopped
           at one incision, so the bot had no move and asked. Shattered bones
           on tough skin: a second cut (at most 2 - without Pins left in the
           backpack the button never comes). */
        const bool cutNeeded = (shattered > 0 && (cuts == 0 || (toughSkin && cuts < 2 && !has("pins")))) || (needsFix && !has("fix it"));
        if (cutNeeded) {
            /* Stable before cutting: every incision costs pulse each move, so a
               "Weak" pulse or a bleed still running turned into "Extremely Weak"
               and a bleed-out a few cuts later (simulator: massive trauma). */
            if (says({ "pulse: weak" }) && has("transfusion")) return "transfusion";
            if (cuts == 0 && bleedSlow && has("stitches")) return "stitches";
            if (awake) return has("anesthetic") ? "anesthetic" : "";
            if (has("scalpel")) return "scalpel";
        }

        /* 8. Close up: all incisions (also once "Fix It" is there - it stays
           until pressed), then any bleeding left. */
        const bool fixReady = has("fix it");
        if ((!needsFix || fixReady) && shattered == 0 && cuts > 0 && has("stitches")) return "stitches";

        /* 9. The repair at the very end, with everything closed up. */
        if (fixReady) return "fix it";
        if (bleedSlow && cuts == 0 && has("stitches")) return "stitches";
        return "";
    }

    /* The wait before a tool is used. The next step always waits for the
       server's new screen as well, so a short delay can not skip a screen. */
    static int SurgWait(int delayMs, std::mt19937& rng) {
        const int base = std::clamp(delayMs, 0, 5000);
        return base + std::uniform_int_distribution<int>(0, std::max(40, base / 2))(rng);
    }

    bool OnSurgeryDialog(const std::string& dialog, const std::string& name, ENetPeer* CLIENT) {
        lastSurgButtons = Buttons(dialog);
        lastSurgSignature = Signature(dialog);

        std::vector<std::string> have;
        for (const auto& b : lastSurgButtons) { auto t = ToolOf(b); if (!t.empty()) have.push_back(t); }
        /* The game refused the tool we just used: not that one again now. */
        const std::string plainNow = Plain(dialog);
        if (!lastSurgTool.empty() && plainNow.find("can't use that tool right now") != std::string::npos)
            have.erase(std::remove(have.begin(), have.end(), lastSurgTool), have.end());
        if (have.empty()) { fixDone = ultrasoundUsed = labKitUsed = false; return false; }  /* start/result page: show it */
        /* @important (real surgery 18.12, herniated disc): a real patient has no
           start page, and the result after "Fix It" is no surgery dialog - so
           fixDone stayed true from the massive trauma before. The new patient
           counted as "repaired": cut, stitched at once, cut, stitched... and
           the bot asked for a tool with nothing open. Every surgery's first
           screen says "prepped for surgery": the memory starts over there. */
        AfterMove(plainNow);
        /* antiseptic is never needed to finish - the bot does not touch it */
        have.erase(std::remove(have.begin(), have.end(), std::string("antiseptic")), have.end());

        /* The wiki rules decide (development builds: what you did by hand
           where no rule applies). */
        std::string tool = RuleTool(plainNow, have), why = "wiki rule";
        surg.lastAdvice = tool.empty() ? "?" : tool + " (" + why + ")";

        if (!surg.on) return false;
        if (tool.empty()) {
            Say(CLIENT, "`4Surg bot:`` no rule for this step - please pick a tool yourself.");
            return false;  /* show this one screen */
        }
        std::string button;
        for (const auto& b : lastSurgButtons) if (ToolOf(b) == tool) { button = b.id; break; }
        if (tool == "fix it") fixDone = true;
        if (tool == "ultrasound") ultrasoundUsed = true;
        if (tool == "lab kit") labKitUsed = true;
        lastSurgTool = tool;
        pendingSurgReply = Reply(dialog, name, button, {});
        pendingSurgDue = NowMs() + SurgWait(surg.delayMs, rng);
        std::string shown = tool;
        if (!shown.empty()) shown[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(shown[0])));
        GamePacket<OnTextOverlay> o;
        o.text = "`2Surg:`` `w" + shown;
        SendGamePacket(CLIENT, o);
        Say(CLIENT, "`oSurg: `w" + shown + "`` `o(" + why + ")");
        return true;
    }

    /* ------------------------------------------------------------ storage */
    static std::filesystem::path Here(const wchar_t* file) {
        return DataFile(file);
    }

};

inline AutomationState Automation;
