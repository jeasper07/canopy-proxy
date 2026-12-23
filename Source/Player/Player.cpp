#include "Player.hpp"
#include "../Packets/Packets.hpp"
#include "../Packets/Variant.hpp"
#include "../Network/Handler.hpp"
#include "../Network/Network.hpp"
#include "../Functions/Functions.hpp"
#include "../Main/Config.hpp"
#include "../Items/Items.hpp"
#include "PunchFx.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <random>
#include <cmath>
#include <cstring>

PlayerState Player;

namespace {

void Notify(ENetPeer* CLIENT, const std::string& text) {
    if (!CLIENT) return;
    GamePacket<OnConsoleMessage> p;
    p.text = text;
    SendGamePacket(CLIENT, p);
}

std::string Lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

/* Poll `done` until it is true or `timeoutMs` passes; also gives up as soon as
   `alive` turns false. */
bool WaitFor(const std::function<bool()>& done, const std::function<bool()>& alive, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (alive()) {
        if (done()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

/* Replace the value of `key|value` in a dialog_return text. */
void ReplaceField(std::string& text, const std::string& key, const std::string& value) {
    const std::string needle = key + "|";
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        if (pos == 0 || text[pos - 1] == '\n') {
            const size_t start = pos + needle.size();
            size_t end = text.find_first_of("|\n", start);
            if (end == std::string::npos) end = text.size();
            text.replace(start, end - start, value);
            return;
        }
        pos += needle.size();
    }
}

/* Integer value of a line-anchored `key|value` field. Unlike
   Packet::ExtractValue it accepts the trailing `|` dialog_return uses
   ("tilex|12|"). */
int FieldInt(const std::string& text, const std::string& key, int def) {
    const std::string needle = key + "|";
    size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        if (pos == 0 || text[pos - 1] == '\n') {
            const size_t start = pos + needle.size();
            size_t end = text.find_first_of("|\n", start);
            if (end == std::string::npos) end = text.size();
            const std::string v = text.substr(start, end - start);
            if (v.empty() || v.size() > 9) return def;
            size_t i = (v[0] == '-') ? 1 : 0;
            if (i == v.size()) return def;
            for (; i < v.size(); ++i) if (!std::isdigit(static_cast<unsigned char>(v[i]))) return def;
            return std::stoi(v);
        }
        pos += needle.size();
    }
    return def;
}

}  // namespace

void PlayerState::Reset() {
    userID = -1;
    tankIDName.clear();
    player_age = 0;
    netID = -1;
    world.clear();

    position.x = 0.0f;
    position.y = 0.0f;

    {
        std::lock_guard<std::mutex> lock(inventoryMutex);
        inventory.items.clear();
        inventory.size = 16;
    }

    StopFarm();
    position.x = 0.0f;
    position.y = 0.0f;

    StopVend("");

    /* Visual overrides survive a world change on purpose; only the cached real
       clothing is dropped because it belongs to the old session. */
    visual.lastClothing.clear();
    visual.lastState.clear();
}

// ---------------- Inventory ----------------
int PlayerState::Inventory::GetCount(int id) const {
    auto it = items.find(id);
    if (it != items.end()) return it->second;
    return 0;
}

bool PlayerState::Inventory::HasItem(int id) const {
    return items.find(id) != items.end();
}

void PlayerState::Inventory::AddItem(int id, int count) {
    if (count <= 0) return;
    auto it = items.find(id);
    if (it != items.end()) {
        it->second = std::min(it->second + count, MAX_STACK);
        return;
    }
    if (items.size() >= static_cast<size_t>(size)) return;
    items[id] = std::min(count, MAX_STACK);
}

void PlayerState::Inventory::RemoveItem(int id, int count) {
    if (count <= 0) return;
    auto it = items.find(id);
    if (it == items.end()) return;
    const int newCount = it->second - count;
    if (newCount <= 0) items.erase(it);
    else it->second = newCount;
}

void PlayerState::Inventory::ResetInventory(int newSize, const std::vector<std::pair<int, int>>& itemsVec) {
    items.clear();
    size = newSize;
    for (const auto& [id, count] : itemsVec) AddItem(id, count);
}

int PlayerState::Inventory::TotalCount() const {
    int total = 0;
    for (const auto& [id, count] : items) total += count;
    return total;
}

// ---------------- PlayerState public ----------------
int PlayerState::TotalItemCount() const { std::lock_guard<std::mutex> l(inventoryMutex); return inventory.TotalCount(); }
int PlayerState::GetItemCount(int id) const { std::lock_guard<std::mutex> l(inventoryMutex); return inventory.GetCount(id); }
bool PlayerState::HasItem(int id) const { std::lock_guard<std::mutex> l(inventoryMutex); return inventory.HasItem(id); }
void PlayerState::AddItem(int id, int count) { std::lock_guard<std::mutex> l(inventoryMutex); inventory.AddItem(id, count); }
void PlayerState::RemoveItem(int id, int count) { std::lock_guard<std::mutex> l(inventoryMutex); inventory.RemoveItem(id, count); }
void PlayerState::ResetInventory(int newSize, const std::vector<std::pair<int, int>>& items) {
    std::lock_guard<std::mutex> l(inventoryMutex);
    inventory.ResetInventory(newSize, items);
}

// ---------------- farm ----------------
void PlayerState::Punch(float X, float Y, int punchX, int punchY, ENetPeer* SERVER, bool left) {
    const int facing = left ? 0x10 : 0;
    PlayerMovingPacket firstPunch;
    firstPunch
        .PacketType(Network.PACKET_TILE_CHANGE_REQUEST)
        .CharacterState(facing)
        .PlantingTree(18)
        .Position(X, Y)
        .Punch(punchX, punchY)
        .Send(SERVER);

    PlayerMovingPacket secondPunch;
    secondPunch
        .PacketType(Network.PACKET_STATE)
        .CharacterState(2592 | facing)
        .Position(X, Y)
        .Punch(punchX, punchY)
        .Send(SERVER);
}

void PlayerState::Place(int id, float X, float Y, int punchX, int punchY, ENetPeer* SERVER, bool left) {
    const int facing = left ? 0x10 : 0;
    PlayerMovingPacket firstPlace;
    firstPlace
        .PacketType(Network.PACKET_TILE_CHANGE_REQUEST)
        .CharacterState(facing)
        .PlantingTree(id)
        .Position(X, Y)
        .Punch(punchX, punchY)
        .Send(SERVER);

    PlayerMovingPacket secondPlace;
    secondPlace
        .PacketType(Network.PACKET_STATE)
        .CharacterState(3104 | facing)
        .PlantingTree(id)
        .Position(X, Y)
        .Punch(punchX, punchY)
        .Send(SERVER);
}

bool PlayerState::AutofarmReady() {
    return autofarm.id > 0 && autofarm.punchX >= 0 && autofarm.punchY >= 0;
}

std::vector<std::pair<int, int>> PlayerState::InventorySnapshot() const {
    std::lock_guard<std::mutex> l(inventoryMutex);
    std::vector<std::pair<int, int>> out(inventory.items.begin(), inventory.items.end());
    std::sort(out.begin(), out.end());
    return out;
}

void PlayerState::StopFarm() {
    autofarm.running = false;
    ++autofarm.generation;
    autofarm.id = -1;
    autofarm.X = autofarm.Y = -1.0f;
    autofarm.punchX = autofarm.punchY = -1;
    autofarm.punchX2 = autofarm.punchY2 = -1;
    autofarm.dual = false;
}

/* Network thread. Places the selected block on the tile(s) in front of you,
   in the direction you are facing, then breaks and replants them. */
std::string PlayerState::StartFarm(ENetPeer* CLIENT, ENetPeer* SERVER) {
    if (autofarm.selectedId <= 0) return "Pick a block first: /autofarm";
    if (position.x <= 0.0f || position.y <= 0.0f) return "Your position is not known yet - take one step and try again.";
    /* No refusal on the backpack copy here: it can be out of date. If there
       really are no blocks, the farm stops itself after two empty rounds. */

    StopFarm();

    const float x = position.x, y = position.y;
    const bool left = facingLeft;
    const int dir = left ? -1 : 1;
    /* colrect is 20x30 from the top-left corner: the tile under its centre. */
    const int tx = static_cast<int>((x + 10.0f) / 32.0f);
    const int ty = static_cast<int>((y + 15.0f) / 32.0f);

    autofarm.id = autofarm.selectedId;
    autofarm.breakHits = BreakHitsFor(autofarm.id);
    autofarm.X = x;
    autofarm.Y = y;
    autofarm.facingLeft = left;
    autofarm.punchX = tx + dir;
    autofarm.punchY = ty;
    autofarm.dual = Farm.DUAL_BLOCKS;
    autofarm.punchX2 = autofarm.dual ? tx + 2 * dir : -1;
    autofarm.punchY2 = autofarm.dual ? ty : -1;

    autofarm.running = true;
    std::thread(&PlayerState::AutoFarm, this, CLIENT, SERVER).detach();
    return {};
}

void PlayerState::OnClientTilePacket(const uint8_t* data, size_t len, int item, int tileX, int tileY) {
    if (!data || len < 60) return;
    const int kind = item == 18 ? 1 : (item > 0 && item != 32 ? 2 : 0);
    if (!kind) return;
    std::lock_guard<std::mutex> lock(human.mtx);
    (kind == 1 ? human.punchTile : human.placeTile).assign(data, data + len);
    human.pendingKind = kind;
    human.pendingX = tileX;
    human.pendingY = tileY;
    human.pendingAt = std::chrono::steady_clock::now();
}

void PlayerState::OnClientStatePacket(const uint8_t* data, size_t len, int charState, float x, float y, int tileX, int tileY) {
    facingLeft = (charState & 0x10) != 0;

    /* The movement packet right after a punch/place carries its animation. */
    if (data && len >= 60) {
        std::lock_guard<std::mutex> lock(human.mtx);
        if (human.pendingKind &&
            std::chrono::steady_clock::now() - human.pendingAt < std::chrono::milliseconds(400) &&
            ((tileX == human.pendingX && tileY == human.pendingY) || tileX <= 0)) {
            (human.pendingKind == 1 ? human.punchState : human.placeState).assign(data, data + len);
            human.pendingKind = 0;
        }
    }

    if (x <= 0.0f || y <= 0.0f) return;
    position.x = x;
    position.y = y;

    /* You walked away: the farm stops instead of freezing you in place. */
    if (autofarm.running && autofarm.X > 0.0f &&
        (std::fabs(x - autofarm.X) > 12.0f || std::fabs(y - autofarm.Y) > 12.0f)) {
        StopFarm();
        ENetPeer *client = nullptr, *server = nullptr;
        Network.CurrentPeers(client, server);
        Notify(client, "Auto-farm `4stopped``: you moved. /farm starts it again from where you stand.");
    }
}

bool PlayerState::HasHumanPackets() {
    std::lock_guard<std::mutex> lock(human.mtx);
    return !human.punchTile.empty() && !human.placeTile.empty();
}

int PlayerState::BreakHitsFor(int itemId) {
    /* items.dat stores block_health as hits * 6 (Dirt 18 -> 3, Rock 60 -> 10). */
    if (itemId > 0 && static_cast<size_t>(itemId) < items.size() && items[itemId].id == itemId) {
        const int health = items[itemId].hits;
        if (health > 0) return std::clamp((health + 5) / 6, 1, 60);
    }
    return 3;
}

void PlayerState::OnServerTileEvent(int packetType, int plantingTree, int punchX, int punchY) {
    if (!autofarm.running) return;

    int k = -1;
    if (punchX == autofarm.punchX && punchY == autofarm.punchY) k = 0;
    else if (autofarm.dual && punchX == autofarm.punchX2 && punchY == autofarm.punchY2) k = 1;
    if (k < 0) return;

    if (Farm.DEBUG_ECHO) LOG_INFO("farm echo: tile {} type {} item {}", k, packetType, plantingTree);

    if (packetType == Network.PACKET_TILE_APPLY_DAMAGE) ++autofarm.srvDamage[k];
    else if (packetType == Network.PACKET_TILE_CHANGE_REQUEST) {
        if (plantingTree == 18) ++autofarm.srvBreak[k];
        else if (plantingTree > 0) ++autofarm.srvPlace[k];
    }
}

namespace {

/* Copy of a recorded client packet with tile, position, item and facing
   replaced. Offsets are tank-header offsets + 4 (message type). */
std::vector<uint8_t> Retarget(const std::vector<uint8_t>& raw, float x, float y, int px, int py, int item, bool left) {
    std::vector<uint8_t> p(raw);
    if (p.size() < 60) return {};
    auto put = [&](size_t off, auto v) { std::memcpy(p.data() + 4 + off, &v, sizeof(v)); };
    int flags = 0;
    std::memcpy(&flags, p.data() + 4 + 0x0C, 4);
    flags = left ? (flags | 0x10) : (flags & ~0x10);
    put(0x0C, flags);
    int oldItem = 0;
    std::memcpy(&oldItem, p.data() + 4 + 0x14, 4);
    if (item > 0 && oldItem != 0) put(0x14, item);
    put(0x18, x);
    put(0x1C, y);
    put(0x2C, px);
    put(0x30, py);
    return p;
}

void SendRaw(ENetPeer* peer, const std::vector<uint8_t>& bytes) {
    if (!peer || bytes.empty()) return;
    ENetPacket* p = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
    if (p) enet_peer_send(peer, 0, p);
}

}  // namespace

void PlayerState::AutoFarm(ENetPeer* /*CLIENT*/, ENetPeer* /*SERVER*/) {
    const int myGeneration = autofarm.generation;
    auto farming = [&] { return autofarm.running && autofarm.generation == myGeneration; };
    std::random_device rd;
    std::mt19937 gen(rd());
    /* Human pace, never metronome-exact: ~3.5-4.5 hits/s, and every 25-60
       cycles a short pause like someone glancing at chat. */
    std::uniform_int_distribution<int> punchDelay(215, 290);
    std::uniform_int_distribution<int> placeDelay(240, 340);
    std::uniform_int_distribution<int> breakEvery(25, 60);
    std::uniform_int_distribution<int> breakLength(700, 2200);
    int cyclesUntilBreak = breakEvery(gen);

    const int id = autofarm.id;
    const float X = autofarm.X, Y = autofarm.Y;
    const bool left = autofarm.facingLeft;
    struct Tile { int x, y; };
    std::vector<Tile> tiles{ { autofarm.punchX, autofarm.punchY } };
    if (autofarm.dual) tiles.push_back({ autofarm.punchX2, autofarm.punchY2 });

    auto sleepMs = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };

