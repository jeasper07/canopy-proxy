#include "../Main/Features.hpp"
#include "Handler.hpp"
#include "Network.hpp"
#include "../Main/Config.hpp"
#include "../Logger/Logger.hpp"
#include "../Functions/Functions.hpp"
#include "../Packets/Packets.hpp"
#include "../Player/Player.hpp"
#include "../Items/Items.hpp"
#include "../Player/PunchFx.hpp"
#include "VendDb.hpp"
#include "WorldScan.hpp"
#include "../Packets/Variant.hpp"
#include "../Player/Automation.hpp"
#include "../Player/Geiger.hpp"
#include "../Player/Builder.hpp"

#ifdef _WIN32
#include <windows.h>
#endif

#include <iomanip>
#include <sstream>
#include <vector>

#include "NET_MESSAGE_GENERIC_TEXT/COMMANDS.hpp"

#include "NET_MESSAGE_GAME_PACKET/PACKET_CALL_FUNCTION.hpp"
#include "NET_MESSAGE_GAME_PACKET/PACKET_TILE_CHANGE_REQUEST.hpp"
#include "NET_MESSAGE_GAME_PACKET/PACKET_SEND_INVENTORY_STATE.hpp"
#include "NET_MESSAGE_GAME_PACKET/PACKET_MODIFY_ITEM_INVENTORY.hpp"

int GetPacketType(const ENetPacket* packet) {
    if (!packet || !packet->data || packet->dataLength < sizeof(int)) return -1;

    int type = 0;
    memcpy(&type, packet->data, sizeof(type));
    return type;
}

std::string GetPacketText(ENetPacket* packet) {
    if (!packet || !packet->data || packet->dataLength <= 4) return "Unknown Packet Text";

    const char* text = reinterpret_cast<const char*>(packet->data + 4);
    const size_t maxLength = packet->dataLength - 4;

    size_t length = 0;
    while (length < maxLength && text[length] != '\0') ++length;
    return std::string(text, length);
}

std::string GetPacketHex(const ENetPacket* packet) {
    if (!packet || packet->dataLength == 0) return "Unknown Packet Hex";
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (size_t i = 0; i < packet->dataLength; ++i) oss << std::setw(2) << static_cast<unsigned>(packet->data[i]) << " ";
    return oss.str();
}

void SendPacket(ENetPeer* peer, int num, const char* data, size_t len) {
    ENetPacket* packet = enet_packet_create(nullptr, len + 5, ENET_PACKET_FLAG_RELIABLE);
    if (!packet) return;
    memcpy(packet->data, &num, 4);
    if (data && len > 0) memcpy(packet->data + 4, data, len);
    packet->data[4 + len] = 0x00;
    enet_peer_send(peer, 0, packet);
}

