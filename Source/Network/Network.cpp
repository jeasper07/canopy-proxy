#include "../Main/Features.hpp"
#include "../Main/DataDir.hpp"
#include "Network.hpp"
#include "Handler.hpp"
#include "../Main/Config.hpp"
#include "../Logger/Logger.hpp"
#include "../Functions/Functions.hpp"
#include "../Http/Http.hpp"
#include "../Items/Items.hpp"
#include "../Player/Automation.hpp"
#include "../Player/Geiger.hpp"
#include "BannerData.hpp"

#include <fstream>
#include "../Player/Builder.hpp"

#include <chrono>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib")
#include <thread>
#include <cstring>
#include <filesystem>

NetworkManager Network;


ENetHost* NetworkManager::GetProxyHost() { return PROXY_HOST; }
ENetHost* NetworkManager::GetServerHost() { return SERVER_HOST; }
ENetAddress& NetworkManager::GetProxyAddress() { return PROXY_ADDRESS; }
ENetAddress& NetworkManager::GetServerAddress() { return SERVER_ADDRESS; }


std::string NetworkManager::Setup(int which) {
    if (which == 1) {
        memset(&PROXY_ADDRESS, 0, sizeof(PROXY_ADDRESS));
        PROXY_ADDRESS.type = ENET_ADDRESS_TYPE_IPV4;
        if (enet_address_set_host_ip(&PROXY_ADDRESS, Local.IP.c_str()) != 0) return "Failed to set proxy host IP (127.0.0.1)";
        PROXY_ADDRESS.port = Local.UDP;

        PROXY_HOST = enet_host_create(ENET_ADDRESS_TYPE_IPV4, &PROXY_ADDRESS, 1024, 2, 0, 0);
        if (!PROXY_HOST) return "Couldn't create the PROXY_HOST!";

        PROXY_HOST->usingNewPacketForServer = 1;
        PROXY_HOST->checksum = enet_crc32;
        PROXY_HOST->mtu = 1400;
        /* @important (crowded-world disconnects): no range-coder compression on
           the game link. ENet only compresses a datagram when that makes it
           smaller, which in practice means the big 20-32 packet bundles of a
           busy world. The game never acknowledged those (logs: hundreds of
           packets stuck at 6-7 sends in blocks of 32 while it kept acking the
           small ones and talking to us at 22 ms rtt), every resend was bundled
           and compressed again, the ordered channel stalled and the game was
           dropped after ~80 s. It is localhost: compression saves nothing.
           The game's own compressed datagrams are still decompressed. */
        enet_host_compress_with_range_coder(PROXY_HOST);
        PROXY_HOST->compressor.compress = [](void*, const ENetBuffer*, size_t, size_t, enet_uint8*, size_t) -> size_t { return 0; };
        enet_host_bandwidth_limit(PROXY_HOST, 0, 0);
        /* Crowded worlds arrive as a burst (map + every player's spawn and
           clothes). The default 256 KB socket buffers can overflow between two
           loop turns, and the lost datagrams stall the join. */
        enet_socket_set_option(PROXY_HOST->socket, ENET_SOCKOPT_RCVBUF, 8 * 1024 * 1024);
        enet_socket_set_option(PROXY_HOST->socket, ENET_SOCKOPT_SNDBUF, 8 * 1024 * 1024);

        STATUS = 1;
    }
    else if (which == 2) {
        memset(&SERVER_ADDRESS, 0, sizeof(SERVER_ADDRESS));
        SERVER_ADDRESS.type = ENET_ADDRESS_TYPE_IPV4;
        if (enet_address_set_host_ip(&SERVER_ADDRESS, Server.IP.c_str()) != 0) return "Invalid server IP!";
        SERVER_ADDRESS.port = Server.UDP;

        SERVER_HOST = enet_host_create(ENET_ADDRESS_TYPE_IPV4, nullptr, 1, 2, 0, 0);
        if (!SERVER_HOST) return "Couldn't create the SERVER_HOST!";

        SERVER_HOST->usingNewPacketForClient = 1;
        SERVER_HOST->checksum = enet_crc32;
        SERVER_HOST->mtu = 1400;
        enet_host_compress_with_range_coder(SERVER_HOST);
        enet_host_bandwidth_limit(SERVER_HOST, 0, 0);
        enet_socket_set_option(SERVER_HOST->socket, ENET_SOCKOPT_RCVBUF, 8 * 1024 * 1024);
        enet_socket_set_option(SERVER_HOST->socket, ENET_SOCKOPT_SNDBUF, 8 * 1024 * 1024);

        STATUS = 2;
    }

    return "";
}

