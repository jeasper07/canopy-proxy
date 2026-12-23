#pragma once

/* Visual name and title (/name, /title) - self-visible only.

   The server tells the game our name in the local OnSpawn ("name|`wFoo``")
   and later in OnNameChanged (netID in the tank header). The proxy keeps the
   real name, and every time the server shows it to us it is swapped for the
   chosen name + title before the game sees it. Other players see nothing:
   nothing is ever sent to the server.

   Titles can be combined, drawn the way the game draws them:
     Doctor      red "Dr." in front of the name
     Legendary   "Name of Legend" (purple) + Legendary Orb icon
     Max Level   blue name: "|maxLevel" in OnCountryState
     Master, Grow4Good, Mentor: the icon next to the name. The server sends
       it as titleIcon JSON in OnSpawn / OnNameChanged, an item sprite:
       {"TitleTexture":"game/tiles_page7.rttex","TitleTextureCoordinates":"8,6"}
       (seen live: that is the Party Popper = Party Animal title). The game
       shows one icon; with several, the first in the list wins.
   The choice is saved to visual_name.txt next to the exe.
   Network thread only (commands and server packets both run there). */

#include "../Main/DataDir.hpp"
#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include "../Items/Items.hpp"

#include "../Packets/Packets.hpp"

class NameFxState {
public:
    /* Title flags. Name/colour titles combine; icon titles are one at a time
       (the game shows one icon). Formats copied from what the live server
       sends for real players (recorded): a doctor with Max Level got
         name|`4Dr.Player``
         country|us|showGuild|maxLevel|doctor
         titleIcon|{"BlendMode":"NORMAL","EnableSmoothing":false,"IsLegendary":false,
                    "PlayerWorldID":195,"RenderScale":1.0,"RenderType":0,
                    "TitleIconID":15856, "WrenchCustomization":{...}}
       TitleIconID is a title item from items.dat (15856 = Royal Winter Title). */
    enum Title : int {
        NONE = 0, DOCTOR = 1, LEGEND = 2, MAXLEVEL = 4, MASTER = 8, G4G = 16, MENTOR = 32,
        PARTY = 64, ROYAL_WINTER = 128, AWARD = 256, IMMORTAL = 512, THANKSGIVING = 1024,
        GROTM_GOLD = 2048, GROTM_SILVER = 4096, GROTM_BRONZE = 8192, ALL = 16383
    };

    struct TitleInfo { int flag; const char* name; int iconItem; };
    static constexpr TitleInfo TITLES[] = {
        { MAXLEVEL,     "Max Level", 0 },
        { LEGEND,       "Legendary Title", 0 },
        { DOCTOR,       "Doctor", 0 },
        { MASTER,       "Master", 9436 },              /* not seen live yet: medal sprite */
        { G4G,          "Grow4Good", 11816 },          /* Grow4Good Title */
        { MENTOR,       "Mentor", 9472 },              /* Dumb Mentor Title */
        { PARTY,        "Party Animal", 14186 },
        { ROYAL_WINTER, "Royal Winter", 15856 },
        { AWARD,        "Award-Winning", 15114 },
        { IMMORTAL,     "Immortal", 16430 },
        { THANKSGIVING, "Thanksgiving", 16440 },
        { GROTM_GOLD,   "Gold Grow Royal of the Month", 14408 },
        { GROTM_SILVER, "Silver Grow Royal of the Month", 14410 },
        { GROTM_BRONZE, "Bronze Grow Royal of the Month", 14412 },
    };
    static constexpr int ICON_TITLES = MASTER | G4G | MENTOR | PARTY | ROYAL_WINTER | AWARD | IMMORTAL | THANKSGIVING |
                                       GROTM_GOLD | GROTM_SILVER | GROTM_BRONZE;

    std::string fakeName;   /* "" = keep the real name */
    int title = NONE;       /* Title flags */
    std::string realName;   /* as the server last sent it, with colour codes */
    std::string realIcon;   /* last titleIcon JSON the server sent for us */
    std::string lastCountry; /* last OnCountryState text for us, untouched */

