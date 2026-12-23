#pragma once

#include "../../Main/Features.hpp"
#include "../Network.hpp"
#include "../../Main/Config.hpp"
#include "../../Packets/Packets.hpp"
#include "../../Packets/Variant.hpp"
#include "../../Logger/Logger.hpp"
#include "../../Functions/Functions.hpp"
#include "../../Player/Player.hpp"
#include "../../Player/PunchFx.hpp"
#include "../../Player/NameFx.hpp"
#include "../../Player/Automation.hpp"
#include "../../Player/Geiger.hpp"
#include "../../Player/Builder.hpp"

#include <cstdio>
#include <string>

/* Server -> client function calls. Only what the proxy needs is touched:

   OnSendToServer  REQUIRED. Every world join / sub-server switch tells the
                   client to reconnect to another IP:port. The proxy must
                   point the client back at itself and remember the real
                   address, otherwise the client leaves the proxy for good.
                   (This handler was deleted in the stripped build, which is
                   why entering a world broke it.)
   OnSpawn         learn our own netID (/farm and the talk bubbles need it).
   OnSetClothing   self-visible clothing: overlay /equip items on our own avatar.
   OnDialogRequest fast vend: count vending dialogs, hide them while replaying.
   OnConsoleMessage / OnTalkBubble  fast vend: purchase success/failure text.

   Everything else, and anything that fails to parse, is forwarded unchanged. */