    auto withPeers = [&](auto&& fn) {
        std::lock_guard<std::recursive_mutex> lock(Network.peer_mutex);
        ENetPeer *client = nullptr, *server = nullptr;
        Network.CurrentPeers(client, server);
        fn(client, server);
    };

    auto notify = [&](const std::string& text) {
        ENetPeer *client = nullptr, *server = nullptr;
        Network.CurrentPeers(client, server);
        Notify(client, text);
    };

    {
        const bool human_ = HasHumanPackets();
        notify(std::string("Auto-farm `2started``: ") + (tiles.size() == 2 ? "2 blocks" : "1 block") +
               " in front of you. Moving stops it." +
               (human_ ? "" : " `o(Punch and place once by hand so the farm copies your exact movement.)"));
    }

    /* Wait (at most ECHO_WAIT_MS) for a server counter to move. */
    auto serverEchoes = [&](std::atomic<int>& flag, const std::atomic<int>& counter, int before) {
        if (flag == 1) return true;
        if (flag == 0) return counter != before;
        const bool seen = WaitFor([&] { return counter != before; }, farming, Farm.ECHO_WAIT_MS);
        flag = seen ? 1 : 0;
        LOG_INFO("farm: server {} our own action", seen ? "echoes" : "does not echo");
        return seen;
    };

