#pragma once

#include "../Network.hpp"
#include "../../Main/Config.hpp"
#include "../../Packets/Packets.hpp"
#include "../../Logger/Logger.hpp"
#include "../../Functions/Functions.hpp"
#include "../../Player/Player.hpp"

#include <variant>
#include <vector>
#include <cstring>
#include <cmath>
#include <mutex>

class PACKET_TILE_CHANGE_REQUEST {
public:
    static inline bool Inject(std::string Method, int Type, ENetPacket* packet, ENetPeer* CLIENT, ENetPeer* SERVER, const PlayerMovingView& pm) {
        const bool fromClient = (Method == "CLIENT -> PROXY -> SERVER");
        const bool fromServer = (Method == "SERVER -> PROXY -> CLIENT");

        /* ---- fast vend: remember the click that opens a machine ------------ */
        if (fromClient && pm.PunchX() >= 0 && pm.PunchY() >= 0)
            Player.OnClientTileAction(packet->data, packet->dataLength, pm.PunchX(), pm.PunchY());

        /* ---- farm: remember your own punch / place, byte for byte ----------- */
        if (fromClient && pm.PunchX() >= 0 && pm.PunchY() >= 0)
            Player.OnClientTilePacket(packet->data, packet->dataLength, pm.PlantingTree(), pm.PunchX(), pm.PunchY());

        /* ---- farm: what the server sent back for the farm tiles ------------ */
        if (fromServer) Player.OnServerTileEvent(Network.PACKET_TILE_CHANGE_REQUEST, pm.PlantingTree(), pm.PunchX(), pm.PunchY());

        /* Fist (18) and wrench (32) are tools, not blocks you placed. */
        const bool placedBlock = pm.PlantingTree() > 0 && pm.PlantingTree() != 18 && pm.PlantingTree() != 32;

        /* ---- inventory bookkeeping ----------------------------------------- */
        if (fromServer && pm.NetID() == Player.netID &&
            placedBlock &&
            pm.X() > 0.00f && pm.Y() > 0.00f &&
            pm.PunchX() > 0 && pm.PunchY() > 0) {

            Player.RemoveItem(pm.PlantingTree(), 1);
        }

        return true;
    }
};
