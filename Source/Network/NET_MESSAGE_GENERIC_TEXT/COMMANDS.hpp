#pragma once

#include "../../Main/Features.hpp"
#include "../../Player/Geiger.hpp"
#include "../../Player/Builder.hpp"
#include "../Network.hpp"
#include "../../Main/Config.hpp"
#include "../../Packets/Packets.hpp"
#include "../../Logger/Logger.hpp"
#include "../../Functions/Functions.hpp"
#include "../../Player/Player.hpp"
#include "../../Items/Items.hpp"
#include "ProxyUI.hpp"

#include <string>

/* Every command opens its own in-game window (ProxyUI); the actions
   themselves are buttons in those windows.

     /proxy, /menu        main window
     /autofarm            Auto Farm window (pick the block by name)
     /farm                start / stop the auto-farm
     /fastvend [amount]   Fast Vend: with an amount it turns on; then wrench a machine to buy
     /clothes [search]    Visual Clothes (only you see them)
     /settings, //settings  every setting in one window
     /unequip, /visual    Visual Clothes
     /outfit [set]        Wear a saved /clothes set (sets are saved in the /clothes window)
     /vendfind <item>     Vend Locator (worlds you visited)
     /warp <world>        join a world (/proxywarp: on/off, off = the game's own /warp)
     /title               Visual Name & Title window
     /name <name|reset>   visual name (only you see it)
     /growscan [search]   world blocks and floating items
     /fastdrop, /fasttrash  toggles
     /autocollect         Auto Collect window      /ac, /collect  on/off
     /autoplant [seed]    Plant & Harvest window   /autoharvest  on/off
     /surg                Surg Bot window          /as  auto-surg on/off
     /auto                all automation
     /players             who is in the world
*/
class COMMANDS {
public:
    static inline bool Inject(std::string command, ENetPeer* CLIENT, ENetPeer* SERVER) {
        LOG_DEBUG("Command:[{}]", command);
        command = ProxyUI::Trim(command);
        const std::string lower = ProxyUI::Lower(command);

        auto is = [&](const char* name) {
            const std::string n(name);
            return lower == n || lower.rfind(n + " ", 0) == 0;
        };

        /* /warp off (warp_off.txt): the game's own /warp (Supersupporter) is
           sent to the server untouched. /proxywarp switches. */
        if (is("/proxywarp")) {
            const bool nowOn = !ProxyUI::ProxyWarp();
            ProxyUI::SetProxyWarp(nowOn);
            ProxyUI::Notify(CLIENT, nowOn ? "`2/warp is handled by the proxy``." : "`4/warp is no longer handled by the proxy`` - the game's own /warp is used.");
            return false;
        }
        if (is("/warp") && !ProxyUI::ProxyWarp()) return true;

        /* No server link right now (entering a world): these need the server. */
        if (!SERVER && (lower == "/farm" || is("/warp") || is("/autoclear")
            )) {
            ProxyUI::Notify(CLIENT, "`4Not connected to the server yet`` - try again in a moment.");
            return false;
        }

        if (is("/proxy") || is("/menu"))   { ProxyUI::ShowMain(CLIENT);  return false; }
        if (is("/autofarm"))               { ProxyUI::ShowFarm(CLIENT, ProxyUI::Trim(command.substr(9))); return false; }
        if (lower == "/farm")              { ProxyUI::ToggleFarm(CLIENT, SERVER); return false; }
        if (is("/fastvend") || is("/vend")) {
            const std::string arg = ProxyUI::Trim(command.substr(command.find(' ') == std::string::npos ? command.size() : command.find(' ')));
            if (!arg.empty() && ProxyUI::AllDigits(arg) && arg.size() <= 4 && std::stoi(arg) >= 1) {
                if (Player.vend.armed) Player.StopVend("");
                Player.ToggleFastVend(std::stoi(arg), CLIENT);
            } else if (Player.vend.armed) Player.StopVend("Fast vend: `4off``.");
            else ProxyUI::ShowVend(CLIENT);
            return false;
        }
        if (is("/clothes"))                { ProxyUI::ShowVisual(CLIENT, ProxyUI::Trim(command.substr(8))); return false; }
        if (is("/visual"))                 { ProxyUI::ShowVisual(CLIENT); return false; }
        if (is("/outfit"))                 { ProxyUI::OutfitCommand(CLIENT, ProxyUI::Trim(command.substr(7))); return false; }
        if (is("/settings") || is("//settings")) { ProxyUI::ShowSettings(CLIENT); return false; }
        if (is("/vendfind"))               { ProxyUI::ShowVendFind(CLIENT, ProxyUI::Trim(command.substr(9))); return false; }
        if (is("/autoclear")
            ) {
            auto m = WorldBuilder::CLEAR;
            std::string label = "Auto-clear";
            if (Builder.mode == m) { Builder.Stop(CLIENT, "`4" + label + " stopped``."); return false; }
            if (Builder.mode != WorldBuilder::NONE) Builder.Stop(CLIENT, "");
            const std::string err = Builder.Start(m, CLIENT);
            if (!err.empty()) ProxyUI::Notify(CLIENT, "`4Cannot start:`` " + err);
            return false;
        }
        if (is("/autogeiger")) {
            if (Automation.geiger) { Geiger.Stop(CLIENT, "`4Auto-geiger stopped``."); return false; }
            const std::string err = Geiger.Start(CLIENT);
            if (!err.empty()) ProxyUI::Notify(CLIENT, "Auto-geiger: " + err);
            return false;
        }
        if (is("/players"))                { ProxyUI::ShowPlayers(CLIENT); return false; }
        if (is("/fastdrop"))               { ProxyUI::ToggleDrop(CLIENT); return false; }
        if (is("/fasttrash"))              { ProxyUI::ToggleTrash(CLIENT); return false; }
        if (is("/autocollect"))            { ProxyUI::ShowCollect(CLIENT); return false; }
        if (lower == "/collect" || lower == "/ac") { ProxyUI::ToggleCollect(CLIENT); return false; }
        if (is("/autoplant"))              { ProxyUI::ShowPlant(CLIENT, ProxyUI::Trim(command.substr(10))); return false; }
        if (is("/autoharvest"))            { ProxyUI::ToggleHarvest(CLIENT); return false; }
        if (is("/as")) {
            Automation.surg.on = !Automation.surg.on;
            ProxyUI::Notify(CLIENT, Automation.surg.on
                ? "`2Auto-surg ON``: start a surgery (patient or Surg-E); the bot clicks the tools itself and only shows which one."
                : "`4Auto-surg OFF``.");
            return false;
        }
        if (is("/surg"))                   { ProxyUI::ShowSurg(CLIENT); return false; }
        if (is("/auto"))                   { ProxyUI::ShowAuto(CLIENT); return false; }
        if (is("/growscan"))               { ProxyUI::ShowGrowscan(CLIENT, "blocks", ProxyUI::Trim(command.substr(9))); return false; }
        if (is("/title"))                  { ProxyUI::ShowTitle(CLIENT); return false; }
        if (is("/name"))                   { ProxyUI::SetName(CLIENT, ProxyUI::Trim(command.substr(5))); return false; }
        if (is("/warp"))                   { ProxyUI::Warp(CLIENT, SERVER, ProxyUI::Trim(command.substr(5))); return false; }

        return true;
    }

};
