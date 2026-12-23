#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ENET/enet.h"

class VariantList;

/* Features in this build: /farm, fast vend (/fastvend) and self-visible
   clothing (/equip, /unequip). */
class PlayerState {
public:
    int userID = -1;
    std::string tankIDName = "";
    int player_age = 0;

    std::atomic<int> netID = -1;
    std::string world = "";

    struct Position {
        std::atomic<float> x = 0.0f;
        std::atomic<float> y = 0.0f;
    } position;

    struct Inventory {
        static constexpr int MAX_STACK = 200;
        int size = 16;
        std::unordered_map<int, int> items;

        int GetCount(int id) const;
        bool HasItem(int id) const;
        void AddItem(int id, int count);
        void RemoveItem(int id, int count);
        void ResetInventory(int newSize, const std::vector<std::pair<int, int>>& itemsVec);
        int TotalCount() const;
    };

    struct Autofarm {
        std::atomic<bool> running = false;
        std::atomic<int> generation = 0;  /* bumped on stop: a quick stop/start never leaves two workers */

        /* Block chosen in /autofarm (by name). Network thread only. */
        int selectedId = -1;

        /* Set by StartFarm() for the current run. */
        int id = -1;
        float X = -1.00f, Y = -1.00f;   /* where you stood when /farm started */
        int punchX = -1, punchY = -1;   /* first tile in front of you */
        int punchX2 = -1, punchY2 = -1; /* second tile in front of you */
        bool dual = false;
        bool facingLeft = false;

        /* Punches needed to break the farmed block: block_health / 6 from
           items.dat (Dirt 3, Grass 2, Rock 10). */
        int breakHits = 3;

        /* What the server sent back for the farm tiles ([0] first, [1] second).
           Whether the server echoes our own actions decides if the proxy has to
           draw them on our screen. echo*: -1 unknown, 0 no, 1 yes. */
        std::atomic<int> srvDamage[2]{}, srvBreak[2]{}, srvPlace[2]{};
        std::atomic<int> echoDamage = -1, echoBreak = -1, echoPlace = -1;

        std::thread worker;
    }; Autofarm autofarm;

    /* ---- human packets -----------------------------------------------------
       The last punch and the last place you did by hand, byte for byte: the
       tile request and the movement packet the client sent right after it
       (that one carries the arm animation the server shows to everybody).
       The farm replays these with only tile, item and facing changed, so the
       server sees exactly what your client sends when you do it yourself. */
    struct HumanPackets {
        std::mutex mtx;
        std::vector<uint8_t> punchTile, punchState, placeTile, placeState;
        int pendingKind = 0;  /* 1 punch, 2 place: waiting for its movement packet */
        int pendingX = -1, pendingY = -1;
        std::chrono::steady_clock::time_point pendingAt{};
    }; HumanPackets human;

    std::atomic<bool> facingLeft = false;  /* from your own movement packets */

    /* ---- fast vend ---------------------------------------------------------
       /fastvend arms it. The next purchase you make by hand is recorded: the
       packet that opened the machine and every dialog_return of the vending
       dialog (the buy, plus a confirmation step if the server asks for one).
       After that the worker replays the sequence, waiting for the server's
       answer at every step instead of sleeping for a fixed time. */
    struct Vend {
        std::atomic<bool> armed = false;    /* /fastvend is on: wrenching a machine buys */
        std::mutex mtx;                     /* guards everything below */
        int buyCount = 1;                   /* amount bought per wrench */
        std::chrono::steady_clock::time_point stage1At{};  /* purchase window answered, waiting for the confirmation */
        std::atomic<int> bought = 0;        /* confirmed purchases since the proxy started */
    }; Vend vend;

    /* ---- self-visible clothing ---------------------------------------------
       Only the local client is told about these items; the server and every
       other player keep seeing your real clothes. Touched only on the network
       thread (commands and server packets both run there). */
    struct Visual {
        static constexpr int SLOTS = 10;      /* clothing:: hair .. ances */
        std::array<int, SLOTS> overrides{};   /* 0 = no override for that slot */
        std::vector<uint8_t> lastClothing;    /* last real OnSetClothing for us, as sent by the server */
        std::vector<uint8_t> lastState;       /* last real SET_CHARACTER_STATE for us (punch effect) */
        int manualEffect = -1;                /* effect picked by hand in the window, -1 = automatic */
        int lastEquipped = 0;                 /* item "Save" stores the effect for */
    }; Visual visual;

private:
    Inventory inventory;
    mutable std::mutex inventoryMutex;  /* network thread writes, workers read */

public:
    void Reset();

    int TotalItemCount() const;
    int GetItemCount(int id) const;
    bool HasItem(int id) const;
    void AddItem(int id, int count);
    void RemoveItem(int id, int count);
    void ResetInventory(int newSize, const std::vector<std::pair<int, int>>& itemsVec);

    void Punch(float X, float Y, int punchX, int punchY, ENetPeer* SERVER, bool left = false);
    void Place(int id, float X, float Y, int punchX, int punchY, ENetPeer* SERVER, bool left = false);

    /* Punch/place using a byte-for-byte copy of your own last punch/place
       when one was captured (same as auto-farm), else a generic packet.
       Caller holds Network.peer_mutex. */
    void HumanAction(bool punch, int id, int px, int py, bool left, ENetPeer* SERVER);

    bool AutofarmReady();
    std::string StartFarm(ENetPeer* CLIENT, ENetPeer* SERVER);  /* "" = started, else why not */
    void StopFarm();
    void OnClientTilePacket(const uint8_t* data, size_t len, int item, int tileX, int tileY);
    void OnClientStatePacket(const uint8_t* data, size_t len, int charState, float x, float y, int tileX, int tileY);
    bool HasHumanPackets();
    std::vector<std::pair<int, int>> InventorySnapshot() const;
    void AutoFarm(ENetPeer* CLIENT, ENetPeer* SERVER);
    void OnServerTileEvent(int packetType, int plantingTree, int punchX, int punchY);
    static int BreakHitsFor(int itemId);  /* network thread only (reads items) */

    /* --- fast vend ------------------------------------------------------- */
    void ToggleFastVend(int buyCount, ENetPeer* CLIENT);
    void StopVend(const std::string& reason);
    void OnClientTileAction(const uint8_t* data, size_t len, int tileX, int tileY);
    void OnClientVendReturn(const std::string& text);
    bool OnServerVendDialog(const std::string& dialog, ENetPeer* SERVER);  /* true = answered, hide it */
    void OnServerText(const std::string& text);

    /* --- self-visible clothing ------------------------------------------- */
    static bool SlotPosition(int slot, size_t& argIndex, int& component);
    static const char* SlotName(int slot);
    void ApplyClothingOverrides(VariantList& clothing) const;
    bool RefreshVisualClothing(ENetPeer* CLIENT);  /* false: no real clothing seen yet */
    int VisualEffect() const;                      /* punch effect to show, -1 = leave the server's */
    void PatchCharacterState(uint8_t* data, size_t len) const;
};

extern PlayerState Player;
