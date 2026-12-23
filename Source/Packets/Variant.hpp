#pragma once

/* Variant list of a PACKET_CALL_FUNCTION game packet (OnSendToServer, OnSpawn,
   OnSetClothing, OnDialogRequest, ...).

   Layout of the whole ENet packet:
     [0..3]   message type (4 = NET_MESSAGE_GAME_PACKET)
     [4..59]  56-byte tank header; [4] = packet type 1, [8..11] = netID,
              [56..59] = size of the extra data that follows
     [60]     number of arguments
     [61..]   arguments: u8 index, u8 type, payload

   Parse() keeps every argument's raw payload, so an argument the proxy does not
   touch is sent back byte-for-byte - including types and trailing arguments a
   newer client may add. Every read is bounds-checked: a malformed packet makes
   Parse() return false and the caller forwards the original untouched. */

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "ENET/enet.h"

class VariantList {
public:
    enum : uint8_t { FLOAT = 1, STRING = 2, VEC2 = 3, VEC3 = 4, UINT = 5, INT64 = 6, INT = 9 };

    struct Arg {
        uint8_t index = 0;
        uint8_t type = 0;
        std::vector<uint8_t> raw;  /* payload without index/type; strings keep their u32 length */
    };

    static constexpr size_t HEADER = 60;

    std::vector<uint8_t> header;  /* bytes [0, 60) of the original packet */
    std::vector<Arg> args;

    bool Parse(const uint8_t* data, size_t len) {
        header.clear();
        args.clear();
        if (!data || len < HEADER + 1) return false;

        header.assign(data, data + HEADER);
        const uint8_t count = data[HEADER];
        size_t cur = HEADER + 1;

        for (uint8_t i = 0; i < count; ++i) {
            if (cur + 2 > len) return false;
            Arg a;
            a.index = data[cur];
            a.type = data[cur + 1];
            cur += 2;

            size_t size = 0;
            switch (a.type) {
                case FLOAT: case UINT: case INT: size = 4; break;
                case VEC2: case INT64: size = 8; break;
                case VEC3: size = 12; break;
                case STRING: {
                    if (cur + 4 > len) return false;
                    uint32_t slen = 0;
                    std::memcpy(&slen, data + cur, 4);
                    if (slen > len - cur - 4) return false;
                    size = 4 + static_cast<size_t>(slen);
                    break;
                }
                default: return false;  /* unknown type: cannot know its size */
            }
            if (size > len - cur) return false;
            a.raw.assign(data + cur, data + cur + size);
            cur += size;
            args.push_back(std::move(a));
        }
        return true;
    }

    size_t Size() const { return args.size(); }

    int NetID() const {
        int v = -1;
        if (header.size() >= 12) std::memcpy(&v, header.data() + 8, 4);
        return v;
    }

    /* --- readers (false / default on a type mismatch) --------------------- */
    bool IsString(size_t i) const { return i < args.size() && args[i].type == STRING; }

    std::string String(size_t i) const {
        if (!IsString(i)) return {};
        return std::string(reinterpret_cast<const char*>(args[i].raw.data()) + 4, args[i].raw.size() - 4);
    }

    bool Int(size_t i, int32_t& out) const {
        if (i >= args.size() || (args[i].type != INT && args[i].type != UINT)) return false;
        std::memcpy(&out, args[i].raw.data(), 4);
        return true;
    }

    bool Vec3At(size_t i, float out[3]) const {
        if (i >= args.size() || args[i].type != VEC3) return false;
        std::memcpy(out, args[i].raw.data(), 12);
        return true;
    }

    std::string Function() const { return String(0); }

    /* --- writers ----------------------------------------------------------- */
    void SetString(size_t i, const std::string& v) {
        if (!IsString(i)) return;
        const uint32_t slen = static_cast<uint32_t>(v.size());
        args[i].raw.resize(4 + v.size());
        std::memcpy(args[i].raw.data(), &slen, 4);
        if (!v.empty()) std::memcpy(args[i].raw.data() + 4, v.data(), v.size());
    }

    void SetInt(size_t i, int32_t v) {
        if (i >= args.size() || (args[i].type != INT && args[i].type != UINT)) return;
        std::memcpy(args[i].raw.data(), &v, 4);
    }

    void SetVec3Component(size_t i, int component, float v) {
        if (i >= args.size() || args[i].type != VEC3 || component < 0 || component > 2) return;
        std::memcpy(args[i].raw.data() + component * 4, &v, 4);
    }

    std::vector<uint8_t> Build() const {
        std::vector<uint8_t> out(header);
        out.resize(HEADER);
        out.push_back(static_cast<uint8_t>(args.size()));
        for (const Arg& a : args) {
            out.push_back(a.index);
            out.push_back(a.type);
            out.insert(out.end(), a.raw.begin(), a.raw.end());
        }
        const uint32_t extra = static_cast<uint32_t>(out.size() - HEADER);
        std::memcpy(out.data() + 56, &extra, 4);
        return out;
    }

    /* Caller must hold Network.peer_mutex (the network thread already does). */
    void Send(ENetPeer* peer) const {
        if (!peer || peer->state != ENET_PEER_STATE_CONNECTED) return;
        const std::vector<uint8_t> bytes = Build();
        ENetPacket* p = enet_packet_create(bytes.data(), bytes.size(), ENET_PACKET_FLAG_RELIABLE);
        if (p) enet_peer_send(peer, 0, p);
    }
};
