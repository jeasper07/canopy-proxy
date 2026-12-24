#pragma once
#include "../../Main/DataDir.hpp"
#include <filesystem>
#include <fstream>
#include <map>
#include <ctime>

/* In-game menu: every window is a normal Growtopia dialog (OnDialogRequest)
   sent only to the local client, so it looks and behaves like any game window.
   The client answers with "action|dialog_return"; dialogs whose name starts
   with "gtp_" belong to the proxy and are never forwarded to the server.

   Windows:
     gtp_main    overview + status, opens the others
     gtp_farm    auto-farm on/off, two-block option
     gtp_vend    fast vend: amount, speed, arm/stop, live status
     gtp_visual  self-visible clothing: what is worn, search, click to wear */

#include "../Network.hpp"
#include "../../Main/Config.hpp"
#include "../../Packets/Packets.hpp"
#include "../../Functions/Functions.hpp"
#include "../../Player/Player.hpp"
#include "../../Items/Items.hpp"
#include "../../Player/PunchFx.hpp"
#include "../VendDb.hpp"
#include "../BannerData.hpp"
#include <shellapi.h>
#include "../WorldScan.hpp"
#include "../NET_MESSAGE_GAME_PACKET/PACKET_SEND_INVENTORY_STATE.hpp"
#include "../../Player/Automation.hpp"
#include "../../Player/NameFx.hpp"
#include "../Handler.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_map>
#include <vector>

class ProxyUI {
public:
    /* ================================================================ helpers */
    /* Colours matching the logo: olive titles, green for good/on, red for
       stop/warnings, light text for explanations. */
    struct Theme {
        static constexpr const char* TITLE = "`9";
        static constexpr const char* SECTION = "`9";
        static constexpr const char* CMD = "`2";
        static constexpr const char* OK = "`2";
        static constexpr const char* BAD = "`4";
    };

    static inline std::string Trim(const std::string& s) {
        const size_t a = s.find_first_not_of(" \t\r");
        if (a == std::string::npos) return {};
        const size_t b = s.find_last_not_of(" \t\r");
        return s.substr(a, b - a + 1);
    }