    /* What the server would show everyone else, drawn for our own screen only
       when the server does not send it back to us. */
    auto drawTile = [&](int type, int item, int px, int py) {
        if (!Farm.SHOW_ANIMATIONS) return;
        withPeers([&](ENetPeer* client, ENetPeer*) {
            if (!client) return;
            PlayerMovingPacket p;
            p.PacketType(type).NetID(netID).PlantingTree(item).Position(X, Y).Punch(px, py).Send(client);
        });
    };

    auto drawMove = [&](ENetPeer* client, int state, int item, int px, int py) {
        if (!client || !Farm.SHOW_ANIMATIONS) return;
        PlayerMovingPacket p;
        p.PacketType(Network.PACKET_STATE).NetID(netID).CharacterState(state | (left ? 0x10 : 0))
         .PlantingTree(item).Position(X, Y).Punch(px, py).Send(client);
    };

    /* One action, sent the way a human's client sends it. */
    auto act = [&](bool punch, int px, int py) {
        std::vector<uint8_t> tile, state;
        {
            std::lock_guard<std::mutex> lock(human.mtx);
            tile = punch ? human.punchTile : human.placeTile;
            state = punch ? human.punchState : human.placeState;
        }
        const int item = punch ? 18 : id;
        withPeers([&](ENetPeer* client, ENetPeer* server) {
            if (!server) return;
            if (!tile.empty()) {
                SendRaw(server, Retarget(tile, X, Y, px, py, item, left));
                if (!state.empty()) SendRaw(server, Retarget(state, X, Y, px, py, item, left));
                else {
                    PlayerMovingPacket p;
                    p.PacketType(Network.PACKET_STATE).CharacterState((punch ? 2592 : 3104) | (left ? 0x10 : 0))
                     .PlantingTree(punch ? 0 : id).Position(X, Y).Punch(px, py).Send(server);
                }
            } else if (punch) Punch(X, Y, px, py, server, left);
            else Place(id, X, Y, px, py, server, left);
            drawMove(client, punch ? 2592 : 3104, punch ? 0 : id, px, py);
        });
    };