bool HandlePacket(int type, ENetPacket* packet, ENetPeer* to) {
    if (!packet) return true;

    ENetPeer* CLIENT = nullptr;
    ENetPeer* SERVER = nullptr;

    std::string Method;
    if (type == Network.CLIENT_PROXY_SERVER) {
        Method = "CLIENT -> PROXY -> SERVER";
        {
            std::lock_guard<std::recursive_mutex> lock(Network.peer_mutex);
            auto it = Network.server_to_client.find(to);
            if (it != Network.server_to_client.end()) {
                SERVER = to;
                CLIENT = it->second;
            }
        }
    }
    else if (type == Network.SERVER_PROXY_CLIENT) {
        Method = "SERVER -> PROXY -> CLIENT";
        {
            std::lock_guard<std::recursive_mutex> lock(Network.peer_mutex);
            auto it = Network.client_to_server.find(to);
            if (it != Network.client_to_server.end()) {
                CLIENT = to;
                SERVER = it->second;
            }
        }
    }

    int Type = GetPacketType(packet);

    switch (Type) {
    case Network.NET_MESSAGE_SERVER_HELLO: {
        if (!Main.BASIC_LOGS && ShouldLogNetMessage(Type)) LOG_INFO("[{}] [{}]\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), GetPacketHex(packet));
        return true;
    }

    case Network.NET_MESSAGE_GENERIC_TEXT: {
        std::string text = GetPacketText(packet);
        if (ShouldLogNetMessage(Type)) LOG_INFO("[{}] [{}]\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), text);

        if (Packet::ContainsValue<std::string>(text, "action")) {
            std::string action = Packet::ExtractValue<std::string>(text, "action", "");

            if (Packet::Contains(text, "action|enter_game") && !Packet::Contains(text, "action|enter_game\ninvitedWorld|")) {
                /* Load items.dat, or reload it when the game just updated it. */
                try {
                    const std::string result = InjectItems();
                    if (!result.empty()) LOG_INFO("{}", result);
                }
                catch (const std::exception& e) { LOG_ERROR("items.dat load failed: {}", e.what()); }
                catch (...) { LOG_ERROR("items.dat load failed with an unknown error."); }
                return true;
            }
            else if (action == "input" && Method == "CLIENT -> PROXY -> SERVER") {
                std::string command = Packet::ExtractValue<std::string>(text, "text", "");
                /* the chat box may add spaces, a \r or invisible characters */
                /* @important (proxy.log 18.12): "/as" arrived as "/as\x84", was not
                   recognised, went to the server - and the surg bot stayed ON while
                   the player operated by hand. Trailing non-ASCII bytes go too. */
                while (!command.empty() && (static_cast<unsigned char>(command.back()) <= ' ' ||
                                            static_cast<unsigned char>(command.back()) >= 0x7F)) command.pop_back();
                size_t lead = 0;
                while (lead < command.size() && static_cast<unsigned char>(command[lead]) <= ' ') ++lead;
                command.erase(0, lead);
                if (!command.empty() && command[0] == '/') {
                    const bool forward = COMMANDS::Inject(command, CLIENT, SERVER);
                    LOG_INFO("command {} -> {}", command.substr(0, 40), forward ? "not a proxy command, sent to the server" : "handled by the proxy");
                    return forward;
                }
            }
            else if ((action == "drop" || action == "trash") && Method == "CLIENT -> PROXY -> SERVER") {
                Automation.OnClientAction(action, text);
                return true;
            }
            else if (action == "dialog_return" && Packet::Contains(text, "dialog_name|surg")) {
                if (Method == "CLIENT -> PROXY -> SERVER") Automation.OnClientDialogReturn(text);
                return true;
            }
            else if (action == "dialog_return" && Packet::Contains(text, "dialog_name|gtp_")) {
                /* The proxy's own menu windows: answered here, never sent on. */
                if (Method == "CLIENT -> PROXY -> SERVER" && ProxyUI::HandleReturn(text, CLIENT, SERVER)) return false;
                return true;
            }
            else if (action == "dialog_return" && Packet::Contains(text, "dialog_name|vending")) {
                /* While /fastvend is armed, the manual purchase is recorded. */
                Player.OnClientVendReturn(text);
                return true;
            }
        }

        return true;
    }

    case Network.NET_MESSAGE_GAME_MESSAGE: {
        std::string text = GetPacketText(packet);
        if (ShouldLogNetMessage(Type)) LOG_INFO("[{}] [{}]\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), text);

        if (Packet::Contains(text, "action|quit_to_exit")) {
            Player.world.clear();
            WorldScan.Clear();
            Automation.OnWorldChange();
            Automation.others.clear();
            if (Player.autofarm.running) {
                Player.StopFarm();
                GamePacket<OnConsoleMessage> p;
                p.text = "Auto-farm stopped: you left the world.";
                SendGamePacket(CLIENT, p);
            }
            return true;
        }
        else if (Packet::Contains(text, "action|quit") && Method == "CLIENT -> PROXY -> SERVER") {
            Player.Reset();
            return true;
        }

        return true;
    }

    case Network.NET_MESSAGE_GAME_PACKET: {
        size_t payloadSize = 0;
        const BYTE* payload = get_packet_payload(packet, payloadSize);
        if (!payload) return true;

        PlayerMovingView pm(payload, payloadSize);


        if (!Main.BASIC_LOGS && ShouldLogNetMessage(Type, Network.LOG_NET_MESSAGE_GAME_PACKET_PLAYER_MOVING) && Type != Network.PACKET_NPC)
            LOG_INFO("[{}] [{}] [{}:{}]\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type),
                     Network.PLAYER_MOVING_STRING(pm.PacketType()), pm.PacketType(), BuildPlayerMovingLog(pm));

        switch (pm.PacketType()) {
        case Network.PACKET_CALL_FUNCTION:
            return PACKET_CALL_FUNCTION::Inject(Method, packet, CLIENT, SERVER);
        case Network.PACKET_STATE:
            /* Our own movement: position, facing, the animation packet of a
               punch/place, and "you moved" for the farm. */
            if (Method == "CLIENT -> PROXY -> SERVER" && !Builder.OnClientMove(packet->data, packet->dataLength, CLIENT))
                return false;
            if (Method == "CLIENT -> PROXY -> SERVER" && !Geiger.OnClientMove(packet->data, packet->dataLength, CLIENT))
                return false;  /* auto-geiger is walking */
            if (Method == "CLIENT -> PROXY -> SERVER")
                Player.OnClientStatePacket(packet->data, packet->dataLength, pm.CharacterState(),
                                           pm.X(), pm.Y(), pm.PunchX(), pm.PunchY());
            return true;
        case Network.PACKET_SEND_PARTICLE_EFFECT:
            if (Method == "SERVER -> PROXY -> CLIENT") Geiger.OnServerParticle(packet->data, packet->dataLength, CLIENT);
            return true;
        case Network.PACKET_SEND_MAP_DATA:
            /* A world arrived: index its vending machines for /vendfind. */
            if (Method == "SERVER -> PROXY -> CLIENT") {
                const std::string world = VendDb.OnMapData(packet->data, packet->dataLength);
                if (!world.empty()) Player.world = world;
                WorldScan.OnMapData(packet->data, packet->dataLength, world);
            }
            return true;
        case Network.PACKET_ITEM_ACTIVATE_OBJECT_REQUEST:
            if (Method == "CLIENT -> PROXY -> SERVER") Automation.OnClientCollectPacket(packet->data, packet->dataLength);
            return true;
        case Network.PACKET_ITEM_CHANGE_OBJECT:
            if (Method == "SERVER -> PROXY -> CLIENT") {
                /* Our own pickups (e.g. the blocks auto-farm breaks) go into the
                   proxy's copy of the backpack; gems are not a backpack item. */
                const auto got = WorldScan.OnItemChange(packet->data, packet->dataLength);
                if (got.picker >= 0 && got.picker == Player.netID && got.item != 112 && got.amount > 0)
                    Player.AddItem(got.item, got.amount);
            }
            return true;
        case Network.PACKET_SET_CHARACTER_STATE:
            if (Method == "SERVER -> PROXY -> CLIENT" && packet->dataLength > PunchFxTable::EFFECT_OFFSET) {
                const int effect = packet->data[PunchFxTable::EFFECT_OFFSET];
                PunchFx.OnCharacterState(pm.NetID(), effect);
                if (pm.NetID() == Player.netID) {
                    if (Player.visual.lastState.empty() || Player.visual.lastState[PunchFxTable::EFFECT_OFFSET] != effect)
                        LOG_INFO("own character state: punch effect {}", effect);
                    Player.visual.lastState.assign(packet->data, packet->data + packet->dataLength);
                    Player.PatchCharacterState(packet->data, packet->dataLength);  /* forwarded as patched */
                }
            }
            return true;
        case Network.PACKET_TILE_APPLY_DAMAGE:
            if (Method == "SERVER -> PROXY -> CLIENT")
            {
                Player.OnServerTileEvent(Network.PACKET_TILE_APPLY_DAMAGE, pm.PlantingTree(), pm.PunchX(), pm.PunchY());
                Builder.OnServerTile(8, pm.PlantingTree(), pm.PunchX(), pm.PunchY());
            }
            return true;
        case Network.PACKET_TILE_ACTIVATE_REQUEST:
            if (Method == "CLIENT -> PROXY -> SERVER" && pm.PunchX() >= 0 && pm.PunchY() >= 0)
                Player.OnClientTileAction(packet->data, packet->dataLength, pm.PunchX(), pm.PunchY());
            return true;
        case Network.PACKET_TILE_CHANGE_REQUEST:
            if (Method == "SERVER -> PROXY -> CLIENT") {
                WorldScan.OnTileChange(pm.PlantingTree(), pm.PunchX(), pm.PunchY());
                Builder.OnServerTile(3, pm.PlantingTree(), pm.PunchX(), pm.PunchY());
            }
            return PACKET_TILE_CHANGE_REQUEST::Inject(Method, Type, packet, CLIENT, SERVER, pm);
        case Network.PACKET_SEND_INVENTORY_STATE:
            return PACKET_SEND_INVENTORY_STATE::Inject(Method, Type, packet, CLIENT, SERVER);
        case Network.PACKET_MODIFY_ITEM_INVENTORY:
            return PACKET_MODIFY_ITEM_INVENTORY::Inject(Method, Type, packet, CLIENT, SERVER, pm);
        default:
            return true;
        }
    }

    case Network.NET_MESSAGE_ERROR: {
        std::string text = GetPacketText(packet);
        if (!Main.BASIC_LOGS && ShouldLogNetMessage(Type)) LOG_WARN("[{}] [{}]\n{}\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), text, GetPacketHex(packet));
        return true;
    }
    case Network.NET_MESSAGE_TRACK:
    case Network.NET_MESSAGE_CLIENT_LOG_REQUEST: {
        std::string text = GetPacketText(packet);
        if (!Main.BASIC_LOGS && ShouldLogNetMessage(Type)) LOG_INFO("[{}] [{}]\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), text);
        return true;
    }
    case Network.NET_MESSAGE_CLIENT_LOG_RESPONSE: {
        std::string text = GetPacketText(packet);
        if (!Main.BASIC_LOGS && ShouldLogNetMessage(Type)) LOG_WARN("[{}] [{}]\n{}\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), text, GetPacketHex(packet));
        return true;
    }

    default: {
        std::string text = GetPacketText(packet);
        if (!Main.BASIC_LOGS && ShouldLogNetMessage(Network.NET_MESSAGE_UNKNOWN)) LOG_ERROR("[{}] [{}]\n{}\n{}\n", Method, Network.RECEIVE_TYPE_STRING(Type), text, GetPacketHex(packet));
        return true;
    }
    }
}


/* A chat command that arrived while there is no server link: run proxy
   commands (they only talk to the game); anything else is lost anyway. */
void HandleClientOnly(ENetPacket* packet, ENetPeer* CLIENT) {
    std::string text = GetPacketText(packet);
    std::string command = Packet::ExtractValue<std::string>(text, "text", "");
    while (!command.empty() && static_cast<unsigned char>(command.back()) <= ' ') command.pop_back();
    size_t lead = 0;
    while (lead < command.size() && static_cast<unsigned char>(command[lead]) <= ' ') ++lead;
    command.erase(0, lead);
    if (command.empty() || command[0] != '/') return;
    const bool forward = COMMANDS::Inject(command, CLIENT, nullptr);
    LOG_INFO("command {} -> {}", command.substr(0, 40), forward ? "not a proxy command (no server link, dropped)" : "handled by the proxy");
}

/* Main/Features.hpp: /proxy opens by itself after the first world. */
void ShowWelcomeMenu(struct _ENetPeer* CLIENT) { ProxyUI::ShowMain(CLIENT); }