    static inline std::string Lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    static inline bool AllDigits(const std::string& s) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    }

    /* User text goes into a dialog line: '|' and newlines would break the
       dialog format, '`' would inject colour codes. */
    static inline std::string Clean(std::string s) {
        s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '|' || c == '\n' || c == '\r' || c == '`'; }), s.end());
        if (s.size() > 40) s.resize(40);
        return s;
    }

    /* Checked against a live items.dat (v27): clothes are action type 20
       (CLOTHING) with slots 0-8; ances are action type 107 (AURA) and every
       one of them is stored with slot 5 or 6, so their slot is forced to 9.
       Blocks also carry a slot byte (usually 0), so the type decides. */
    static inline int SlotOf(const Items& i) {
        if (i.type == type::AURA) return clothing::ances;
        if (i.type == type::CLOTHING && i.cloth_type < clothing::ances) return i.cloth_type;
        return -1;
    }

    static inline bool Wearable(const Items& i) { return SlotOf(i) >= 0; }

    static inline const Items* ById(int id) {
        if (id <= 0) return nullptr;
        if (static_cast<size_t>(id) < items.size() && items[id].id == id) return &items[id];
        for (const Items& i : items) if (i.id == id) return &i;
        return nullptr;
    }

    static inline std::string NameOf(int id) {
        const Items* i = ById(id);
        return i ? i->raw_name : "#" + std::to_string(id);
    }

    /* Icon by item name, so the menu never shows a wrong sprite when ids shift. */
    static inline int Icon(const std::string& name, int fallback) {
        for (const Items& i : items) if (i.raw_name == name) return i.id;
        return fallback;
    }

    /* By id, then exact name (any case), then a unique partial match among
       wearable items. */
    static inline const Items* FindItem(const std::string& query, std::string& error) {
        if (items.empty()) {
            error = "Item list is not loaded (items.dat) - enter a world once and try again.";
            return nullptr;
        }
        if (AllDigits(query) && query.size() <= 6) {
            if (const Items* i = ById(std::stoi(query))) return i;
            error = "No item with id " + query + ".";
            return nullptr;
        }
        const std::string q = Lower(query);
        for (const Items& i : items) if (Lower(i.raw_name) == q && Wearable(i)) return &i;
        for (const Items& i : items) if (Lower(i.raw_name) == q) return &i;

        std::vector<const Items*> hits = Search(query, 7);
        if (hits.size() == 1) return hits.front();
        if (hits.empty()) { error = "No wearable item matches '" + query + "'."; return nullptr; }
        error = "Several items match, be more specific:";
        for (size_t k = 0; k < hits.size() && k < 6; ++k) error += " `w" + hits[k]->raw_name + "``(" + std::to_string(hits[k]->id) + ")";
        return nullptr;
    }

    static inline std::vector<const Items*> Search(const std::string& query, size_t limit) {
        std::vector<const Items*> hits;
        const std::string q = Lower(Trim(query));
        if (q.empty()) return hits;
        const bool byId = AllDigits(q);
        for (const Items& i : items) {
            if (!Wearable(i)) continue;
            if (byId ? std::to_string(i.id) == q : Lower(i.raw_name).find(q) != std::string::npos) {
                hits.push_back(&i);
                if (hits.size() >= limit) break;
            }
        }
        return hits;
    }

    /* /warp handled by the proxy unless warp_off.txt exists next to the exe. */
    static inline bool ProxyWarp() { std::error_code ec; return !std::filesystem::exists(HereFile(L"warp_off.txt"), ec); }
    static inline void SetProxyWarp(bool on) {
        if (on) { std::error_code ec; std::filesystem::remove(HereFile(L"warp_off.txt"), ec); }
        else std::ofstream(HereFile(L"warp_off.txt")) << "1\n";
    }

    static inline std::filesystem::path HereFile(const wchar_t* name) {
        return DataFile(name);
    }

    static inline void Notify(ENetPeer* CLIENT, const std::string& text) {
        GamePacket<OnConsoleMessage> p;
        p.text = text;
        SendGamePacket(CLIENT, p);
    }

    /* ============================================================== windows */
    /* /proxy: an introduction, every command with what it does. */
    static inline void ShowMain(ENetPeer* CLIENT) {
        Dialog d;
        d.Banner();
        d.Header(Main.NAME + " `ov" + Main.VERSION, Icon("Wrench", 32));
        d.Small("`oA personal Growtopia proxy. Visual features are only seen by you; automation acts for you with human-like timing and stops itself on moderator visits or server warnings.");
        d.Spacer();
        auto section = [&](const std::string& title, std::initializer_list<std::pair<const char*, const char*>> cmds) {
            d.Section(title);
            for (const auto& [c, what] : cmds) d.Small(std::string(Theme::CMD) + c + "`` `o(" + what + ")");
            d.Spacer();
        };
        section("Farming & automation", {
            { "/autofarm [block]", "pick the block to farm" }, { "/farm", "start / stop auto-farm" },
            { "/autocollect", "pickup settings" }, { "/ac", "auto-collect on / off" },
            { "/autoplant [seed]", "plant seeds around you" }, { "/autoharvest", "harvest ripe trees on / off" },
            { "/surg", "surgery bot settings" }, { "/as", "surgery bot on / off" }, { "/autogeiger", "walk to the Geiger Counter crystal" } });
        section("Trading", {
            { "/fastvend [amount]", "wrench a vending machine to buy instantly" }, { "/vendfind <item>", "cheapest vending machines seen" },
            { "/fastdrop", "drop whole stacks without asking" }, { "/fasttrash", "trash whole stacks without asking" } });
        section("Looks (only you see them)", {
            { "/clothes [item]", "wear any item (only you see it)" }, { "/outfit [set]", "wear a saved /clothes set" }, { "/name <name|reset>", "change your name" },
            { "/title", "titles: Doctor, Legendary, Max Level, Master, G4G, Mentor" } });
        section("World & tools", {
            { "/proxywarp", "proxy /warp on / off" }, { "/warp <world>", "join a world" }, { "/growscan [item]", "blocks and floating items here" },
            { "/players", "who is here, moderators marked" }
            , { "/autoclear", "breaks every block in the world" }, { "/settings", "every setting in one window" } });
        d.End("gtp_main", "Close", "");
        d.Send(CLIENT);
    }

    /* //settings and /settings: everything adjustable, one Save button. */
    static inline void ShowSettings(ENetPeer* CLIENT) {
        Dialog d;
        d.Banner();
        d.Header(Main.NAME + " `o- Settings", Icon("Wrench", 32));
        d.Small("`oChanges apply as soon as you press Save.");
        d.Spacer();

        d.Section("Auto-collect");
        d.Input("s_crange", "Range (tiles, 1-10):", std::to_string(Automation.collect.range), 2);
        d.Input("s_cdelay", "Delay between pickups (ms):", std::to_string(Automation.collect.intervalMs), 5);
        d.Checkbox("s_cown", "Leave items I drop myself", Automation.collect.skipOwn);
        d.Spacer();

        d.Section("Plant & harvest");
        d.Input("s_prange", "Range (tiles, 1-4):", std::to_string(Automation.farm.range), 2);
        d.Input("s_pdelay", "Delay between actions (ms):", std::to_string(Automation.farm.intervalMs), 5);
        d.Spacer();


        d.Section("Surgery bot");
        d.Input("s_sdelay", "Delay per step (ms, 0-5000, lower = faster):", std::to_string(Automation.surg.delayMs), 5);
        d.Spacer();

        d.Section("Commands");
        d.Checkbox("s_warp", "The proxy handles /warp (off: the game's own /warp, e.g. Supersupporter)", ProxyWarp());
        d.Spacer();

        d.Section("Safety");
        d.Checkbox("s_gmod", "Stop everything when a moderator / guardian arrives", Automation.guardMods);
        d.Checkbox("s_gwarn", "Stop everything when the server warns about speed", Automation.guardWarnings);
        d.Spacer();

        d.Button("s_save", Theme::OK + std::string("Save settings"));
        d.End("gtp_settings", "Close", "");
        d.Send(CLIENT);
    }

    /* Blocks that can be placed and broken again: no seeds, tools, locks,
       clothes, consumables, doors or unbreakable blocks. */
    static inline bool Farmable(const Items& i) {
        switch (i.type) {
            case type::FIST: case type::WRENCH: case type::LOCK: case type::GEM:
            case type::CONSUMEABLE: case type::MAIN_DOOR: case type::STRONG:
            case type::SEED: case type::CLOTHING: case type::AURA:
                return false;
            default:
                return i.id > 0 && i.hits > 0;
        }
    }

    static inline std::vector<const Items*> SearchFarmable(const std::string& query, size_t limit) {
        std::vector<const Items*> hits;
        const std::string q = Lower(Trim(query));
        if (q.empty()) return hits;
        const bool byId = AllDigits(q);
        for (const Items& i : items) {
            if (!Farmable(i)) continue;
            if (byId ? std::to_string(i.id) == q : Lower(i.raw_name).find(q) != std::string::npos) {
                hits.push_back(&i);
                if (hits.size() >= limit) break;
            }
        }
        return hits;
    }

    /* /farm and the Start/Stop button. */
    static inline void ToggleFarm(ENetPeer* CLIENT, ENetPeer* SERVER) {
        if (Player.autofarm.running) {
            Player.StopFarm();
            Notify(CLIENT, "Auto-farm `4stopped``.");
            return;
        }
        const std::string err = Player.StartFarm(CLIENT, SERVER);
        if (!err.empty()) {
            Notify(CLIENT, "Auto-farm: " + err);
            if (Player.autofarm.selectedId <= 0) ShowFarm(CLIENT);
        }
    }

    static inline void ShowFarm(ENetPeer* CLIENT, const std::string& query = "") {
        const int sel = Player.autofarm.selectedId;

        Dialog d;
        d.Header("`wAuto Farm", sel > 0 ? sel : Icon("Dirt", 2));
        d.Line("`wStatus: " + FarmStatus());
        if (sel > 0) {
            d.LabelIcon("`wBlock: `2" + NameOf(sel) + " `o(" + std::to_string(PlayerState::BreakHitsFor(sel)) +
                        " punches, " + std::to_string(Player.GetItemCount(sel)) + " in backpack)", sel);
        } else {
            d.Line("`wBlock: `4none selected");
        }
        d.Small("`oStand with free space in front of you and type `w/farm``. The block is placed on the " +
                std::string(Farm.DUAL_BLOCKS ? "2 tiles" : "tile") +
                " in front of you, broken and placed again. Moving stops the farm; /farm stops it too.");
        d.Spacer();

        d.Checkbox("dual", "Two blocks (default)", Farm.DUAL_BLOCKS);
        d.Checkbox("anim", "Show breaking / placing on my screen", Farm.SHOW_ANIMATIONS);
        if (!Player.HasHumanPackets())
            d.Small("`9Tip:`` punch and place any block once by hand - the farm then sends exactly the packets your game sends, so everybody sees the animations.");
        d.Spacer();

        if (items.empty()) {
            d.Small("`4Item list not loaded yet - enter a world first.");
        } else {
            /* Quick picks: farmable blocks you already carry. */
            std::vector<const Items*> carried;
            for (const auto& [id, count] : Player.InventorySnapshot()) {
                const Items* i = ById(id);
                if (i && Farmable(*i) && count > 0) carried.push_back(i);
                if (carried.size() >= 24) break;
            }
            if (!carried.empty()) {
                d.Small("`oFrom your backpack - click to select:");
                for (const Items* i : carried) d.IconButton("pick_" + std::to_string(i->id), i->raw_name, i->id, i->id == sel);
                d.EndIcons();
            }

            d.Input("query", "Search block by name:", Clean(query), 30);
            d.Button("search", "`wSearch");
            if (!Trim(query).empty()) {
                const auto hits = SearchFarmable(query, 40);
                if (hits.empty()) d.Small("`oNo block matches `w" + Clean(query) + "``.");
                else {
                    for (const Items* i : hits) d.IconButton("pick_" + std::to_string(i->id), i->raw_name, i->id, i->id == sel);
                    d.EndIcons();
                }
            }
        }
        d.Spacer();
        d.Embed("lastquery", Clean(query));
        if (Player.autofarm.running) d.Button("farm_toggle", "`4Stop farming");
        else d.Button("farm_toggle", "`2Start farming");
        d.Button("back", "Back");
        d.End("gtp_farm", "Close", "Save");
        d.Send(CLIENT);
    }

    /* ====================================================== automation */
    static inline std::string OnOff(bool on) { return on ? "`2ON``" : "`4OFF``"; }

    static inline int ClampInt(const std::string& v, int lo, int hi, int fallback) {
        const std::string t = Trim(v);
        if (t.empty() || t.size() > 6 || !AllDigits(t)) return fallback;
        return std::clamp(std::stoi(t), lo, hi);
    }

    static inline void ToggleDrop(ENetPeer* CLIENT) {
        Automation.fastDrop = !Automation.fastDrop;
        Notify(CLIENT, "Fast drop " + OnOff(Automation.fastDrop) + " `o- drop dialogs are confirmed with the whole stack.");
    }
    static inline void ToggleTrash(ENetPeer* CLIENT) {
        Automation.fastTrash = !Automation.fastTrash;
        Notify(CLIENT, "Fast trash " + OnOff(Automation.fastTrash) + " `o- trash dialogs are confirmed with the whole stack.");
    }
    static inline void ToggleCollect(ENetPeer* CLIENT) {
        Automation.collect.on = !Automation.collect.on;
        Notify(CLIENT, "Auto-collect " + OnOff(Automation.collect.on) + " `o(range " + std::to_string(Automation.collect.range) + " tiles).");
    }
    static inline void ToggleHarvest(ENetPeer* CLIENT) {
        Automation.farm.harvest = !Automation.farm.harvest;
        std::string note;
        if (Automation.farm.harvest && !WorldScan.reliable) note = " `4- this world's map is not reliable, re-enter the world.";
        Notify(CLIENT, "Auto-harvest " + OnOff(Automation.farm.harvest) + " `o(ripe trees within " + std::to_string(Automation.farm.range) + " tiles)." + note);
    }

    static inline void ShowPlayers(ENetPeer* CLIENT) {
        Dialog d;
        d.Header("`wPlayers in " + (Player.world.empty() ? std::string("this world") : Player.world), Icon("Top Hat", 48));
        const auto& o = Automation.others;
        int mods = 0;
        for (const auto& [id, p] : o) mods += p.mod;
        d.Line("`o" + std::to_string(o.size()) + " other player(s)" + (mods ? ", `4" + std::to_string(mods) + " moderator/guardian``" : std::string("")));
        if (o.empty()) d.Small("`oNobody else here (or you entered before the proxy started).");
        const long long now = AutomationState::NowMs();
        for (const auto& [id, p] : o) {
            const long long min = (now - p.since) / 60000;
            d.Line((p.mod ? "`4[MOD]`` " : "") + p.name + "``  `o(netID " + std::to_string(id) + ", here " +
                   (min < 1 ? std::string("<1") : std::to_string(min)) + " min)");
        }
        d.End("gtp_players", "Close", "");
        d.Send(CLIENT);
    }

    static inline void ShowAuto(ENetPeer* CLIENT) {
        Dialog d;
        d.Header("`wAutomation", Icon("Surgical Scalpel", 1260));
        d.Small("`oActions only happen within a few tiles of where you stand.");
        d.Spacer();
        d.Line("`wFast drop: " + OnOff(Automation.fastDrop) + "   `wFast trash: " + OnOff(Automation.fastTrash));
        d.Button("a_stopall", "`4STOP ALL AUTOMATION");
        d.Checkbox("a_guardmods", "Stop everything when a moderator/guardian enters", Automation.guardMods);
        d.Checkbox("a_guardwarn", "Stop everything when the server warns about speed/spam", Automation.guardWarnings);
        if (!Automation.lastGuard.empty()) d.Small("`oLast safety stop: " + Automation.lastGuard);
        d.Button("a_save", "Save safety settings");
        d.Spacer();
        d.Button("a_drop", "Toggle fast drop");
        d.Button("a_trash", "Toggle fast trash");
        d.Spacer();
        d.Line("`wAuto-collect: " + OnOff(Automation.collect.on) + "   `wAuto-plant: " + OnOff(Automation.farm.plant) +
               "   `wAuto-harvest: " + OnOff(Automation.farm.harvest) + "   `wSurg bot: " + OnOff(Automation.surg.on));
        d.IconButton("open_collect", "Auto Collect", Icon("Gems", 112));
        d.IconButton("open_plant", "Plant & Harvest", Automation.farm.seed > 0 ? Automation.farm.seed : Icon("Dirt Seed", 3));
        d.IconButton("open_surg", "Surg Bot", Icon("Surgical Scalpel", 1260));
        d.EndIcons();
        d.End("gtp_auto", "Close", "");
        d.Send(CLIENT);
    }

    static inline void ShowCollect(ENetPeer* CLIENT, const std::string& query = "") {
        auto& c = Automation.collect;
        Dialog d;
        d.Header("`wAuto Collect", Icon("Gems", 112));
        d.Line("`oStatus: " + OnOff(c.on));
        d.Button("c_toggle", c.on ? "`4Stop collecting" : "`2Start collecting");
        d.Spacer();
        d.Line("`wWhat to pick up");
        d.Button("c_mode0", std::string(c.mode == 0 ? "`2> " : "") + "Everything");
        d.Button("c_mode1", std::string(c.mode == 1 ? "`2> " : "") + "Gems only");
        d.Button("c_mode2", std::string(c.mode == 2 ? "`2> " : "") + "One item: " + (c.item > 0 ? NameOf(c.item) : std::string("(pick below)")));
        if (!Trim(query).empty() && !items.empty()) {
            const auto hits = Search(query, 24);
            for (const Items* i : hits) d.IconButton("c_item_" + std::to_string(i->id), i->raw_name, i->id, i->id == c.item);
            if (!hits.empty()) d.EndIcons();
        }
        d.Input("c_query", "Find item:", Clean(query), 30);
        d.Button("c_search", "Search");
        d.Spacer();
        d.Input("c_range", "Range (tiles, 1-10):", std::to_string(c.range), 2);
        if (c.range > 4) d.Small("`4Range above 4 tiles: the server may refuse far pickups or notice them. Use it carefully.");
        d.Input("c_interval", "Delay between pickups (ms, 100-2000):", std::to_string(c.intervalMs), 5);
        d.Checkbox("c_skipown", "Leave items I drop myself", c.skipOwn);
        d.Button("c_save", "`wSave settings");
        d.End("gtp_collect", "Close", "");
        d.Send(CLIENT);
    }

    static inline void ShowPlant(ENetPeer* CLIENT, const std::string& query = "") {
        auto& f = Automation.farm;
        Dialog d;
        d.Header("`wPlant & Harvest", f.seed > 0 ? f.seed : Icon("Dirt Seed", 3));
        if (!WorldScan.reliable)
            d.Small("`4This world's map could not be verified - plant/harvest stay idle here. Re-enter the world; "
                    "worlds with some special blocks cannot be verified yet.");
        d.Line("`oSeed: " + (f.seed > 0 ? "`w" + NameOf(f.seed) + "`` `o(" + std::to_string(AutomationState::SeedCount(f.seed)) + " in backpack)" : std::string("`4none selected")));
        d.Line("`oAuto-plant: " + OnOff(f.plant) + "   `oAuto-harvest: " + OnOff(f.harvest));
        d.Button("p_toggle", f.plant ? "`4Stop planting" : "`2Start planting");
        d.Button("h_toggle", f.harvest ? "`4Stop harvesting" : "`2Start harvesting");
        d.Small("`oWalk along your farm: empty tiles with a block below get planted, ripe trees in reach get harvested.");
        d.Spacer();

        std::vector<const Items*> seeds;
        for (const auto& [id, n] : Player.InventorySnapshot())
            if (id > 0 && static_cast<size_t>(id) < items.size() && items[id].type == 0x13 && n > 0) seeds.push_back(&items[id]);
        const std::string lq = Lower(Trim(query));
        if (!lq.empty()) seeds.erase(std::remove_if(seeds.begin(), seeds.end(), [&](const Items* i) { return Lower(i->raw_name).find(lq) == std::string::npos; }), seeds.end());
        d.Line("`wSeeds in your backpack" + std::string(lq.empty() ? "" : " matching `2" + Clean(query)));
        if (seeds.empty()) d.Small("`oNone.");
        for (size_t k = 0; k < seeds.size() && k < 40; ++k) d.IconButton("seed_" + std::to_string(seeds[k]->id), seeds[k]->raw_name, seeds[k]->id, seeds[k]->id == f.seed);
        if (!seeds.empty()) d.EndIcons();
        d.Input("p_query", "Filter seeds:", Clean(query), 30);
        d.Button("p_search", "Search");
        d.Spacer();
        d.Input("p_range", "Range (tiles, 1-4):", std::to_string(f.range), 2);
        d.Input("p_interval", "Delay between actions (ms, 100-2000):", std::to_string(f.intervalMs), 5);
        d.Button("p_save", "`wSave settings");
        d.End("gtp_plant", "Close", "");
        d.Send(CLIENT);
    }

    static inline void ShowSurg(ENetPeer* CLIENT) {
        auto& s = Automation.surg;
        Dialog d;
        d.Header("`wSurg Bot", Icon("Surgical Scalpel", 1260));
        d.Line("`oStatus: " + OnOff(s.on));
        d.Button("s_toggle", s.on ? "`4Turn off" : "`2Turn on");
        d.Spacer();
        d.Small("`oStart a surgery as usual. With the bot on, it picks each tool itself after a short delay (`w/settings``).");
        if (!s.lastAdvice.empty()) d.Line("`oLast suggestion: `w" + s.lastAdvice);
        d.Spacer();
        d.Input("s_delay", "Delay per step (ms, 0-5000, lower = faster):", std::to_string(s.delayMs), 5);
        d.Button("s_save", "`wSave");
        d.End("gtp_surg", "Close", "");
        d.Send(CLIENT);
    }

    /* ===================================================== name / title */
    static inline bool ValidName(const std::string& n) {
        if (n.empty() || n.size() > 18 || n.front() == ' ' || n.back() == ' ') return false;
        return std::all_of(n.begin(), n.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == ' ' || c == '_'; });
    }

    static inline void ApplyName(ENetPeer* CLIENT) {
        NameFx.Save();
        NameFx.Apply(CLIENT, Player.netID);
    }

    /* /name <name>: empty or "reset" goes back to the real name. */
    static inline void SetName(ENetPeer* CLIENT, const std::string& arg) {
        const std::string n = Trim(arg);
        if (n.empty()) { ShowTitle(CLIENT); return; }
        if (Lower(n) == "reset") {
            NameFx.Active();  /* loads the saved state before it is overwritten */
            NameFx.fakeName.clear();
            ApplyName(CLIENT);
            Notify(CLIENT, "Visual name reset - only you saw it anyway.");
            return;
        }
        if (!ValidName(n)) { Notify(CLIENT, "`4Name: 1-18 letters, digits, spaces or _."); return; }
        NameFx.Active();
        NameFx.fakeName = n;
        ApplyName(CLIENT);
        Notify(CLIENT, "Visual name: " + NameFx.Display() + " `o(only you see it).");
    }

    /* /title: like the game's own "Obtained Titles" window. Titles combine;
       nothing changes until Save. */
    static inline int& PendingTitle() { static int t = -1; return t; }

    static inline void ShowTitle(ENetPeer* CLIENT) {
        NameFx.Active();
        if (PendingTitle() < 0) PendingTitle() = NameFx.title;
        const int t = PendingTitle();
        Dialog d;
        d.t += "add_label_with_icon|big|`2Obtained Titles``|left|1794|\n";
        d.Spacer();
        for (const auto& ti : NameFxState::TITLES) {
            const bool on = (t & ti.flag) != 0;
            if (ti.flag == NameFxState::MASTER) d.Small("`oIcon (one at a time):");
            d.Button("tt_" + std::to_string(ti.flag), std::string(on ? "`2" : "`w") + ti.name + (on ? "  `2(on)" : ""));
        }
        d.Button("tt_clear", "Clear All Titles");
        d.Spacer();
        NameFxState preview = NameFx;
        preview.title = t;
        d.Small("`oPreview: " + preview.Display() + "   `o(only you see it)");
        d.End("gtp_title", "Cancel", "Save");
        d.Send(CLIENT);
    }

    /* ============================================================ warp */
    static inline bool ValidWorld(const std::string& w) {
        return !w.empty() && w.size() <= 24 &&
               std::all_of(w.begin(), w.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
    }

    /* The same requests the game sends when you leave a world and type a
       world name in the world menu. */
    static inline void Warp(ENetPeer* CLIENT, ENetPeer* SERVER, std::string world) {
        std::transform(world.begin(), world.end(), world.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        if (!ValidWorld(world)) { Notify(CLIENT, "Usage: /warp WORLDNAME  (letters and digits, up to 24)"); return; }
        if (!SERVER) { Notify(CLIENT, "Not connected."); return; }
        /* Rapid world hopping is one of the easiest patterns to flag. */
        static long long lastWarp = 0;
        const long long now = AutomationState::NowMs();
        if (now - lastWarp < 6000) { Notify(CLIENT, "`4Wait a few seconds between warps."); return; }
        lastWarp = now;

        Player.StopVend("");
        if (Player.autofarm.running) Player.StopFarm();

        const std::string quit = "action|quit_to_exit";
        const std::string join = "action|join_request\nname|" + world + "\ninvitedWorld|0";
        {
            std::lock_guard<std::recursive_mutex> lock(Network.peer_mutex);
            if (!Player.world.empty()) SendPacket(SERVER, Network.NET_MESSAGE_GAME_MESSAGE, quit.c_str(), quit.size());
            SendPacket(SERVER, Network.NET_MESSAGE_GAME_MESSAGE, join.c_str(), join.size());
        }
        Player.world.clear();
        Notify(CLIENT, "Warping to `w" + world + "``...");
    }

    /* ======================================================= vend finder */
    static inline std::string PriceText(int price) {
        if (price < 0) return "`9" + std::to_string(-price) + " per World Lock``";
        return "`9" + std::to_string(price) + (price == 1 ? " World Lock each``" : " World Locks each``");
    }

    static inline std::string Age(std::time_t when) {
        const long long s = static_cast<long long>(std::time(nullptr) - when);
        if (s < 3600) return std::to_string(std::max(0LL, s / 60)) + " min ago";
        if (s < 86400) return std::to_string(s / 3600) + " h ago";
        return std::to_string(s / 86400) + " days ago";
    }

    /* ======================================================== growscan */
    static inline void ShowGrowscan(ENetPeer* CLIENT, const std::string& tab, const std::string& query) {
        Dialog d;
        d.Header("`wGrowscan", Icon("Growscan 9000", 6016));
        if (WorldScan.world.empty() || WorldScan.width == 0) {
            d.Line("`4No world scanned yet. Enter a world (or re-enter this one) and try again.");
            d.End("gtp_growscan", "Close", "");
            d.Send(CLIENT);
            return;
        }
        const bool floating = tab == "floating";
        d.Line("`oWorld: `w" + WorldScan.world + "`` (" + std::to_string(WorldScan.width) + "x" + std::to_string(WorldScan.height) + ")");
        const size_t total = static_cast<size_t>(WorldScan.width) * WorldScan.height;
        if (!WorldScan.exact) {
            if (WorldScan.tilesRead >= total)
                d.Small("`o" + std::to_string(WorldScan.uncertain) + " special tile(s) were skipped over; counts are complete, "
                        "but blocks placed/broken now update only after re-entering.");
            else
                d.Small("`4Partial scan:`` `oread " + std::to_string(WorldScan.tilesRead) + " of " + std::to_string(total) +
                        " tiles. Counts may be a little low.");
        }
        d.Button("tab_blocks", floating ? "World Blocks" : "`2> World Blocks");
        d.Button("tab_floating", floating ? "`2> Floating Items" : "Floating Items");
        d.Spacer();

        std::map<int, int> counts = floating ? WorldScan.DropCount() : WorldScan.blockCount;
        const std::string lq = Lower(Trim(query));
        std::vector<std::pair<int, int>> rows;
        long long gems = 0;
        for (const auto& [item, n] : counts) {
            if (floating && item == 112) { gems += n; continue; }
            if (!lq.empty() && Lower(NameOf(item)).find(lq) == std::string::npos) continue;
            rows.push_back({ item, n });
        }
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });

        if (floating) d.LabelIcon("`wGems on the ground: `2" + std::to_string(gems), 112);
        if (rows.empty()) d.Line(lq.empty() ? "`oNothing here." : "`oNo match for `w" + Clean(query) + "``.");
        const size_t shown = std::min<size_t>(rows.size(), 150);
        for (size_t i = 0; i < shown; ++i)
            d.LabelIcon("`w" + NameOf(rows[i].first) + ": `2" + std::to_string(rows[i].second), rows[i].first);
        if (rows.size() > shown) d.Small("`o..." + std::to_string(rows.size() - shown) + " more - use the search.");

        d.Spacer();
        d.Embed("tab", floating ? "floating" : "blocks");
        d.Input("query", "Search:", Clean(query), 30);
        d.Button("search", "`wSearch");
        d.End("gtp_growscan", "Close", "");
        d.Send(CLIENT);
    }

    static inline void ShowVendFind(ENetPeer* CLIENT, const std::string& query) {
        Dialog d;
        d.Header("`2Vend Locator", Icon("Vending Machine", 2978));
        d.Line("`oIndexed `w" + std::to_string(VendDb.WorldCount()) + "`` worlds you visited. Found `w" +
               std::to_string(VendDb.VendCount()) + "`` vending machines in total.");
        d.Small("`oEvery world you enter is added automatically.");
        d.Spacer();

        const std::string q = Trim(query);
        std::vector<int> ids;
        std::string label = q;
        if (!q.empty() && !items.empty()) {
            const std::string lq = Lower(q);
            for (const Items& i : items) if (Lower(i.raw_name) == lq) ids.push_back(i.id);
            if (ids.empty()) {
                for (const Items& i : items) {
                    if (Lower(i.raw_name).find(lq) != std::string::npos) ids.push_back(i.id);
                    if (ids.size() >= 300) break;
                }
            }
        }

        std::vector<std::string> warpWorlds;
        if (q.empty()) {
            d.Line("`oType an item name below.");
        } else if (items.empty()) {
            d.Small("`4Item list not loaded yet - enter a world first.");
        } else if (ids.empty()) {
            d.Line("`4No item called `w" + Clean(q) + "``.");
        } else {
            const auto hits = VendDb.Find(ids, 60);
            if (hits.empty()) {
                d.Line("`4Not found`` `oin the worlds you visited.");
            } else {
                const auto& best = hits.front();
                d.Line("`2Cheapest:`` `w" + NameOf(best.item) + "  " + PriceText(best.price) + "  `win `2" + best.world +
                       "  `o(" + Age(best.when) + ")");
                d.Button("warp_" + best.world, "`2Warp to " + best.world);
                d.Spacer();
                d.Line("`wAll machines, cheapest first:");
                for (const auto& h : hits) {
                    d.LabelIcon("`w" + NameOf(h.item) + "  " + PriceText(h.price) + "  `win `2" + h.world + "  `o" + Age(h.when), h.item);
                    if (warpWorlds.size() < 12 && std::find(warpWorlds.begin(), warpWorlds.end(), h.world) == warpWorlds.end())
                        warpWorlds.push_back(h.world);
                }
            }
        }

        if (!warpWorlds.empty()) {
            d.Spacer();
            d.Small("`oWarp to:");
            for (const auto& w : warpWorlds) d.Button("warp_" + w, "`w" + w);
        }
        d.Spacer();
        d.Input("query", "Item name:", Clean(q), 30);
        d.Button("search", "`wSearch");
        d.End("gtp_vendfind", "Close", "");
        d.Send(CLIENT);
    }

    static inline void ShowVend(ENetPeer* CLIENT) {
        int amount;
        { std::lock_guard<std::mutex> lock(Player.vend.mtx); amount = Player.vend.buyCount; }

        Dialog d;
        d.Header("`wFast Vend", Icon("Vending Machine", 2978));
        d.Line("`wStatus: " + VendStatus());
        d.Spacer();
        d.Small("`oSet the amount and turn it on. Then wrench a vending machine: the proxy buys that amount right away, the machine's window does not open. One wrench = one purchase.");
        d.Small("`oYour own machines and empty ones open normally.");
        d.Spacer();
        d.Input("amount", "Amount to buy:", std::to_string(amount), 4);
        d.Spacer();
        if (Player.vend.armed) d.Button("vend_stop", "`4Turn off");
        else d.Button("vend_arm", "`2Turn on");
        d.Button("back", "Back");
        d.End("gtp_vend", "Close", "Save");
        d.Send(CLIENT);
    }

    static inline void ShowVisual(ENetPeer* CLIENT, const std::string& query = "") {
        Dialog d;
        d.Header("`wVisual Clothes", Icon("Top Hat", 48));
        d.Small("`oWear any item. `4Only you`` can see it - the server and other players see your real clothes.");
        d.Spacer();

        bool any = false;
        for (int slot = 0; slot < PlayerState::Visual::SLOTS; ++slot) {
            const int id = Player.visual.overrides[slot];
            if (id <= 0) continue;
            any = true;
            d.LabelIcon("`w" + std::string(PlayerState::SlotName(slot)) + ": `o" + NameOf(id), id);
            d.Button("uq_" + std::to_string(slot), "Remove " + std::string(PlayerState::SlotName(slot)));
        }
        if (!any) d.Line("`oNothing worn yet.");
        else d.Button("uq_all", "`4Remove all");
        d.Spacer();

        /* Punch effect: the server never sends one for items it does not see. */
        if (any) {
            const int effect = Player.VisualEffect();
            const int last = Player.visual.lastEquipped;
            std::string line = "`wPunch effect: ";
            if (Player.visual.manualEffect >= 0) line += "`9#" + std::to_string(effect) + " (testing - punch to see it)";
            else if (effect > 0) line += "`2#" + std::to_string(effect);
            else line += "`ounknown / none";
            d.Line(line);
            if (last > 0) {
                const int k = PunchFx.EffectFor(last);
                d.Small("`o" + NameOf(last) + ": " + (k > 0 ? "effect `w#" + std::to_string(k) + "``" : k == 0 ? "no effect" : "effect not learned yet") +
                        ". Effects are learned automatically from players around you (" + std::to_string(PunchFx.KnownCount()) +
                        " known). Or try them here and save the right one.");
            }
            d.Button("fx_prev", "< Previous effect");
            d.Button("fx_next", "Next effect >");
            if (Player.visual.manualEffect >= 0) {
                if (last > 0) d.Button("fx_save", "`2Save #" + std::to_string(Player.visual.manualEffect) + " for " + NameOf(last));
                d.Button("fx_auto", "Automatic");
            }
            d.Spacer();
        }

        /* Saved sets (outfits.txt next to the exe). */
        {
            const auto sets = LoadOutfits();
            d.Line("`wSaved sets");
            if (sets.empty()) d.Small("`oNone yet. Wear some items, type a name and press Save.");
            for (size_t i = 0; i < sets.size(); ++i) {
                std::string what;
                for (int id : sets[i].second) { if (!what.empty()) what += ", "; what += NameOf(id); }
                d.LabelIcon("`w" + sets[i].first + " `o(" + std::to_string(sets[i].second.size()) + " items)", sets[i].second.front());
                d.Small("`o" + what);
                const std::string n = std::to_string(i);
                d.Button("os_wear_" + n, "`2Wear");
                if (any) d.Button("os_upd_" + n, "Update with what I wear");
                d.Button("os_del_" + n, "`4Delete");
            }
            if (any) {
                d.Input("setname", "Set name:", "", 20);
                d.Button("os_save", "`2Save what I wear as a set");
            }
            d.Spacer();
        }

        d.Input("query", "Search item (name or id):", Clean(query), 30);
        d.Button("search", "`wSearch");

        if (items.empty()) {
            d.Small("`4Item list not loaded yet - enter a world first.");
        } else if (!Trim(query).empty()) {
            const auto hits = Search(query, 40);
            d.Spacer();
            if (hits.empty()) d.Small("`oNo wearable item matches `w" + Clean(query) + "``.");
            else {
                d.Small("`o" + std::to_string(hits.size()) + (hits.size() >= 40 ? "+" : "") + " result(s) - click one to wear it:");
                for (const Items* i : hits) {
                    const bool worn = Player.visual.overrides[SlotOf(*i)] == i->id;
                    d.IconButton("eq_" + std::to_string(i->id), i->raw_name, i->id, worn);
                }
                d.EndIcons();
            }
        }
        d.Spacer();
        d.Embed("lastquery", Clean(query));
        d.Button("back", "Back");
        d.End("gtp_visual", "Close", "");
        d.Send(CLIENT);
    }

    /* ======================================================= dialog_return */
    /* Returns true when the dialog belongs to the proxy (then it must not be
       forwarded to the server). */
    static inline bool HandleReturn(const std::string& text, ENetPeer* CLIENT, ENetPeer* SERVER) {
        const auto f = Fields(text);
        const std::string name = Get(f, "dialog_name");
        if (name.rfind("gtp_", 0) != 0) return false;

        const std::string button = Get(f, "buttonClicked");

        if (button == "gtp_banner") {  /* the banner advertises the Discord server */
            /* through explorer, so the browser does not inherit the proxy's admin rights */
            ShellExecuteW(nullptr, L"open", L"explorer.exe", kDiscordUrl, nullptr, SW_SHOWNORMAL);
            Notify(CLIENT, "Opening `2discord.gg/pc5muVbG6c`` in your browser...");
            return true;
        }
        if (button == "back" || button == "refresh") { ShowMain(CLIENT); return true; }

        if (name == "gtp_main") {
            if (button == "open_farm") ShowFarm(CLIENT);
            else if (button == "open_vend") ShowVend(CLIENT);
            else if (button == "open_visual") ShowVisual(CLIENT);
            else if (button == "open_vendfind") ShowVendFind(CLIENT, "");
            else if (button == "open_title") ShowTitle(CLIENT);
            else if (button == "open_growscan") ShowGrowscan(CLIENT, "blocks", "");
            else if (button == "open_auto") ShowAuto(CLIENT);
            return true;
        }

        if (name == "gtp_farm") {
            if (f.count("dual")) Farm.DUAL_BLOCKS = Get(f, "dual") == "1";
            if (f.count("anim")) Farm.SHOW_ANIMATIONS = Get(f, "anim") == "1";
            const std::string query = f.count("query") ? Get(f, "query") : Get(f, "lastquery");

            if (button.rfind("pick_", 0) == 0) {
                const std::string id = button.substr(5);
                const Items* item = AllDigits(id) && id.size() <= 6 ? ById(std::stoi(id)) : nullptr;
                if (item && Farmable(*item)) {
                    Player.autofarm.selectedId = item->id;
                    Notify(CLIENT, "Auto-farm block: `w" + item->raw_name + "``. Type /farm to start.");
                }
                ShowFarm(CLIENT, query);
            } else if (button == "search") {
                ShowFarm(CLIENT, query);
            } else if (button == "farm_toggle") {
                ToggleFarm(CLIENT, SERVER);
            }
            return true;
        }

        if (name == "gtp_settings") {
            if (button != "s_save") return true;
            auto box = [&](const char* k, bool& v) { if (f.count(k)) v = Get(f, k) == "1"; };
            Automation.collect.range = ClampInt(Get(f, "s_crange"), 1, 10, Automation.collect.range);
            Automation.collect.intervalMs = ClampInt(Get(f, "s_cdelay"), 100, 2000, Automation.collect.intervalMs);
            box("s_cown", Automation.collect.skipOwn);
            Automation.farm.range = ClampInt(Get(f, "s_prange"), 1, 4, Automation.farm.range);
            Automation.farm.intervalMs = ClampInt(Get(f, "s_pdelay"), 100, 2000, Automation.farm.intervalMs);
            Automation.surg.delayMs = ClampInt(Get(f, "s_sdelay"), 0, 5000, Automation.surg.delayMs);
            box("s_gmod", Automation.guardMods);
            box("s_gwarn", Automation.guardWarnings);
            if (f.count("s_warp")) SetProxyWarp(Get(f, "s_warp") == "1");
            Notify(CLIENT, Theme::OK + std::string("Settings saved."));
            return true;
        }

        if (name == "gtp_auto") {
            if (!Get(f, "a_guardmods").empty()) Automation.guardMods = Get(f, "a_guardmods") == "1";
            if (!Get(f, "a_guardwarn").empty()) Automation.guardWarnings = Get(f, "a_guardwarn") == "1";
            if (button == "a_stopall") Automation.StopAll(CLIENT, "Stopped by you");
            else if (button == "a_save") Notify(CLIENT, "Safety settings saved.");
            else if (button == "a_drop") { ToggleDrop(CLIENT); ShowAuto(CLIENT); }
            else if (button == "a_trash") { ToggleTrash(CLIENT); ShowAuto(CLIENT); }
            else if (button == "open_collect") ShowCollect(CLIENT);
            else if (button == "open_plant") ShowPlant(CLIENT);
            else if (button == "open_surg") ShowSurg(CLIENT);
            return true;
        }

        if (name == "gtp_collect") {
            auto& c = Automation.collect;
            c.range = ClampInt(Get(f, "c_range"), 1, 10, c.range);
            c.intervalMs = ClampInt(Get(f, "c_interval"), 100, 2000, c.intervalMs);
            if (!Get(f, "c_skipown").empty()) c.skipOwn = Get(f, "c_skipown") == "1";
            if (button == "c_toggle") ToggleCollect(CLIENT);
            else if (button == "c_mode0") c.mode = 0;
            else if (button == "c_mode1") c.mode = 1;
            else if (button == "c_mode2") { if (c.item > 0) c.mode = 2; else Notify(CLIENT, "Search and pick an item first."); }
            else if (button.rfind("c_item_", 0) == 0 && AllDigits(button.substr(7)) && button.size() < 14) { c.item = std::stoi(button.substr(7)); c.mode = 2; }
            else if (button == "c_save") Notify(CLIENT, "Auto-collect settings saved.");
            if (button == "c_search") ShowCollect(CLIENT, Get(f, "c_query"));
            else if (button != "c_save") ShowCollect(CLIENT);
            return true;
        }

        if (name == "gtp_plant") {
            auto& fm = Automation.farm;
            fm.range = ClampInt(Get(f, "p_range"), 1, 4, fm.range);
            fm.intervalMs = ClampInt(Get(f, "p_interval"), 100, 2000, fm.intervalMs);
            if (button == "p_toggle") {
                if (!fm.plant && fm.seed <= 0) Notify(CLIENT, "Pick a seed first.");
                else {
                    fm.plant = !fm.plant;
                    Notify(CLIENT, "Auto-plant " + OnOff(fm.plant) + (fm.plant && !WorldScan.reliable ? " `4- map not reliable here, re-enter the world." : ""));
                }
            }
            else if (button == "h_toggle") ToggleHarvest(CLIENT);
            else if (button.rfind("seed_", 0) == 0 && AllDigits(button.substr(5)) && button.size() < 12) fm.seed = std::stoi(button.substr(5));
            else if (button == "p_save") { Notify(CLIENT, "Plant & harvest settings saved."); return true; }
            ShowPlant(CLIENT, button == "p_search" ? Get(f, "p_query") : "");
            return true;
        }

        if (name == "gtp_surg") {
            auto& s = Automation.surg;
            s.delayMs = ClampInt(Get(f, "s_delay"), 0, 5000, s.delayMs);
            if (button == "s_toggle") {
                s.on = !s.on;
                Notify(CLIENT, "Surg bot " + OnOff(s.on) + (s.on ? " `o- start or continue a surgery." : ""));
            }
            if (button != "s_save") ShowSurg(CLIENT); else Notify(CLIENT, "Surg bot settings saved.");
            return true;
        }

        if (name == "gtp_title") {
            if (PendingTitle() < 0) PendingTitle() = NameFx.title;
            if (button.rfind("tt_", 0) == 0) {
                const std::string n = button.substr(3);
                if (n == "clear") PendingTitle() = NameFxState::NONE;
                else if (AllDigits(n) && n.size() <= 5) {
                    const int flag = std::stoi(n) & NameFxState::ALL;
                    /* one icon at a time: picking an icon title drops the other icons */
                    if ((flag & NameFxState::ICON_TITLES) && !(PendingTitle() & flag)) PendingTitle() &= ~NameFxState::ICON_TITLES;
                    PendingTitle() ^= flag;
                }
                ShowTitle(CLIENT);
                return true;
            }
            if (button.empty() || button == "Save" || button == "save") {   /* the Save button */
                NameFx.title = PendingTitle();
                PendingTitle() = -1;
                ApplyName(CLIENT);
                Notify(CLIENT, "Titles saved: " + NameFx.Display() + " `o(only you see it)");
            } else PendingTitle() = -1;  /* Cancel */
            return true;
        }

        if (name == "gtp_growscan") {
            if (button == "tab_blocks") ShowGrowscan(CLIENT, "blocks", "");
            else if (button == "tab_floating") ShowGrowscan(CLIENT, "floating", "");
            else if (button == "search") ShowGrowscan(CLIENT, Get(f, "tab"), Get(f, "query"));
            return true;
        }

        if (name == "gtp_vendfind") {
            if (button.rfind("warp_", 0) == 0) Warp(CLIENT, SERVER, button.substr(5));
            else if (button == "search") ShowVendFind(CLIENT, Get(f, "query"));
            return true;
        }

        if (name == "gtp_vend") {
            const std::string err = SaveVendSettings(f);
            if (!err.empty()) {
                Notify(CLIENT, err);
                ShowVend(CLIENT);
                return true;
            }
            if (button == "vend_arm" || button == "vend_stop") {
                int amount;
                { std::lock_guard<std::mutex> lock(Player.vend.mtx); amount = Player.vend.buyCount; }
                Player.ToggleFastVend(amount, CLIENT);
                ShowVend(CLIENT);
            }
            return true;
        }

        if (name == "gtp_visual") {
            const std::string query = f.count("query") ? Get(f, "query") : Get(f, "lastquery");

            if (button.rfind("eq_", 0) == 0) {
                const std::string id = button.substr(3);
                const Items* item = AllDigits(id) && id.size() <= 6 ? ById(std::stoi(id)) : nullptr;
                if (item && Wearable(*item)) Wear(CLIENT, *item, false);
            } else if (button == "uq_all") {
                Player.visual.overrides.fill(0);
                Player.RefreshVisualClothing(CLIENT);
            } else if (button.rfind("uq_", 0) == 0) {
                const std::string slot = button.substr(3);
                if (AllDigits(slot) && slot.size() <= 2 && std::stoi(slot) < PlayerState::Visual::SLOTS) {
                    Player.visual.overrides[std::stoi(slot)] = 0;
                    Player.RefreshVisualClothing(CLIENT);
                }
            } else if (button == "fx_prev" || button == "fx_next") {
                int e = Player.visual.manualEffect >= 0 ? Player.visual.manualEffect : std::max(0, Player.VisualEffect());
                e = button == "fx_next" ? (e + 1) % 256 : (e + 255) % 256;
                Player.visual.manualEffect = e;
                Player.RefreshVisualClothing(CLIENT);
            } else if (button == "fx_auto") {
                Player.visual.manualEffect = -1;
                Player.RefreshVisualClothing(CLIENT);
            } else if (button == "fx_save") {
                if (Player.visual.lastEquipped > 0 && Player.visual.manualEffect >= 0) {
                    PunchFx.Set(Player.visual.lastEquipped, Player.visual.manualEffect, "saved by hand");
                    Notify(CLIENT, "Saved: `w" + NameOf(Player.visual.lastEquipped) + "`` punches with effect #" + std::to_string(Player.visual.manualEffect) + ".");
                    Player.visual.manualEffect = -1;
                    Player.RefreshVisualClothing(CLIENT);
                }
            } else if (button == "os_save") {
                const std::string err = SaveOutfit(Get(f, "setname"));
                Notify(CLIENT, err.empty() ? "Set `w" + OutfitName(Get(f, "setname")) + "`` saved." : "`4" + err);
            } else if (button.rfind("os_wear_", 0) == 0 || button.rfind("os_del_", 0) == 0 || button.rfind("os_upd_", 0) == 0) {
                const char kind = button[3];  /* w, d, u */
                const std::string n = button.substr(kind == 'w' ? 8 : 7);
                auto sets = LoadOutfits();
                if (AllDigits(n) && n.size() <= 3 && static_cast<size_t>(std::stoi(n)) < sets.size()) {
                    const size_t i = static_cast<size_t>(std::stoi(n));
                    if (kind == 'w') WearOutfit(CLIENT, sets[i]);
                    else if (kind == 'u') {
                        const std::string err = SaveOutfit(sets[i].first);
                        Notify(CLIENT, err.empty() ? "Set `w" + sets[i].first + "`` updated." : "`4" + err);
                    } else {
                        Notify(CLIENT, "Set `w" + sets[i].first + "`` deleted.");
                        sets.erase(sets.begin() + static_cast<long>(i));
                        StoreOutfits(sets);
                    }
                }
            } else if (button != "search") {
                return true;  /* closed */
            }
            ShowVisual(CLIENT, query);
            return true;
        }

        return true;
    }

    /* Wear an item visually; used by the menu, /clothes and the saved sets. */
    static inline void Wear(ENetPeer* CLIENT, const Items& item, bool verbose) {
        if (!Wearable(item)) return;
        Player.visual.overrides[SlotOf(item)] = item.id;
        Player.visual.lastEquipped = item.id;
        Player.visual.manualEffect = -1;
        const bool shown = Player.RefreshVisualClothing(CLIENT);
        if (verbose || !shown) {
            Notify(CLIENT, shown
                ? "Wearing `w" + item.raw_name + "`` (" + PlayerState::SlotName(SlotOf(item)) + ") - only you can see it."
                : "Saved `w" + item.raw_name + "``; it appears when you enter a world.");
        }
    }

    /* ---- saved /clothes sets: outfits.txt next to the exe, one per line
       "name|id,id,...". */
    using Outfit = std::pair<std::string, std::vector<int>>;

    static inline std::string OutfitName(const std::string& raw) {
        std::string n;
        for (char c : Clean(raw))
            if (std::isalnum(static_cast<unsigned char>(c)) || c == ' ' || c == '-' || c == '_') n += c;
        n = Trim(n);
        if (n.size() > 20) n.resize(20);
        return n;
    }

    static inline std::vector<Outfit> LoadOutfits() {
        std::vector<Outfit> out;
        std::ifstream in(HereFile(L"outfits.txt"));
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t bar = line.find('|');
            if (bar == std::string::npos || line[0] == '#') continue;
            Outfit o{ OutfitName(line.substr(0, bar)), {} };
            std::string num;
            for (char c : line.substr(bar + 1) + ",") {
                if (std::isdigit(static_cast<unsigned char>(c))) { if (num.size() < 7) num += c; }
                else { if (!num.empty()) o.second.push_back(std::stoi(num)); num.clear(); }
            }
            if (!o.first.empty() && !o.second.empty()) out.push_back(std::move(o));
        }
        return out;
    }

    static inline void StoreOutfits(const std::vector<Outfit>& sets) {
        std::ofstream out(HereFile(L"outfits.txt"), std::ios::trunc);
        out << "# saved /clothes sets: name|item ids\n";
        for (const auto& [name, ids] : sets) {
            out << name << '|';
            for (size_t i = 0; i < ids.size(); ++i) out << (i ? "," : "") << ids[i];
            out << '\n';
        }
    }

    /* Empty on success, otherwise the reason. Saving under an existing name
       replaces that set. */
    static inline std::string SaveOutfit(const std::string& raw) {
        const std::string name = OutfitName(raw);
        if (name.empty()) return "Type a name for the set (letters, digits, space, - or _).";
        std::vector<int> ids;
        for (int id : Player.visual.overrides) if (id > 0) ids.push_back(id);
        if (ids.empty()) return "You are not wearing any /clothes item.";
        auto sets = LoadOutfits();
        auto it = std::find_if(sets.begin(), sets.end(), [&](const Outfit& o) { return Lower(o.first) == Lower(name); });
        if (it != sets.end()) it->second = ids;
        else if (sets.size() >= 30) return "30 sets is the limit - delete one first.";
        else sets.push_back({ name, ids });
        StoreOutfits(sets);
        return {};
    }

    /* Replaces what is worn with the set. */
    static inline void WearOutfit(ENetPeer* CLIENT, const Outfit& set) {
        Player.visual.overrides.fill(0);
        int n = 0;
        for (int id : set.second)
            if (const Items* item = ById(id); item && Wearable(*item)) { Wear(CLIENT, *item, false); ++n; }
        Player.RefreshVisualClothing(CLIENT);
        Notify(CLIENT, n ? "Wearing set `w" + set.first + "`` (" + std::to_string(n) + " items) - only you can see it."
                         : "`4Set " + set.first + " could not be worn - the item list is not loaded yet, enter a world first.");
    }

    /* /outfit <name>: wear a saved set; no name opens the window. */
    static inline void OutfitCommand(ENetPeer* CLIENT, const std::string& arg) {
        const std::string name = OutfitName(arg);
        if (name.empty()) { ShowVisual(CLIENT); return; }
        for (const auto& o : LoadOutfits())
            if (Lower(o.first) == Lower(name)) { WearOutfit(CLIENT, o); return; }
        Notify(CLIENT, "`4No saved set called " + name + "``. Type /outfit to see your sets.");
    }

    static inline void UnFreeze(ENetPeer* CLIENT) {
        GamePacket<OnSetFreezeState> p;
        p.seconds = 0;
        SendGamePacket(CLIENT, p, Player.netID);
    }