    auto breakTile = [&](int k) {
        const int px = tiles[k].x, py = tiles[k].y;
        const int hits = std::max(1, autofarm.breakHits);
        const int breaksBefore = autofarm.srvBreak[k];

        for (int i = 0; farming(); ++i) {
            const int damageBefore = autofarm.srvDamage[k];
            act(true, px, py);
            if (!serverEchoes(autofarm.echoDamage, autofarm.srvDamage[k], damageBefore))
                drawTile(Network.PACKET_TILE_APPLY_DAMAGE, 6, px, py);  /* cracks */
            sleepMs(punchDelay(gen));

            if (autofarm.srvBreak[k] != breaksBefore) { autofarm.echoBreak = 1; return; }
            if (i + 1 >= hits) {
                if (autofarm.echoBreak == 1) {
                    if (i + 1 >= hits + 3) return;  /* lag margin */
                    continue;
                }
                if (!serverEchoes(autofarm.echoBreak, autofarm.srvBreak[k], breaksBefore))
                    drawTile(Network.PACKET_TILE_CHANGE_REQUEST, 18, px, py);  /* block disappears */
                return;
            }
        }
    };

    auto placeTile = [&](int k) {
        const int px = tiles[k].x, py = tiles[k].y;
        const int placesBefore = autofarm.srvPlace[k];
        act(false, px, py);
        if (!serverEchoes(autofarm.echoPlace, autofarm.srvPlace[k], placesBefore))
            drawTile(Network.PACKET_TILE_CHANGE_REQUEST, id, px, py);  /* block appears */
        sleepMs(placeDelay(gen));
    };