void NetworkManager::Injector() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadAffinityMask(GetCurrentThread(), 1 << 2);

    FastLog::Logger::set_thread_name("NETWORK");

    if (STATUS == 0) {
        std::string log = Setup(1);
        if (!log.empty()) LOG_ERROR("{}", log);
    }
    if (STATUS != 1) {
        LOG_USER_ERROR("The proxy could not open its game port. Close other proxies or a second copy of this one, then restart.");
        return;
    }

    LOG_INFO("Started ENET server");

    int process_id = -1;
    bool waiting_logged = false;

    int listenTicks = 0;
    while (!Http.listening) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (++listenTicks >= 100) {
            listenTicks = 0;
            LOG_WARN("Still waiting for the HTTPS listener on port 443. Run the proxy as "
                     "administrator and make sure nothing else (IIS, another proxy, Teams) uses 443.");
        }
    }

    /* The installer may have used the ANSI spelling of the profile folder
       (C:\Users\agaç instead of C:\Users\ağaç); growtopiaExe() checks both. */
    const std::filesystem::path gameExe = System::growtopiaExe();
    const std::wstring gamePath = gameExe.wstring();
    const bool gameInstalled = !gameExe.empty();

    if (!gameInstalled) {
        LOG_USER("Growtopia was not found on this PC. Start the game yourself; the proxy is waiting.");
        LOG_ERROR("Growtopia.exe was not found in %LOCALAPPDATA%\\Growtopia (checked the Unicode and "
                  "the ANSI spelling of your user folder). Start the game yourself -- the proxy keeps "
                  "waiting and will pick it up.");
    } else {
        const std::u8string u8 = gameExe.u8string();
        LOG_INFO("Growtopia found: {}", std::string(u8.begin(), u8.end()));
        /* the menu banner ships inside the exe: put it where the game loads it.
           @important: with a non-ASCII user folder there are two game folders
           (Unicode and ANSI spelling, see growtopiaDirs) and the game reads its
           interface files from the ANSI one - write into every one of them. */
        std::vector<std::filesystem::path> dirs = System::growtopiaDirs();
        dirs.push_back(gameExe.parent_path());
        std::error_code ec;
        int written = 0;
        for (const auto& dir : dirs) {
            const auto large = dir / L"interface" / L"large";
            if (!std::filesystem::is_directory(large, ec)) continue;
            /* the banners of earlier versions (gtp_banner*.rttex under another name) */
            std::vector<std::filesystem::path> old;
            for (const auto& e : std::filesystem::directory_iterator(large, ec)) {
                const std::wstring f = e.path().filename().wstring();
                if (f.rfind(L"gtp_banner", 0) == 0 && f != kBannerFileW) old.push_back(e.path());
            }
            for (const auto& o : old) std::filesystem::remove(o, ec);
            const auto banner = large / kBannerFileW;
            std::string have;
            if (std::ifstream in{ banner, std::ios::binary }) have.assign(std::istreambuf_iterator<char>(in), {});
            if (have.size() == kBannerRttexSize && std::memcmp(have.data(), kBannerRttex, kBannerRttexSize) == 0) { ++written; continue; }
            std::ofstream out(banner, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(kBannerRttex), static_cast<std::streamsize>(kBannerRttexSize));
            if (out) ++written;
        }
        if (written == 0) LOG_WARN("could not write the menu banner to the game folder");
    }

    while ((process_id = System::findProcess(L"Growtopia.exe")) == -1) {
        std::this_thread::sleep_for(std::chrono::seconds(1));

        if (!waiting_logged) {
            waiting_logged = true;

            if (gameInstalled) {
                LOG_WARN("Starting Growtopia.exe");
                LOG_USER("Starting Growtopia...");
                if (!System::startProcessChecked(gamePath)) {
                    LOG_WARN("Automatic start failed; start the game manually and the proxy will continue.");
                    LOG_USER_ERROR("Growtopia could not be started automatically. Start it yourself; the proxy is waiting.");
                }
            } else {
                LOG_WARN("Waiting for you to start Growtopia.exe manually.");
            }
        }
    }

    Sleep(3000);

    LOG_INFO("Spoofed the Growtopia.exe ({})", process_id);

    /* items.dat: load it now, so names and icons work from the first packet. */
    try {
        const std::string result = InjectItems();
        if (!result.empty()) LOG_INFO("{}", result);
    } catch (const std::exception& e) { LOG_ERROR("items.dat load failed: {}", e.what()); }

    LOG_WARN("Press the 'Play Online' button to fetch the server api");
    LOG_USER("Growtopia is running. Press \"Play Online\" in the game.");

    while (Http.server_data_cache.empty()) std::this_thread::sleep_for(std::chrono::seconds(3));

    Sleep(1000);

    LOG_WARN("Waiting for the Growtopia.exe to connect the proxy");

    std::string log2 = Setup(2);
    if (!log2.empty()) LOG_ERROR("{}", log2);

    /* A proxy -> server connection that has not completed yet. The game sits
       on "Located server address" while this is pending, so it must either
       finish or fail visibly (logged + the game is told to retry). */
    ENetPeer* pendingServer = nullptr;
    ENetPeer* pendingClient = nullptr;
    bool userConnected = false;  /* "Connected" is said once, not on every world change */
    auto pendingSince = std::chrono::steady_clock::now();
    auto serverText = [&]() {
        char ip[64] = "?";
        enet_address_get_host_ip(&SERVER_ADDRESS, ip, sizeof(ip));
        std::string text(ip);  /* this ENet build already formats "ip:port" */
        if (text.find(':') == std::string::npos) text += ":" + std::to_string(SERVER_ADDRESS.port);
        return text;
    };

    /* Sleep(1) is ~15.6 ms on Windows unless the timer resolution is raised;
       15 ms gaps were long enough for bursts to pile up. */
    timeBeginPeriod(1);
    auto lastStats = std::chrono::steady_clock::now();

    /* Diagnostics for disconnects: traffic since the current client connected. */
    size_t fromServerBytes = 0, fromServerPackets = 0, toClientBytes = 0;
    auto clientSince = std::chrono::steady_clock::now();
    auto lastTurn = std::chrono::steady_clock::now();
    auto timedHandle = [&](int dir, ENetPacket* pkt, ENetPeer* to) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool forward = HandlePacket(dir, pkt, to);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        if (ms >= 30) {
            int msgType = 0, tankType = -1;
            if (pkt->dataLength >= 4) std::memcpy(&msgType, pkt->data, 4);
            if (msgType == 4 && pkt->dataLength >= 5) tankType = pkt->data[4];
            LOG_WARN("slow packet: {} ms handling message {} (game packet {}, {} bytes) {}", ms, msgType, tankType, pkt->dataLength, dir == CLIENT_PROXY_SERVER ? "client->server" : "server->client");
        }
        return forward;
    };
    auto peerStats = [](ENetPeer* p) {
        if (!p) return std::string("none");
        return "rtt " + std::to_string(p->roundTripTime) + " ms, loss " + std::to_string(p->packetLoss * 100 / ENET_PEER_PACKET_LOSS_SCALE) +
               "%, reliable in flight " + std::to_string(p->reliableDataInTransit) + " B, state " + std::to_string(static_cast<int>(p->state));
    };

    while (STATUS == 2) {
        {
            const auto now = std::chrono::steady_clock::now();
            const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastTurn).count();
            if (gap >= 250) LOG_WARN("network loop stalled for {} ms", gap);
            lastTurn = now;
        }
        {
        /* One iteration of ENet work under the shared lock; the workers get their
           turn during the 1 ms sleep below. */
        std::lock_guard<std::recursive_mutex> serviceLock(peer_mutex);
        if (PROXY_HOST) {
            while (enet_host_service(PROXY_HOST, &PROXY_EVENT, 0) > 0) {
                ENetPeer* client_peer = PROXY_EVENT.peer;

                switch (PROXY_EVENT.type) {
                    case ENET_EVENT_TYPE_CONNECT: {
                        char baseIP[64];
                        enet_address_get_host_ip(&client_peer->address, baseIP, sizeof(baseIP));
                        std::string ClientIP = std::string(baseIP);

                        LOG_INFO("Client connected to the Proxy");
                        fromServerBytes = fromServerPackets = toClientBytes = 0;
                        clientSince = std::chrono::steady_clock::now();
                        std::string route;
                        if (!RouteNewClient(route)) {
                            LOG_ERROR("No game server known yet (server_data.php has not been answered). Disconnecting the game so it retries.");
                            enet_peer_disconnect_now(client_peer, 0);
                            break;
                        }
                        LOG_WARN("Connecting to the real {} {} ...", route, serverText());

                        /* Drop a server connection left over from a previous session:
                           SERVER_HOST has a single peer slot. */
                        for (size_t i = 0; i < SERVER_HOST->peerCount; ++i) {
                            ENetPeer* old = &SERVER_HOST->peers[i];
                            if (old->state != ENET_PEER_STATE_DISCONNECTED) enet_peer_reset(old);
                        }

                        ENetPeer* server_peer = enet_host_connect(SERVER_HOST, &SERVER_ADDRESS, 2, 0);
                        if (!server_peer) {
                            LOG_ERROR("Proxy couldn't connected to the Server!");
                            LOG_USER_ERROR("Could not connect to the Growtopia server. The game will retry.");
                            enet_peer_disconnect_now(client_peer, 0);
                            break;
                        }

                        client_peer->pingInterval = 300;
                        enet_peer_throttle_configure(client_peer, 0, 0, 0);
                        /* @important: the game freezes for several seconds while a
                           crowded world loads and stops acknowledging. On localhost
                           the measured RTT is ~20 ms, so ENet's default 5 s minimum
                           timeout declared the game dead and dropped it ("disconnect
                           ~10 s after entering a busy world"). Give it a minute. */
                        enet_peer_timeout(client_peer, 0, 30000, 60000);
                        /* At most 8 KB unacknowledged towards the game: a frozen
                           game (crowded world loading) is not buried under data
                           its socket buffer cannot hold. */
                        client_peer->windowSize = 8192;

                        {
                            std::lock_guard<std::recursive_mutex> lock(peer_mutex);

                            client_to_server.clear();
                            server_to_client.clear();

                            client_to_server[client_peer] = server_peer;
                            server_to_client[server_peer] = client_peer;
                        }
                        pendingServer = server_peer;
                        pendingClient = client_peer;
                        pendingSince = std::chrono::steady_clock::now();

                        break;
                    }
                    case ENET_EVENT_TYPE_DISCONNECT: {
                        {
                            ENetPeer* srv = nullptr;
                            {
                                std::lock_guard<std::recursive_mutex> lock(peer_mutex);
                                auto it = client_to_server.find(client_peer);
                                if (it != client_to_server.end()) srv = it->second;
                            }
                            LOG_INFO("Client disconnected from the Proxy after {} ms (reason {}). Server->client so far: {} packets, {} KB in, {} KB out. "
                                     "Game link: {}. Server link: {}.",
                                     std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - clientSince).count(),
                                     PROXY_EVENT.data, fromServerPackets, fromServerBytes / 1024, toClientBytes / 1024,
                                     peerStats(client_peer), srv ? peerStats(srv) : std::string("(not this session)"));
                        }
                        if (client_peer == pendingClient) pendingClient = pendingServer = nullptr;
                        std::lock_guard<std::recursive_mutex> lock(peer_mutex);
                        auto it = client_to_server.find(client_peer);
                        if (it != client_to_server.end()) {
                            ENetPeer* server_peer = it->second;
                            if (server_peer) {
                                enet_peer_disconnect_now(server_peer, 0);
                                server_to_client.erase(server_peer);
                                client_to_server.erase(client_peer);
                            }
                        }

                        break;
                    }
                    case ENET_EVENT_TYPE_RECEIVE: {
                        if (!PROXY_EVENT.packet) break;

                        ENetPeer* server_peer = nullptr;
                        {
                            std::lock_guard<std::recursive_mutex> lock(peer_mutex);
                            auto it = client_to_server.find(client_peer);
                            if (it != client_to_server.end()) server_peer = it->second;
                        }

                        if (server_peer) {
                            if (timedHandle(CLIENT_PROXY_SERVER, PROXY_EVENT.packet, server_peer)) enet_peer_send(server_peer, PROXY_EVENT.channelID < server_peer->channelCount ? PROXY_EVENT.channelID : 0, PROXY_EVENT.packet);
                            else enet_packet_destroy(PROXY_EVENT.packet);
                        } else {
                            /* No server link yet (still connecting, or switching to a
                               sub-server): proxy commands typed now are still handled
                               here instead of vanishing with the packet. */
                            ENetPacket* pk = PROXY_EVENT.packet;
                            if (pk->dataLength > 4) {
                                int msgType = 0;
                                std::memcpy(&msgType, pk->data, 4);
                                if (msgType == 2 || msgType == 3) {
                                    std::string text(reinterpret_cast<const char*>(pk->data + 4), strnlen(reinterpret_cast<const char*>(pk->data + 4), pk->dataLength - 4));
                                    if (text.find("action|input") != std::string::npos && text.find("|text|/") != std::string::npos) {
                                        LOG_INFO("command typed while no server link - handled by the proxy only");
                                        HandleClientOnly(pk, client_peer);
                                    }
                                }
                            }
                            enet_packet_destroy(pk);
                        }

                        break;
                    }
                    default: { break; }
                }
            }
        }

        if (SERVER_HOST) {
            while (enet_host_service(SERVER_HOST, &SERVER_EVENT, 0) > 0) {
                ENetPeer* server_peer = SERVER_EVENT.peer;

                switch (SERVER_EVENT.type) {
                    case ENET_EVENT_TYPE_CONNECT: {
                        if (!userConnected) { userConnected = true; LOG_USER("Connected to Growtopia. Type /proxy in the game for the menu."); }
                        LOG_INFO("Proxy connected to the Server {} in {} ms", serverText(),
                                 std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - pendingSince).count());
                        if (server_peer == pendingServer) pendingServer = pendingClient = nullptr;
                        server_peer->pingInterval = 300;
                        enet_peer_throttle_configure(server_peer, 0, 0, 0);
                        /* Same tolerance towards the server: while the game is frozen
                           the proxy keeps the server link alive on its own. */
                        enet_peer_timeout(server_peer, 0, 30000, 60000);

                        break;
                    }
                    case ENET_EVENT_TYPE_DISCONNECT: {
                        LOG_WARN("The Server closed the connection ({}, reason {})", serverText(), SERVER_EVENT.data);
                        if (server_peer == pendingServer) pendingServer = pendingClient = nullptr;
                        std::lock_guard<std::recursive_mutex> lock(peer_mutex);
                        auto it = server_to_client.find(server_peer);
                        if (it != server_to_client.end()) {
                            ENetPeer* client_peer = it->second;
                            if (client_peer) {
                                enet_peer_disconnect_now(client_peer, 0);
                                client_to_server.erase(client_peer);
                                server_to_client.erase(server_peer);
                            }
                        }

                        break;
                    }
                    case ENET_EVENT_TYPE_RECEIVE: {
                        if (!SERVER_EVENT.packet) break;

                        ENetPeer* client_peer = nullptr;
                        {
                            std::lock_guard<std::recursive_mutex> lock(peer_mutex);
                            auto it = server_to_client.find(server_peer);
                            if (it != server_to_client.end()) client_peer = it->second;
                        }

                        if (client_peer) {
                            ++fromServerPackets;
                            fromServerBytes += SERVER_EVENT.packet->dataLength;
                            const size_t bytes = SERVER_EVENT.packet->dataLength;
                            if (timedHandle(SERVER_PROXY_CLIENT, SERVER_EVENT.packet, client_peer)) {
                                toClientBytes += bytes;
                                enet_peer_send(client_peer, SERVER_EVENT.channelID < client_peer->channelCount ? SERVER_EVENT.channelID : 0, SERVER_EVENT.packet);
                            }
                            else enet_packet_destroy(SERVER_EVENT.packet);
                        }

                        break;
                    }
                    default: { break; }
                }
            }
        }

        /* Auto-collect / plant / harvest / surgery: one step at most. */
        {
            ENetPeer* c = nullptr; ENetPeer* s = nullptr;
            CurrentPeers(c, s);
            Automation.Tick(c, s);
            Geiger.Tick(c, s);
            Builder.Tick(c, s);
            if (c && !g_welcomeDone && g_welcomeDueMs != 0 && GetTickCount64() >= g_welcomeDueMs) {
                g_welcomeDone = true;
                ShowWelcomeMenu(c);
            }
        }

        /* Link health every 2 s during the first minute of each connection:
           shows which side stops answering before a disconnect. */
        if (std::chrono::steady_clock::now() - lastStats >= std::chrono::seconds(2) &&
            std::chrono::steady_clock::now() - clientSince <= std::chrono::seconds(60)) {
            lastStats = std::chrono::steady_clock::now();
            ENetPeer* c = nullptr; ENetPeer* s = nullptr;
            CurrentPeers(c, s);
            auto line = [](ENetHost* h, ENetPeer* p) {
                if (!h || !p || p->state != ENET_PEER_STATE_CONNECTED) return std::string("-");
                const long long silent = static_cast<long long>(h->serviceTime) - static_cast<long long>(p->lastReceiveTime);
                size_t unacked = 0;
                for (ENetListIterator it = enet_list_begin(&p->sentReliableCommands); it != enet_list_end(&p->sentReliableCommands); it = enet_list_next(it)) ++unacked;
                return "rtt " + std::to_string(p->roundTripTime) + " ms, unacked " + std::to_string(unacked) +
                       " (" + std::to_string(p->reliableDataInTransit) + " B), sent " + std::to_string(p->packetsSent) +
                       ", lost " + std::to_string(p->packetsLost) + ", silent " + std::to_string(silent) + " ms";
            };
            if (c) LOG_INFO("link t+{}s | game: {} | server: {} | {} pkts / {} KB from server",
                            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - clientSince).count(),
                            line(PROXY_HOST, c), line(SERVER_HOST, s), fromServerPackets, fromServerBytes / 1024);
        }

        /* Packets the game keeps refusing to acknowledge (resent 4+ times):
           which ones they are tells why the game later drops the link. */
        static auto lastStuck = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - lastStuck >= std::chrono::seconds(3)) {
            lastStuck = std::chrono::steady_clock::now();
            ENetPeer* c = nullptr; ENetPeer* s = nullptr;
            CurrentPeers(c, s);
            if (c && c->state == ENET_PEER_STATE_CONNECTED) {
                size_t stuck = 0, total = 0, frags = 0, ch1 = 0;
                ENetOutgoingCommand* worst = nullptr;
                unsigned minSeq = 65535, maxSeq = 0;
                for (ENetListIterator it = enet_list_begin(&c->sentReliableCommands); it != enet_list_end(&c->sentReliableCommands); it = enet_list_next(it)) {
                    auto* oc = reinterpret_cast<ENetOutgoingCommand*>(it);
                    ++total;
                    if (oc->sendAttempts < 4) continue;
                    ++stuck;
                    if ((oc->command.header.command & ENET_PROTOCOL_COMMAND_MASK) == ENET_PROTOCOL_COMMAND_SEND_FRAGMENT) ++frags;
                    if (oc->command.header.channelID != 0) ++ch1;
                    minSeq = (std::min)(minSeq, static_cast<unsigned>(oc->reliableSequenceNumber));
                    maxSeq = (std::max)(maxSeq, static_cast<unsigned>(oc->reliableSequenceNumber));
                    if (!worst || oc->sendAttempts > worst->sendAttempts) worst = oc;
                }
                if (stuck) {
                    std::string head;
                    if (worst->packet) {
                        char b[4];
                        for (size_t i = 0; i < worst->packet->dataLength && i < 24; ++i) { snprintf(b, sizeof b, "%02X", worst->packet->data[i]); head += b; }
                    }
                    LOG_WARN("game link: {} of {} reliable packets unacknowledged after 4+ sends (seq {}-{}, {} fragments, {} on channel>0); "
                             "worst: seq {} ch {} cmd {} sent {}x, packet {} B, starts {}",
                             stuck, total, minSeq, maxSeq, frags, ch1, worst->reliableSequenceNumber, static_cast<int>(worst->command.header.channelID),
                             worst->command.header.command & ENET_PROTOCOL_COMMAND_MASK, worst->sendAttempts,
                             worst->packet ? worst->packet->dataLength : 0, head);
                }
            }
        }

        /* @important (crowded-world disconnects): on localhost the RTT is ~20 ms,
           so ENet resent every unacknowledged packet after ~40-80 ms, doubling
           from there. While the game froze 1-3 s loading a busy world, the
           same ~60 KB went out 6-7 times ("lost 1861 of 2625"), its UDP
           receive buffer overflowed, our acks to it were dropped as well and
           the game gave up on the proxy. Resends now wait at least ~620 ms
           (rtt + 4 x variance). */
        {
            ENetPeer* c = nullptr; ENetPeer* s = nullptr;
            CurrentPeers(c, s);
            if (c && c->state == ENET_PEER_STATE_CONNECTED && c->roundTripTimeVariance < 150) c->roundTripTimeVariance = 150;
            /* @important (crowded-world disconnects, 16.12 logs): the 32 KB window
               set at connect does not hold, ENet recalculates it (48 KB was in
               flight at t+2 s). While the game froze loading the world its socket
               dropped that burst, it then held hundreds of later packets waiting
               for the lost ones and never acknowledged their resends: the
               ordered channel deadlocked and the game was dropped. Re-applied
               every turn and kept small, so a frozen game is never sent more
               than it can buffer (simulated: 32 KB deadlocks, 12 KB deadlocks a game
               buffering 16 KB, 8 KB never did). 8 KB per ~10 ms round trip is still
               ~800 KB/s, far above what any world needs. */
            if (c && c->state == ENET_PEER_STATE_CONNECTED && c->windowSize > 8192) c->windowSize = 8192;
        }
        if (PROXY_HOST) enet_host_flush(PROXY_HOST);
        if (SERVER_HOST) enet_host_flush(SERVER_HOST);

        /* The real server never answered: say so and let the game retry. */
        if (pendingServer && std::chrono::steady_clock::now() - pendingSince > std::chrono::seconds(7)) {
            LOG_USER_ERROR("The Growtopia server is not answering. The game will retry; if it keeps happening, Growtopia may be down.");
            userConnected = false;
            LOG_ERROR("The real server {} did not answer within 7 s. The game is told to retry. "
                      "If this repeats: Growtopia may be down, or your connection blocks UDP.", serverText());
            enet_peer_reset(pendingServer);
            if (pendingClient) enet_peer_disconnect_now(pendingClient, 0);
            client_to_server.erase(pendingClient);
            server_to_client.erase(pendingServer);
            pendingServer = pendingClient = nullptr;
        }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}