class PACKET_CALL_FUNCTION {
public:
    static inline bool Inject(const std::string& Method, ENetPacket* packet, ENetPeer* CLIENT, ENetPeer* SERVER) {
        if (Method != "SERVER -> PROXY -> CLIENT" || !packet) return true;

        VariantList v;
        if (!v.Parse(packet->data, packet->dataLength)) return true;

        const std::string fn = v.Function();

        if (fn == "OnSendToServer") return OnSendToServer(v, CLIENT, SERVER);

        if (fn == "OnSpawn") {
            const std::string spawn = v.String(1);
            if (spawn.find("spawn|avatar") != std::string::npos && spawn.find("type|local") == std::string::npos)
                Automation.OnOtherSpawn(spawn, CLIENT);
            if (spawn.find("spawn|avatar") != std::string::npos && spawn.find("type|local") != std::string::npos) {
                const int id = Packet::ExtractValue<int>(spawn, "netID", -1);
                const int uid = Packet::ExtractValue<int>(spawn, "userID", -1);
                if (id >= 0) Player.netID = id;
                if (uid >= 0) Player.userID = uid;
                /* posXY|2368|736: where we stand until the first movement packet. */
                const size_t pos = spawn.find("posXY|");
                if (pos != std::string::npos) {
                    float x = 0, y = 0;
                    if (std::sscanf(spawn.c_str() + pos, "posXY|%f|%f", &x, &y) == 2 && x > 0 && y > 0) {
                        Player.position.x = x;
                        Player.position.y = y;
                    }
                }
                LOG_INFO("local player spawned, netID {}", id);
                /* the first world of this run: open /proxy a moment later */
                if (!g_welcomeDone && g_welcomeDueMs == 0) g_welcomeDueMs = GetTickCount64() + 1500;

                /* /name, /title: show our chosen name instead of the real one. */
                std::string text = spawn;
                if (NameFx.RewriteSpawn(text)) {
                    v.SetString(1, text);
                    v.Send(CLIENT);
                    return false;
                }
            }
            return true;
        }

        if (fn == "OnNameChanged" && Player.netID >= 0 && v.NetID() == Player.netID && v.IsString(1)) {
            NameFx.realName = v.String(1);
            if (v.IsString(2)) NameFx.realIcon = v.String(2);
            if (!NameFx.Active()) return true;
            v.SetString(1, NameFx.Display());
            if (v.IsString(2) && NameFx.IconItem()) v.SetString(2, NameFx.IconJson(NameFx.realIcon, Player.netID));
            v.Send(CLIENT);
            return false;
        }

        if (fn == "OnCountryState" && Player.netID >= 0 && v.NetID() == Player.netID && v.IsString(1)) {
            NameFx.lastCountry = v.String(1);
            const std::string text = NameFx.CountryText(NameFx.lastCountry);
            if (text == NameFx.lastCountry) return true;
            v.SetString(1, text);
            v.Send(CLIENT);
            return false;
        }

        if (fn == "OnSetClothing") {
            /* Everyone's real clothes: the punch-effect learner needs them. */
            {
                std::vector<int> worn;
                for (size_t arg : { 1u, 2u, 3u, 5u }) {
                    float f[3];
                    if (!v.Vec3At(arg, f)) continue;
                    for (int c = 0; c < (arg == 5u ? 1 : 3); ++c) if (f[c] >= 1.0f && f[c] < 65536.0f) worn.push_back(static_cast<int>(f[c]));
                }
                PunchFx.OnClothing(v.NetID(), worn);
            }

            if (v.NetID() != Player.netID || Player.netID < 0) return true;

            /* Keep the real clothing; it is the base /equip draws on. */
            Player.visual.lastClothing.assign(packet->data, packet->data + packet->dataLength);

            bool any = false;
            for (int o : Player.visual.overrides) any = any || o > 0;
            if (!any) return true;

            Player.ApplyClothingOverrides(v);
            v.Send(CLIENT);
            return false;
        }

        if (fn == "OnRemove") {
            const int id = Packet::ExtractValue<int>(v.String(1), "netID", -1);
            if (id >= 0) { PunchFx.OnRemove(id); Automation.OnOtherRemove(id); }
            return true;
        }

        if (fn == "OnDialogRequest") {
            const std::string dialog = v.String(1);
            /* Fast drop/trash answers the dialog itself; the surgery bot reads it. */
            if (Automation.OnServerDialog(dialog, CLIENT, SERVER)) return false;
            if (dialog.find("end_dialog|vending") != std::string::npos ||
                dialog.find("dialog_name|vending") != std::string::npos) {
                if (Player.OnServerVendDialog(dialog, SERVER)) return false;
            }
            return true;
        }

        if (fn == "OnConsoleMessage") {
            Player.OnServerText(v.String(1));
            Automation.OnServerText(v.String(1), CLIENT);
            Geiger.OnServerText(v.String(1), CLIENT);
            return true;
        }

        if (fn == "OnTalkBubble") {
            int32_t who = -1;
            if (v.Int(1, who) && who == Player.netID) Player.OnServerText(v.String(2));
            return true;
        }

        return true;
    }

private:
    /* [0] OnSendToServer  [1] port  [2] token  [3] userId
       [4] "ip|doorID|uuid..."  [5] lmode  [6] name (optional) */
    static inline bool OnSendToServer(VariantList& v, ENetPeer* CLIENT, ENetPeer* SERVER) {
        int32_t port = 0;
        if (!v.Int(1, port) || !v.IsString(4)) {
            LOG_ERROR("OnSendToServer with an unexpected layout - forwarding it, the client will leave the proxy.");
            return true;
        }

        std::string target = v.String(4);
        const size_t bar = target.find('|');
        const std::string realIP = target.substr(0, bar);

        ENetAddress server{};
        server.type = ENET_ADDRESS_TYPE_IPV4;
        if (enet_address_set_host_ip(&server, realIP.c_str()) != 0) {
            LOG_ERROR("OnSendToServer: invalid server address '{}' - forwarding unchanged.", realIP);
            return true;
        }
        server.port = static_cast<enet_uint16>(port);
        Network.ExpectSubServer(server);  /* the client's reconnect goes there */
        LOG_INFO("OnSendToServer: next server {}:{}", realIP, port);

        /* Point the client back at the proxy; keep doorID, token and every
           other field exactly as the server sent them. */
        target = Local.IP + (bar == std::string::npos ? std::string() : target.substr(bar));
        v.SetString(4, target);
        v.SetInt(1, Local.UDP);

        Player.visual.lastClothing.clear();
        Player.visual.lastState.clear();
        PunchFx.OnWorldChange();
        /* Our netID belongs to the old world: in the next one another player
           may get that number, and their packets must not be taken for ours. */
        Player.netID = -1;
        NameFx.lastCountry.clear();
        Automation.OnWorldChange();
        Geiger.OnWorldChange();
        Builder.OnWorldChange();

        v.Send(CLIENT);
        if (SERVER) enet_peer_disconnect_now(SERVER, 0);
        return false;
    }
};