    /* The proxy's copy of the backpack can lag behind (pickups it did not
       see), so it alone never stops the farm: only when it says "none" AND
       the server accepted no placement for two rounds in a row. */
    std::string why;
    int emptyRounds = 0;
    while (farming()) {
        if (--cyclesUntilBreak <= 0) { sleepMs(breakLength(gen)); cyclesUntilBreak = breakEvery(gen); }
        if (!farming()) break;
        const bool copySaysNone = TotalItemCount() > 0 && !HasItem(id);
        int placedBefore = 0;
        for (size_t k = 0; k < tiles.size(); ++k) placedBefore += autofarm.srvPlace[k];
        for (size_t k = 0; k < tiles.size() && farming(); ++k) placeTile(static_cast<int>(k));
        for (size_t k = 0; k < tiles.size() && farming(); ++k) breakTile(static_cast<int>(k));
        int placedAfter = 0;
        for (size_t k = 0; k < tiles.size(); ++k) placedAfter += autofarm.srvPlace[k];
        const bool serverPlaced = placedAfter != placedBefore;

        if (serverPlaced) {
            emptyRounds = 0;
            if (copySaysNone) AddItem(id, 1);  /* we clearly still have some: repair the copy */
        } else if (copySaysNone) {
            /* Server never echoes our own placements: the copy is all we have. */
            if (autofarm.echoPlace == 0 || ++emptyRounds >= 2) { why = "Auto-farm `4stopped``: no blocks left."; break; }
        }
    }

    if (!why.empty() && farming()) {
        StopFarm();
        notify(why);
    }
}

