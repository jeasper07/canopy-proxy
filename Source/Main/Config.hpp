#pragma once

#include <unordered_map>
#include <algorithm>
#include <string>
#include "../Network/Network.hpp"


struct gMain {
    std::string NAME = "Canopy Proxy";
    std::string VERSION = "1.0";
    bool BASIC_LOGS = false;
};
inline gMain Main;


struct gLocal {
	std::string IP = "127.0.0.1";
	uint16_t TCP = 443;
	uint16_t UDP = 17123;
};
inline gLocal Local;


struct gServer {
	/* @important: Fetching from www.growtopia2.com(do not change) */
	std::string IP = ""; // empty if real gt
	uint16_t UDP = -1; // -1 if real gt
};
inline gServer Server;


struct gClient {
    /* @important: these are only a fallback for the startup probe.
       The authoritative values are the ones the game client itself sends to
       /growtopia/server_data.php -- HttpManager::Fetcher() forwards that body
       verbatim. Hard-coding them here is exactly what broke the upstream build
       when Growtopia moved from 5.61/225 to 5.62/228: the proxy kept asking for
       the old protocol and the login never lined up. */
    std::string VERSION = "5.63";
    std::string PROTOCOL = "228";   /* @info: current live protocol */
    std::string PLATFORM = "0,1,1"; /* @info: Don't change if you are on 'Windows' */
};
inline gClient Client;


struct gFarm {
    /* /farm plants two adjacent blocks and breaks both in a loop.
       Falls back to the single-block behaviour until a second tile is learned. */
    bool DUAL_BLOCKS = true;

    /* Draw the farm on your own screen: block breaking (cracks + removal),
       block placing and your character's punch/place movement. Only used for
       what the server does not already send back to you, so nothing appears
       twice. Other players always see the real thing from the server. */
    bool SHOW_ANIMATIONS = true;

    /* How long to wait for the server's echo before drawing it ourselves
       (only while it is still unknown whether the server echoes at all). */
    int ECHO_WAIT_MS = 200;

    /* Log every tile packet the server sends for the farm tiles. */
    bool DEBUG_ECHO = false;
};
inline gFarm Farm;


struct gVend {
    /* Fast vend: type /fastvend, then buy once by hand. The proxy records what
       your client sent for that purchase (the click that opened the machine and
       every dialog_return of the vending dialog) and replays it until the
       inventory is full or the locks run out. Nothing here depends on a guessed
       packet layout. /fastvend again stops it. */
    bool ENABLED = true;

    /* After your manual purchase, wait this long for further dialog steps (a
       confirmation dialog) before the loop starts. Raise it if you are slow to
       click the confirmation. */
    int SETTLE_MS = 2000;

    /* Re-open the machine before every purchase by replaying your click. Turn
       off only if your server accepts dialog_return without an open dialog. */
    bool REOPEN_DIALOG = true;

    /* How long to wait for the server to show the vending dialog. */
    int DIALOG_TIMEOUT_MS = 1500;

    /* How long to wait for the purchase result (inventory/lock change or a
       "bought" message) before the attempt counts as failed. */
    int RESULT_TIMEOUT_MS = 1500;

    /* Pause between two purchases. Lower = faster, but the server rate-limits
       dialog spam; 100-200 ms is a sensible range. */
    int STEP_DELAY_MS = 200;  /* was 120: rapid-fire dialog answers are an easy pattern to flag */

    /* Stop after this many failed attempts in a row. */
    int MAX_FAILS = 3;

    /* Currency watched for "did the purchase go through": 242 = World Lock. */
    int LOCK_ITEM_ID = 242;
};
inline gVend VendCfg;


inline bool ShouldLogNetMessage(int type, int extra = 0) {
    /* @important: Customize the Logging System
        return true = print
        return false = !print
    */

    /* Quiet by default: printing every packet in hex slowed the network
       thread down, and NET_MESSAGE_GENERIC_TEXT from the client carries your
       login token - it must not end up in proxy.log. Turn single types on
       here when you need them for debugging. */
    switch (type) {
        case Network.NET_MESSAGE_SERVER_HELLO: return false;
        case Network.NET_MESSAGE_GENERIC_TEXT: return false;
        case Network.NET_MESSAGE_GAME_MESSAGE: return true;
        case Network.NET_MESSAGE_GAME_PACKET:  return false;
        case Network.NET_MESSAGE_ERROR: return true;
        case Network.NET_MESSAGE_TRACK: return false;
        case Network.NET_MESSAGE_CLIENT_LOG_REQUEST: return false;
        case Network.NET_MESSAGE_CLIENT_LOG_RESPONSE: return false;
        case Network.NET_MESSAGE_UNKNOWN:
        default: return true;
    }
}