private:
    /* ===================================================== status strings */
    static inline std::string FarmStatus() {
        if (!Player.autofarm.running) return "`4OFF";
        return "`2ON `o(" + NameOf(Player.autofarm.id) + (Player.autofarm.dual ? ", two blocks)" : ", one block)");
    }

    static inline std::string VendStatus() {
        if (!Player.vend.armed) return "`4OFF";
        int amount;
        { std::lock_guard<std::mutex> lock(Player.vend.mtx); amount = Player.vend.buyCount; }
        return "`2ON `o(wrench a machine to buy " + std::to_string(amount) + ", " + std::to_string(Player.vend.bought.load()) + " bought)";
    }

    static inline std::string VisualStatus() {
        int n = 0;
        for (int o : Player.visual.overrides) n += o > 0;
        return n ? "`2" + std::to_string(n) + " item(s)" : "`ooff";
    }

    static inline std::string SaveVendSettings(const std::unordered_map<std::string, std::string>& f) {
        auto num = [&](const char* key, int lo, int hi, int& out) -> bool {
            if (!f.count(key)) return true;
            const std::string v = Trim(f.at(key));
            if (!AllDigits(v) || v.size() > 5) return false;
            const int n = std::stoi(v);
            if (n < lo || n > hi) return false;
            out = n;
            return true;
        };

        std::lock_guard<std::mutex> lock(Player.vend.mtx);
        int amount = Player.vend.buyCount, unused = 0;
        if (!num("amount", 1, 9999, amount)) return "Amount must be 1-9999.";
        (void)unused;
        Player.vend.buyCount = amount;
        return {};
    }

    /* "key|value" lines of a dialog_return. */
    static inline std::unordered_map<std::string, std::string> Fields(const std::string& text) {
        std::unordered_map<std::string, std::string> out;
        size_t pos = 0;
        while (pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos) end = text.size();
            const std::string line = text.substr(pos, end - pos);
            const size_t bar = line.find('|');
            if (bar != std::string::npos) {
                std::string value = line.substr(bar + 1);
                if (!value.empty() && value.back() == '|') value.pop_back();
                out.emplace(line.substr(0, bar), value);
            }
            pos = end + 1;
        }
        return out;
    }

    static inline std::string Get(const std::unordered_map<std::string, std::string>& f, const std::string& key) {
        auto it = f.find(key);
        return it == f.end() ? std::string() : it->second;
    }

    /* =============================================== dialog text builder */
    struct Dialog {
        /* The proxy's theme, like the banner: dark green window, yellow frame. */
        std::string t = "set_default_color|`o\nset_bg_color|14,40,22,235|\nset_border_color|255,214,10,255|\n";

        /* Same look everywhere: olive title (the logo's colour), a thin gap. */
        void Header(std::string title, int icon) {
            if (title.rfind("`w", 0) == 0 || title.rfind("`2", 0) == 0) title = title.substr(2);
            if (title.empty() || title[0] != '`') title = Theme::TITLE + title;
            t += "add_label_with_icon|big|" + title + "``|left|" + std::to_string(icon) + "|\n";
            t += "add_spacer|small|\n";
        }
        void Section(const std::string& text) { t += "add_textbox|" + std::string(Theme::SECTION) + text + "``|left|\n"; }
        /* the banner, then a gap before the window's title */
        void Banner() { t += std::string("add_image_button|gtp_banner|interface/large/") + kBannerName + ".rttex|bannerlayout|||\nadd_spacer|big|\n"; }
        void LabelIcon(const std::string& text, int icon) { t += "add_label_with_icon|small|" + text + "``|left|" + std::to_string(icon) + "|\n"; }
        void Line(const std::string& text) { t += "add_textbox|" + text + "``|left|\n"; }
        void Small(const std::string& text) { t += "add_smalltext|" + text + "``|left|\n"; }
        void Spacer() { t += "add_spacer|small|\n"; }
        void Button(const std::string& id, const std::string& label) { t += "add_button|" + id + "|" + label + "``|noflags|0|0|\n"; }
        void IconButton(const std::string& id, const std::string& label, int icon, bool selected = false) {
            t += "add_button_with_icon|" + id + "|" + label + "|" + (selected ? "staticBlueFrame" : "noflags") + "|" + std::to_string(icon) + "||\n";
        }
        void EndIcons() { t += "add_button_with_icon||END_LIST|noflags|0||\n"; }
        void Checkbox(const std::string& id, const std::string& label, bool on) { t += "add_checkbox|" + id + "|" + label + "|" + (on ? "1" : "0") + "|\n"; }
        void Input(const std::string& id, const std::string& label, const std::string& value, int max) {
            t += "add_text_input|" + id + "|" + label + "|" + value + "|" + std::to_string(max) + "|\n";
        }
        void Embed(const std::string& key, const std::string& value) { t += "embed_data|" + key + "|" + value + "\n"; }
        void End(const std::string& name, const std::string& cancel, const std::string& ok) {
            t += "add_quick_exit|\nend_dialog|" + name + "|" + cancel + "|" + ok + "|\n";
        }
        void Send(ENetPeer* CLIENT) const {
            GamePacket<OnDialogRequest> p;
            p.text = t;
            SendGamePacket(CLIENT, p);
        }
    };
};