// ---------------- fast vend ----------------
/* Quick buy: set the amount, then wrench a vending machine. Its window never
   opens - the proxy answers it (and the confirmation that follows) with that
   amount. Every field the server put in the window (embed_data: position,
   price, item) is sent back as it came, so nothing about the machine is
   guessed. One wrench = one purchase. The dialogs and answers are logged so
   a server-side change shows up in proxy.log. */
void PlayerState::ToggleFastVend(int buyCount, ENetPeer* CLIENT) {
    if (vend.armed) { StopVend("Fast vend: `4off``."); return; }
    if (buyCount < 1) { Notify(CLIENT, "Fast vend: set an amount (1 or more) first."); return; }
    {
        std::lock_guard<std::mutex> lock(vend.mtx);
        vend.buyCount = buyCount;
        vend.stage1At = {};
    }
    vend.armed = true;
    Notify(CLIENT, "Fast vend: `2on``. Wrench a vending machine to buy `w" + std::to_string(buyCount) +
                   "`` right away (no window). /fastvend turns it off.");
}

void PlayerState::StopVend(const std::string& reason) {
    const bool wasArmed = vend.armed.exchange(false);
    if (wasArmed && !reason.empty()) {
        ENetPeer *client = nullptr, *server = nullptr;
        Network.CurrentPeers(client, server);
        Notify(client, reason);
    }
}

void PlayerState::OnClientTileAction(const uint8_t*, size_t, int, int) {}
void PlayerState::OnClientVendReturn(const std::string&) {}
void PlayerState::OnServerText(const std::string&) {}

bool PlayerState::OnServerVendDialog(const std::string& dialog, ENetPeer* SERVER) {
    if (!vend.armed || !SERVER) return false;

    std::vector<std::pair<std::string, std::string>> embed;
    bool amountBox = false, verify = false;
    size_t pos = 0;
    while (pos < dialog.size()) {
        size_t end = dialog.find('\n', pos);
        if (end == std::string::npos) end = dialog.size();
        std::string line = dialog.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("embed_data|", 0) == 0) {
            const size_t a = 11, b = line.find('|', a);
            if (b == std::string::npos) continue;
            std::string value = line.substr(b + 1);
            if (!value.empty() && value.back() == '|') value.pop_back();
            const std::string key = line.substr(a, b - a);
            if (key == "verify") verify = true;
            embed.emplace_back(key, value);
        } else if (line.rfind("add_text_input|buycount|", 0) == 0) {
            amountBox = true;
        }
    }

    int amount;
    bool stage2;
    {
        std::lock_guard<std::mutex> lock(vend.mtx);
        amount = vend.buyCount;
        const bool justBought = vend.stage1At.time_since_epoch().count() != 0 &&
            std::chrono::steady_clock::now() - vend.stage1At < std::chrono::seconds(4);
        /* The confirmation: no amount box, and only right after our own answer. */
        stage2 = !amountBox && justBought && (verify || dialog.find("end_dialog|vending") != std::string::npos);
        if (amountBox) vend.stage1At = std::chrono::steady_clock::now();
        else if (stage2) vend.stage1At = {};
    }
    if (!amountBox && !stage2) {
        /* Your own machine, an empty one, or something new: show it. */
        LOG_INFO("vend: window shown (not a purchase window):\n{}", dialog);
        return false;
    }

    std::string text = "action|dialog_return\ndialog_name|vending\n";
    bool hasCount = false;
    for (const auto& [k, v] : embed) {
        if (k == "buycount") hasCount = true;
        text += k + "|" + v + "|\n";
    }
    if (!hasCount) text += "buycount|" + std::to_string(amount) + "|\n";

    LOG_INFO("vend: {} window answered with:\n{}", stage2 ? "confirmation" : "purchase", text);
    {
        std::lock_guard<std::recursive_mutex> lock(Network.peer_mutex);
        SendPacket(SERVER, Network.NET_MESSAGE_GENERIC_TEXT, text.c_str(), text.size());
    }
    if (stage2) ++vend.bought;
    return true;  /* hidden from the game */
}

// ---------------- self-visible clothing ----------------
/* OnSetClothing arguments: [1] hair/shirt/pants, [2] feet/face/hand,
   [3] back/mask/necklace, [4] skin colour, [5] ances/?/?.
   Slot numbers follow the items.dat clothing type (clothing:: enum). */