    bool Active() { Load(); return !fakeName.empty() || title != NONE; }
    bool Has(int flag) const { return (title & flag) != 0; }

    /* Plain name without colour codes. */
    static std::string Plain(const std::string& s) {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '`') { ++i; continue; }
            out += s[i];
        }
        return out;
    }

    /* What the game should show for us. */
    std::string Display() {
        Load();
        std::string base = fakeName.empty() ? Plain(realName) : fakeName;
        /* Real names may already carry a title (e.g. a real doctor). */
        if (Has(DOCTOR) && base.rfind("Dr.", 0) == 0) base = base.substr(3);
        if (Has(LEGEND)) {
            const std::string suffix = " of Legend";
            if (base.size() > suffix.size() && base.compare(base.size() - suffix.size(), suffix.size(), suffix) == 0)
                base.resize(base.size() - suffix.size());
        }
        while (!base.empty() && base.front() == ' ') base.erase(base.begin());

        std::string color = "`w";
        if (fakeName.empty() && realName.size() >= 2 && realName[0] == '`') color = realName.substr(0, 2);
        if (Has(LEGEND)) color = "`9";
        if (Has(MAXLEVEL)) color = "`1";

        /* A real doctor's name comes exactly like this from the server; the
           game itself draws the doctor look from the "|doctor" flag. */
        if (Has(DOCTOR)) color = "`4";
        std::string name = color + (Has(DOCTOR) ? "Dr." : "") + base;
        if (Has(LEGEND)) name += " of Legend";
        return name + "``";
    }

    /* The icon item for the chosen titles (0 = none). */
    int IconItem() const {
        for (const auto& t : TITLES) if (t.iconItem && Has(t.flag)) return t.iconItem;
        return 0;
    }

    /* titleIcon JSON in the server's own format, keeping the real wrench part. */
    std::string IconJson(const std::string& real, int netID) const {
        const int id = IconItem();
        if (id <= 0) return real.empty() ? "{\"PlayerWorldID\":" + std::to_string(netID) + "}" : real;
        std::string wrench = "\"WrenchCustomization\":{\"WrenchForegroundCanRotate\":false,\"WrenchForegroundID\":-1,\"WrenchIconID\":-1}";
        const size_t w = real.find("\"WrenchCustomization\":{");
        if (w != std::string::npos) {
            const size_t e = real.find('}', w);
            if (e != std::string::npos) wrench = real.substr(w, e + 1 - w);
        }
        if (id == 9436) {   /* Master: sprite form (no title item known) */
            const Items* it = static_cast<size_t>(id) < items.size() ? &items[id] : nullptr;
            if (it && !it->texture.empty())
                return "{\"PlayerWorldID\":" + std::to_string(netID) + ",\"TitleTexture\":\"game/" + it->texture +
                       "\",\"TitleTextureCoordinates\":\"" + std::to_string(it->texX) + "," + std::to_string(it->texY) + "\"," + wrench + "}";
        }
        return "{\"BlendMode\":\"NORMAL\",\"EnableSmoothing\":false,\"IsLegendary\":false,\"PlayerWorldID\":" + std::to_string(netID) +
               ",\"RenderScale\":1.0,\"RenderType\":0,\"TitleIconID\":" + std::to_string(id) + "," + wrench + "}";
    }

    /* Local OnSpawn: remember the real name, rewrite the name| line.
       Returns true if the text was changed. */
    bool RewriteSpawn(std::string& spawn) {
        const size_t at = spawn.find("\nname|");
        if (at == std::string::npos) return false;
        const size_t start = at + 6;
        const size_t end = spawn.find('\n', start);
        realName = spawn.substr(start, end == std::string::npos ? std::string::npos : end - start);
        const size_t ic = spawn.find("\ntitleIcon|");
        if (ic != std::string::npos) {
            const size_t a = ic + 11, e = spawn.find('\n', a);
            realIcon = spawn.substr(a, e == std::string::npos ? std::string::npos : e - a);
        }
        const size_t co = spawn.find("\ncountry|");
        if (co != std::string::npos) {
            const size_t a = co + 9, e = spawn.find('\n', a);
            lastCountry = spawn.substr(a, e == std::string::npos ? std::string::npos : e - a);
        }
        if (!Active()) return false;
        spawn.replace(start, (end == std::string::npos ? spawn.size() : end) - start, Display());
        const size_t co2 = spawn.find("\ncountry|");
        if (co2 != std::string::npos) {
            const size_t a = co2 + 9, e = spawn.find('\n', a);
            spawn.replace(a, (e == std::string::npos ? spawn.size() : e) - a, CountryText(lastCountry));
        }
        if (IconItem()) {
            int netID = -1;
            const size_t n = spawn.find("netID|");
            if (n != std::string::npos) netID = std::atoi(spawn.c_str() + n + 6);
            const size_t ic2 = spawn.find("\ntitleIcon|");
            if (ic2 != std::string::npos) {
                const size_t a = ic2 + 11, e = spawn.find('\n', a);
                spawn.replace(a, (e == std::string::npos ? spawn.size() : e) - a, IconJson(realIcon, netID));
            } else {
                spawn += (spawn.empty() || spawn.back() == '\n' ? "" : "\n") + std::string("titleIcon|") + IconJson("", netID) + "\n";
            }
        }
        return true;
    }

    /* Country state: add/remove the max-level flag. Returns true if changed. */
    std::string CountryText(const std::string& real) {
        std::string text = real;
        auto add = [&](const char* flag) { if (text.find(flag) == std::string::npos) text += flag; };
        if (Has(MAXLEVEL)) add("|maxLevel");
        if (Has(DOCTOR)) add("|doctor");
        return text;
    }

    /* Send the current look to our own game. */
    void Apply(ENetPeer* CLIENT, int netID) {
        if (!CLIENT || netID < 0 || (realName.empty() && fakeName.empty())) return;
        {
            GamePacketBuilder p(0, netID);
            p.Insert(std::string("OnNameChanged")).Insert(Active() ? Display() : realName)
             .Insert(Active() ? IconJson(realIcon, netID) : (realIcon.empty() ? "{\"PlayerWorldID\":" + std::to_string(netID) + "}" : realIcon));
            p.CreatePacket(CLIENT);
        }
        if (!lastCountry.empty()) {
            GamePacketBuilder p(0, netID);
            p.Insert(std::string("OnCountryState")).Insert(CountryText(lastCountry));
            p.CreatePacket(CLIENT);
        }
    }

    void Save() {
        std::ofstream out(File(), std::ios::trunc);
        if (!out) return;
        out << "v2 " << title << '\n' << fakeName << '\n';
    }

private:
    bool loaded_ = false;

    void Load() {
        if (loaded_) return;
        loaded_ = true;
        std::ifstream in(File());
        int t = 0;
        std::string name, tag;
        std::streampos at = in.tellg();
        bool v2 = (in >> tag) && tag == "v2";
        if (!v2) { in.clear(); in.seekg(at); }
        if (in >> t) {
            /* old single-choice file: 1 doctor, 2 legend, 3 max level, 4 doctor+legend */
            if (!v2) { static const int old[] = { NONE, DOCTOR, LEGEND, MAXLEVEL, DOCTOR | LEGEND }; t = (t >= 0 && t <= 4) ? old[t] : NONE; }
            std::getline(in, name);
            std::getline(in, name);
            if (t > NONE && t <= ALL) title = t;
            if (name.size() <= 24) fakeName = name;
        }
    }

    static std::filesystem::path File() {
        return DataFile(L"visual_name.txt");
    }
};

inline NameFxState NameFx;