bool PlayerState::SlotPosition(int slot, size_t& argIndex, int& component) {
    switch (slot) {
        case 0: argIndex = 1; component = 0; return true;  /* hat / hair */
        case 1: argIndex = 1; component = 1; return true;  /* shirt */
        case 2: argIndex = 1; component = 2; return true;  /* pants */
        case 3: argIndex = 2; component = 0; return true;  /* feet */
        case 4: argIndex = 2; component = 1; return true;  /* face */
        case 5: argIndex = 2; component = 2; return true;  /* hand */
        case 6: argIndex = 3; component = 0; return true;  /* back */
        case 7: argIndex = 3; component = 1; return true;  /* mask / head */
        case 8: argIndex = 3; component = 2; return true;  /* necklace / charm */
        case 9: argIndex = 5; component = 0; return true;  /* ances */
        default: return false;
    }
}

const char* PlayerState::SlotName(int slot) {
    static const char* const names[] = { "hat", "shirt", "pants", "feet", "face", "hand", "back", "mask", "necklace", "ances" };
    return (slot >= 0 && slot < Visual::SLOTS) ? names[slot] : "?";
}

void PlayerState::ApplyClothingOverrides(VariantList& clothing) const {
    for (int slot = 0; slot < Visual::SLOTS; ++slot) {
        if (visual.overrides[slot] <= 0) continue;
        size_t arg = 0; int comp = 0;
        if (SlotPosition(slot, arg, comp)) clothing.SetVec3Component(arg, comp, static_cast<float>(visual.overrides[slot]));
    }
}

int PlayerState::VisualEffect() const {
    if (visual.manualEffect >= 0) return visual.manualEffect;
    /* Hand items first: that is where most punch effects come from. */
    static const int order[] = { 5, 1, 4, 7, 6, 8, 0, 2, 3, 9 };
    for (int slot : order) {
        const int id = visual.overrides[slot];
        if (id <= 0) continue;
        const int e = PunchFx.EffectFor(id);
        if (e > 0) return e;
    }
    return -1;
}

void PlayerState::PatchCharacterState(uint8_t* data, size_t len) const {
    const int e = VisualEffect();
    if (e >= 0 && data && len > PunchFxTable::EFFECT_OFFSET) data[PunchFxTable::EFFECT_OFFSET] = static_cast<uint8_t>(e);
}

bool PlayerState::RefreshVisualClothing(ENetPeer* CLIENT) {
    if (visual.lastClothing.empty() || !CLIENT) return false;
    VariantList v;
    if (!v.Parse(visual.lastClothing.data(), visual.lastClothing.size())) return false;
    ApplyClothingOverrides(v);
    std::lock_guard<std::recursive_mutex> lock(Network.peer_mutex);
    v.Send(CLIENT);

    /* The punch effect travels in the character state, not in the clothing. */
    if (!visual.lastState.empty()) {
        std::vector<uint8_t> state(visual.lastState);
        PatchCharacterState(state.data(), state.size());
        ENetPacket* p = enet_packet_create(state.data(), state.size(), ENET_PACKET_FLAG_RELIABLE);
        if (p) enet_peer_send(CLIENT, 0, p);
    }
    return true;
}

void PlayerState::HumanAction(bool punch, int id, int px, int py, bool left, ENetPeer* SERVER) {
    if (!SERVER) return;
    const float X = position.x, Y = position.y;
    std::vector<uint8_t> tile, state;
    {
        std::lock_guard<std::mutex> lock(human.mtx);
        tile = punch ? human.punchTile : human.placeTile;
        state = punch ? human.punchState : human.placeState;
    }
    const int item = punch ? 18 : id;
    if (tile.empty()) {
        if (punch) Punch(X, Y, px, py, SERVER, left);
        else Place(id, X, Y, px, py, SERVER, left);
        return;
    }
    SendRaw(SERVER, Retarget(tile, X, Y, px, py, item, left));
    if (!state.empty()) SendRaw(SERVER, Retarget(state, X, Y, px, py, item, left));
    else {
        PlayerMovingPacket p;
        p.PacketType(Network.PACKET_STATE).CharacterState((punch ? 2592 : 3104) | (left ? 0x10 : 0))
         .PlantingTree(punch ? 0 : id).Position(X, Y).Punch(px, py).Send(SERVER);
    }
}

